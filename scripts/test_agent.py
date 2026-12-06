"""Launch a real, ephemeral Codex CLI session against the production Antenna MCP."""

import argparse
from collections import Counter
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
from urllib.parse import urlsplit
import uuid

import certifi

from production_config import DEFAULT_RELAY_ENV, PRODUCTION_ORIGIN, read_relay_env

ROOT = Path(__file__).resolve().parents[1]
AGENT_ENV = "ANTENNA_AGENT_TOKEN"
TOOLS = (
    "inspect_device", "get_skill", "prepare_upload", "deploy_module", "get_job",
    "invoke_module", "read_output", "open_channel", "close_channel",
)
DISCOVERY = ("list_devices", "list_skills")
ADVERTISED_TOOLS = TOOLS + DISCOVERY + ("stop_module", "reboot_device", "rollback_module")
BYTE_TOOLS = ("download", "upload", "open_stream", "sample_stream",
              "sdk_sources", "compile_module", "make_input", "verify_echo")
SHA = re.compile(r"[a-f0-9]{64}\Z")


def executable(path):
    if path:
        binary = shutil.which(path)
    else:
        binary = shutil.which("codex")
        if not binary:
            releases = Path.home() / ".codex/packages/app-server-daemon/releases"
            binaries = list(releases.glob("*/bin/codex.exe"))
            if binaries:
                binary = max(binaries, key=lambda p: p.stat().st_mtime)
    if not binary:
        raise ValueError("Codex CLI unavailable; specify --codex with its executable path")
    return str(Path(binary).resolve())


def config(name, value):
    return ["-c", f"{name}={json.dumps(value, ensure_ascii=False)}"]


def preflight_prompt():
    return """Use the native antenna MCP tools to inspect this authorized production Relay.
Discover and enumerate its available Antenna tools. Call list_devices and list_skills, then
inspect_device. An unseen or offline board is a valid preflight observation. Use get_skill
for the platform profile reported by the board, or the latest listed platform Skill when
there is no board snapshot. Read its attachment SHA-256. Perform only read operations. Never print any
bearer or ticket value. Return a single JSON object with tools (array of unprefixed discovered
tool names), board_status (online, offline, or unseen), and sdk_sha256. If a tool is inaccessible
say so rather than inventing a response."""


def make_schema(preflight):
    text = {"type": "string"}
    digest = {"type": "string", "pattern": "^[a-f0-9]{64}$"}
    fields = {
        "tools": {"type": "array", "items": text},
        "board_status": {"type": "string", "enum": ["online", "offline", "unseen"]},
        "sdk_sha256": digest,
    } if preflight else {
        "status": {"type": "string", "enum": ["passed", "blocked"]},
        "blocker": {"type": "string", "enum": [
            "none", "workspace_access", "shell_unavailable", "compiler_unavailable",
            "compile_error", "device", "transport", "permissions", "other",
        ]},
        "boot_id": text, "baseline_job": text, "new_job": text, "rotation_job": text,
        "readback_job": text, "echo_job": text, "stream_control_job": text, "sdk_sha256": digest,
    }
    return {"type": "object", "properties": fields, "required": list(fields), "additionalProperties": False}


