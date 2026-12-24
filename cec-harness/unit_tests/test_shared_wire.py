"""Two DUT adapter pins joined into one TV or receiver CEC wire."""

from pathlib import Path
import sys
import threading
import time
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import (AvrAttachment, AvrComponent, CecAddress, CecError, CecSession, DUT, Frame,
                           PlaybackComponent, PowerState, SwitchComponent, TvComponent, TxResult)
from amity_harness.shared_wire import (PlaybackAttachment, SharedWire, SharedWires, SwitchAttachment, TvAttachment,
                                       adapter_address)
from amity_harness.theater import views
from unit_tests.virtual_time import use_virtual_time


class Pin:
    """One bench wire with a DUT adapter that ACKs its own logical address."""

    def __init__(self, gpio, addresses):
        self.gpio, self.addresses = gpio, addresses
        self.sent, self.claimed, self.received = [], [], []
        self.condition = threading.Condition()

    def open(self):
        pass

    def configure(self, components):
        wanted = [component.address.logical for component in components]
        if self.addresses.get(self.gpio) in wanted:
            raise CecError("address in use")
        self.claimed = wanted

    def transmit(self, frame):
        self.sent.append(frame)
        acked = frame.destination in (15, self.addresses.get(self.gpio))
        return TxResult(frame, 1 if acked else 4, time.monotonic_ns())

    def hear(self, frame):
        with self.condition:
            self.received.append(Frame.from_bytes(frame.raw, timestamp_ns=time.monotonic_ns()))
            self.condition.notify_all()

    def receive(self, timeout):
        with self.condition:
            self.condition.wait_for(lambda: self.received, timeout)
            return self.received.pop(0) if self.received else None

    def close(self):
        self.claimed = []


