"""Exercise ownership, cleanup and observation criteria without a network or board."""
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import test_controls as controls


class Clock:
    def __init__(self):
        self.now = 0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class ControlsTest(unittest.TestCase):
    def test_servo_releases_after_rejected_pulse(self):
        invoke = Mock(side_effect=[{"enabled": True, "frequency_hz": 50, "pulse_us": 1500},
                                   RuntimeError("lost pulse result"), {"enabled": False}])
        with patch.object(controls, "time", Clock()), self.assertRaisesRegex(RuntimeError, "lost pulse"):
            controls.exercise_servo(invoke)
        self.assertEqual(invoke.call_args.args, ("release",))

    def test_stop_after_failed_exercise_and_preserve_replacement(self):
        board = {"device_id": "device", "boot_id": "boot", "inventory_revision": 42}
        dep = {"deployment_id": "ours", "sha256": "elf", "operations":
               [{"name": "release"}, {"name": "set_pulse_us"}]}
        running = dict(board, active_deployment=dep)
        client = Mock()
        client.tool.return_value = {"job_id": "job", "deployment_id": "ours"}
        for replaced in (False, True):
            with self.subTest(replaced=replaced):
                current = dict(board, active_deployment={"deployment_id": "theirs"}) if replaced else running
                with (patch.object(controls, "inspect", side_effect=[board, running, current, board]),
                      patch.object(controls, "check_board"), patch.object(controls, "control") as stop):
                    with self.assertRaises(RuntimeError):
                        with controls.running_example(client, board, "artifact", "elf", "servo"):
                            raise RuntimeError("failed inspection")
                    if replaced:
                        stop.assert_not_called()
                    else:
                        stop.assert_called_once_with(client, current, "stop_module")

    def test_joystick_requires_both_axes_and_both_switch_states(self):
        for moved_y, pressed, passes in [(0, True, False), (1000, False, False), (1000, True, True)]:
            with self.subTest(moved_y=moved_y, pressed=pressed), tempfile.TemporaryDirectory() as tmp:
                clock = Clock()
                def sample(_):
                    moved = clock.monotonic() > 10
                    return {"x_raw": 2048 + 900 * moved, "y_raw": 2000 + moved_y * moved,
                            "pressed": pressed and moved}
                with patch.object(controls, "time", clock):
                    if passes:
                        controls.exercise_joystick(sample, Path(tmp))
                    else:
                        with self.assertRaisesRegex(ValueError, "travel"):
                            controls.exercise_joystick(sample, Path(tmp))
                self.assertGreaterEqual(clock.monotonic(), 30)
                self.assertTrue((Path(tmp) / "joystick.jsonl").stat().st_size)


if __name__ == "__main__":
    unittest.main()
