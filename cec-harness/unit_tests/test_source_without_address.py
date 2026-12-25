"""The scenario of a source without an address against simulated mains."""

from contextlib import contextmanager
from pathlib import Path
import sys
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import AvrComponent, CecSession, DUT, Frame, PlaybackComponent, TvComponent
from functional_tests import source_without_address as scenario
from unit_tests.test_shared_wire import Pin
from unit_tests.virtual_time import use_virtual_time

AMITY = 1


class Wire(Pin):
    def __init__(self, gpio, heard):
        super().__init__(gpio, {gpio: AMITY})
        self.heard = heard

    def transmit(self, frame):
        result = super().transmit(frame)
        self.heard(frame)
        return result


class Main:
    """Starts one activity as Amity does. ``unknown`` says what it does without the source's address."""

    def __init__(self, case, unknown):
        self.unknown, self.active, self.address = unknown, False, 0xffff
        self.dut, self.pins = DUT("amity-dut"), {}
        tentacle = self.dut.tentacle(0)
        self.tv = TvComponent(tentacle.front, "Scan TV")
        self.avr = AvrComponent(tentacle.back, "Scan AVR")
        self.player = PlaybackComponent(self.avr, "Scan Player", port=1)
        self.other = PlaybackComponent(self.avr, "Other Player", port=2, address_type="tuner")
        self.session = CecSession([self.tv, self.avr, self.player, self.other], backend_factory=self.wire)
        self.session.__enter__()
        case.addCleanup(self.session.close)
        self.dut.scan_hdmi, self.dut.create_activity, self.dut.wait_for = self.scan, self.create, self.wait_for
        self.scan()

    def wire(self, gpio):
        self.pins[gpio] = Wire(gpio, self.heard)
        return self.pins[gpio]

    def send(self, component, opcode, operands=b"", *, broadcast=False):
        self.pins[component.gpio].hear(Frame(AMITY, 15 if broadcast else component.address.logical, opcode, operands))

    def heard(self, frame):
        if frame.source == self.player.address.logical and frame.opcode == 0x84:
            self.address = int.from_bytes(frame.operands[:2], "big")
            if self.active:
                self.select_source()
        elif frame.source == self.other.address.logical and frame.opcode == 0x82 and self.active:
            self.send(self.other, 0x36)
            self.start()

    def scan(self):
        self.address = 0xffff
        for component in self.session.components:
            self.send(component, 0x83)
            self.send(component, 0x46)
        time.sleep(1)
        self.dut.last_scan = SimpleNamespace(initiators={gpio: AMITY for gpio in self.pins}, _session=self.session,
                                             assert_contains=lambda *components: None)
        return self.dut.last_scan

    def wait_for(self, predicate):
        assert predicate({"devices": [{"title": self.player.name, "physical_address": self.address}]})

    def select_source(self):
        self.send(self.player, 0x86, self.address.to_bytes(2, "big"), broadcast=True)

    def start(self):
        self.active = True
        action = self.action()
        self.send(self.tv, 0x04)
        for component in (self.avr, self.player):
            self.send(component, 0x44, [0x6d])
            self.send(component, 0x45)
        if self.address != 0xffff:
            self.select_source()
        else:
            self.unknown(self)
        return action

    def standby(self):
        self.active = False
        action = self.action()
        for component in (self.tv, self.avr, self.player):
            self.send(component, 0x36)
        return action

    def action(self):
        return SimpleNamespace(dut=self.dut, session=self.session, started_ns=time.monotonic_ns(),
                               initiators=self.dut.last_scan.initiators)

    @contextmanager
    def create(self, name, **selections):
        assert selections == {"display": self.tv, "source": self.player, "audio": self.avr,
                              "switch_device": self.avr, "switch_input": 4}
        yield SimpleNamespace(start=self.start, standby=self.standby, assert_active=lambda: None)

    @contextmanager
    def scanned_devices(self, *, extra_player):
        assert extra_player
        yield self.dut, self.tv, self.avr, self.player, self.other


def switch_input(main):
    main.send(main.player, 0x83)
    main.send(main.avr, 0x44, [0x69, 4])
    main.send(main.avr, 0x45)


class SourceWithoutAddressTests(unittest.TestCase):
    def setUp(self):
        use_virtual_time(self)

    def run_scenario(self, unknown):
        main = Main(self, unknown)
        with patch.object(scenario, "scanned_devices", main.scanned_devices):
            scenario.test_source_without_address()

    def test_the_configured_input_replaces_an_unknown_address(self):
        self.run_scenario(switch_input)

    def test_a_request_for_the_unknown_address_and_no_switch_input_fail(self):
        with self.assertRaisesRegex(TimeoutError, "Select AV Input Function for input 4"):
            self.run_scenario(Main.select_source)

    def test_a_request_for_the_unknown_address_fails_beside_the_switch_input(self):
        with self.assertRaisesRegex(AssertionError, "input of an unknown address"):
            self.run_scenario(lambda main: (main.select_source(), switch_input(main)))

    def test_a_source_that_is_never_asked_fails(self):
        with self.assertRaisesRegex(AssertionError, "did not ask the source"):
            self.run_scenario(lambda main: (main.send(main.avr, 0x44, [0x69, 4]), main.send(main.avr, 0x45)))


if __name__ == "__main__":
    unittest.main()
