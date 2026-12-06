"""Build and run the Flash catalog failure-injection regression with a native C compiler."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    src = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        headers = ("esp_err.h", "esp_crc.h", "esp_heap_caps.h", "esp_partition.h",
                   "nvs.h", "nvs_flash.h", "psa/crypto.h")
        for header in headers:
            path = root / header
            path.parent.mkdir(exist_ok=True)
            path.write_text('#include "mock_idf.h"\n', encoding="ascii")
        binary = root / ("store-test.exe" if os.name == "nt" else "store-test")
        subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-Wall", "-Werror",
                        "-I", str(root), "-I", str(src), str(src / "store_power_cut.c"),
                        "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
