"""Run the SPI display or USB probe ELF on the provisioned LAN demonstration board."""
import argparse
import base64
import hashlib
from html.parser import HTMLParser
import io
import json
import math
import os
import struct
import subprocess
import sys
import time
import uuid
import wave

from test_board import Client, ROOT, RUN
from test_native_lifecycle import active, control, snapshot


class DemoForm(HTMLParser):
    def __init__(self):
        super().__init__()
        self.fields = {}

    def handle_starttag(self, tag, attrs):
        values = dict(attrs)
        if tag == "input" and values.get("type") == "hidden":
            self.fields[values["name"]] = values["value"]


def select_peripherals(client, board, extra):
    cfg = json.loads((RUN / "relay.json").read_text(encoding="utf-8"))
    origin = cfg["ANTENNA_BASE_URL"]
    password = cfg.get("ANTENNA_DEMO_PASSWORD") or os.environ.get("ANTENNA_DEMO_PASSWORD")
    if not password:
        raise ValueError("Set ANTENNA_DEMO_PASSWORD for both the LAN Relay and its peripheral test client")
    auth = ("demo", password)
    url = origin + "/_demo/peripherals"
    page = client.http.get(url, auth=auth, timeout=5)
    page.raise_for_status()
    form = DemoForm()
    form.feed(page.text)
    chosen = {p["instance_id"] for p in board["peripherals"]} | set(extra)
    if chosen == {p["instance_id"] for p in board["peripherals"]} and int(form.fields["revision"]) == board["inventory_revision"]:
        return board
    result = client.http.post(url, headers={"Origin": origin}, auth=auth, data={
        "action": "save", "revision": form.fields["revision"], "csrf": form.fields["csrf"],
        "peripheral": sorted(chosen),
    }, timeout=10)
    result.raise_for_status()
    applied = DemoForm()
    applied.feed(result.text)
    revision = int(applied.fields["revision"])
    return snapshot(client, lambda s: s["inventory_revision"] == revision and
                    chosen == {p["instance_id"] for p in s["peripherals"]},
                    "device did not confirm the demo inventory", 20)


def output_bytes(client, result):
    response = client.rpc("tools/call", {"name": "read_output", "arguments": {"output_id": result["output_ids"][0]}})
    if response.get("isError"):
        raise RuntimeError(response["content"])
    ref = response["structuredContent"]
    if "download" in ref:
        raw = client.download(ref["download"])
    elif "base64" in ref:
        raw = base64.b64decode(ref["base64"], validate=True)
    else:
        images = [item["data"] for item in response["content"]
                  if item["type"] == "image" and item["mimeType"] == ref["media_type"]]
        if len(images) != 1:
            raise ValueError("Expected one inline MCP image")
        raw = base64.b64decode(images[0], validate=True)
    if hashlib.sha256(raw).hexdigest() != ref["sha256"]:
        raise ValueError("Device output digest mismatch")
    return raw


