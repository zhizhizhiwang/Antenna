"""Exercise the SG90 and joystick on an idle, operator-configured production board."""
import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time
import uuid
import zipfile

from agent_bytes import Transfers
from production_config import DEFAULT_RELAY_ENV, PRODUCTION_ORIGIN, read_relay_env
from test_board import Client, RUN
from test_native_lifecycle import active, control


CONTROLS = {
    "servo": ("servo_sg90", "device/servo-sg90@1", "sg90", {"pwm": 16}, {"set_pulse_us", "release"}),
    "joystick": ("joystick_xy", "device/joystick-xy@1", "joystick",
                 {"x": 6, "y": 7, "sw": 15, "power": 17}, {"read_joystick"}),
}
PLATFORM = "platform/antenna-s3-build@3"
SAMPLE_SECONDS = 30


def inspect(client, device, boot):
    board = client.tool("inspect_device", device_id=device)
    if not board.get("online") or board.get("device_id") != device or board.get("boot_id") != boot:
        raise RuntimeError("Expected the online production device and the specified serial boot ID")
    return board


def check_board(board, modes):
    if active(board):
        raise RuntimeError("The board must be idle before starting this acceptance run")
    if ((board.get("target"), board.get("host_abi"), board.get("build_profile")) !=
            ("esp32s3", "antenna-host@2", "antenna-s3-build@3") or board["skill_ids"]["platform"] != PLATFORM):
        raise ValueError("Expected an ESP32-S3 with the profile 3 SDK")
    peripherals = {p["instance_id"]: p for p in board["peripherals"]}
    for mode in modes:
        instance, skill, _, pins, _ = CONTROLS[mode]
        p = peripherals.get(instance)
        if instance not in board.get("supported_peripheral_ids", []) or not p or p.get("skill_id") != skill:
            raise RuntimeError(f"Select {instance} on the demo page and wait for board confirmation")
        actual = {k: v["gpio"] for k, v in p["binding"]["signals"].items()}
        if actual != pins:
            raise RuntimeError(f"{instance} wiring differs from the SDK example")


def build_examples(archive, directory, compiler, modes):
    names = [CONTROLS[mode][2] for mode in modes]
    sources = [f"peripherals/{name}.c" for name in names]
    # Extract only the recipe, headers and sources used by this specific build.
    with zipfile.ZipFile(archive) as sdk:
        for name in ["build.py", "exports.def", "profile.c", "include/antenna_host.h", "native-headers.zip", *sources]:
            info = sdk.getinfo(name)
            limit = 12 << 20 if name == "native-headers.zip" else 128 << 10
            if info.file_size > limit or sdk.namelist().count(name) != 1:
                raise ValueError(f"Unexpected SDK member: {name}")
            path = directory / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(sdk.read(info))
    subprocess.run([sys.executable, "-I", directory / "build.py", "--cc", compiler,
                    "--out", directory, *(directory / src for src in sources)], check=True)
    return {mode: directory / f"{CONTROLS[mode][2]}.app.elf" for mode in modes}


@contextmanager
def running_example(client, board, artifact, digest, mode):
    device, boot = board["device_id"], board["boot_id"]
    latest = inspect(client, device, boot)
    check_board(latest, [mode])
    if latest["inventory_revision"] != board["inventory_revision"]:
        raise RuntimeError("Inventory changed while preparing the examples")
    ref = client.tool("deploy_module", device_id=device, artifact_id=artifact, expected_active=None,
                      inventory_revision=latest["inventory_revision"], request_id=str(uuid.uuid4()))
    dep = ref["deployment_id"]
    try:
        client.wait_job(ref)
        running = inspect(client, device, boot).get("active_deployment") or {}
        operations = {op["name"] for op in running.get("operations", [])}
        if (running.get("deployment_id") != dep or running.get("sha256") != digest
                or not CONTROLS[mode][4] <= operations):
            raise RuntimeError("Board did not confirm this ELF and its expected operations")
        print(f"{mode} deployment {dep}, ELF SHA-256 {digest}", flush=True)

        def invoke(name, **arguments):
            return client.job("invoke_module", device_id=device, deployment_id=dep, operation=name,
                              request_id=str(uuid.uuid4()), arguments=arguments)["value"]

        yield invoke
    finally:
        current = inspect(client, device, boot)
        if active(current) == dep:
            control(client, current, "stop_module")
            current = inspect(client, device, boot)
        if active(current) is not None:
            raise RuntimeError("Another deployment is active; the board did not return to idle")
        print("IDLE CONFIRMED. Check the onboard RGB has returned to white.", flush=True)


