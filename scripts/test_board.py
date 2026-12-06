"""Exercise the provisioned physical board using the public MCP and WSS APIs."""

import argparse
import base64
import hashlib
import io
import json
import math
from pathlib import Path
import ssl
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile

import requests
from websockets.sync.client import connect
from production_config import DEFAULT_RELAY_ENV, PRODUCTION_ORIGIN, read_relay_env

ROOT = Path(__file__).resolve().parents[1]
RUN = ROOT / ".local/run"
TOOLS = {
    "inspect_device", "get_skill", "prepare_upload", "deploy_module", "get_job",
    "invoke_module", "read_output", "open_channel", "close_channel",
    "list_devices", "list_skills", "stop_module", "reboot_device", "rollback_module",
}
COLORS = ("red", "green", "blue")


class Client:
    def __init__(self, *, origin=None, agent_token=None, ca_file=None):
        if origin is None and agent_token is None:
            local = json.loads((RUN / "relay.json").read_text(encoding="utf-8"))
            origin = local["ANTENNA_BASE_URL"]
            agent_token = local["ANTENNA_AGENT_TOKEN"]
            ca_file = ca_file or RUN / "ca.pem"
        if not origin or not agent_token:
            raise ValueError("Both the Relay origin and the agent credential are required")
        self.http = requests.Session()
        self.http.trust_env = False
        self.http.verify = str(ca_file) if ca_file else True
        self.url = origin.rstrip("/") + "/"
        self.headers = {
            "Authorization": "Bearer " + agent_token,
            "Accept": "application/json, text/event-stream",
        }
        self.counter = 0
        init = self.rpc("initialize", {
            "protocolVersion": "2025-11-25",
            "capabilities": {},
            "clientInfo": {"name": "antenna-board-test", "version": "1"},
        })
        self.server_info = init["serverInfo"]
        self.headers["MCP-Protocol-Version"] = init["protocolVersion"]
        self.rpc("notifications/initialized", {}, notification=True)

    def rpc(self, method, params, notification=False):
        self.counter += 1
        body = {"jsonrpc": "2.0", "method": method, "params": params}
        if not notification:
            body["id"] = self.counter
        response = self.http.post(self.url, headers=self.headers, json=body, timeout=20)
        response.raise_for_status()
        if session := response.headers.get("Mcp-Session-Id"):
            self.headers["Mcp-Session-Id"] = session
        if notification:
            return None
        if response.headers.get("Content-Type", "").startswith("text/event-stream"):
            messages = (
                json.loads(line[5:]) for line in response.text.splitlines()
                if line.startswith("data:") and line[5:].strip()
            )
            msg = next(m for m in messages if m.get("id") == self.counter)
        else:
            msg = response.json()
        if "error" in msg:
            raise RuntimeError(msg["error"])
        return msg["result"]

    def tool(self, name, **args):
        result = self.rpc("tools/call", {"name": name, "arguments": args})
        if result.get("isError"):
            raise RuntimeError(f"{name}: {result['content']}")
        return result.get("structuredContent") or json.loads(result["content"][0]["text"])

    def job(self, name, **args):
        ref = self.tool(name, **args)
        return self.wait_job(ref)

    def wait_job(self, ref):
        deadline = time.monotonic() + 100
        while time.monotonic() < deadline:
            job = self.tool("get_job", job_id=ref["job_id"])
            if job["state"] == "succeeded":
                return job["result"]
            if job["state"] in ("unknown", "failed"):
                raise RuntimeError(job)
            time.sleep(0.015)
        raise TimeoutError(ref)

    def download(self, ref):
        headers = {"Authorization": "Bearer " + ref["download_token"]}
        response = self.http.get(ref["url"], headers=headers, timeout=15)
        response.raise_for_status()
        return response.content

    def upload(self, data, kind, device, **meta):
        ticket = self.tool(
            "prepare_upload", device_id=device, kind=kind, size_bytes=len(data),
            sha256=hashlib.sha256(data).hexdigest(), media_type="application/octet-stream",
            **meta,
        )
        headers = {
            "Authorization": "Bearer " + ticket["upload_token"],
            "Content-Type": "application/octet-stream",
        }
        response = self.http.put(ticket["put_url"], data=data, headers=headers, timeout=20)
        response.raise_for_status()
        return response.json()["artifact_id" if kind == "elf" else "input_id"]


def percentiles(samples):
    values = sorted(samples)
    return {
        "p50_ms": round(statistics.median(values), 1),
        "p95_ms": round(values[math.ceil(0.95 * len(values)) - 1], 1),
    }


