"""Offline checks for evidence obtained from Codex's native MCP event stream."""

from collections import Counter
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from zipfile import ZipFile

from agent_workspace import MEMBERS, ModuleWorkspace, SDK_ROOT, digest
from test_agent import ADVERTISED_TOOLS, record_event, verify_preflight


class PreflightEvidenceTest(unittest.TestCase):
    def setUp(self):
        self.calls = Counter()
        self.facts = {}
        self.ledger = []
        self.sha = "a1" * 32
        self.report = {"board_status": "unseen", "sdk_sha256": self.sha, "tools": list(ADVERTISED_TOOLS)}

    def call(self, tool, result, **extra):
        item = {"type": "mcp_tool_call", "server": "antenna", "tool": tool, "result": result, **extra}
        stream = io.StringIO()
        with redirect_stdout(stream):
            record_event({"type": "item.completed", "item": item}, self.calls, {}, self.ledger, self.facts)
        return stream.getvalue()

    def skill(self):
        key = "TEST-PRIVATE-DOWNLOAD-CREDENTIAL"
        log = self.call("get_skill", {"structuredContent": {
            "skill_id": "platform/antenna-s3-build@1", "attachments": [
                {"sha256": self.sha, "url": "https://example.test/v1/files/file-abc", "download_token": key},
            ],
        }})
        self.assertNotIn(key, log)
        self.assertNotIn(key, repr(self.facts))

    def unseen(self):
        self.call("list_devices", {"structuredContent": {"devices": []}})
        self.call("list_skills", {"structuredContent": {"skills": []}})
        self.call("inspect_device", {"isError": True, "content": [
            {"type": "text", "text": json.dumps({"code": "DEVICE_NOT_FOUND", "message": "No snapshot"})},
        ]}, status="failed")

    def test_structured_skill_and_semantic_device_not_found(self):
        self.skill()
        self.unseen()
        verified = verify_preflight(self.report, self.calls, self.facts)
        self.assertEqual(verified["board_status"], "unseen")
        self.assertEqual(verified["sdk_sha256"], self.sha)

    def test_agent_cannot_synthesize_a_digest(self):
        self.skill()
        self.unseen()
        for wrong in ("0" * 64, "b2" * 32):
            with self.subTest(wrong=wrong), self.assertRaises(ValueError):
                verify_preflight({**self.report, "sdk_sha256": wrong}, self.calls, self.facts)

    def test_denied_call_is_not_a_successful_observation(self):
        self.skill()
        self.call("inspect_device", None, status="failed", error={"message": "User declined tool approval"})
        self.assertNotIn("inspect_device", self.calls)
        with self.assertRaises(ValueError):
            verify_preflight(self.report, self.calls, self.facts)

    def test_wrong_device_error_cannot_prove_an_unused_binding(self):
        self.skill()
        self.call("inspect_device", {"isError": True, "structuredContent": {"code": "FORBIDDEN"}})
        with self.assertRaises(ValueError):
            verify_preflight(self.report, self.calls, self.facts)


class WorkspaceEvidenceTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        # These tests stop before spawning the compiler.
        compiler = self.root / "xtensa-esp32s3-elf-gcc.exe"
        compiler.touch(mode=0o700)
        self.workspace = ModuleWorkspace(self.root, compiler)

    def sdk(self, changed_build=False):
        archive = self.root / "sdk.zip"
        with ZipFile(archive, "w") as sdk:
            for member in MEMBERS:
                source = SDK_ROOT.parent / member if member == "LICENSE" else SDK_ROOT / member
                data = source.read_bytes()
                if changed_build and member == "build.py":
                    data += b"\n# different\n"
                sdk.writestr(member, data)
        receipt = {"event": "download", "filename": "sdk.zip", "sha256": digest(archive.read_bytes())}
        (self.root / "byte-events.jsonl").write_text(json.dumps(receipt), encoding="utf-8")
        return archive

    def test_sdk_requires_matching_transfer_and_trusted_recipe(self):
        archive = self.sdk()
        data = self.workspace.sdk_sources()
        self.assertIn("sample_once", data["baseline_source"])
        self.assertEqual(digest(archive.read_bytes()), data["sdk_sha256"])
        archive.write_bytes(archive.read_bytes() + b"unexpected")
        with self.assertRaisesRegex(ValueError, "verified download"):
            self.workspace.sdk_sources()
        self.sdk(changed_build=True)
        with self.assertRaisesRegex(ValueError, "build recipe"):
            self.workspace.sdk_sources()

    def test_edit_requires_exactly_one_original_match(self):
        self.sdk()
        with self.assertRaisesRegex(ValueError, "exactly once"):
            self.workspace.compile_module("rotate", [{"old": "extern double qqq;", "new": "rotate_rgb"}])

    def test_compiler_does_not_inherit_mcp_stdin_or_credentials(self):
        self.sdk()
        failure = subprocess.CompletedProcess([], 1, "fixed test diagnostic")
        with patch.dict("os.environ", {"ANTENNA_AGENT_TOKEN": "unit-test-only"}):
            with patch("agent_workspace.subprocess.run", return_value=failure) as child:
                result = self.workspace.compile_module("button_rgb", [])
        self.assertEqual(result, {"compiled": False, "diagnostics": "fixed test diagnostic"})
        self.assertEqual(child.call_args.kwargs["stdin"], subprocess.DEVNULL)
        self.assertNotIn("ANTENNA_AGENT_TOKEN", child.call_args.kwargs["env"])

    def test_echo_checks_all_bytes(self):
        metadata = self.workspace.make_input()
        original = (self.root / "input.bin").read_bytes()
        (self.root / "output.bin").write_bytes(original)
        self.assertTrue(self.workspace.verify_echo()["matches"])
        (self.root / "output.bin").write_bytes(b"x" + original[1:])
        self.assertFalse(self.workspace.verify_echo()["matches"])
        self.assertEqual(metadata["size_bytes"], 73728)


if __name__ == "__main__":
    unittest.main()