def exercise_servo(invoke):
    print("SERVO WINDOW START. Observe a small movement around center, then release.", flush=True)
    try:
        for width in (1500, 1450, 1550, 1500):
            result = invoke("set_pulse_us", pulse_us=width)
            if result.get("enabled") is not True or (result.get("frequency_hz"), result.get("pulse_us")) != (50, width):
                raise RuntimeError(f"Servo did not acknowledge a 50 Hz command of {width} us")
            print("Servo command acknowledged:", width, "us", flush=True)
            time.sleep(.5)
    finally:
        if invoke("release").get("enabled") is not False:
            raise RuntimeError("Servo PWM release was not acknowledged")
        print("SERVO WINDOW END. Board acknowledged PWM release.", flush=True)


def exercise_joystick(invoke, directory):
    print(f"JOYSTICK WINDOW START ({SAMPLE_SECONDS} s). Move both axes through their travel "
          "and hold the switch for several seconds, then release it.", flush=True)
    start = time.monotonic()
    samples = []
    try:
        with (directory / "joystick.jsonl").open("x", encoding="utf-8") as output:
            while time.monotonic() - start < SAMPLE_SECONDS:
                value = invoke("read_joystick")
                x, y, pressed = (value.get(k) for k in ("x_raw", "y_raw", "pressed"))
                if not (type(x) is int and 0 <= x <= 4095 and type(y) is int and 0 <= y <= 4095 and type(pressed) is bool):
                    raise ValueError("Unexpected joystick sample")
                sample = dict(elapsed_s=round(time.monotonic() - start, 3), x=x, y=y, pressed=pressed)
                samples.append(sample)
                output.write(json.dumps(sample) + "\n")
                output.flush()
                time.sleep(.15)
    finally:
        print(f"JOYSTICK WINDOW END. Received {len(samples)} samples.", flush=True)
    spans = {axis: [min(s[axis] for s in samples), max(s[axis] for s in samples)] for axis in ("x", "y")}
    states = {s["pressed"] for s in samples}
    print("Observed ranges", spans, "pressed", True in states, "released", False in states, flush=True)
    if any(hi - lo < 512 for lo, hi in spans.values()) or states != {True, False}:
        raise ValueError("Need at least 512 counts of travel on both axes and both switch states")


def run(args):
    creds = read_relay_env(args.env_file, ("ANTENNA_DEVICE_ID", "ANTENNA_AGENT_TOKEN"))
    client = Client(origin=PRODUCTION_ORIGIN, agent_token=creds["ANTENNA_AGENT_TOKEN"])
    device = creds["ANTENNA_DEVICE_ID"]
    modes = tuple(CONTROLS) if args.mode == "all" else (args.mode,)
    board = inspect(client, device, str(args.expect_boot))
    check_board(board, modes)
    directory = RUN / "controls" / str(uuid.uuid4())
    directory.mkdir(parents=True)
    print("Board", device, "boot", board["boot_id"], "evidence", directory, flush=True)
    for mode in modes:
        skill = client.tool("get_skill", skill_id=CONTROLS[mode][1])
        if skill.get("skill_id") != CONTROLS[mode][1] or not skill.get("body"):
            raise ValueError(f"Missing {mode} wiring Skill")
    skill = client.tool("get_skill", skill_id=PLATFORM)
    ref, = [r for r in skill["attachments"] if r["name"] == "antenna-sdk.zip"]
    transfers = Transfers(directory)
    sdk = transfers.download(ref["url"], ref["download_token"], "sdk.zip", ref["sha256"])
    if sdk["size_bytes"] != ref["size_bytes"]:
        raise ValueError("SDK size differs from the official attachment")
    print("Verified SDK SHA-256", sdk["sha256"], flush=True)
    images = build_examples(directory / "sdk.zip", directory, args.cc, modes)
    for mode, path in images.items():
        data = path.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        profile = {k: board[k] for k in ("target", "build_profile", "host_abi")}
        ticket = client.tool("prepare_upload", kind="elf", device_id=device, sha256=digest, size_bytes=len(data),
                             media_type="application/octet-stream", **profile)
        uploaded = transfers.upload(ticket["put_url"], ticket["upload_token"], path.name, digest)
        with running_example(client, board, uploaded["artifact_id"], digest, mode) as invoke:
            if mode == "servo":
                exercise_servo(invoke)
            else:
                exercise_joystick(invoke, directory)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", nargs="?", choices=("all", "servo", "joystick"), default="all")
    parser.add_argument("--expect-boot", required=True, type=uuid.UUID, help="Boot UUID from the board's serial log")
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    parser.add_argument("--env-file", type=Path, default=DEFAULT_RELAY_ENV)
    run(parser.parse_args())
