# Native Linux module build acceptance

The `antenna-s3-build@1` platform Skill and its downloadable SDK guide must be sufficient to compile a module on a GNU/Linux host with Python 3. The build uses Espressif's standalone `esp-15.2.0_20251204` toolchain for ESP32-S3 and the existing `antenna-host@1` ABI. The official archive and its checksum depend on the build host's architecture. [ESP-IDF v6.1.1 tool manifest](https://github.com/espressif/esp-idf/blob/v6.1.1/tools/tools.json#L169-L230)

## Acceptance

- Start an ephemeral Codex session on a native AMD64 Linux host with an empty toolchain cache. Ask it to build the SDK's `button_rgb` example using the platform Skill served by an isolated Relay. Verify the attachment digest, the resulting ELF and the digest reported by the agent.
- On a native ARM64 GitHub runner, package the candidate SDK and run the documented build commands verbatim from the extracted archive. Verify a little-endian Xtensa ELF32 shared object, a nonzero entry point and the expected ABI, profile and target in its `.antenna` section.
- Remove the temporary checkouts, credentials, downloads, compiler caches and test processes. Remove the temporary GitHub run and its branch after recording the result.
- After the operator updates the production Relay, fetch the Skill and its attachment over authenticated MCP. Check the server version, compare the served Skill and archived README with the release tag and verify the archive against the digest advertised for that download.

## Results on 2026-12-06

| Native host | Observed build |
| --- | --- |
| Arch Linux x86-64, glibc 2.44 | Codex CLI 0.174.0 called `get_skill`, downloaded and verified the candidate SDK, obtained the pinned toolchain in an empty directory and reported the resulting ELF digest. The prompt supplied the Skill ID, example name and requested output. |
| Ubuntu 24.04 ARM64, GitHub-hosted | The literal recipe from the packaged README built the sample with GCC 15.2.0 and strip 2.45. A second run found the installed toolchain on `PATH` and produced the same bytes. |

Both hosts used the same 12,422-byte SDK archive (SHA-256 `07ca608c86a29555a00a65e5924fab2e36ba2fbcfa21d58f17085b7f8ff01e57`). The resulting `button_rgb.app.elf` was 5,292 bytes on both hosts, SHA-256 `b093e234d98e906a76c8875cffec9d9711d4b90be81e0fc6f1a638e0a470bdfc`. Independent ELF inspection confirmed an Xtensa ELF32 little-endian shared object, entry point `0xa34` and the expected `.antenna` values for the ABI, build profile and target.