def hardware_prompt(args, workspace):
    return f"""You are the agent operating this authorized production demo board. Your workspace is
{workspace}. Use the real native antenna MCP tools for all semantic calls. The antenna_bytes MCP
helper provides scoped HTTP/WSS transfers, SDK source editing, compilation and byte checks.
Use the helper for all filesystem and build operations: the Windows shell is unavailable.
Pass tokens only as structured helper tool arguments. Never print or save credentials or raw MCP
transcripts. Poll each job to a terminal state. Prefix new request IDs with {workspace.name};
reuse the same request_id for byte-identical retries, and reconcile unknowns before moving on.

1. Discover the actual device inventory, target/build/ABI, boot ID, limits and active deployment
   with native tools. Require this board online, GPIO0 BOOT, GPIO38 RGB, active_deployment null
   and the expected USB boot ID {args.expect_boot or "(use the freshly inspected ID)"}.
   Stop and report any mismatch before deploying. Fetch the device and platform skills and read them.
2. Use the platform attachment's scoped ticket and SHA with antenna_bytes.download to download
   sdk.zip. Call sdk_sources() to extract the verified SDK and read its actual C source/header.
   Call compile_module(name="button_rgb",edits=[]) to build the original sample. Use the returned
   filename, size and SHA-256 with native prepare_upload, scoped helper upload, then native deploy_module
   against the observed inventory_revision and expected_active. Wait for get_job success, verify
   baseline operations exclude rotate_rgb. Record baseline_job.
3. Author an actual new SDK application in rotate.c based on that freshly extracted C sample.
   Implement a new declared operation rotate_rgb with no arguments. It must use the LED driver
   to apply (green,blue,red) to the existing color, return its actual state, and retain original
   operations and board_io. Supply your own exact C replacements for the manifest and handler
   as a list of old/new string objects to compile_module(name="rotate",edits=[...]).
   Each old string must occur exactly once. Read compiler diagnostics and correct your edits
   if needed; each retry applies the entire edit list to the fresh baseline. Use the resulting
   out/rotate.app.elf, its returned size and SHA-256 to upload and
   conditionally hot-replace the current deployment. Verify advertised capabilities and stable
   boot ID. Independently inspect and read back. Record new_job. For the actual test set RGB to
   [3,7,11], invoke rotate_rgb (rotation_job), then call sample_once (readback_job); expect [7,11,3].
4. Call make_input() to create input.bin as bytes(range(256))*288, exactly 73728 bytes. Upload as kind input bound
   to the new deployment, invoke echo_blob with its ID (echo_job), read_output and download
   the output with its issued download token to output.bin. Call verify_echo() and check its matches,
   size and SHA-256 against make_input().
5. Open advertised duplex board_io using native open_channel. Use antenna_bytes.open_stream
   with its returned WSS URL/token and RGB [4,9,3]. It receives a real BOOT sample and keeps
   the socket open. While the stream is live, finish a separate native sample_once call
   (stream_control_job), verifying the applied [4,9,3]. Call antenna_bytes.sample_stream and
   verify another BOOT frame with a later uptime. Call native close_channel on this same
   live channel ID and require closed:true. This closes the socket on the production Relay.
6. Confirm the new module and same boot ID via inspect_device. Leave the new module deployed
   for the operator's final reset. Keep source, verified SDK and binaries in this workspace.
   Report only the JSON evidence specified by the output schema. All six job fields start
   with job- and refer to actual Relay jobs. This is an actual acceptance run, so never
   substitute mock values or bypass an unavailable operation. If blocked, return status=blocked
   and the most specific blocker code; empty strings are sufficient for unavailable job IDs."""


def verified_rgb(value, expected):
    return [value.get(key) for key in ("red", "green", "blue")] == expected


