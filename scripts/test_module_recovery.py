"""Test ESP32-S3 ELF crash recovery. --live replaces both stored modules and reboots the LAN board."""
import argparse
import base64
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile

from test_board import Client
from test_native_lifecycle import active, control, snapshot

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = Path(__file__).with_name("fixtures")
NAMES = ("recovery_baseline", "recovery_fault")


def compile_fixtures(sdk, output_dir, compiler):
    sources = [FIXTURES / (name + ".c") for name in NAMES]
    subprocess.run([sys.executable, str(sdk / "build.py"), "--cc", compiler, "--debug",
                    "--out", str(output_dir), "--", *map(str, sources)], cwd=sdk, check=True)
    return [(output_dir / (name + ".app.elf")).read_bytes() for name in NAMES]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def binutil(compiler, name):
    found = shutil.which(compiler)
    if not found:
        raise ValueError("The target compiler was not found")
    path = Path(found)
    return path.with_name(path.name.removesuffix(path.suffix).removesuffix("gcc") + name + path.suffix)


def text_section(compiler, elf):
    table = subprocess.check_output([binutil(compiler, "readelf"), "-SW", elf], text=True)
    section = re.search(r"\[\s*\d+\]\s+\.text\s+PROGBITS\s+([\da-f]+)\s+[\da-f]+\s+([\da-f]+)", table, re.I)
    if not section:
        raise ValueError("Debug ELF has no .text section")
    return tuple(int(v, 16) for v in section.groups())


def source_frame(compiler, elf, crash):
    text, size = text_section(compiler, elf)
    base = crash["text_base"]
    assert isinstance(base, int) and base > 0
    for pc in crash["pcs"]:
        if not base <= pc < base + size:
            continue
        address = text + pc - base
        output = subprocess.check_output([binutil(compiler, "addr2line"), "-f", "-e", elf, hex(address)], text=True)
        function, _, location = output.strip().partition("\n")
        if function.startswith("recovery_trap_site") and re.search(r"recovery_fault\.c:[1-9][0-9]*", location):
            return {"pc": hex(pc), "elf_pc": hex(address), "function": function, "location": Path(location).name}
    raise AssertionError("No recorded PC symbolized to the deliberate fixture trap")


def job_args(board):
    return {"device_id": board["device_id"], "request_id": str(uuid.uuid4())}


def deploy(client, board, image):
    artifact = client.upload(image, "elf", board["device_id"],
                             **{k: board[k] for k in ("host_abi", "target", "build_profile")})
    result = client.job("deploy_module", **job_args(board), expected_active=active(board), artifact_id=artifact,
                        inventory_revision=board["inventory_revision"])
    dep = result["deployment_id"]
    board = snapshot(client, lambda s: active(s) == dep, "deployment was not acknowledged")
    assert board["active_deployment"]["artifact_id"] == artifact
    assert board["active_deployment"]["sha256"] == sha(image)
    return board


def invoke(client, board, operation):
    return client.job("invoke_module", **job_args(board), operation=operation, arguments={},
                      input_ids=[], deployment_id=active(board))


def wait_crash_job(client, job_id):
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        job = client.tool("get_job", job_id=job_id)
        if job.get("last_crash") and job["state"] == "failed":
            assert job["error"]["code"] == "MODULE_CRASH"
            return job["last_crash"]
        if job["state"] == "succeeded":
            raise AssertionError("The deliberate trap returned a successful invocation")
        time.sleep(0.5)
    raise TimeoutError("The invocation job never received the board's crash attribution")


def cleanup(client, hashes):
    board = snapshot(client, lambda s: True, "Board unavailable during recovery cleanup")
    running = board.get("active_deployment") or {}
    if running.get("sha256") in hashes:
        control(client, board, "stop_module")
    elif not running and board.get("persistence", {}).get("autostart"):
        prev = board.get("previous_deployment") or {}
        if prev.get("sha256") in hashes:
            control(client, board, "rollback_module", expected_previous=prev["deployment_id"])
            board = snapshot(client, lambda s: (s.get("active_deployment") or {}).get("sha256") in hashes,
                             "Could not activate the test image for cleanup")
            control(client, board, "stop_module")


