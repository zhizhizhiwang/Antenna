"""Local transfer and optional SDK build tools for the Codex acceptance run."""
import argparse
import hashlib
import json
import re
import socket
import ssl
import time
from pathlib import Path
from queue import Empty, Full, Queue
from threading import Lock, Thread
from urllib.parse import urlsplit

import requests
from mcp.server.fastmcp import FastMCP
from websockets.sync.client import connect

from production_config import PRODUCTION_ORIGIN


UUID = r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"
ROUTES = {"upload": rf"/v1/uploads/up-{UUID}", "download": rf"/v1/files/(file-{UUID})",
          "stream": rf"/v1/channels/({UUID})/ws"}
MAX_OBJECT = 1 << 20
MAX_SDK = 16 << 20


def check_ticket(url, route, credential):
    """Match the exact credential audience and route before opening a socket."""
    origin = PRODUCTION_ORIGIN.replace("https://", "wss://", 1) if route == "stream" else PRODUCTION_ORIGIN
    match = re.fullmatch(re.escape(origin) + ROUTES[route], url)
    if not match or not re.fullmatch(r"[a-zA-Z0-9_-]{32,128}", credential):
        raise ValueError("Invalid transfer URL or scoped credential")
    return match


def checked_hash(data, expected):
    computed = hashlib.sha256(data).hexdigest()
    if computed != expected:
        raise ValueError("SHA-256 mismatch")
    return computed


def button_sample(sample):
    if not isinstance(sample, bytes) or len(sample) != 5 or sample[4] not in (0, 1):
        raise ValueError("Invalid BOOT sample")
    return {"uptime_ms": int.from_bytes(sample[:4], "big"), "pressed": bool(sample[4]),
            "sample_hex": sample.hex()}


def drain_samples(stream, samples):
    """Keep the WebSocket readable while the agent awaits a separate MCP job."""
    try:
        for frame in stream:
            sample = button_sample(frame)
            try:
                samples.put_nowait(sample)
            except Full:
                try:
                    samples.get_nowait()
                except Empty:
                    pass
                samples.put_nowait(sample)
    except Exception:
        # The main thread checks liveness and reports receipt errors to the client.
        stream.close()


