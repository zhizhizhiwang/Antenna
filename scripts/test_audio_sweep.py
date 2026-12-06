"""Play a continuous 30-second linear chirp through the CAM12 USB speaker."""
import argparse
from array import array
import hashlib
import math
import subprocess
import sys
import time
import uuid
import wave

from test_board import Client, ROOT
from test_native_lifecycle import active, snapshot


RATE = 16000
SECONDS = 30
END_HZ = 8000
OUT = ROOT / "build/peripheral-acceptance"


def generate():
    OUT.mkdir(parents=True, exist_ok=True)
    path = OUT / "cam12-sweep-0-8000Hz.wav"
    samples = array("h")
    total = RATE * SECONDS
    fade = RATE // 20
    for frame in range(total):
        t = frame / RATE
        phase = math.pi * (END_HZ / SECONDS) * t * t
        envelope = min(1.0, frame / fade, (total - 1 - frame) / fade)
        samples.append(round(11796 * envelope * math.sin(phase)))
    if sys.byteorder != "little":
        samples.byteswap()
    with wave.open(str(path), "wb") as wav:
        wav.setparams((1, 2, RATE, total, "NONE", "not compressed"))
        wav.writeframes(samples.tobytes())
    print(path, total, "frames", hashlib.sha256(path.read_bytes()).hexdigest(), flush=True)
    return path


def run(compiler, wav, repeat, volume_db):
    client = Client()
    board = snapshot(client, lambda s: "cam12_usb" in {p["instance_id"] for p in s["peripherals"]},
                     "CAM12 missing from the board inventory")
    instance = active(board)
    if repeat:
        operations = (board.get("active_deployment") or {}).get("operations", [])
        if "start_playback" not in {op["name"] for op in operations}:
            raise ValueError("Deploy the CAM12 long-playback module first")
    else:
        subprocess.run([sys.executable, ROOT / "sdk/build.py", "--cc", compiler, "--out", OUT,
                        ROOT / "sdk/peripherals/cam12_media.c"], check=True)
        elf = (OUT / "cam12_media.app.elf").read_bytes()
        if (board.get("active_deployment") or {}).get("sha256") != hashlib.sha256(elf).hexdigest():
            meta = {key: board[key] for key in ("target", "build_profile", "host_abi")}
            artifact = client.upload(elf, "elf", board["device_id"], **meta)
            deployed = client.job("deploy_module", device_id=board["device_id"], artifact_id=artifact,
                                  expected_active=instance, inventory_revision=board["inventory_revision"],
                                  request_id=str(uuid.uuid4()))
            instance = deployed["deployment_id"]
    snapshot(client, lambda s: active(s) == instance and s["persistence"]["state"] == "confirmed",
             "module qualification failed before USB playback")

    def invoke(operation, inputs=None, arguments=None):
        return client.job("invoke_module", device_id=board["device_id"], deployment_id=instance,
                          operation=operation, input_ids=inputs or [], arguments=arguments or {},
                          request_id=str(uuid.uuid4()))["value"]

    deadline = time.monotonic() + 12
    while True:
        info = invoke("media_info")
        if info.get("connected"):
            if (info.get("speaker_hz"), info.get("speaker_channels")) != (RATE, 1):
                raise ValueError("The CAM12 did not advertise mono 16 kHz playback")
            break
        if time.monotonic() >= deadline:
            raise TimeoutError("CAM12 USB enumeration")
        time.sleep(.3)
    if volume_db is not None:
        print("Speaker level", invoke("set_speaker_level", arguments={"volume_db256": volume_db * 256}), flush=True)
    audio = client.upload(wav.read_bytes(), "input", board["device_id"], deployment_id=instance)
    print("Playback started", invoke("start_playback", [audio]), flush=True)
    deadline = time.monotonic() + SECONDS + 12
    while time.monotonic() < deadline:
        state = invoke("playback_status")
        print(state, flush=True)
        if state.get("state") == "completed":
            assert state["playback_frames"] == RATE * SECONDS and state["dropped_packets"] == 0
            return
        if state.get("state") == "failed":
            raise RuntimeError(state)
        time.sleep(2)
    raise TimeoutError("USB playback did not confirm the final frames")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    parser.add_argument("--generate-only", action="store_true")
    parser.add_argument("--repeat", action="store_true", help="Replay using the active CAM12 module")
    parser.add_argument("--volume-db", type=int, help="Request a device-supported speaker gain in dB")
    args = parser.parse_args()
    path = generate()
    if not args.generate_only:
        run(args.cc, path, args.repeat, args.volume_db)
