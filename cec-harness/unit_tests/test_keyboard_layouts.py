"""The pointer scenario judges the downloaded log, not the harness's own record."""

from contextlib import contextmanager
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness.diagnostics import LogCapture
from functional_tests import keyboard_layouts as scenarios


PRESS = "I (1000) remote_input: Atomic: Select pressed (page=0x0007 usage=0x0028 remote=0)"
MOVE = "I (2000) remote_input: Atomic: Unknown pressed (page=0x0001 usage=0x0030 remote=0)"


class PointerScenarioTests(unittest.TestCase):
    def run_scenario(self, *logs):
        captures = [LogCapture("".join(line + "\n" for line in lines).encode(), "d", "b", "b", None, 1, 2)
                    for lines in logs]
        calls = []

        class Main:
            def capture_logs(self, *, expected_boot=None):
                calls.append("logs")
                return captures.pop(0)

        class Keyboard:
            def move_pointer(self, steps):
                calls.append(("move", steps))

        @contextmanager
        def paired(layout):
            self.assertEqual(layout, "pointer")
            yield Main(), Keyboard(), lambda: calls.append("keys")

        with patch.object(scenarios, "_paired", paired):
            scenarios.test_keyboard_pointer()
        return calls

    def test_press_that_stays_in_the_log_passes(self):
        self.assertEqual(self.run_scenario([PRESS], ["(1000) partial", PRESS, "I (3000) other"]),
                         ["keys", "logs", ("move", 200), "logs", "keys"])

    def test_press_that_movement_displaced_fails(self):
        with self.assertRaisesRegex(AssertionError, "pushed an earlier button press out"):
            self.run_scenario([PRESS], [MOVE] * 3)

    def test_log_without_the_press_proves_nothing(self):
        with self.assertRaisesRegex(AssertionError, "does not show the button"):
            self.run_scenario([MOVE], [MOVE])


if __name__ == "__main__":
    unittest.main()