class Transfers:
    def __init__(self, work_dir):
        self.root = work_dir.resolve(strict=True)
        if not self.root.is_dir():
            raise ValueError("Work directory required")
        self.audit = self.root / "byte-events.jsonl"
        self.stream = None
        self.channel = None
        self.samples = None
        self.reader = None
        self.lock = Lock()

    def path(self, filename):
        path = (self.root / filename).resolve()
        if self.root not in path.parents or path == self.audit:
            raise ValueError("File must be inside this run's workspace")
        return path

    def receipt(self, event, **fields):
        record = {"event": event, "monotonic_ns": time.monotonic_ns(), **fields}
        if self.audit.resolve() != self.audit:
            raise ValueError("Receipt file must be inside this run's workspace")
        with self.audit.open("a", encoding="utf-8") as output:
            output.write(json.dumps(record) + "\n")
        return record

    def download(self, url: str, download_token: str, filename: str, sha256: str) -> dict:
        """Download a scoped SDK or output into the work directory, verifying SHA-256."""
        file_id = check_ticket(url, "download", download_token).group(1)
        path = self.path(filename)
        with requests.Session() as client:
            client.trust_env = False
            try:
                with client.get(url, headers={"Authorization": "Bearer " + download_token},
                                timeout=(10, 45), allow_redirects=False, stream=True) as response:
                    if response.status_code != 200:
                        raise ValueError(f"Download returned HTTP {response.status_code}")
                    body = bytearray()
                    for block in response.iter_content(64 << 10):
                        if len(body) + len(block) > MAX_SDK:
                            raise ValueError("Download exceeds the acceptance workspace limit")
                        body.extend(block)
            except requests.RequestException:
                raise RuntimeError("HTTPS download failed") from None
        checked_hash(body, sha256)
        path.parent.mkdir(parents=True, exist_ok=True)
        try:
            with path.open("xb") as output:
                try:
                    output.write(body)
                except OSError:
                    output.close()
                    path.unlink(missing_ok=True)
                    raise
        except FileExistsError:
            if path.stat().st_size != len(body) or path.read_bytes() != body:
                raise ValueError("Download destination already contains different data") from None
        return self.receipt("download", file_id=file_id, filename=str(path.relative_to(self.root)), sha256=sha256,
                            size_bytes=len(body))

    def upload(self, put_url: str, upload_token: str, filename: str, sha256: str) -> dict:
        """PUT a verified file to its scoped upload ticket and return the Relay object ID."""
        check_ticket(put_url, "upload", upload_token)
        path = self.path(filename)
        with path.open("rb") as source:
            data = source.read(MAX_OBJECT + 1)
        if len(data) > MAX_OBJECT:
            raise ValueError("Upload exceeds the Relay object limit")
        checked_hash(data, sha256)
        headers = {"Authorization": "Bearer " + upload_token, "Content-Type": "application/octet-stream"}
        with requests.Session() as client:
            client.trust_env = False
            try:
                with client.put(put_url, headers=headers, data=data, timeout=(10, 45),
                                allow_redirects=False, stream=True) as response:
                    if response.status_code != 201:
                        raise ValueError(f"Upload returned HTTP {response.status_code}")
                    body = response.raw.read(4097)
                    if len(body) > 4096:
                        raise ValueError("Oversized upload receipt")
                    receipt = json.loads(body)
            except (requests.RequestException, json.JSONDecodeError):
                raise RuntimeError("Upload failed to produce a valid HTTP receipt") from None
        if isinstance(receipt, dict) and receipt.get("state") == "ready":
            for key, prefix in (("artifact_id", "art-"), ("input_id", "in-")):
                obj = receipt.get(key)
                if isinstance(obj, str) and re.fullmatch(prefix + UUID, obj):
                    return self.receipt("upload", filename=str(path.relative_to(self.root)),
                                        sha256=sha256, size_bytes=len(data), **{key: obj})
        raise ValueError("Unexpected upload receipt")

    def open_stream(self, ws_url: str, channel_token: str, red: int, green: int, blue: int) -> dict:
        """Send RGB, receive a BOOT sample and keep the duplex connection live for MCP controls."""
        channel = check_ticket(ws_url, "stream", channel_token).group(1)
        rgb = bytes((red, green, blue))
        with self.lock:
            if self.stream is not None:
                if self.reader.is_alive():
                    raise ValueError("A channel is already open")
                self.release()
            host = urlsplit(PRODUCTION_ORIGIN).hostname
            try:
                # A pre-connected socket also prevents the WS client from following redirects.
                sock = socket.create_connection((host, 443), timeout=10)
                try:
                    stream = connect(ws_url, sock=sock, proxy=None, ssl=ssl.create_default_context(),
                                     origin=PRODUCTION_ORIGIN, open_timeout=12, close_timeout=3,
                                     max_size=5, max_queue=8, compression=None,
                                     additional_headers={"Authorization": "Bearer " + channel_token})
                except Exception:
                    sock.close()
                    raise
                try:
                    stream.send(rgb)
                    sample = button_sample(stream.recv(timeout=12))
                    result = self.receipt("open_stream", channel_id=channel, rgb=list(rgb), **sample)
                except Exception:
                    stream.close()
                    raise
            except Exception:
                raise RuntimeError("WSS handshake, send or initial sample failed") from None
            self.stream, self.channel = stream, channel
            self.samples = Queue(maxsize=1)
            self.reader = Thread(target=drain_samples, args=(stream, self.samples), daemon=True)
            self.reader.start()
            return result

    def sample_stream(self) -> dict:
        """Check liveness and receive a fresh BOOT sample. The native close_channel tool ends this channel."""
        with self.lock:
            stream, channel = self.stream, self.channel
            if stream is None:
                raise ValueError("No active channel")
            try:
                if not stream.ping().wait(5):
                    raise RuntimeError("Channel heartbeat timed out")
                # Wait for a frame observed after this MCP call reached the helper.
                try:
                    self.samples.get_nowait()
                except Empty:
                    pass
                sample = self.samples.get(timeout=12)
                return self.receipt("sample_stream", channel_id=channel, **sample)
            except Exception:
                self.release()
                raise RuntimeError("WSS heartbeat or follow-up sample failed") from None

    def release(self):
        if self.stream is not None:
            try:
                self.stream.close()
            finally:
                self.reader.join(timeout=4)
                self.reader, self.samples = None, None
                self.stream, self.channel = None, None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--cc", type=Path, help="Enable module authoring with this Xtensa compiler")
    args = parser.parse_args()
    tools = Transfers(args.work_dir)
    server = FastMCP("Antenna test workspace", log_level="WARNING")
    for method in (tools.download, tools.upload, tools.open_stream, tools.sample_stream):
        server.add_tool(method)
    if args.cc is not None:
        from agent_workspace import ModuleWorkspace

        workspace = ModuleWorkspace(args.work_dir, args.cc)
        for method in (workspace.sdk_sources, workspace.compile_module, workspace.make_input, workspace.verify_echo):
            server.add_tool(method)
    try:
        server.run(transport="stdio")
    finally:
        tools.release()


if __name__ == "__main__":
    main()
