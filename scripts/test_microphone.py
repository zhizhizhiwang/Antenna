"""Record speech from the CAM12 on the provisioned LAN board and save the verified WAV."""
import argparse
import datetime as dt
import hashlib
import io
import subprocess
import sys
import time
import uuid
import wave

from test_board import Client, ROOT, RUN
from test_native_lifecycle import active, snapshot
from test_peripherals import output_bytes


def prepare(client, compiler):
    board = snapshot(client, lambda b: "cam12_usb" in {p["instance_id"] for p in b["peripherals"]},
                     "CAM12 missing from the reported inventory")
    out = ROOT / "build/peripheral-acceptance"
    subprocess.run([sys.executable, ROOT / "sdk/build.py", "--cc", compiler, "--out", out,
                    ROOT / "sdk/peripherals/cam12_media.c"], check=True)
    image = (out / "cam12_media.app.elf").read_bytes()
    if (board.get("active_deployment") or {}).get("sha256") != hashlib.sha256(image).hexdigest():
        meta = {k: board[k] for k in ("target", "host_abi", "build_profile")}
        artifact = client.upload(image, "elf", board["device_id"], **meta)
        result = client.job("deploy_module", device_id=board["device_id"], artifact_id=artifact,
                            inventory_revision=board["inventory_revision"], expected_active=active(board),
                            request_id=str(uuid.uuid4()))
        dep = result["deployment_id"]
    else:
        dep = active(board)
    board = snapshot(client, lambda b: active(b) == dep and b["persistence"]["state"] == "confirmed",
                     "microphone ELF failed Flash qualification")
    print("Microphone module ready", board["boot_id"], dep, flush=True)


def record(client, millis, action):
    board = client.tool("inspect_device")
    manifest = (board.get("active_deployment") or {}).get("operations", [])
    if not board.get("online") or not {"start_recording", "read_recording"} <= {op["name"] for op in manifest}:
        raise ValueError("Prepare the CAM12 recording module first")

    def call(operation, **arguments):
        return client.job("invoke_module", device_id=board["device_id"], deployment_id=active(board),
                          operation=operation, arguments=arguments, request_id=str(uuid.uuid4()))

    if action != "fetch":
        status = call("start_recording", duration_ms=millis)["value"]
        print("Recording started", status, flush=True)
        if action == "start":
            return
    # A separate fetch can follow a recording of any supported duration.
    deadline = time.monotonic() + (12 if action == "fetch" else millis / 1000) + 8
    while time.monotonic() < deadline:
        state = call("recording_status")["value"]
        if state["state"] == "completed":
            break
        if state["state"] in ("failed", "cancelled", "idle"):
            raise RuntimeError(state)
        time.sleep(.6)
    else:
        raise TimeoutError("Board did not finish audio capture")
    raw = output_bytes(client, call("read_recording"))
    with wave.open(io.BytesIO(raw), "rb") as audio:
        rate, frames, channels = audio.getframerate(), audio.getnframes(), audio.getnchannels()
        assert audio.getsampwidth() == 2 and channels == 1 and rate == 16000
        assert state["dropped_packets"] == 0 and frames == state["recorded_frames"] == state["total_frames"]
        if action != "fetch":
            assert frames == rate * millis // 1000
    path = RUN / ("cam12-speech-" + dt.datetime.now().strftime("%Y%m%d-%H%M%S") + ".wav")
    path.write_bytes(raw)
    print(path, frames, "frames,", state["dropped_packets"], "dropped packets,", hashlib.sha256(raw).hexdigest(), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("prepare", "record", "start", "fetch"))
    parser.add_argument("--duration-ms", type=int, default=12000, choices=range(100, 12001), metavar="100..12000")
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    args = parser.parse_args()
    client = Client()
    if args.action == "prepare":
        prepare(client, args.cc)
    else:
        record(client, args.duration_ms, args.action)