def download_and_build(client, board, compiler):
    for peripheral in board["peripherals"]:
        assert client.tool("get_skill", skill_id=peripheral["skill_id"])["body"]
    skill = client.tool("get_skill", skill_id=board["skill_ids"]["platform"])
    ref = skill["attachments"][0]
    archive = client.download(ref)
    assert hashlib.sha256(archive).hexdigest() == ref["sha256"]
    with tempfile.TemporaryDirectory(dir=RUN) as directory:
        sdk = Path(directory)
        with zipfile.ZipFile(io.BytesIO(archive)) as package:
            package.extractall(sdk)
        subprocess.run([sys.executable, sdk / "build.py", "--cc", compiler], check=True)
        images = [
            (sdk / "build" / f"{name}.app.elf").read_bytes()
            for name in ("button_rgb", "button_rgb_plus")
        ]
    return ref["sha256"], images


def wait_for_board(client, args):
    deadline = time.monotonic() + args.wait_seconds
    while True:
        try:
            board = client.tool("inspect_device")
        except RuntimeError as exc:
            if "DEVICE_NOT_FOUND" not in str(exc) or time.monotonic() >= deadline:
                raise
        else:
            if board.get("online") or args.inspect or time.monotonic() >= deadline:
                return board
        time.sleep(2)


def verify_production_boot(serial_boot, wait_seconds, env_file):
    creds = read_relay_env(env_file, ("ANTENNA_DEVICE_ID", "ANTENNA_AGENT_TOKEN"))
    client = Client(origin=PRODUCTION_ORIGIN, agent_token=creds["ANTENNA_AGENT_TOKEN"])
    device = creds["ANTENNA_DEVICE_ID"]
    deadline = time.monotonic() + wait_seconds
    while True:
        try:
            board = client.tool("inspect_device", device_id=device)
        except RuntimeError as exc:
            if "DEVICE_NOT_FOUND" not in str(exc):
                raise
        else:
            if board.get("online") and board.get("boot_id") == str(serial_boot):
                if board.get("device_id") != device or board.get("target") != "esp32s3":
                    raise RuntimeError("Unexpected production board identity")
                if board["active_deployment"] is not None:
                    raise RuntimeError("Production board still has an active deployment")
                print(json.dumps({key: board[key] for key in
                                  ("device_id", "boot_id", "online", "active_deployment")}))
                return
        if time.monotonic() >= deadline:
            raise TimeoutError("Production Relay did not report the expected USB boot online")
        time.sleep(1)


