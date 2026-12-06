"""Export native C headers from the exact configured ESP32-S3 firmware build."""

import argparse
import json
from pathlib import Path
import re
import zipfile


ROOT = Path(__file__).resolve().parents[1]
USB = ROOT / "managed_components/espressif__usb"


def add_file(files, name, path):
    data = path.read_bytes().replace(b"\r\n", b"\n")
    files[name] = data


def export(build_dir, destination):
    build_dir = build_dir.resolve()
    project = json.loads((build_dir / "project_description.json").read_bytes())
    idf = Path(project["idf_path"]).resolve()
    if project["target"] != "esp32s3" or project.get("git_revision") != "v6.1.1":
        raise ValueError("Generate the native headers with ESP-IDF v6.1.1 for ESP32-S3")
    commands = json.loads((build_dir / "compile_commands.json").read_bytes())
    entry = next(c for c in commands if Path(c["file"]).name == "native_exports.c")
    dirs = re.findall(r'(?:^|\s)(?:"-I([^"]+)"|-I"([^"]+)"|-I([^\s]+))', entry["command"])
    files, includes = {}, ["config"]
    for group in dirs:
        directory = Path(next(part for part in group if part)).resolve()
        if directory.is_relative_to(idf / "components"):
            prefix = "idf/" + directory.relative_to(idf / "components").as_posix()
        elif directory.is_relative_to(USB / "include"):
            prefix = "usb/" + directory.relative_to(USB).as_posix()
        else:
            continue
        if prefix in includes:
            continue
        includes.append(prefix)
        for path in directory.rglob("*"):
            if path.is_file() and path.suffix.lower() in (".h", ".inc", ".hpp"):
                add_file(files, prefix + "/" + path.relative_to(directory).as_posix(), path)
    required = {"usb/include", "idf/esp_driver_spi/include", "idf/esp_driver_ledc/include", "idf/esp_adc/include"}
    if missing := required - set(includes):
        raise ValueError("Reconfigure the firmware before exporting native headers: " + ", ".join(sorted(missing)))
    config = (build_dir / "config/sdkconfig.h").read_text(encoding="utf-8")
    if re.search(r'^#define \w*(PASSWORD|SSID|TOKEN|PRIVATE_KEY)\w* "[^"]+"', config, re.M):
        raise ValueError("Provisioning values must not be present in the public firmware sdkconfig")
    files["config/sdkconfig.h"] = config.encode("utf-8")
    add_file(files, "licenses/esp-idf-LICENSE", idf / "LICENSE")
    for component, source in [("FreeRTOS", idf / "components/freertos/FreeRTOS-Kernel/LICENSE.md"),
                              ("lwIP", idf / "components/lwip/lwip/COPYING"),
                              ("USB", USB / "LICENSE")]:
        if not source.is_file():
            raise ValueError(f"Missing {component} license: {source}")
        add_file(files, "licenses/" + component + "-LICENSE", source)
    files["includes.json"] = json.dumps(includes, indent=2).encode() + b"\n"
    staging = destination.with_suffix(".tmp")
    with zipfile.ZipFile(staging, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for name, data in sorted(files.items()):
            info = zipfile.ZipInfo(name, (2020, 1, 1, 0, 0, 0))
            info.create_system = 3
            archive.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
    staging.replace(destination)
    print(f"Exported {len(files)} native headers and metadata files to {destination}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--out", type=Path, default=ROOT / "sdk/native-headers.zip")
    args = parser.parse_args()
    export(args.build_dir, args.out)