def verify_hardware(workspace, report, agent_token, expected_boot, ledger, facts):
    from test_board import Client

    if not SHA.fullmatch(str(report.get("sdk_sha256", ""))):
        raise ValueError("Missing SDK hash")
    boot = str(uuid.UUID(report["boot_id"]))
    if boot != expected_boot or facts.get("initial") != (boot, True, True):
        raise ValueError("Boot ID differs from requested board")
    if not set(TOOLS + BYTE_TOOLS) <= {entry[0] for entry in ledger}:
        raise ValueError("Some required production or workspace MCP tools have no native receipts")
    client = Client(origin=PRODUCTION_ORIGIN, agent_token=agent_token)
    ids, results = {}, {}
    for name in ("baseline_job", "new_job", "rotation_job", "readback_job", "echo_job", "stream_control_job"):
        job = str(report.get(name, ""))
        if not re.fullmatch(r"job-[0-9a-f-]{36}", job):
            raise ValueError("Missing verified job ID for " + name)
        state = client.tool("get_job", job_id=job)
        if state["state"] != "succeeded":
            raise ValueError("Job failed verification: " + name)
        ids[name], results[name] = job, state["result"]
    if len(set(ids.values())) != len(ids):
        raise ValueError("Expected distinct acceptance jobs")
    snapshot = client.tool("inspect_device")
    base, new = (results[key]["active_deployment"] for key in ("baseline_job", "new_job"))
    if (snapshot["boot_id"] != boot or not snapshot["online"]
            or snapshot["active_deployment"]["deployment_id"] != new["deployment_id"]
            or base["deployment_id"] == new["deployment_id"] or base["sha256"] == new["sha256"]):
        raise ValueError("Device boot or active deployment failed verification")
    if any(op["name"] == "rotate_rgb" for op in base["operations"]) or not any(
        op["name"] == "rotate_rgb" for op in new["operations"]
    ):
        raise ValueError("New operation not demonstrated by the two manifests")
    for filename, digest in [
        ("sdk.zip", report["sdk_sha256"]), ("out/button_rgb.app.elf", base["sha256"]),
        ("out/rotate.app.elf", new["sha256"]),
    ]:
        if hashlib.sha256((workspace / filename).read_bytes()).hexdigest() != digest:
            raise ValueError("Hash verification failed for " + filename)
    source = (workspace / "rotate.c").read_bytes()
    if source == (workspace / "sdk/examples/button_rgb.c").read_bytes() or b"rotate_rgb" not in source:
        raise ValueError("No new source operation found")
    if not all(verified_rgb(results[k]["value"], [7, 11, 3]) for k in ("rotation_job", "readback_job")):
        raise ValueError("Device rotation and readback disagree")
    if not verified_rgb(results["stream_control_job"]["value"], [4, 9, 3]):
        raise ValueError("Missing concurrent RGB readback")
    data = (workspace / "input.bin").read_bytes()
    if data != bytes(range(256)) * 288 or data != (workspace / "output.bin").read_bytes():
        raise ValueError("Echo content mismatch")
    echo = results["echo_job"]
    if echo["value"]["size_bytes"] != len(data) or len(echo["output_ids"]) != 1:
        raise ValueError("Echo job does not identify the expected output")
    receipts = [json.loads(line) for line in (workspace / "byte-events.jsonl").read_text().splitlines()]
    artifact_receipts = {
        r["artifact_id"]: r["sha256"] for r in receipts if r.get("event") == "upload" and "artifact_id" in r
    }
    if any(artifact_receipts.get(a["artifact_id"]) != a["sha256"] for a in (base, new)):
        raise ValueError("Authenticated ELF upload receipts and live artifact hashes disagree")
    output = client.tool("read_output", output_id=echo["output_ids"][0])
    echo_sha = hashlib.sha256(data).hexdigest()
    if output.get("sha256") != echo_sha:
        raise ValueError("Relay output metadata does not match the returned bytes")
    files = {(r.get("file_id"), r.get("sha256")) for r in receipts if r.get("event") == "download"}
    if ((facts.get("sdk_file"), report["sdk_sha256"]) not in files or
            not any((ticket, echo_sha) in files for oid, ticket in facts.get("output_files", set())
                    if oid == echo["output_ids"][0])):
        raise ValueError("Downloaded SDK or echo bytes could not be linked to the issued native MCP ticket")
    opened = next(r for r in receipts if r["event"] == "open_stream" and r["rgb"] == [4,9,3])
    sampled = next(r for r in receipts if r["event"] == "sample_stream" and r["channel_id"] == opened["channel_id"])
    control = [stamp for tool, job, stamp in ledger if tool == "get_job" and job == ids["stream_control_job"]]
    if (not any(opened["monotonic_ns"] < stamp < sampled["monotonic_ns"] for stamp in control)
            or not 0 < (sampled["uptime_ms"] - opened["uptime_ms"]) % (2**32) < 2**31
            or facts.get("closed_channel") != opened["channel_id"]
            or facts.get("close_ns", 0) <= sampled["monotonic_ns"]):
        raise ValueError("Concurrent job and fresh duplex sampling not demonstrated")
    return {
        "boot_id": boot, "sdk_sha256": report["sdk_sha256"], "jobs": ids,
        "baseline_deployment": base["deployment_id"], "new_deployment": new["deployment_id"],
        "baseline_sha256": base["sha256"], "new_sha256": new["sha256"],
        "source_sha256": hashlib.sha256(source).hexdigest(), "readback_rgb": [7,11,3],
        "initial_active_deployment": None, "closed_channel_id": facts.get("closed_channel"),
        "stream_rgb": [4,9,3], "channel_id": opened["channel_id"],
        "boot_samples": [opened["sample_hex"], sampled["sample_hex"]],
        "echo_sha256": echo_sha, "echo_size_bytes": len(data), "output_id": echo["output_ids"][0],
    }


