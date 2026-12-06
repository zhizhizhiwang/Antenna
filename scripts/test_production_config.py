import tempfile
import unittest
from pathlib import Path

from production_config import PRODUCTION_ORIGIN, read_relay_env


class ProductionEnvTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / "relay.env"

    def test_only_requested_identity_leaves_the_reader(self):
        self.path.write_text(
            'export ANTENNA_DEVICE_ID="board-demo"  # the bound board\n'
            "ANTENNA_DEVICE_TOKEN='example#device'\n"
            "ANTENNA_AGENT_TOKEN=example-agent\n"
            f"ANTENNA_BASE_URL={PRODUCTION_ORIGIN}/\n",
            encoding="utf-8-sig",
        )
        self.assertEqual(
            read_relay_env(self.path, ["ANTENNA_DEVICE_ID", "ANTENNA_DEVICE_TOKEN"]),
            {"ANTENNA_DEVICE_ID": "board-demo", "ANTENNA_DEVICE_TOKEN": "example#device"},
        )

    def test_missing_file_or_field_names_the_required_setting(self):
        with self.assertRaisesRegex(ValueError, "ANTENNA_DEVICE_TOKEN"):
            read_relay_env(self.path, ["ANTENNA_DEVICE_TOKEN"])
        self.path.write_text("ANTENNA_DEVICE_ID=board-demo\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Missing production settings: ANTENNA_DEVICE_TOKEN"):
            read_relay_env(self.path, ["ANTENNA_DEVICE_TOKEN"])

    def test_ambiguous_or_mismatched_values_fail_without_disclosing_them(self):
        cases = [
            'ANTENNA_AGENT_TOKEN="unclosed-example',
            "ANTENNA_AGENT_TOKEN=example-secret\nANTENNA_AGENT_TOKEN=another-secret",
            "ANTENNA_AGENT_TOKEN=example-secret\nANTENNA_BASE_URL=https://elsewhere.invalid",
        ]
        for content in cases:
            with self.subTest(content=content):
                self.path.write_text(content, encoding="utf-8")
                with self.assertRaises(ValueError) as raised:
                    read_relay_env(self.path, ["ANTENNA_AGENT_TOKEN"])
                for value in ("unclosed-example", "example-secret", "another-secret"):
                    self.assertNotIn(value, str(raised.exception))


if __name__ == "__main__":
    unittest.main()
