"""Exercise v2 module persistence and guarded controls on the provisioned LAN board."""
import argparse
import hashlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile

from test_board import Client, echo_object


def snapshot(client, predicate, description, timeout=65):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        board = client.tool("inspect_device")
        if board.get("online") and predicate(board):
            return board
        time.sleep(0.5)
    raise TimeoutError(description)


def active(board):
    return (board.get("active_deployment") or {}).get("deployment_id")


def control(client, board, name, **extra):
    args = dict(device_id=board["device_id"], expected_boot_id=board["boot_id"],
                expected_active=active(board), request_id=str(uuid.uuid4()), **extra)
    if name != "reboot_device":
        return client.job(name, **args)
    # The board can drop Wi-Fi before the ACK arrives. Keep the same job and
    # allow its authenticated receipt on the next boot to resolve uncertainty.
    job_id = client.tool(name, **args)["job_id"]
    deadline = time.monotonic() + 95
    while time.monotonic() < deadline:
        job = client.tool("get_job", job_id=job_id)
        if job["state"] == "succeeded":
            return job["result"]
        if job["state"] == "failed":
            raise RuntimeError(f"Reboot {job_id} failed: {job.get('error', {}).get('code')}")
        time.sleep(0.5)
    raise TimeoutError(f"No confirmed reboot receipt for {job_id}")


def run(compiler):
    client = Client()
    board = snapshot(client, lambda s: s["host_abi"] == "antenna-host@2", "v2 board unavailable")
    ref = client.tool("get_skill", skill_id=board["skill_ids"]["platform"])["attachments"][0]
    package = client.download(ref)
    if hashlib.sha256(package).hexdigest() != ref["sha256"]:
        raise ValueError("SDK digest mismatch")
    with tempfile.TemporaryDirectory() as folder:
        sdk = Path(folder)
        with zipfile.ZipFile(io.BytesIO(package)) as archive:
            archive.extractall(sdk)
        subprocess.run([sys.executable, sdk / "build.py", "--cc", compiler], cwd=sdk, check=True)
        bins = [(sdk / "build" / (name + ".app.elf")).read_bytes()
                for name in ("button_rgb", "button_rgb_plus")]
    versions = []
    for image in bins:
        digest = hashlib.sha256(image).hexdigest()
        meta = {key: board[key] for key in ("target", "host_abi", "build_profile")}
        artifact = client.upload(image, "elf", board["device_id"], **meta)
        result = client.job("deploy_module", device_id=board["device_id"], artifact_id=artifact,
                            expected_active=active(board), inventory_revision=board["inventory_revision"],
                            request_id=str(uuid.uuid4()))
        board = snapshot(client, lambda s: active(s) == result["deployment_id"]
                         and s["persistence"]["state"] == "confirmed",
                         f"module {digest} failed to qualify")
        assert board["persistence"]["current"]["sha256"] == digest
        versions.append(digest)
        print("Flash confirmed", digest, flush=True)

    previous = board["previous_deployment"]
    assert previous["sha256"] == versions[0]
    boot, instance = board["boot_id"], active(board)
    control(client, board, "reboot_device")
    board = snapshot(client, lambda s: s["boot_id"] != boot and active(s) and active(s) != instance,
                     "fresh boot and activation not observed")
    assert board["active_deployment"]["sha256"] == versions[1]
    print("Restored current image with fresh activation", board["boot_id"], flush=True)
    echo = echo_object(client, board["device_id"], active(board), 73728)
    print("Restored activation returned verified bytes", echo["size_bytes"], echo["sha256"], flush=True)

    control(client, board, "rollback_module", expected_previous=board["previous_deployment"]["deployment_id"])
    board = snapshot(client, lambda s: active(s) and s["active_deployment"]["sha256"] == versions[0],
                     "manual rollback did not restore the older image")
    print("Rollback confirmed", active(board), flush=True)
    control(client, board, "stop_module")
    board = snapshot(client, lambda s: not active(s) and not s["persistence"]["autostart"],
                     "module did not stop")
    boot = board["boot_id"]
    control(client, board, "reboot_device")
    board = snapshot(client, lambda s: s["boot_id"] != boot and not active(s),
                     "stopped module resumed after reboot")
    assert not board["persistence"]["autostart"]
    print("Manual stop survived reboot", board["boot_id"], flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    run(parser.parse_args().cc)
