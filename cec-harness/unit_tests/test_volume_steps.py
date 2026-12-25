"""The volume step scenarios against simulated mains."""

from pathlib import Path
import sys
import threading
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import AvrComponent, CecSession, DUT, Frame, Key, PlaybackComponent, TvComponent
from amity_harness.volume_watch import VolumeWatch
from functional_tests import volume_steps as scenario
from unit_tests.test_shared_wire import Pin
from unit_tests.virtual_time import use_virtual_time


class Main:
    """Sends one press to the receiver every 250 ms, as Amity does."""

    def __init__(self, press):
        self.press, self.waiting, self.stopped = press, [], False
        self.thread = threading.Thread(target=self._run, daemon=True)

    def _run(self):
        while not self.stopped:
            if self.waiting:
                self.press(self.waiting.pop(0))
                time.sleep(.25)
            else:
                time.sleep(.02)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_):
        self.stopped = True
        self.thread.join()


class MatterMain(Main):
    def step_volume(self, size):
        time.sleep(.06)
        presses = self.presses(abs(size))
        if presses > 100:
            return 1
        self.waiting += [0x41 if size > 0 else 0x42] * presses
        return 0

    @staticmethod
    def presses(size):
        return max(1, round(size / 2.54))


class VolumeStepsCase(unittest.TestCase):
    def setUp(self):
        use_virtual_time(self)
        tentacle = DUT("amity-dut").tentacle(0)
        self.tv = TvComponent(tentacle.front, "Volume TV")
        self.avr = AvrComponent(tentacle.back, "Volume AVR")
        self.player = PlaybackComponent(self.avr, "Volume Player", port=1)
        self.pins = {}
        session = CecSession([self.tv, self.avr, self.player], backend_factory=self.pin)
        session.__enter__()
        self.addCleanup(session.close)
        watch = VolumeWatch(self.avr, self.tv, self.player)
        self.watch = watch.__enter__()

    def pin(self, gpio):
        self.pins[gpio] = Pin(gpio, {})
        return self.pins[gpio]

    def press(self, key, component=None):
        component = component or self.avr
        pin = self.pins[component.gpio]
        pin.hear(Frame(1, component.address.logical, 0x44, bytes([key])))
        pin.hear(Frame(1, component.address.logical, 0x45))


class VolumeWatchTests(VolumeStepsCase):
    def test_presses_after_the_boundary_are_returned_once_none_follows(self):
        self.press(0x41)
        time.sleep(.2)
        since = time.monotonic_ns()
        threading.Timer(1, lambda: self.press(0x42)).start()
        threading.Timer(2, lambda: self.press(0x41)).start()
        presses = self.watch.settled(since=since)
        self.assertEqual([key for key, _ in presses], [Key.VOLUME_DOWN, Key.VOLUME_UP])
        self.assertAlmostEqual((presses[1][1] - since) / 1e9, 2, places=1)
        self.assertGreaterEqual(time.monotonic_ns() - presses[1][1], 1.5e9)

    def test_other_keys_and_fixture_traffic_are_no_volume_presses(self):
        since = time.monotonic_ns()
        self.press(0x43)
        self.player.send(5, 0x44, [0x41])
        self.assertEqual(self.watch.settled(since=since), [])

    def test_a_press_at_other_equipment_fails(self):
        since = time.monotonic_ns()
        self.press(0x41, self.tv)
        with self.assertRaisesRegex(AssertionError, "other than the receiver"):
            self.watch.settled(since=since)

    def test_presses_that_never_end_fail(self):
        since = time.monotonic_ns()
        with Main(self.press) as main:
            main.waiting += [0x41] * 100
            with self.assertRaisesRegex(AssertionError, "still came after 5 seconds"):
                self.watch.settled(since=since, timeout=5)


class MatterStepTests(VolumeStepsCase):
    def test_a_share_of_the_range_passes(self):
        with MatterMain(self.press) as main:
            scenario._matter_steps(main, self.watch)

    def test_a_press_for_every_unit_of_the_step_fails(self):
        with MatterMain(self.press) as main:
            main.presses = lambda size: size
            with self.assertRaisesRegex(AssertionError, "step of 25 caused 25 presses, expected 10: VOLUME_UP"):
                scenario._matter_steps(main, self.watch)

    def test_a_refused_step_fails(self):
        with MatterMain(self.press) as main:
            main.presses = lambda size: size if size > 100 else MatterMain.presses(size)
            with self.assertRaisesRegex(AssertionError, "refused a volume step of -127 with status 1"):
                scenario._matter_steps(main, self.watch)


if __name__ == "__main__":
    unittest.main()
