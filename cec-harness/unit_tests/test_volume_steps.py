"""The volume step scenarios against simulated mains."""

from pathlib import Path
import sys
import threading
import time
import unittest
from unittest.mock import patch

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


class HomeKitMain(Main):
    """Keeps at most two presses waiting, and only of the latest direction."""

    answer_seconds = .03

    def step_volume(self, direction):
        time.sleep(self.answer_seconds)
        key = 0x41 if direction > 0 else 0x42
        self.waiting = [waiting for waiting in self.waiting if waiting == key][:1] + [key]
        return 0


class QueueingMain(HomeKitMain):
    """Sends every press in turn and refuses more than eight waiting ones."""

    def step_volume(self, direction):
        time.sleep(self.answer_seconds)
        if len(self.waiting) == 8:
            return -70402
        self.waiting.append(0x41 if direction > 0 else 0x42)
        return 0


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


class EmptyMatterStepTests(VolumeStepsCase):
    def step(self, status, presses=()):
        with MatterMain(self.press) as main:
            def step_volume(size):
                self.assertEqual(size, 0)
                main.waiting += presses
                return status
            main.step_volume = step_volume
            scenario._empty_matter_step(main, self.watch)

    def test_a_refused_step_without_a_press_passes(self):
        self.step(0x85)

    def test_an_accepted_step_fails(self):
        with self.assertRaisesRegex(AssertionError, "step of size 0 with status 0, expected 133"):
            self.step(0)

    def test_a_press_fails(self):
        with self.assertRaisesRegex(AssertionError, r"step of size 0 caused \['VOLUME_UP'\]"):
            self.step(0x85, [0x41])


class HomeKitPressTests(VolumeStepsCase):
    def test_a_short_tail_and_a_prompt_reversal_pass(self):
        with HomeKitMain(self.press) as main:
            scenario._burst(main, self.watch)
            scenario._reversal(main, self.watch)

    def test_a_refused_press_fails(self):
        with QueueingMain(self.press) as main:
            with self.assertRaisesRegex(AssertionError, r"refused quick volume press 1\d of 20 with status -70402"):
                scenario._burst(main, self.watch)

    def test_a_long_tail_fails(self):
        with QueueingMain(self.press) as main:
            with patch.object(scenario, "PRESS_INTERVAL", .15):
                with self.assertRaisesRegex(AssertionError, r"still rose [12]\.\d s after the last HomeKit press"):
                    scenario._burst(main, self.watch)

    def test_a_reversal_that_waits_for_the_earlier_presses_fails(self):
        with QueueingMain(self.press) as main:
            with self.assertRaisesRegex(AssertionError, "Volume Up went on for .* s after Volume Down"):
                scenario._reversal(main, self.watch)

    def test_a_lost_reversal_or_another_press_after_it_fails(self):
        for replacement in ([], [0x42, 0x42]):
            with self.subTest(replacement=replacement), HomeKitMain(self.press) as main:
                original = main.step_volume

                def step(direction):
                    status = original(direction)
                    if direction < 0:
                        main.waiting = list(replacement)
                    return status

                main.step_volume = step
                with self.assertRaisesRegex(AssertionError, "Volume Up and then Down in HomeKit caused"):
                    scenario._reversal(main, self.watch)

    def test_answers_too_slow_for_a_burst_fail(self):
        with HomeKitMain(self.press) as main:
            main.answer_seconds = .3
            with self.assertRaisesRegex(AssertionError, "too slow to test quick presses"):
                scenario._burst(main, self.watch)


if __name__ == "__main__":
    unittest.main()
