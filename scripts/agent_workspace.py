"""Local, fixed-file SDK build and byte checks for a native Codex acceptance run."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from threading import Lock
from zipfile import ZipFile


LEGACY_MEMBERS = ("build.py", "profile.c", "include/antenna_host.h", "examples/button_rgb.c",
                  "examples/button_rgb_plus.c", "exports.def", "native-headers.zip", "README.md", "LICENSE")
MEMBERS = (*LEGACY_MEMBERS, "include/antenna_rgb_timing.h")
# The complete v0.2.1 SDK archive, shipped unchanged for profile 2 devices.
FROZEN_V2_SHA256 = "a6bde761f64c7e9fe27d7571b627ab296aac8e6c5ee431beaf4a4a3885c6689d"
SDK_ROOT = Path(__file__).resolve().parents[1] / "sdk"
INPUT = bytes(range(256)) * 288


def digest(data):
    return hashlib.sha256(data).hexdigest()


class ModuleWorkspace:
    def __init__(self, work_dir, cc):
        self.root = Path(work_dir).resolve(strict=True)
        self.cc = Path(shutil.which(str(cc)) or "").resolve()
        if not self.cc.is_file() or self.cc.name.lower() not in (
                "xtensa-esp32s3-elf-gcc", "xtensa-esp32s3-elf-gcc.exe"):
            raise ValueError("The ESP-IDF Xtensa compiler is unavailable")
        self.lock = Lock()

    def path(self, name):
        path = self.root / name
        if path.resolve() != path:
            raise ValueError("Workspace files must not be symbolic links")
        return path

    def sdk_sources(self) -> dict:
        """Extract the ticket-verified SDK and return baseline_source and host_header for authoring C edits."""
        with self.lock:
            return self._extract()

    def _extract(self):
        archive = self.path("sdk.zip")
        if archive.stat().st_size > 16 << 20:
            raise ValueError("SDK archive exceeds the supported size")
        sha = digest(archive.read_bytes())
        receipts = self.path("byte-events.jsonl").read_text(encoding="utf-8").splitlines()
        if not any(row.get("event") == "download" and row.get("filename") == "sdk.zip" and
                   row.get("sha256") == sha for row in map(json.loads, receipts)):
            raise ValueError("SDK archive does not match the verified download receipt")
        with ZipFile(archive) as sdk:
            legacy = sha == FROZEN_V2_SHA256
            for name in LEGACY_MEMBERS if legacy else MEMBERS:
                info = sdk.getinfo(name)
                limit = (12 << 20) if name == "native-headers.zip" else (128 << 10)
                if info.file_size > limit or sdk.namelist().count(name) != 1:
                    raise ValueError("Unexpected SDK member size or duplicate name")
                data = sdk.read(info)
                # The helper executes this recipe on the host. Authenticate its source
                # against the installed SDK tooling independently of the Relay ticket.
                if not legacy and name in {"build.py", "native-headers.zip"}:
                    trusted = (SDK_ROOT / name).read_bytes()
                    if name == "build.py":
                        trusted = trusted.replace(b"\r\n", b"\n")
                        matches = data.replace(b"\r\n", b"\n") == trusted
                    else:
                        matches = data == trusted
                    if not matches:
                        raise ValueError("Downloaded build recipe or headers differ from the installed SDK")
                path = self.path("sdk/" + name)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
        return {
            "baseline_source": self.path("sdk/examples/button_rgb.c").read_text(encoding="utf-8"),
            "host_header": self.path("sdk/include/antenna_host.h").read_text(encoding="utf-8"),
            "sdk_sha256": sha,
        }

    def compile_module(self, name: str, edits: list[dict[str, str]]) -> dict:
        """Compile button_rgb with [] or rotate with exact unique {old,new} C replacements against baseline_source."""
        if name not in ("button_rgb", "rotate") or len(edits) > 16 or bool(edits) != (name == "rotate"):
            raise ValueError("Use button_rgb with no edits or rotate with 1 to 16 C replacements")
        with self.lock:
            source = self._extract()["baseline_source"]
            source_path = self.path("sdk/examples/button_rgb.c")
            if edits:
                for edit in edits:
                    if set(edit) != {"old", "new"} or not edit["old"] or source.count(edit["old"]) != 1:
                        raise ValueError("Each old string must match exactly once in the current C source")
                    source = source.replace(edit["old"], edit["new"], 1)
                    if len(source.encode("utf-8")) > 128 * 1024:
                        raise ValueError("Edited source exceeds the supported size")
                if "rotate_rgb" not in source:
                    raise ValueError("The rotate module must declare the new rotate_rgb operation")
                source_path = self.path("rotate.c")
                source_path.write_bytes(source.encode("utf-8"))
            out = self.path("out")
            filename = f"out/{name}.app.elf"
            output = self.path(filename)
            self.path(f"out/{name}.app.tmp")
            env = {k: v for k, v in os.environ.items() if k.upper() in {
                "PATH", "SYSTEMROOT", "WINDIR", "TEMP", "TMP", "TMPDIR", "PATHEXT", "COMSPEC",
            }}
            command = [sys.executable, "-I", self.path("sdk/build.py"), "--cc", self.cc,
                       "--out", out, source_path]
            result = subprocess.run(command, cwd=self.root, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, errors="replace", timeout=90)
            if result.returncode:
                return {"compiled": False, "diagnostics": result.stdout[:6000]}
            binary = output.read_bytes()
            return {"compiled": True, "filename": filename, "size_bytes": len(binary),
                    "sha256": digest(binary), "source_sha256": digest(source_path.read_bytes())}

    def make_input(self) -> dict:
        """Create the deterministic 73,728-byte input.bin and report its SHA-256."""
        self.path("input.bin").write_bytes(INPUT)
        return {"filename": "input.bin", "size_bytes": len(INPUT), "sha256": digest(INPUT)}

    def verify_echo(self) -> dict:
        """Compare input.bin, output.bin and the expected binary fixture byte-for-byte."""
        original = self.path("input.bin").read_bytes()
        returned = self.path("output.bin").read_bytes()
        return {"matches": original == returned == INPUT, "sha256": digest(returned),
                "size_bytes": len(returned)}
