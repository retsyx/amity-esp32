"""The scenario of a lost Play or Pause against simulated mains."""

from contextlib import contextmanager, nullcontext
from pathlib import Path
import sys
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import AvrComponent, CecSession, DUT, Frame, PlaybackComponent, PowerState, TvComponent
from amity_harness.cec_pin import PinFrame
from functional_tests import lost_playback_press as scenario
from unit_tests.test_nack import MonitorBackend
from unit_tests.virtual_time import use_virtual_time

PLAY, PAUSE = 0x44, 0x46


class Main:
    """Sends Play and Pause in turn. ``counts(delivered)`` says whether a press changes the turn."""

    def __init__(self, case, counts):
        self.counts, self.playing, self.presses = counts, False, 1
        dut = self.dut = DUT("amity-dut")
        dut._runtime = SimpleNamespace(cec_timeout=1)
        tentacle = dut.tentacle(0)
        self.tv = TvComponent(tentacle.front, "Scan TV", power=PowerState.ON)
        self.avr = AvrComponent(tentacle.back, "Scan AVR", power=PowerState.ON)
        self.player = PlaybackComponent(self.avr, "Scan Player", port=1, power=PowerState.ON)
        self.equipment = (self.tv, self.avr, self.player)
        self.session = CecSession(self.equipment, backend_factory=MonitorBackend)
        self.session.__enter__()
        case.addCleanup(self.session.close)
        dut._testbed = SimpleNamespace(_entered=True, _closed=False, session=self.session, duts=(dut,))
        owner = dut.identity.device_id
        dut.last_scan = SimpleNamespace(
            dut=dut, _session=self.session, _testbed=dut._testbed, expected=self.equipment,
            owner_boots={owner: "a" * 32}, owner_duts={owner: dut},
            initiators={self.tv.gpio: 4, self.avr.gpio: 0}, validate_owners=lambda components: None)
        dut.create_activity = lambda name, **selections: nullcontext(self)

    def send(self, component, opcode, operands=b"", *, destination=None):
        destination = component.address.logical if destination is None else destination
        frame = Frame(self.dut.last_scan.initiators[component.gpio], destination, opcode, operands,
                      timestamp_ns=time.monotonic_ns())
        if component.power != PowerState.OFF:
            component.receive(frame)
            return True
        backend = self.session._backends[component.gpio]
        backend.queue.put(PinFrame.observed(frame.raw[:1], timestamp_ns=frame.timestamp_ns, eom=(False,), ack=(True,),
                                            synchronized_ns=backend.synchronized_ns))
        return False

    def send_key(self, code):
        assert code == 11
        for _ in range(self.presses):
            key = PAUSE if self.playing else PLAY
            if self.counts(self.send(self.player, 0x44, [key])):
                self.playing = key == PLAY
        self.send(self.player, 0x45)
        return 0

    def action(self):
        return SimpleNamespace(dut=self.dut, session=self.session, started_ns=time.monotonic_ns(),
                               initiators=self.dut.last_scan.initiators)

    def start(self):
        action = self.action()
        self.send(self.tv, 0x04)
        for component in (self.avr, self.player):
            self.send(component, 0x44, [0x6d])
        self.send(self.avr, 0x86, self.player.address.physical.to_bytes(2, "big"), destination=15)
        return action

    def standby(self):
        action = self.action()
        for component in self.equipment:
            self.send(component, 0x36)
        return action

    def assert_active(self):
        pass

    @contextmanager
    def scanned_devices(self):
        yield self.dut, *self.equipment


class LostPlaybackPressTests(unittest.TestCase):
    def setUp(self):
        use_virtual_time(self)

    def run_scenario(self, counts, **changes):
        main = Main(self, counts)
        for name, value in changes.items():
            setattr(main, name, value)
        with patch.object(scenario, "scanned_devices", main.scanned_devices), \
                patch.object(scenario, "HomeKitAccessory", lambda dut: nullcontext(main)):
            scenario.test_lost_playback_press()

    def test_turns_that_follow_received_presses_pass(self):
        self.run_scenario(lambda delivered: delivered)

    def test_turns_that_follow_every_press_fail(self):
        with self.assertRaisesRegex(AssertionError, r"After a lost PLAY the next press sent \['PAUSE'\]"):
            self.run_scenario(lambda delivered: True)

    def test_a_button_that_never_alternates_fails(self):
        with self.assertRaisesRegex(AssertionError, r"After a lost PAUSE the next press sent \['PLAY'\]"):
            self.run_scenario(lambda delivered: False)

    def test_more_than_one_press_fails(self):
        with self.assertRaisesRegex(AssertionError, r"After a lost PLAY the next press sent \['PLAY', 'PAUSE'\]"):
            self.run_scenario(lambda delivered: delivered, presses=2)

    def test_a_press_that_was_never_sent_is_no_lost_press(self):
        with self.assertRaisesRegex(AssertionError, "never reached the wire"):
            self.run_scenario(lambda delivered: delivered, send_key=lambda code: 0)


if __name__ == "__main__":
    unittest.main()
