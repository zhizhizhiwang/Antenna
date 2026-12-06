"""Start one provisioned Antenna service in the foreground."""
import argparse
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("service", choices=["relay", "webhook"])
    args = parser.parse_args()
    config = json.loads((ROOT / ".local/run/relay.json").read_text(encoding="utf-8"))
    env = {**os.environ, **config}
    name = args.service + (".exe" if os.name == "nt" else "")
    binary = ROOT / ".local/run" / name
    target = "." if args.service == "relay" else "./cmd/webhook"
    subprocess.run(["go", "build", "-o", binary, target], cwd=ROOT / "relay", env=env, check=True)
    raise SystemExit(subprocess.call([binary], cwd=ROOT / "relay", env=env))