def parse_tool_result(result):
    if not isinstance(result, dict):
        return {}
    for key in ("structuredContent", "structured_content"):
        if isinstance(result.get(key), dict):
            return result[key]
    for block in result.get("content", []):
        if isinstance(block, dict) and block.get("type") == "text":
            try:
                value = json.loads(block.get("text", ""))
            except ValueError:
                continue
            if isinstance(value, dict):
                return value
    return {}


def record_event(event, calls, report, ledger, facts):
    item = event.get("item") or {}
    if not isinstance(item, dict) or event.get("type") != "item.completed":
        return
    if item.get("type") == "command_execution":
        code = item.get("exit_code")
        text = str(item.get("aggregated_output", "")).lower()
        category = "access denied" if any(k in text for k in (
            "access is denied", "permission denied", "access denied", "拒绝访问",
        )) else "command exited"
        print(f"Workspace {category} ({code if isinstance(code, int) else 'unknown'})", flush=True)
    if item.get("type") == "mcp_tool_call":
        tool = str(item.get("tool", "")).split("__")[-1]
        if tool in ADVERTISED_TOOLS + BYTE_TOOLS:
            result = item.get("result")
            response = parse_tool_result(result)
            unseen = tool == "inspect_device" and response.get("code") == "DEVICE_NOT_FOUND"
            if (item.get("error") or item.get("status") == "failed" or
                    (isinstance(result, dict) and (result.get("isError") or result.get("is_error")))) and not unseen:
                reason = item.get("error") or {"message": "failed"}
                message = reason.get("message", "") if isinstance(reason, dict) else str(reason)
                if re.search("approval|declined|reject|denied|approv", message, re.I):
                    message = "tool approval unavailable"
                else:
                    message = failure_category(message) or "tool call failed"
                code = str(response.get("code", ""))
                if re.fullmatch(r"[A-Z_]{3,35}", code):
                    message = code
                print("MCP", tool, message, flush=True)
                return
            calls[tool] += 1
            if tool == "get_skill" and re.fullmatch(r"platform/antenna-s3-build@\d+", str(response.get("skill_id"))):
                for attachment in response.get("attachments", []):
                    if isinstance(attachment, dict) and SHA.fullmatch(str(attachment.get("sha256"))):
                        facts["sdk_sha256"] = attachment["sha256"]
                        facts["sdk_file"] = urlsplit(attachment.get("url", "")).path.split("/")[-1]
                        break
            if tool == "read_output" and isinstance(response.get("download"), dict):
                ticket = urlsplit(response["download"].get("url", "")).path.split("/")[-1]
                facts.setdefault("output_files", set()).add((response.get("output_id"), ticket))
            if tool == "close_channel" and response.get("closed") is True:
                facts["closed_channel"] = str(uuid.UUID(response["channel_id"]))
                facts["close_ns"] = time.monotonic_ns()
            if tool == "inspect_device":
                if isinstance(response.get("online"), bool):
                    facts["board_status"] = "online" if response["online"] else "offline"
                    facts.setdefault("initial", (response.get("boot_id"), response["online"],
                                                 response.get("active_deployment") is None))
                elif response.get("code") == "DEVICE_NOT_FOUND":
                    facts["board_status"] = "unseen"
            args = item.get("arguments") or {}
            if isinstance(args, str):
                try:
                    args = json.loads(args)
                except ValueError:
                    args = {}
            job = args.get("job_id") if isinstance(args, dict) else None
            ledger.append((tool, job if re.fullmatch(r"job-[0-9a-f-]{36}", str(job)) else None,
                           time.monotonic_ns()))
            print("MCP", tool, "returned structured result" if response else "returned no JSON object", flush=True)
    if item.get("type") == "agent_message":
        raw = item.get("text", "").strip()
        raw = re.sub(r"^" + chr(96) * 3 + r"(?:json)?\s*", "", raw)
        raw = re.sub(r"\s*" + chr(96) * 3 + r"$", "", raw)
        try:
            obj = json.loads(raw)
        except ValueError:
            return
        if isinstance(obj, dict):
            report.clear()
            report.update(obj)


