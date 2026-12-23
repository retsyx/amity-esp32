"""Violations a user would notice, and equipment traffic at chosen moments."""

from pathlib import Path
import sys
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import CecError, Frame
from amity_harness.theater import OnCommand, TheaterWatch
from unit_tests.test_shared_wire import SharedWireCase


class OnCommandTests(SharedWireCase):
    def hear(self):
        self.pins[self.outer.back.gpio].hear(Frame(0, 5, 0x44, b"\x6d"))

    def test_action_runs_once_after_its_delay(self):
        times = []
        with self.session():
            with OnCommand(self.avr, 0x44, lambda: times.append(time.monotonic()), delay=0.1):
                self.pins[self.outer.back.gpio].hear(Frame(0, 5, 0x45))
                time.sleep(0.2)
                self.assertEqual(times, [])
                heard = time.monotonic()
                self.hear()
                self.hear()
                time.sleep(0.2)
            self.assertEqual(len(times), 1)
            self.assertAlmostEqual(times[0] - heard, 0.1, places=2)
            self.hear()
            time.sleep(0.2)
            self.assertEqual(len(times), 1)

    def test_failed_action_fails_the_scenario(self):
        def fail():
            raise CecError("not sent")

        with self.session():
            with self.assertRaisesRegex(CecError, "not sent"):
                with OnCommand(self.avr, 0x44, fail):
                    self.hear()
                    time.sleep(0.1)


class TheaterWatchTests(SharedWireCase):
    """Every violation a user would notice is reported, repaired or not."""

    def judged(self, frames, *, on, inputs=None, before=(), quiet=False):
        with self.session() as session:
            self.joined(session)
            for component in before:
                component.power_on()
            with TheaterWatch(session, (self.tv, self.avr, self.player), hold=3) as watch:
                for endpoint, frame in frames:
                    self.pins[endpoint.gpio].hear(frame)
                    time.sleep(0.1)  # Separate pins have no common order.
                found = watch.violations("step", on=on, inputs=inputs, quiet=quiet)
            self.close()
        return found

    def test_expected_commands_pass(self):
        self.assertEqual(self.judged([(self.outer.front, Frame(4, 0, 0x04)),
                                      (self.outer.back, Frame(0, 5, 0x44, b"\x6d")),
                                      (self.outer.back, Frame(0, 3, 0x44, b"\x6d")),
                                      (self.outer.front, Frame(4, 15, 0x82, b"\x10\x00")),
                                      (self.outer.back, Frame(0, 15, 0x86, b"\x11\x00"))],
                                     on=(self.tv, self.avr, self.player), inputs={self.tv: 1, self.avr: 1}), [])

    def test_repaired_standby_is_reported(self):
        found = self.judged([(self.outer.front, Frame(4, 0, 0x36)), (self.second.front, Frame(8, 0, 0x04))],
                            on=(self.tv,), before=(self.tv,))
        self.assertEqual(len(found), 1)
        self.assertIn("40:36 from amity-dut adapter 0 front", found[0])

    def test_equipment_left_off_or_on_is_reported(self):
        found = self.judged([(self.outer.back, Frame(0, 15, 0x36))], on=(self.avr,), before=(self.tv, self.avr))
        self.assertEqual([text.split(" (")[0] for text in found],
                         ["step: Shared TV", "step: Shared TV", "step: Shared AVR", "step: Shared AVR"])

    def test_switching_back_to_the_old_input_is_reported(self):
        found = self.judged([(self.nested.front, Frame(4, 15, 0x82, b"\x12\x00")),
                             (self.outer.back, Frame(0, 15, 0x86, b"\x11\x00"))],
                            on=(self.avr,), inputs={self.avr: 2}, before=(self.avr,))
        self.assertTrue(any("switched away by 0f:86:11:00" in text for text in found), found)
        self.assertTrue(any("ended on input 1, expected 2" in text for text in found), found)

    def test_quiet_step_allows_questions_and_answers(self):
        frames = [(self.outer.back, Frame(0, 5, 0x83)), (self.outer.front, Frame(4, 0, 0x47, b"amity"))]
        self.assertEqual(self.judged(frames, on=(self.avr,), before=(self.avr,), quiet=True), [])

    def test_quiet_step_reports_a_repeated_command(self):
        frames = [(self.outer.back, Frame(0, 15, 0x86, b"\x12\x00"))] * 2
        found = self.judged(frames, on=(self.avr,), before=(self.avr,), quiet=True)
        self.assertEqual(len(found), 2)
        self.assertTrue(all("0f:86:12:00 from amity-dut 0 back" in text for text in found), found)


if __name__ == "__main__":
    unittest.main()