class SharedWireCase(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        self.dut = DUT("amity-dut")
        outer, nested, second = self.dut.tentacle(0), self.dut.tentacle(1), self.dut.tentacle(2, tv_input=2)
        self.tv = TvComponent(outer.front, "Shared TV")
        self.avr = AvrComponent(outer.back, "Shared AVR")
        self.player = PlaybackComponent(self.avr, "Shared Player", port=1, address_type="tuner")
        self.avr_input = AvrAttachment(self.avr, nested.front)
        self.player_input = PlaybackAttachment(self.player, nested.front, address=CecAddress(3, "1.1.0.0"))
        self.tv_input = TvAttachment(self.tv, second.front)
        self.outer, self.nested, self.second = outer, nested, second
        self.tv_wire = SharedWire(outer.front, second.front, [(self.tv, self.tv_input)])
        self.avr_wire = SharedWire(outer.back, nested.front,
                                   [(self.avr, self.avr_input), (self.player, self.player_input)])
        # What each DUT adapter would claim next to the other one.
        self.addresses = {outer.front.gpio: 4, outer.back.gpio: 0, nested.front.gpio: 4}
        self.pins = {}

    def pin(self, gpio):
        self.pins[gpio] = Pin(gpio, self.addresses)
        return self.pins[gpio]

    def session(self):
        return CecSession((self.tv, self.avr, self.player, self.avr_input, self.player_input, self.tv_input),
                          backend_factory=self.pin)

    def joined(self, session):
        self.tv_wire.reserve(session, 4)
        self.avr_wire.reserve(session, 0)
        self.addresses[self.second.front.gpio] = 8
        self.tv_wire.join()
        self.avr_wire.join()
        for pin in self.pins.values():
            pin.sent.clear()

    def sent(self, endpoint):
        # Let the wire threads and relay workers finish what they heard.
        time.sleep(0.2)
        return [frame.raw.hex(":") for frame in self.pins[endpoint.gpio].sent]

    def close(self):
        self.tv_wire.close()
        self.avr_wire.close()


class SharedWireTests(SharedWireCase):
    def test_one_device_keeps_one_state_and_separate_wire_evidence(self):
        with self.session():
            self.assertEqual(views(self.tv), (self.tv, self.tv_input))
            self.tv_input.receive(Frame(8, 0, 0x04, timestamp_ns=time.monotonic_ns()))
            self.assertEqual(self.tv.power, PowerState.ON)
            self.assertEqual(len(self.tv_input.power_events), 1)
            self.assertEqual(self.tv.power_events, ())
            self.tv.receive(Frame(4, 0, 0x36, timestamp_ns=time.monotonic_ns()))
            self.assertEqual(self.tv_input.power, PowerState.STANDBY)
            self.player_input.receive(Frame(4, 15, 0x86, b"\x11\x00", timestamp_ns=time.monotonic_ns()))
            self.assertTrue(self.player.active)
            self.assertEqual(self.player.power, PowerState.ON)

    def test_adapters_claim_distinct_addresses_next_to_each_other(self):
        with self.session() as session:
            self.assertEqual(adapter_address(self.outer.front, session), 4)
            self.assertIsNone(adapter_address(self.second.front, session))
            self.joined(session)
            self.assertEqual(self.tv_wire.second_stand_in.address.logical, 8)
            self.assertIn(8, self.pins[self.outer.front.gpio].claimed)
            self.assertIn(4, self.pins[self.second.front.gpio].claimed)
            self.close()
            self.assertNotIn(8, self.pins[self.outer.front.gpio].claimed)
            self.assertNotIn(4, self.pins[self.second.front.gpio].claimed)

    def test_join_rejects_adapters_that_kept_one_address(self):
        with self.session() as session:
            self.tv_wire.reserve(session, 4)
            with self.assertRaisesRegex(AssertionError, "did not claim"):
                self.tv_wire.join()
            self.tv_wire.close()

    def test_dut_broadcast_reaches_the_other_pin_once_and_unchanged(self):
        with self.session() as session:
            self.joined(session)
            self.pins[self.nested.front.gpio].hear(Frame(4, 15, 0x82, b"\x12\x00"))
            self.assertEqual(self.sent(self.outer.back), ["4f:82:12:00"])
            # The receiver heard it once, and nothing travels back.
            self.assertEqual(self.avr.active_input, 0x1200)
            self.assertEqual(self.avr.routing_events, ())
            self.assertEqual(self.sent(self.nested.front), [])
            self.assertEqual(self.sent(self.second.front), [])
            relayed = [record for record in session.records if record.get("relayed")]
            self.assertEqual([record["frame"] for record in relayed], ["4f:82:12:00"])
            self.close()

    def test_directed_traffic_between_the_adapters_is_answered_by_the_real_one(self):
        with self.session() as session:
            self.joined(session)
            self.pins[self.outer.back.gpio].hear(Frame(0, 4, 0x46))
            self.assertEqual(self.sent(self.nested.front), ["04:46"])
            self.assertEqual(self.sent(self.outer.back), [])
            self.pins[self.nested.front.gpio].hear(Frame(4, 0, 0x47, b"amity"))
            self.assertEqual(self.sent(self.outer.back), ["40:47:61:6d:69:74:79"])
            self.close()

    def test_commands_to_the_shared_device_stay_on_their_pin(self):
        with self.session() as session:
            self.joined(session)
            self.pins[self.second.front.gpio].hear(Frame(8, 0, 0x04))
            self.assertEqual(self.sent(self.outer.front), [])
            self.assertEqual(self.tv.power, PowerState.ON)
            self.close()

    def test_equipment_broadcast_is_repeated_from_its_other_attachment(self):
        with self.session() as session:
            self.joined(session)
            self.player.activate()
            self.assertEqual(self.sent(self.outer.back), ["3f:82:11:00"])
            self.assertEqual(self.sent(self.nested.front), ["3f:82:11:00"])
            self.close()

    def test_changed_dut_address_fails_the_session(self):
        with self.assertRaises(CecError):
            with self.session() as session:
                self.joined(session)
                self.pins[self.second.front.gpio].hear(Frame(11, 15, 0x82, b"\x20\x00"))
                self.sent(self.outer.front)
                session.assert_healthy()

    def test_switch_stays_on_and_follows_only_what_is_behind_it(self):
        switch = SwitchComponent(self.avr, "Shared Switch", port=2)
        behind = SwitchAttachment(switch, self.nested.front, address=CecAddress(14, "1.2.0.0"))
        with CecSession((self.tv, self.avr, self.avr_input, self.player, self.player_input, switch, behind),
                        backend_factory=self.pin):
            self.assertEqual(switch.address, behind.address)
            behind.receive(Frame(4, 15, 0x82, b"\x12\x10", timestamp_ns=time.monotonic_ns()))
            for opcode, operands in ((0x82, b"\x11\x00"), (0x82, b"\x12\x00"), (0x86, b"\x10\x00"), (0x36, b"")):
                switch.receive(Frame(0, 15, opcode, operands, timestamp_ns=time.monotonic_ns()))
            self.assertEqual((switch.active_input, behind.active_input), (0x1210, 0x1210))
            self.assertEqual((switch.power, behind.power), (PowerState.ON, PowerState.ON))

    def test_attachments_need_their_original_and_another_pin(self):
        with self.assertRaises(TypeError):
            TvAttachment(self.tv_input, self.dut.tentacle(3).front)
        with self.assertRaises(ValueError):
            TvAttachment(self.tv, self.tv.endpoint)
        with self.assertRaises(ValueError):
            SharedWire(self.outer.front, self.second.front, [(self.tv, self.avr_input)])


class SharedWiresTests(SharedWireCase):
    """The main restarts between its old and its shared-wire addresses."""

    def setUp(self):
        super().setUp()
        self.addresses[self.second.front.gpio] = 4
        self.claims = [8, 4]  # Next to the first adapter, then alone again.
        self.boot, self.down, self.requests = 1, 0, []
        self.config = {"config_revision": "3", "presentation_revision": "4"}
        self.dut.request, self.dut.get_system = self.request, self.system
        self.dut.probe_ready, self.dut.authenticate = self.ready, lambda: setattr(self.dut, "_token", "token")

    def identity(self):
        return f"{self.boot:032x}"

    def system(self):
        return {"boot_id": self.identity(), "ready": True, "configuration_pending": False,
                "applied_config_revision": "3", "applied_presentation_revision": "4"}

    def request(self, path, data=None, **kwargs):
        self.requests.append(path)
        if path == "/api/config":
            return dict(self.config)
        self.assertEqual((path, data), ("/api/reboot", {}))
        for endpoint in (self.outer.front, self.outer.back, self.nested.front, self.second.front):
            self.addresses.pop(endpoint.gpio)
        self.down = 2
        return {"ok": True}

    def ready(self, *, timeout):
        self.assertIsNone(self.dut._token)
        if self.down:
            self.down -= 1
            if self.down:
                raise ConnectionRefusedError()
            self.boot += 1
            self.addresses.update({self.outer.front.gpio: 4, self.outer.back.gpio: 0, self.nested.front.gpio: 4,
                                   self.second.front.gpio: self.claims.pop(0)})
        return {"device_id": self.dut.identity.device_id, "ready": True, "boot_id": self.identity()}

    def bed(self, session):
        return SimpleNamespace(session=session, components=session.components, add_cleanup=self.cleanups.append)

    def test_restart_joins_the_wires_and_cleanup_restores_the_addresses(self):
        self.cleanups = []
        with self.session() as session:
            wires = SharedWires(self.bed(session), self.tv_wire, self.avr_wire)
            wires.restart_main(self.dut)
            self.assertEqual(self.tv_wire.second_stand_in.address.logical, 8)
            self.assertEqual(self.cleanups, [wires.close])
            self.cleanups[0]()
            self.assertEqual(self.requests.count("/api/reboot"), 2)
            self.assertEqual(adapter_address(self.second.front, session), 4)
            self.assertEqual(len(session.components), 6)

    def test_cleanup_restarts_the_main_even_after_the_cec_session_failed(self):
        self.cleanups = []
        with self.assertRaises(CecError):
            with self.session() as session:
                wires = SharedWires(self.bed(session), self.tv_wire, self.avr_wire)
                wires.restart_main(self.dut)
                session.fail(CecError("worker"))
                with self.assertRaises(CecError):
                    wires.close()
                self.assertEqual(self.requests.count("/api/reboot"), 2)

    def test_restart_with_changed_configuration_fails(self):
        self.cleanups = []
        with self.session() as session:
            wires = SharedWires(self.bed(session), self.tv_wire, self.avr_wire)
            original = self.ready

            def ready(**kwargs):
                self.config = {"config_revision": "9", "presentation_revision": "4"}
                return original(**kwargs)

            self.dut.probe_ready = ready
            with self.assertRaisesRegex(AssertionError, "changed its saved configuration"):
                wires.restart_main(self.dut)


class SessionComponentTests(SharedWireCase):
    def test_attach_and_detach_reject_foreign_or_colliding_components(self):
        with self.session() as session:
            other = PlaybackComponent(self.outer.front, "Other", address=CecAddress(4, "1.0.0.0"))
            self.addresses.pop(self.outer.front.gpio)
            session.attach(other)
            self.assertIn(4, self.pins[self.outer.front.gpio].claimed)
            with self.assertRaisesRegex(CecError, "already belongs"):
                session.attach(other)
            with self.assertRaisesRegex(CecError, "collision"):
                session.attach(PlaybackComponent(self.outer.front, "Twin", address=CecAddress(4, "2.0.0.0")))
            with self.assertRaisesRegex(CecError, "wire of this session"):
                session.attach(PlaybackComponent(self.dut.tentacle(3).back, "Far", address=CecAddress(4, "1.0.0.0")))
            session.detach(other)
            self.assertIsNone(other._session)
            self.assertNotIn(4, self.pins[self.outer.front.gpio].claimed)
            with self.assertRaisesRegex(CecError, "does not belong"):
                session.detach(other)

    def test_failed_claim_fences_the_session(self):
        with self.assertRaises(CecError):
            with self.session() as session:
                with self.assertRaisesRegex(CecError, "address in use"):
                    session.attach(PlaybackComponent(self.outer.front, "Other", address=CecAddress(4, "1.0.0.0")))
                session.assert_healthy()


if __name__ == "__main__":
    unittest.main()