def check_media(client, board, instance, out):
    from PIL import Image

    def invoke(operation, arguments=None, inputs=None):
        return client.job("invoke_module", device_id=board["device_id"], deployment_id=instance,
                          operation=operation, arguments=arguments or {}, input_ids=inputs or [],
                          request_id=str(uuid.uuid4()))

    deadline = time.monotonic() + 10
    while True:
        info = invoke("media_info")["value"]
        if info["connected"]:
            break
        if time.monotonic() >= deadline:
            raise TimeoutError("S3 did not enumerate a camera")
        time.sleep(.25)
    print("Negotiated modes", info, flush=True)
    failures = []
    try:
        image = output_bytes(client, invoke("capture_photo"))
        with Image.open(io.BytesIO(image)) as frame:
            frame.load()
            assert frame.size == (info["width"], info["height"])
            (out / ("cam12." + {"JPEG": "jpg", "BMP": "bmp"}[frame.format])).write_bytes(image)
            print("Decoded", frame.format, frame.size, len(image), "bytes", flush=True)
    except (RuntimeError, OSError, ValueError, AssertionError) as exc:
        failures.append(f"Camera: {exc}")
    try:
        audio = output_bytes(client, invoke("record_audio", {"duration_ms": 500}))
        with wave.open(io.BytesIO(audio), "rb") as wav:
            assert (wav.getframerate(), wav.getnchannels(), wav.getsampwidth()) == (
                info["mic_hz"], info["mic_channels"], 2)
            frames = wav.getnframes()
            assert frames > 0
            samples = struct.iter_unpack("<h", wav.readframes(frames))
            peak = max(abs(sample[0]) for sample in samples)
        (out / "cam12-recording.wav").write_bytes(audio)
        print("Microphone", frames, "frames, peak amplitude", peak, flush=True)
    except (RuntimeError, OSError, ValueError, AssertionError, wave.Error) as exc:
        failures.append(f"Microphone: {exc}")
    try:
        rate, channels = info["speaker_hz"], info["speaker_channels"]
        assert rate > 0 and channels in (1, 2)
        tone = io.BytesIO()
        with wave.open(tone, "wb") as wav:
            wav.setparams((channels, 2, rate, 0, "NONE", "not compressed"))
            count = rate // 2
            wav.writeframes(b"".join(
                struct.pack("<h", round(2500 * math.sin(2 * math.pi * 660 * i / rate))) * channels
                for i in range(count)))
        input_id = client.upload(tone.getvalue(), "input", board["device_id"], deployment_id=instance)
        print("Speaker transfer", invoke("play_audio", inputs=[input_id])["value"], flush=True)
    except (RuntimeError, OSError, ValueError, AssertionError) as exc:
        failures.append(f"Speaker: {exc}")
    if failures:
        raise RuntimeError("\n".join(failures))


def run(args):
    client = Client()
    board = snapshot(client, lambda s: s["host_abi"] == "antenna-host@2", "v2 board is offline")
    if active(board):
        control(client, board, "stop_module")
        board = snapshot(client, lambda s: not active(s), "previous module still active")
    selected = "st7789_gmt020" if args.peripheral == "screen" else "cam12_usb"
    board = select_peripherals(client, board, [selected])
    sample, operation = {"screen": ("st7789", "draw_test_pattern"),
                         "camera": ("cam12_probe", "read_descriptors"),
                         "media": ("cam12_media", "media_info")}[args.peripheral]
    out = ROOT / "build" / "peripheral-acceptance"
    subprocess.run([sys.executable, ROOT / "sdk/build.py", "--cc", args.cc, "--out", out,
                    "--debug", ROOT / "sdk/peripherals" / (sample + ".c")], check=True)
    binary = (out / (sample + ".app.elf")).read_bytes()
    meta = {k: board[k] for k in ("target", "build_profile", "host_abi")}
    image = client.upload(binary, "elf", board["device_id"], **meta)
    deployed = client.job("deploy_module", device_id=board["device_id"], artifact_id=image,
                          expected_active=active(board), inventory_revision=board["inventory_revision"],
                          request_id=str(uuid.uuid4()))
    instance = deployed["deployment_id"]
    if args.peripheral == "media":
        check_media(client, board, instance, out)
        return
    # Each probe call reads state on the S3 without changing the USB device.
    deadline = time.monotonic() + 8
    while True:
        try:
            result = client.job("invoke_module", device_id=board["device_id"], deployment_id=instance,
                                operation=operation, arguments={}, request_id=str(uuid.uuid4()))
        except RuntimeError as exc:
            if sample != "cam12_probe" or "No enumerated USB device" not in str(exc) or time.monotonic() >= deadline:
                raise
            time.sleep(.5)
        else:
            break
    print(sample, board["boot_id"], instance, result["value"])
    if sample == "st7789":
        assert result["value"]["bytes_written"] == 240 * 320 * 2
    else:
        raw = output_bytes(client, result)
        assert len(raw) == result["value"]["configuration_bytes"]
        (out / "cam12-config.bin").write_bytes(raw)
        print("Active USB configuration", len(raw), "bytes", hashlib.sha256(raw).hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("peripheral", choices=("screen", "camera", "media"))
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    run(parser.parse_args())
