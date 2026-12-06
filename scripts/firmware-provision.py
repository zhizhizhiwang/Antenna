"""Generate the selected board profile's private header inside its build directory."""
import argparse
import json
from pathlib import Path
import sys

from production_config import DEFAULT_RELAY_ENV, PRODUCTION_ORIGIN, read_relay_env


def literal(value):
    # Preserve the exact Wi-Fi SSID bytes independently of the compiler locale.
    return '"' + ''.join(f'\\x{b:02x}' for b in value.encode("utf-8")) + '"'


def required(config, key):
    value = config.get(key)
    if not isinstance(value, str) or not value or any(ord(c) < 32 for c in value):
        raise ValueError(f"Missing or invalid firmware setting: {key}")
    return value


def firmware_header(profile, source, relay_env):
    production = profile == "production"
    values = dict(ssid="", password="", relay_url="", device_id="", device_token="",
                  ca_pem="", ntp_server="pool.ntp.org")
    provisioned = production or source.exists()
    if provisioned:
        config = json.loads(source.read_text(encoding="utf-8-sig"))
        if not isinstance(config, dict):
            raise ValueError("Wi-Fi provisioning requires a JSON object")
        for key in ("ssid", "password"):
            values[key] = required(config, key)
        if len(values["ssid"].encode()) > 32 or len(values["password"].encode()) > 63:
            raise ValueError("Wi-Fi credential exceeds the station field length")
        if "ntp_server" in config:
            values["ntp_server"] = required(config, "ntp_server")
            if any(c.isspace() for c in values["ntp_server"]):
                raise ValueError("ntp_server must be a server hostname or address")
        if production:
            relay = read_relay_env(relay_env, ("ANTENNA_DEVICE_ID", "ANTENNA_DEVICE_TOKEN"))
            values["device_id"] = relay["ANTENNA_DEVICE_ID"]
            values["device_token"] = relay["ANTENNA_DEVICE_TOKEN"]
            values["relay_url"] = "wss://" + PRODUCTION_ORIGIN.removeprefix("https://") + "/v1/device/ws"
        else:
            for key in ("relay_url", "device_id", "device_token"):
                values[key] = required(config, key)
            if not values["relay_url"].startswith("wss://"):
                raise ValueError("relay_url must use wss://")
            pem = (source.parent / required(config, "ca_file")).read_text(encoding="ascii")
            if "-----BEGIN CERTIFICATE-----" not in pem:
                raise ValueError("ca_file must contain a PEM certificate")
            values["ca_pem"] = pem
    lines = ["#pragma once", f"#define ANTENNA_PROVISIONED {int(provisioned)}",
             f"#define ANTENNA_PUBLIC_CA_BUNDLE {int(production)}"]
    lines.extend(f"#define ANTENNA_{key.upper()} {literal(value)}" for key, value in values.items())
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=("production", "lan"), required=True)
    parser.add_argument("--relay-env", type=Path, default=DEFAULT_RELAY_ENV)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        header = firmware_header(args.profile, args.source, args.relay_env)
        args.output.write_text(header, encoding="ascii")
    except (OSError, ValueError) as error:
        sys.exit(f"Firmware provisioning failed: {error}")


if __name__ == "__main__":
    main()