def run_live(compiler, work):
    client = Client()
    board = snapshot(client, lambda b: b["host_abi"] == "antenna-host@2", "No v2 board at the local Relay")
    ref = client.tool("get_skill", skill_id=board["skill_ids"]["platform"])["attachments"][0]
    package = client.download(ref)
    assert len(package) == ref["size_bytes"] and sha(package) == ref["sha256"]
    sdk = work / "sdk"
    sdk.mkdir()
    with zipfile.ZipFile(io.BytesIO(package)) as zipped:
        zipped.extractall(sdk)
    bins = compile_fixtures(sdk, work, compiler)
    hashes = [sha(b) for b in bins]
    try:
        board = deploy(client, board, bins[0])
        baseline_id = active(board)
        first_boot = board["boot_id"]
        board = snapshot(client, lambda b: active(b) == baseline_id and b["persistence"]["state"] == "confirmed",
                         "Baseline did not pass its 30-second qualification")
        board = deploy(client, board, bins[1])
        assert board["persistence"]["state"] == "probation"
        original_fault_id = active(board)
        prior_artifact = board["active_deployment"]["artifact_id"]
        result = invoke(client, board, "finish_with_output")
        assert result["value"]["bytes"] == 12288
        out = client.tool("read_output", output_id=result["output_ids"][0])
        content = client.download(out["download"]) if "download" in out else base64.b64decode(out["base64"])
        assert content == bytes((i * 13 + 7) & 255 for i in range(12288))
        board = snapshot(client, lambda b: not active(b) and b["persistence"]["state"] == "completed",
                         "Clean completion did not release the runtime after sending the output")
        assert board["persistence"]["current"]["sha256"] == hashes[1]
        print("Clean completion returned bytes", len(content), sha(content), flush=True)
        control(client, board, "reboot_device")
        board = snapshot(client, lambda b: b["boot_id"] != first_boot and active(b), "Normal reboot did not restore")
        assert active(board) != original_fault_id and board["active_deployment"]["sha256"] == hashes[1]
        assert board["active_deployment"]["artifact_id"] == prior_artifact
        fault_boot, fault_dep = board["boot_id"], active(board)
        timing = invoke(client, board, "startup_time")["value"]
        timing["wifi_init_ms"] = board["metrics"]["wifi_init_uptime_ms"]
        timing["first_wss_ms"] = board["metrics"]["first_wss_connect_uptime_ms"]
        assert 0 < timing["started_ms"] <= timing["wifi_init_ms"] < timing["first_wss_ms"] <= timing["now_ms"]
        print("Autonomous restore timing", fault_boot, json.dumps(timing), flush=True)
        job_id = client.tool("invoke_module", **job_args(board), deployment_id=fault_dep,
                             operation="trigger_test_fault", arguments={}, input_ids=[])["job_id"]
        board = snapshot(client, lambda b: b["boot_id"] != fault_boot and
                         (b.get("last_crash") or {}).get("job_id") == job_id, "Expected module crash did not reconnect")
        crash = wait_crash_job(client, job_id)
        assert not active(board) and board["persistence"]["autostart"] is False
        assert crash == board["last_crash"] and crash["boot_id"] == fault_boot
        assert crash["deployment_id"] == fault_dep and crash["artifact_id"] == prior_artifact
        assert crash["phase"] == "invoke" and crash["reason"] == "panic"
        assert any("recovery fixture entering deliberate trap" in s for s in crash["log_tail"])
        frame = source_frame(compiler, work / "recovery_fault.debug.elf", crash)
        previous = board["previous_deployment"]
        assert previous["deployment_id"] == baseline_id and previous["sha256"] == hashes[0]
        control(client, board, "rollback_module", expected_previous=baseline_id)
        board = snapshot(client, lambda b: (b.get("active_deployment") or {}).get("sha256") == hashes[0],
                         "Manual rollback did not activate the healthy baseline")
        assert active(board) not in (baseline_id, fault_dep, original_fault_id)
        assert invoke(client, board, "ping")["value"] == {"healthy": True}
        print(json.dumps({"job_id": job_id, "fault_boot": fault_boot, "recovered_boot": board["boot_id"],
                          "fault_activation": fault_dep, "rollback_activation": active(board),
                          "sdk_sha256": ref["sha256"], "artifact_sha256": hashes[1], "frame": frame,
                          "restored_startup_ms": timing["started_ms"]}), flush=True)
    finally:
        cleanup(client, hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--live", action="store_true", help="Run on the provisioned LAN board with exclusive access")
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        if args.live:
            run_live(args.cc, work)
        else:
            bins = compile_fixtures(ROOT / "sdk", work, args.cc)
            text, size = text_section(args.cc, work / "recovery_fault.debug.elf")
            symbols = subprocess.check_output([binutil(args.cc, "nm"), "-n", work / "recovery_fault.debug.elf"], text=True)
            site = re.search(r"^([0-9a-f]+)\s+[tT]\s+recovery_trap_site\b", symbols, re.M)
            if not site:
                raise ValueError("Fault fixture has no debug trap-site symbol")
            synthetic_base = 0x42000000
            pc = int(site[1], 16)
            assert text <= pc < text + size
            frame = source_frame(args.cc, work / "recovery_fault.debug.elf",
                                 {"pcs": [synthetic_base + pc - text], "text_base": synthetic_base})
            print(json.dumps({"built_sha256": [sha(b) for b in bins], "symbolization_self_test": frame}))


if __name__ == "__main__":
    main()
