"""Check the device-specific inputs and TLS trust selected by each profile."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest


spec = importlib.util.spec_from_file_location("firmware_provision", Path(__file__).with_name("firmware-provision.py"))
firmware = importlib.util.module_from_spec(spec)
spec.loader.exec_module(firmware)


class FirmwareProfileTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.board = root / "wifi.json"
        self.env = root / "relay.env"
        self.pem = root / "lan.pem"
        self.pem.write_text("-----BEGIN CERTIFICATE-----\ntest-only LAN root\n-----END CERTIFICATE-----\n")
        self.config = dict(ssid="Antenna’s test hotspot", password="wifi-test-only", relay_url="wss://lan.invalid/v1/device/ws",
                           device_id="test-lan-board", device_token="lan-device-secret", ca_file="lan.pem")
        self.board.write_text(json.dumps(self.config))
        self.env.write_text("ANTENNA_DEVICE_ID=test-production-board\nANTENNA_DEVICE_TOKEN=production-device-secret\n"
                            "ANTENNA_AGENT_TOKEN=agent-only-secret\n")

    def test_production_reuses_only_wifi_from_lan(self):
        self.pem.unlink()
        header = firmware.firmware_header("production", self.board, self.env)
        self.assertIn("#define ANTENNA_PUBLIC_CA_BUNDLE 1", header)
        for text in ("test-production-board", "production-device-secret", self.config["ssid"], self.config["password"],
                     "wss://mcp.tongji.sh/v1/device/ws"):
            self.assertIn(firmware.literal(text), header)
        for text in ("agent-only-secret", self.config["device_token"], self.config["relay_url"], self.config["device_id"]):
            self.assertNotIn(firmware.literal(text), header)
        self.assertIn('#define ANTENNA_CA_PEM ""', header)

    def test_missing_device_setting_fails_with_field_name(self):
        self.env.write_text("ANTENNA_AGENT_TOKEN=agent-only-secret\nANTENNA_DEVICE_ID=test-production-board\n")
        with self.assertRaisesRegex(ValueError, "ANTENNA_DEVICE_TOKEN") as failure:
            firmware.firmware_header("production", self.board, self.env)
        self.assertNotIn("agent-only-secret", str(failure.exception))

    def test_lan_uses_pem_and_local_tokens_without_production_settings(self):
        self.env.unlink()
        header = firmware.firmware_header("lan", self.board, self.env)
        self.assertIn("#define ANTENNA_PUBLIC_CA_BUNDLE 0", header)
        self.assertIn(firmware.literal(self.pem.read_text()), header)
        for key in ("ssid", "password", "device_id", "device_token", "relay_url"):
            self.assertIn(firmware.literal(self.config[key]), header)
        self.pem.unlink()
        with self.assertRaises(FileNotFoundError):
            firmware.firmware_header("lan", self.board, self.env)

    def test_empty_checkout_allows_only_unprovisioned_lan_build(self):
        self.board.unlink()
        self.env.unlink()
        self.assertIn("#define ANTENNA_PROVISIONED 0", firmware.firmware_header("lan", self.board, self.env))
        with self.assertRaises(FileNotFoundError):
            firmware.firmware_header("production", self.board, self.env)


if __name__ == "__main__":
    unittest.main()