def failure_category(line):
    text = line.lower()
    for pattern, label in (
        ("401", "HTTP 401"), ("403", "HTTP 403"), ("timed out", "connection timeout"),
        ("rate limit", "rate limit"), ("unauthorized", "authentication failed"),
        ("not logged in", "CLI needs login"), ("config", "configuration error"),
        ("ssl", "TLS error"), ("sandbox", "sandbox error"), ("http request failed", "HTTP transport error"),
        ("failed to connect", "connection failure"), ("unexpected argument", "CLI option unsupported"),
    ):
        if pattern in text:
            return label
    return None


def launch(binary, workspace, env, preflight, prompt, compiler=None):
    args = [binary, "exec", "--ephemeral", "--ignore-user-config", "--skip-git-repo-check",
            "--json", "--color", "never", "--sandbox", "read-only" if preflight else "workspace-write",
            "--cd", str(workspace)]
    schema = workspace / "report-schema.json"
    schema.write_text(json.dumps(make_schema(preflight)), encoding="utf-8")
    args.extend(["--output-schema", str(schema)])
    args += config("mcp_servers.antenna.url", PRODUCTION_ORIGIN)
    args += config("mcp_servers.antenna.bearer_token_env_var", AGENT_ENV)
    args += config("mcp_servers.antenna.required", True)
    for tool in (("inspect_device", "get_skill") + DISCOVERY if preflight else TOOLS + DISCOVERY):
        args += config(f"mcp_servers.antenna.tools.{tool}.approval_mode", "approve")
    args += config("shell_environment_policy.exclude", [AGENT_ENV])
    if not preflight:
        args += config("mcp_servers.antenna_bytes.command", sys.executable)
        args += config("mcp_servers.antenna_bytes.args", [
            str(Path(__file__).with_name("agent_bytes.py").resolve()), "--work-dir", str(workspace), "--cc", compiler,
        ])
        args += config("mcp_servers.antenna_bytes.required", True)
        args += config("mcp_servers.antenna_bytes.default_tools_approval_mode", "approve")
    args.append("-")
    calls, final, failures, ledger, facts = Counter(), {}, set(), [], {}
    # The JSONL stream contains scoped credentials in MCP results. Process it
    # in memory and emit only allowlisted names and validated evidence fields.
    with subprocess.Popen(
        args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        cwd=workspace, env=env, text=True, encoding="utf-8", errors="replace",
    ) as child:
        try:
            child.stdin.write(prompt + "\n")
            child.stdin.close()
            for line in child.stdout:
                try:
                    event = json.loads(line)
                except ValueError:
                    event = {}
                if isinstance(event, dict):
                    record_event(event, calls, final, ledger, facts)
                if (not event or event.get("type") in {"error", "turn.failed"}):
                    reason = failure_category(line)
                    if reason:
                        failures.add(reason)
            status = child.wait()
        except BaseException:
            child.kill()
            raise
    if status:
        diagnostic = ", ".join(sorted(failures)) or "no recognized diagnostic"
        raise RuntimeError(f"Codex CLI exited {status} ({diagnostic})")
    return calls, final, ledger, facts


