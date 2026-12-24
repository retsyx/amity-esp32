"""A silent Bluetooth device beside Add: scenario order, timing checks and BlueZ requests without a bench."""

import asyncio
from contextlib import nullcontext
from pathlib import Path
import sys
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import silent_device
from amity_harness.matter_advertisements import MATTER_SERVICE
from amity_harness.silent_device import (ADD_SERVICE, BlueZCentral, BlueZMatterCentral, SilentBluetoothDevice,
                                         SilentMatterDevice)
from functional_tests import add_amity as scenarios
from unit_tests.test_membership import Fixture
from unit_tests.virtual_time import use_virtual_time


class Board(Fixture):
    """A waiting board. ``limit`` is how long it keeps a silent device, and ``restarts`` whether a hold replaces its window."""

    def __init__(self, clock, *, limit=10, restarts=True):
        super().__init__()
        self.clock, self.limit, self.restarts = clock, limit, restarts
        self.window, self.link, self.links, self.failures = 0, None, 0, 0
        self.found_while_linked = False
        press = self.candidate.press_fw_reset

        def hold(seconds):
            before = dict(self.admission)
            press(seconds)
            if before["phase"] != "scanning":
                # Only a searching main finds the waiting board.
                self.admission.update(before)
            if not self.window or self.restarts:
                self.drop()
                self.window += 1
            self.found_while_linked = self.link is not None

        self.candidate.press_fw_reset = hold

    def central(self, adapter, service, name, changed):
        assert (adapter, service, name) == ("hci1", ADD_SERVICE, "A-" + self.candidate.identity.device_id[-6:])
        self.changed = changed
        return SimpleNamespace(start=lambda: None, connect=self.connect, stop=self.drop)

    def connect(self):
        assert self.window and self.link is None
        if self.failures:
            self.failures -= 1
            raise RuntimeError("BlueZ rejected Connect (org.bluez.Error.Failed)")
        self.links += 1
        link = self.link = self.links
        self.changed(True, self.clock.monotonic_ns())
        if self.limit is not None:
            self.clock.Thread(target=self.expire, args=(link,), daemon=True).start()

    def expire(self, link):
        self.clock.sleep(self.limit)
        if self.link == link:
            self.drop()

    def drop(self):
        if self.link is not None:
            self.link = None
            self.changed(False, self.clock.monotonic_ns())


class SilentDeviceTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        for name, value in (("observer_adapter", lambda: "hci1"), ("_adapter_lock", lambda adapter: nullcontext())):
            patcher = patch.object(silent_device, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def run_scenario(self, board):
        duts = {"amity-dut": board.main, "amity-dut-2": board.candidate}
        with patch.multiple(scenarios, DUT=duts.__getitem__, TestBed=lambda *duts, **options: nullcontext(board.bed),
                            SilentBluetoothDevice=lambda dut: SilentBluetoothDevice(dut, central=board.central)):
            scenarios.test_add_amity_beside_silent_device()

    def test_scenario_passes_when_silence_ends_the_link_and_a_hold_restarts_the_window(self):
        board = Board(self.clock)
        board.failures = 2
        self.run_scenario(board)
        self.assertEqual((board.links, board.window, board.link), (3, 3, None))
        self.assertFalse(board.found_while_linked)
        self.assertEqual((len(board.posts("add")), len(board.posts("remove"))), (1, 1))
        phases = [check["phase"] for check in board.bed.control_observations[0]["checks"]]
        self.assertEqual(phases, ["ready", "connect_failed", "connect_failed", "connected", "dropped", "connected",
                                  "dropped", "connected"])

    def test_scenario_fails_on_a_board_that_keeps_the_link_or_ignores_the_hold(self):
        for options, links, message in (
                ({"limit": None, "restarts": False}, 1, "kept a silent Bluetooth device for 15.0 seconds"),
                ({"limit": None}, 1, "kept a silent Bluetooth device for 15.0 seconds"),
                ({"limit": 2}, 1, "after 2.0 seconds, not 8 to 15"),
                ({"restarts": False}, 2, "kept a silent Bluetooth device for 5.5 seconds")):
            with self.subTest(**options):
                board = Board(self.clock, **options)
                with self.assertRaisesRegex(AssertionError, message):
                    self.run_scenario(board)
                # Leaving the scenario ends the link, and nothing was added.
                self.assertEqual((board.links, board.link, board.posts("scan")), (links, None, []))

    def test_a_board_the_pi_cannot_connect_to_is_an_error(self):
        board = Board(self.clock)
        board.window, board.failures = 1, 3
        with SilentBluetoothDevice(board.candidate, central=board.central) as silent:
            with self.assertRaisesRegex(RuntimeError, "could not connect"):
                silent.connect()
        with self.assertRaisesRegex(RuntimeError, "inside its context"):
            silent.connect()

    def test_only_the_main_has_matter_setup_to_connect_to(self):
        board = Board(self.clock)
        board.main._runtime = board.candidate._runtime = SimpleNamespace(main_dut=board.main.name)
        SilentMatterDevice(board.main)
        with self.assertRaisesRegex(ValueError, "selected main"):
            SilentMatterDevice(board.candidate)


class FakeBlueZ:
    """The bus and BlueZ on it: one board waiting to be added, beside others."""

    BOARD, OTHER, FOREIGN = "/org/bluez/hci1/dev_AA", "/org/bluez/hci1/dev_BB", "/org/bluez/hci0/dev_AA"

    def __init__(self, *, heard=True):
        self.heard, self.calls, self.handler, self.connected = heard, [], None, False
        value = lambda data: SimpleNamespace(value=data)
        self.waiting = {"Name": value("A-a1b2c3"), "UUIDs": value([ADD_SERVICE]), "RSSI": value(-40)}
        self.value = value

    def modules(self):
        module, aio = ModuleType("dbus_next"), ModuleType("dbus_next.aio")
        module.BusType = SimpleNamespace(SYSTEM="system")
        module.MessageType = SimpleNamespace(ERROR="error")
        module.Message = lambda **fields: SimpleNamespace(**fields)
        module.Variant = lambda signature, data: SimpleNamespace(signature=signature, value=data)
        aio.MessageBus = lambda bus_type: self
        return patch.dict(sys.modules, {"dbus_next": module, "dbus_next.aio": aio})

    async def connect(self):
        return self

    def disconnect(self):
        self.calls.append(("bus closed", None))

    def add_message_handler(self, handler):
        self.handler = handler

    def remove_message_handler(self, handler):
        self.handler = None

    def added(self, path, properties):
        self.signal("InterfacesAdded", "/", [path, {"org.bluez.Device1": properties}])

    def changed(self, path, properties):
        self.signal("PropertiesChanged", path, ["org.bluez.Device1", properties, []])

    def signal(self, member, path, body):
        if self.handler is not None:
            self.handler(SimpleNamespace(member=member, path=path, body=body))

    async def call(self, message):
        self.calls.append((message.member, message.path))
        body = []
        if message.member == "GetManagedObjects":
            # An earlier run's board is remembered, but it is not on the air.
            body = [{self.BOARD: {"org.bluez.Device1": {"Name": self.waiting["Name"], "UUIDs": self.waiting["UUIDs"]}}}]
        elif message.member == "SetDiscoveryFilter":
            self.filter = {name: option.value for name, option in message.body[0].items()}
        elif message.member == "StartDiscovery":
            self.added(self.FOREIGN, self.waiting)
            self.added(self.OTHER, {**self.waiting, "Name": self.value("A-000000")})
            self.changed(self.BOARD, {"ServicesResolved": self.value(False)})
            if self.heard:
                self.changed(self.BOARD, {"RSSI": self.value(-41)})
        elif message.member == "Connect":
            assert self.calls[-2][0] == "StopDiscovery"
            self.changed(self.OTHER, {"Connected": self.value(True)})
            self.changed(message.path, {"Connected": self.value(True)})
        elif message.member == "RemoveDevice":
            self.removed = message.body
        return SimpleNamespace(message_type="return", body=body)


class CentralTests(unittest.TestCase):
    def test_central_connects_only_to_the_named_board_it_hears_now(self):
        bluez, seen = FakeBlueZ(), []
        central = BlueZCentral("hci1", ADD_SERVICE, "A-a1b2c3", lambda connected, timestamp: seen.append(connected))
        with bluez.modules():
            central.start()
            central.connect()
            self.assertEqual(bluez.filter, {"Transport": "le", "UUIDs": [ADD_SERVICE], "DuplicateData": True})
            self.assertEqual(bluez.calls[-1], ("Connect", FakeBlueZ.BOARD))
            self.assertEqual(seen, [True])
            asyncio.run_coroutine_threadsafe(self.drop(bluez), central._loop).result(5)
            self.assertEqual(seen, [True, False])
            central.connect()
            central.stop()
        self.assertEqual(seen, [True, False, True])
        self.assertEqual((bluez.removed, bluez.calls[-1][0]), ([FakeBlueZ.BOARD], "bus closed"))
        self.assertIsNone(central.error)

    def test_matter_central_connects_only_to_the_setup_with_the_discriminator(self):
        bluez, seen = FakeBlueZ(), []
        setup = lambda low: {"RSSI": bluez.value(-40), "ServiceData": bluez.value(
            {MATTER_SERVICE: bluez.value(bytes((0, low, 5, 0, 0, 0, 0, 0)))})}
        bluez.waiting = {**bluez.waiting, **setup(0xA4)}
        call = bluez.call

        async def advertise(message):
            reply = await call(message)
            if message.member == "StartDiscovery":
                bluez.changed(bluez.BOARD, setup(0xA3))
            return reply

        bluez.call = advertise
        central = BlueZMatterCentral("hci1", 0x5A3, lambda connected, timestamp: seen.append(connected))
        with bluez.modules():
            central.start()
            central.connect()
            central.stop()
        self.assertEqual(bluez.filter, {"Transport": "le", "DuplicateData": True})
        self.assertIn(("Connect", bluez.BOARD), bluez.calls)
        self.assertEqual((seen, bluez.removed), ([True], [bluez.BOARD]))

    @staticmethod
    async def drop(bluez):
        bluez.changed(bluez.BOARD, {"Connected": bluez.value(False)})

    def test_a_board_that_is_not_on_the_air_is_not_connected_to(self):
        bluez = FakeBlueZ(heard=False)
        central = BlueZCentral("hci1", ADD_SERVICE, "A-a1b2c3", lambda connected, timestamp: None)
        with bluez.modules(), patch.object(silent_device, "HEARD_SECONDS", .05):
            central.start()
            with self.assertRaisesRegex(AssertionError, "did not hear the board"):
                central.connect()
            central.stop()
        self.assertNotIn("Connect", [member for member, _ in bluez.calls])
        self.assertIn("StopDiscovery", [member for member, _ in bluez.calls])

    def test_the_service_is_the_one_a_waiting_board_advertises(self):
        source = (Path(__file__).resolve().parents[2] / "components/consortium/gatt_transport.cpp").read_text()
        octets = source.split("ble_uuid128_t service_uuid=BLE_UUID128_INIT(")[1].split(")")[0].split(",")
        self.assertEqual("".join(octet[2:] for octet in reversed(octets)), ADD_SERVICE.replace("-", ""))


if __name__ == "__main__":
    unittest.main()
