"""Run the host inventory regression after ESP-IDF has resolved the firmware's cJSON dependency."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    tests = Path(__file__).resolve().parent
    main_dir = tests.parent
    cjson = main_dir.parent / "managed_components/espressif__cjson/cJSON"
    with tempfile.TemporaryDirectory() as temporary:
        tmp = Path(temporary)
        (tmp / "esp_err.h").write_text('#include "mock_idf.h"\n', encoding="ascii")
        binary = tmp / ("inventory-test.exe" if os.name == "nt" else "inventory-test")
        subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-Wall", "-Werror",
                        "-I", tmp, "-I", tests, "-I", main_dir, "-I", cjson,
                        tests / "inventory_state.c", main_dir / "inventory.c", cjson / "cJSON.c",
                        "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