def echo_object(client, device, dep, size):
    data = (bytes(range(256)) * ((size + 255) // 256))[:size]
    started = time.monotonic()
    input_id = client.upload(data, "input", device, deployment_id=dep)
    uploaded = time.monotonic()
    result = client.job(
        "invoke_module", device_id=device, deployment_id=dep, operation="echo_blob",
        arguments={}, input_ids=[input_id], request_id=str(uuid.uuid4()),
    )
    completed = time.monotonic()
    content = client.tool("read_output", output_id=result["output_ids"][0])
    if "download" in content:
        actual = client.download(content["download"])
    else:
        actual = base64.b64decode(content["base64"])
    assert result["value"]["size_bytes"] == size and actual == data
    return {
        "size_bytes": size,
        "sha256": hashlib.sha256(actual).hexdigest(),
        "upload_ms": round((uploaded - started) * 1000, 1),
        "invoke_round_trip_ms": round((completed - uploaded) * 1000, 1),
        "end_to_end_ms": round((time.monotonic() - started) * 1000, 1),
    }


def run(client, args):
    assert TOOLS <= {tool["name"] for tool in client.rpc("tools/list", {})["tools"]}
    board = wait_for_board(client, args)
    if args.inspect:
        print(json.dumps(board, indent=2))
        return
    assert board["online"], "board offline"
    device, boot = board["device_id"], board["boot_id"]
    print(f"Connected to {device}, boot {boot}", flush=True)
    pins = {
        pin["gpio"] for peripheral in board["peripherals"] if peripheral["instance_id"] in ("boot_button", "rgb_led")
        for pin in peripheral["binding"]["signals"].values()
    }
    assert pins == {0, 38}, pins
    archive_hash, images = download_and_build(client, board, args.cc)
    profile = {key: board[key] for key in ("target", "host_abi", "build_profile")}
    artifacts = [client.upload(image, "elf", device, **profile) for image in images]
    dep = (board.get("active_deployment") or {}).get("deployment_id")
    results = []

    def deploy(index):
        nonlocal dep
        result = client.job(
            "deploy_module", device_id=device, expected_active=dep, artifact_id=artifacts[index],
            request_id=str(uuid.uuid4()), inventory_revision=board["inventory_revision"],
        )
        assert result["deployment_id"] != dep
        dep = result["deployment_id"]
        active = result["active_deployment"]
        assert active["sha256"] == hashlib.sha256(images[index]).hexdigest()
        operations = {op["name"] for op in active["operations"]}
        assert ("invert_color" in operations) == bool(index)
        results.append({
            "deployment_id": dep, "sha256": active["sha256"], "bytes": len(images[index]),
            **{key: result[key] for key in ("transfer_ms", "activation_ms", "metrics")},
        })
        print(f"Completed physical deployment {len(results)}/{args.deployments}", flush=True)

    def invoke(operation, arguments=None):
        return client.job(
            "invoke_module", device_id=device, deployment_id=dep, operation=operation,
            arguments=arguments or {}, request_id=str(uuid.uuid4()),
        )["value"]

    def timings():
        samples = []
        for _ in range(20):
            started = time.monotonic()
            invoke("sample_once")
            samples.append(1000 * (time.monotonic() - started))
        return percentiles(samples)

    deploy(0)
    assert invoke("set_period", {"period_ms": 100})["effective_period_ms"] == 100
    assert invoke("sample_once")["effective_period_ms"] == 100
    try:
        client.upload(images[0], "elf", device, **dict(profile, host_abi="antenna-host@99"))
    except RuntimeError as exc:
        assert "INCOMPATIBLE_ELF" in str(exc)
    else:
        raise AssertionError("incompatible ABI accepted")
    assert client.tool("inspect_device")["active_deployment"]["deployment_id"] == dep
    idle = timings()
    echoed = echo_object(client, device, dep, 73_728)

    ticket = client.tool("open_channel", device_id=device, deployment_id=dep, channel_name="board_io")
    context = ssl.create_default_context(cafile=str(RUN / "ca.pem"))
    with connect(
        ticket["ws_url"], additional_headers={"Authorization": "Bearer " + ticket["channel_token"]},
        ssl=context, proxy=None, open_timeout=10,
    ) as stream:
        stream.send(bytes([4, 9, 3]))
        uptime, pressed = struct.unpack(">IB", stream.recv(timeout=5))
        state = invoke("sample_once")
        assert [state[k] for k in COLORS] == [4, 9, 3] and pressed in (0, 1)
        streaming = timings()
        client.tool("close_channel", channel_id=ticket["channel_id"])

    deploy(1)
    initial = invoke("set_rgb", {"red": 252, "green": 250, "blue": 248})
    inverted = invoke("invert_color")
    assert all(inverted[k] == 255 - initial[k] for k in COLORS)
    for i in range(2, args.deployments):
        deploy(i % 2)

    boundary = echo_object(client, device, dep, board["limits"]["max_blob_bytes"])
    boundary.update(boot_id=boot, deployment_id=dep)
    (RUN / "boundary-results.json").write_text(json.dumps(boundary, indent=2), encoding="utf-8")
    last = client.tool("inspect_device")
    assert last["boot_id"] == boot and last["active_deployment"]["deployment_id"] == dep
    summary = {
        "device_id": device, "boot_id": boot, "deployments": results, "idle": idle,
        "streaming": streaming, "echo_bytes": echoed["size_bytes"],
        "echo_sha256": echoed["sha256"], "echo_round_trip_ms": echoed["end_to_end_ms"],
        "sample_uptime_ms": uptime, "sample_pressed": pressed,
        "rgb_after_invert": [inverted[k] for k in COLORS], "sdk_sha256": archive_hash,
        "last_deployment": dep, "boundary": boundary,
    }
    (RUN / "board-results.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deployments", type=int, default=20)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--inspect", action="store_true")
    mode.add_argument("--verify-production-boot", type=uuid.UUID, metavar="USB_BOOT_ID",
                      help="Confirm that the production board matches this boot ID and has no module")
    parser.add_argument("--env-file", type=Path, default=DEFAULT_RELAY_ENV,
                        help="Credential file for --verify-production-boot")
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc")
    parser.add_argument(
        "--wait-seconds", type=int, default=0,
        help="Wait for an authenticated device hello before starting",
    )
    options = parser.parse_args()
    if options.deployments < 2 or options.wait_seconds < 0:
        parser.error("--deployments must be at least 2 and --wait-seconds must be nonnegative")
    if options.verify_production_boot:
        verify_production_boot(options.verify_production_boot, options.wait_seconds, options.env_file)
    else:
        run(Client(), options)

