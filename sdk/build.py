"""Build a profile 3 ESP32-S3 module for host ABI 2 with the ESP-IDF v6.1.1 toolchain."""
import argparse
from pathlib import Path
import json
import re
import shutil
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parent
FLAGS = [
    "-std=gnu23", "-O2", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
    "-fPIC", "-mlongcalls", "-mtext-section-literals", "-fvisibility=hidden",
    "-fdata-sections", "-ffunction-sections", "-fno-stack-protector",
    "-nostdlib", "-nostartfiles", "-shared", "-Wl,-e,app_main",
    "-Wl,--gc-sections", "-Wl,-u,antenna_profile_note", "-Wl,--build-id=none",
    "-DESP_PLATFORM", '-DIDF_VER="v6.1.1"', "-D_GNU_SOURCE",
    "-DSOC_MMU_PAGE_SIZE=CONFIG_MMU_PAGE_SIZE", "-DSOC_XTAL_FREQ_MHZ=CONFIG_XTAL_FREQ",
    "-D__PICOLIBC_ERRNO_FUNCTION=__errno", "-D_POSIX_READER_WRITER_LOCKS", "-mdisable-hardware-atomics",
    "-fstrict-volatile-bitfields", "-fno-jump-tables", "-fno-tree-switch-conversion",
]


def native_includes(directory):
    with zipfile.ZipFile(ROOT / "native-headers.zip") as archive:
        names = archive.namelist()
        if any(not (directory / name).resolve().is_relative_to(directory) for name in names):
            raise ValueError("Invalid native header archive")
        archive.extractall(directory)
    paths = json.loads((directory / "includes.json").read_bytes())
    return ["-I" + str(directory / name) for name in paths]


def check_imports(cc, elf):
    nm = cc.with_name(cc.name.replace("gcc", "nm"))
    output = subprocess.check_output([nm, "-D", "-u", elf], text=True)
    imports = {line.split()[-1] for line in output.splitlines() if line.split()[:-1] == ["U"]}
    available = set(re.findall(r"^ANTENNA_EXPORT(?:_ALIAS)?\((\w+)[,)]",
                               (ROOT / "exports.def").read_text(), re.M))
    missing = sorted(imports - available)
    if missing:
        raise ValueError("Not exported by this firmware profile: " + ", ".join(missing))
    readelf = cc.with_name(cc.name.replace("gcc", "readelf"))
    relocations = subprocess.check_output([readelf, "-rW", elf], text=True)
    supported = {"R_XTENSA_RTLD", "R_XTENSA_RELATIVE", "R_XTENSA_GLOB_DAT", "R_XTENSA_JMP_SLOT"}
    unsupported = set(re.findall(r"\bR_XTENSA_\w+", relocations)) - supported
    if unsupported:
        raise ValueError("Unsupported Xtensa relocations: " + ", ".join(sorted(unsupported)))


def compile_module(cc, includes, out, name, sources, debug):
    with tempfile.TemporaryDirectory(prefix=".link-", dir=out) as tmp:
        linked = Path(tmp) / "module.elf"
        flags = ["-g3", "-gdwarf-4", "-fdebug-prefix-map=" + str(ROOT) + "=/sdk"] if debug else []
        subprocess.run([cc, *FLAGS, *flags, *includes, "-isystem", cc.parent.parent / "picolibc/include",
                        "-I", ROOT / "include", ROOT / "profile.c",
                        *sources, "-o", linked], check=True)
        check_imports(cc, linked)
        strip = cc.with_name(cc.name.replace("gcc", "strip"))
        deployable = Path(tmp) / "module.app.elf"
        subprocess.run([strip, "--strip-all", "--remove-section=.comment", "--remove-section=.xt.lit",
                        "--remove-section=.xt.prop", "--remove-section=.xtensa.info",
                        "-o", deployable, linked], check=True)
        if debug:
            linked.replace(out / f"{name}.debug.elf")
        output = out / f"{name}.app.elf"
        deployable.replace(output)
        print(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sources", type=Path, nargs="*", help="Build one .app.elf per C source")
    parser.add_argument("--cc", default="xtensa-esp32s3-elf-gcc", help="Cross compiler path or name")
    parser.add_argument("--out", default=ROOT / "build", type=Path, help="Output directory")
    parser.add_argument("--name", help="Link all supplied C sources into one named module")
    parser.add_argument("--debug", action="store_true", help="Keep an unstripped <name>.debug.elf with DWARF")
    args = parser.parse_args()
    compiler = shutil.which(args.cc)
    if compiler is None:
        parser.error(f"Compiler {args.cc} unavailable. Activate ESP-IDF v6.1.1 or pass --cc.")
    cc = Path(compiler)
    version = subprocess.check_output([cc, "--version"], text=True).splitlines()[0]
    if "(crosstool-NG esp-15.2.0_20251204) 15.2.0" not in version:
        parser.error("This SDK requires esp-15.2.0_20251204 from ESP-IDF v6.1.1")
    if args.name and (not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]*", args.name) or not args.sources):
        parser.error("--name requires a simple output name and one or more C sources")
    args.out.mkdir(parents=True, exist_ok=True)
    sources = args.sources or sorted((ROOT / "examples").glob("*.c"))
    groups = [(args.name, sources)] if args.name else [(src.stem, [src]) for src in sources]
    if len({name for name, _ in groups}) != len(groups):
        parser.error("Sources with the same basename need separate output names")
    try:
        with tempfile.TemporaryDirectory(prefix="antenna-headers-") as tmp:
            includes = native_includes(Path(tmp).resolve())
            for name, files in groups:
                compile_module(cc, includes, args.out, name, files, args.debug)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")
    except subprocess.CalledProcessError as exc:
        parser.exit(exc.returncode, "Native module build failed\n")


if __name__ == "__main__":
    main()