def verify_preflight(report, calls, facts):
    names = report.get("tools")
    names = [str(n).split("__")[-1] for n in names] if isinstance(names, list) else []
    sha = report.get("sdk_sha256")
    board = report.get("board_status")
    if (not set(ADVERTISED_TOOLS) <= set(names) or board not in ("online", "offline", "unseen")
            or not SHA.fullmatch(str(sha)) or sha == "0" * 64
            or sha != facts.get("sdk_sha256") or board != facts.get("board_status")
            or not {"get_skill", "inspect_device", *DISCOVERY} <= set(calls)):
        raise ValueError(f"Native preflight discovery incomplete: missing={sorted(set(ADVERTISED_TOOLS) - set(names))}, "
                         f"SDK verified={bool(sha == facts.get('sdk_sha256'))}, calls={dict(calls)}")
    return {"tools": sorted(names), "board_status": board, "sdk_sha256": sha}


def run(args):
    credentials = read_relay_env(args.env_file, [AGENT_ENV])
    env = dict(os.environ)
    env.update(credentials)
    if not args.preflight and args.expect_boot:
        from test_board import Client
        args.expect_boot = str(uuid.UUID(args.expect_boot))
        board = Client(origin=PRODUCTION_ORIGIN, agent_token=credentials[AGENT_ENV]).tool("inspect_device")
        if (not board.get("online") or board.get("boot_id") != args.expect_boot or
                board.get("active_deployment") is not None):
            raise ValueError("Production device differs from the expected fresh, idle board")
    env.setdefault("CODEX_CA_CERTIFICATE", env.get("SSL_CERT_FILE") or certifi.where())
    # The Relay is directly reachable even on hosts using an OpenAI proxy.
    bypass = ",".join(filter(None, [env.get("NO_PROXY") or env.get("no_proxy"), "mcp.tongji.sh"]))
    env["NO_PROXY"] = env["no_proxy"] = bypass
    binary = executable(args.codex)
    run_id = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ-") + uuid.uuid4().hex[:10]
    workspace = (args.run_dir or ROOT / ".local/production/e2e" / run_id).resolve()
    # On Windows the CLI sandbox uses a separate account. Inherit the private
    # workspace's normal ACL so its shell can build the downloaded source.
    # Credentials live outside the run directory.
    workspace.mkdir(parents=True, exist_ok=False, mode=0o777 if os.name == "nt" else 0o700)
    print(f"Ephemeral Codex {'preflight' if args.preflight else 'hardware run'}: {workspace}", flush=True)
    prompt = preflight_prompt() if args.preflight else hardware_prompt(args, workspace)
    compiler = None if args.preflight else shutil.which(args.cc or "xtensa-esp32s3-elf-gcc")
    if not args.preflight and not compiler:
        raise ValueError("ESP-IDF Xtensa compiler unavailable; specify --cc")
    calls, report, ledger, facts = launch(binary, workspace, env, args.preflight, prompt, compiler)
    # These entries contain only names and validated job IDs. Retain them even
    # if a later check rejects the run so a partially completed job is traceable.
    (workspace / "native-events.json").write_text(json.dumps(ledger, indent=2), encoding="utf-8")
    if args.preflight:
        summary = verify_preflight(report, calls, facts)
    else:
        if report.get("status") != "passed":
            blocker = report.get("blocker")
            allowed = make_schema(False)["properties"]["blocker"]["enum"]
            raise RuntimeError("Native hardware acceptance blocked: " +
                               (blocker if blocker in allowed else "unspecified"))
        if not facts.get("closed_channel"):
            raise ValueError("Missing native channel close acknowledgement")
        summary = verify_hardware(workspace, report, credentials[AGENT_ENV], args.expect_boot, ledger, facts)
    summary["native_tool_counts"] = dict(calls)
    (workspace / "evidence.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--env-file", type=Path, default=DEFAULT_RELAY_ENV)
    parser.add_argument("--codex", help="Path to the native Codex CLI")
    parser.add_argument("--cc", help="Path to the ESP-IDF Xtensa compiler")
    parser.add_argument("--run-dir", type=Path, help="New directory for this run and its evidence")
    parser.add_argument("--expect-boot", help="Require the boot UUID observed on the target board")
    parser.add_argument("--preflight", action="store_true", help="Read-only native MCP tool discovery")
    opts = parser.parse_args()
    if not opts.preflight and not opts.expect_boot:
        parser.error("--expect-boot is required for a live hardware run")
    try:
        run(opts)
    except (OSError, RuntimeError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")
