"""A test keyboard's Battery Service and the battery HomeKit and Matter publish."""

import asyncio
from pathlib import Path
import sys
import tempfile
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness.ble_keyboard import KeyboardConflict, LocalKeyboard, PairedKeyboard
from amity_harness.ble_keyboard_worker import BlueZKeyboard, KeyboardWorker, _interfaces
from amity_harness.config import RunConfig
from amity_harness.homekit import HAP_RESOURCE_ABSENT, HomeKitAccessory, HomeKitError, _Layout, _Session
from amity_harness.matter import (REMOTE_BATTERY_ENDPOINT, MatterAccessory, MatterError, _check_reply,
                                  _operate, _reply, _validate_request)
from amity_harness.remote_battery import RemoteBattery, published
from unit_tests.test_ble_keyboard import SlotFixture
from unit_tests.test_ble_keyboard_worker import FakeBackend
from unit_tests.test_homekit import FakeDUT, FakeWorker, accessory_graph
from unit_tests.virtual_time import use_virtual_time


def battery_graph():
    graph = accessory_graph()
    graph[0]["services"].append({"type": "96", "characteristics": [
        {"type": "68", "iid": 900, "value": 100}, {"type": "79", "iid": 901, "value": 0},
        {"type": "8F", "iid": 902, "value": 0}, {"type": "23", "iid": 903, "value": "Remote battery"}]})
    return graph


class BatteryBackend(FakeBackend):
    def __init__(self, level):
        super().__init__()
        self.battery_level = level

    async def open(self):
        return {**await super().open(), "battery_level": self.battery_level}

    async def set_battery(self, level):
        self.events.append(("battery", level))
        self.battery_level = level
        return {"level": level, "notifying": True}


class KeyboardBatteryTests(unittest.IsolatedAsyncioTestCase):
    async def test_worker_changes_only_a_served_battery_to_a_valid_level(self):
        worker = KeyboardWorker(BatteryBackend(80))
        opened = await worker.dispatch("open", {"protocol_version": 1})
        self.assertEqual(opened["battery_level"], 80)
        self.assertEqual(await worker.dispatch("battery", {"level": 0}), {"level": 0, "notifying": True})
        for level in (-1, 101, True, None, "5"):
            with self.subTest(level=level), self.assertRaises(ValueError):
                await worker.dispatch("battery", {"level": level})
        plain = KeyboardWorker(FakeBackend())
        await plain.dispatch("open", {"protocol_version": 1})
        with self.assertRaisesRegex(RuntimeError, "no battery service"):
            await plain.dispatch("battery", {"level": 50})

    def test_battery_service_is_served_only_with_a_level_and_notifies_changes(self):
        class Interface:
            def __init__(self, name):
                self.name, self.changes = name, []

            def emit_properties_changed(self, values):
                self.changes.append(values)

        dbus, service = ModuleType("dbus_next"), ModuleType("dbus_next.service")
        dbus.DBusError = RuntimeError
        dbus.PropertyAccess = SimpleNamespace(READ=1)
        dbus.Variant = lambda signature, value: SimpleNamespace(value=value)
        service.ServiceInterface = Interface
        service.dbus_property = lambda **kwargs: property
        service.method = lambda **kwargs: lambda function: function
        for level in (None, 42):
            with self.subTest(level=level):
                owner = BlueZKeyboard("hci0", battery_level=level)
                with patch.dict(sys.modules, {"dbus_next": dbus, "dbus_next.service": service}):
                    _interfaces(owner)
                exports = dict(owner._exports)
                battery = owner.path + "/service1"
                if level is None:
                    self.assertNotIn(battery, exports)
                    self.assertIsNone(owner.battery)
                    continue
                self.assertEqual(exports[battery].UUID, "0000180f-0000-1000-8000-00805f9b34fb")
                characteristic = exports[battery + "/char0"]
                self.assertIs(characteristic, owner.battery)
                self.assertEqual((characteristic.UUID, characteristic.Service, characteristic.Value),
                                 ("00002a19-0000-1000-8000-00805f9b34fb", battery, bytes((42,))))
                self.assertEqual(characteristic.Flags, ["read", "notify", "encrypt-read"])
                characteristic.StartNotify()
                receipt = asyncio.run(owner.set_battery(7))
                self.assertEqual(receipt, {"level": 7, "notifying": True})
                self.assertEqual(characteristic.changes[-1], {"Value": bytes((7,))})
                # The HID reports keep their own service.
                self.assertEqual(owner.characteristics[1].Service, owner.path + "/service0")
        with self.assertRaises(ValueError):
            BlueZKeyboard("hci0", battery_level=101)

    def test_local_keyboard_requests_and_verifies_the_served_battery(self):
        self.assertEqual(LocalKeyboard(battery_level=30)._command()[-2:], ["--battery-level", "30"])
        self.assertNotIn("--battery-level", LocalKeyboard()._command())
        for level in (-1, 101, 1.5):
            with self.subTest(level=level), self.assertRaises(ValueError):
                LocalKeyboard(battery_level=level)


class PairedBatteryTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def test_level_reaches_the_worker_and_changes_are_confirmed(self):
        fixture = SlotFixture()
        options = []

        def factory(**kwargs):
            options.append(kwargs)
            worker = fixture.factory()
            opened = worker.open
            worker.open = lambda: {**opened(), "battery_level": kwargs.get("battery_level")}
            worker.set_battery = lambda level: {"level": level, "notifying": True}
            return worker

        fixture.main._runtime = RunConfig(timeout=30, keyboard_factory=factory)
        with fixture.main.pair_ble_keyboard(battery_level=60) as first, fixture.main.pair_ble_keyboard() as second:
            self.assertEqual(first.set_battery(15), {"level": 15, "notifying": True})
            self.assertEqual(first.battery_level, 15)
            with self.assertRaises(ValueError):
                second.set_battery(10)
            with self.assertRaises(ValueError):
                first.set_battery(101)
            fixture.workers[0].set_battery = lambda level: {"level": level + 1, "notifying": True}
            with self.assertRaisesRegex(KeyboardConflict, "battery level"):
                first.set_battery(20)
        self.assertEqual(options, [{"battery_level": 60}, {}])

    def test_worker_without_the_requested_battery_service_is_refused(self):
        fixture = SlotFixture()
        fixture.main._runtime = RunConfig(timeout=30, keyboard_factory=lambda **kwargs: fixture.factory())
        with self.assertRaisesRegex(KeyboardConflict, "battery service"):
            fixture.main.pair_ble_keyboard(battery_level=50)
        self.assertNotIn("/api/remotes/pair", [path for path, _ in fixture.calls])

    def test_closed_keyboards_free_their_address_for_a_later_round(self):
        fixture = SlotFixture()
        workers = iter(fixture.ADDRESSES * 2)

        def factory(**kwargs):
            worker = fixture.factory()
            worker.address = next(workers)
            return worker

        fixture.workers = []
        fixture.main._runtime = RunConfig(timeout=30, keyboard_factory=factory)
        for _ in range(2):
            fixture.workers.clear()
            with PairedKeyboard(fixture.main) as keyboard:
                keyboard.open()
                keyboard.pair()
        self.assertEqual(fixture.remotes, [])


class HomeKitBatteryTests(unittest.IsolatedAsyncioTestCase):
    def session(self, directory, graph):
        session = _Session(directory)
        session.layout = _Layout(graph, "68EE8F502B44")
        values = {(accessory["aid"], char["iid"]): {"value": char["value"]}
                  for accessory in graph for service in accessory["services"] for char in service["characteristics"]}
        session.pairing = SimpleNamespace(
            get_characteristics=AsyncMock(side_effect=lambda locations: {key: values[key] for key in locations}))
        return session, values

    async def test_absent_level_is_unknown_and_other_failures_are_errors(self):
        with tempfile.TemporaryDirectory() as directory:
            session, values = self.session(directory, battery_graph())
            self.assertEqual(await session.operation("read_battery", {}), {"level": 100, "low": 0, "charging": 0})
            for name in ("level", "low", "charging"):
                values[session.layout.battery[name]] = {"status": HAP_RESOURCE_ABSENT}
            self.assertEqual(await session.operation("read_battery", {}),
                             {"level": None, "low": None, "charging": None})
            values[session.layout.battery["level"]] = {"status": -70402}
            with self.assertRaises(HomeKitError):
                await session.operation("read_battery", {})
            values[session.layout.battery["level"]] = {}
            with self.assertRaises(HomeKitError):
                await session.operation("read_battery", {})

    async def test_battery_service_is_optional_in_the_layout_but_required_to_read(self):
        with tempfile.TemporaryDirectory() as directory:
            session, _ = self.session(directory, accessory_graph())
            self.assertIsNone(session.layout.battery)
            with self.assertRaisesRegex(HomeKitError, "no remote battery"):
                await session.operation("read_battery", {})
        graph = battery_graph()
        graph[0]["services"].append(dict(graph[0]["services"][-1]))
        with self.assertRaises(HomeKitError):
            _Layout(graph, "68EE8F502B44")

    def test_accessory_rejects_malformed_battery_results(self):
        dut = FakeDUT()
        for result, valid in (({"level": 55, "low": 0, "charging": None}, True),
                              ({"level": None, "low": None, "charging": None}, True),
                              ({"level": 101, "low": 0, "charging": 0}, False),
                              ({"level": 50, "low": 2, "charging": 0}, False),
                              ({"level": 50, "low": 0}, False), ({"level": True, "low": 0, "charging": 0}, False)):
            with self.subTest(result=result):
                worker = FakeWorker(dut)
                worker.rpc = Mock(return_value=result)
                accessory = HomeKitAccessory(dut, worker_factory=Mock(return_value=worker))
                accessory._paired = True
                if valid:
                    self.assertEqual(accessory.read_battery(), result)
                else:
                    with self.assertRaises(HomeKitError):
                        accessory.read_battery()


class MatterBatteryTests(unittest.IsolatedAsyncioTestCase):
    async def test_power_source_attributes_with_null_percentage(self):
        class Nullable:
            pass

        types = ModuleType("chip.clusters.Types")
        types.Nullable = Nullable
        attributes = SimpleNamespace(Status=object(), BatPercentRemaining=object(),
                                     BatChargeLevel=object(), BatChargeState=object())
        cluster = type("PowerSource", (), {"Attributes": attributes})
        for percent, expected in ((Nullable(), None), (160, 160)):
            values = {attributes.Status: 1, attributes.BatPercentRemaining: percent,
                      attributes.BatChargeLevel: 0, attributes.BatChargeState: 0}
            controller = SimpleNamespace(ReadAttribute=AsyncMock(return_value={REMOTE_BATTERY_ENDPOINT: {cluster: values}}))
            with patch.dict(sys.modules, {"chip": ModuleType("chip"), "chip.clusters": ModuleType("chip.clusters"),
                                          "chip.clusters.Types": types}):
                result = await _operate(controller, SimpleNamespace(PowerSource=cluster),
                                        {"operation": "read_battery", "arguments": {}}, 1)
            self.assertEqual(result, {"status": 1, "percent_remaining": expected, "charge_level": 0, "charge_state": 0})
            node, paths = controller.ReadAttribute.await_args.args
            self.assertEqual(node, 1)
            self.assertEqual({endpoint for endpoint, _ in paths}, {REMOTE_BATTERY_ENDPOINT})

    def test_accessory_requests_and_validates_battery_attributes(self):
        self.assertEqual(_validate_request({"request_id": "a" * 32, "device_id": "b" * 32,
                                            "operation": "read_battery", "arguments": {}})["operation"],
                         "read_battery")
        with self.assertRaises(ValueError):
            _validate_request({"request_id": "a" * 32, "device_id": "b" * 32,
                               "operation": "read_battery", "arguments": {"endpoint": 3}})
        for result, valid in (({"status": 1, "percent_remaining": None, "charge_level": 0, "charge_state": 0}, True),
                              ({"status": 0, "percent_remaining": 200, "charge_level": 0, "charge_state": 3}, True),
                              ({"status": 1, "percent_remaining": 201, "charge_level": 0, "charge_state": 0}, False),
                              ({"status": 1, "percent_remaining": 20, "charge_level": None, "charge_state": 0}, False),
                              ({"status": 1, "percent_remaining": 20}, False)):
            with self.subTest(result=result):
                worker = Mock()
                worker.rpc.side_effect = lambda request: _check_reply(_reply(request,
                    {"opened": True} if request["operation"] == "open" else
                    {"closed": True} if request["operation"] == "close" else result), request)
                enrollment = SimpleNamespace(timeout=90)
                dut = SimpleNamespace(name="amity-dut", identity=SimpleNamespace(device_id="c" * 32),
                                      _runtime=RunConfig(timeout=60, enrollment_factory=lambda: enrollment))
                with MatterAccessory(dut, worker_factory=Mock(return_value=worker)) as accessory:
                    if valid:
                        self.assertEqual(accessory.read_battery(), result)
                    else:
                        with self.assertRaises(MatterError):
                            accessory.read_battery()


class Accessory:
    def __init__(self, values):
        self.values, self.reads = values, 0

    def read_battery(self):
        self.reads += 1
        value = self.values[0] if len(self.values) == 1 else self.values.pop(0)
        return dict(value)


class PublishedBatteryTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def test_published_values_follow_the_documented_thresholds(self):
        self.assertEqual(published(None, paired=False),
                         {"homekit": {"level": 100, "low": 0, "charging": 0},
                          "matter": {"status": 0, "percent_remaining": 200, "charge_level": 0, "charge_state": 3}})
        # A paired remote that never reported a level is full.
        self.assertEqual(published(None), published(100))
        for level, low, charge in ((100, 0, 0), (21, 0, 0), (20, 1, 1), (11, 1, 1), (10, 1, 2), (0, 1, 2)):
            with self.subTest(level=level):
                self.assertEqual(published(level)["homekit"], {"level": level, "low": low, "charging": None})
                self.assertEqual(published(level)["matter"], {"status": 1, "percent_remaining": 2 * level,
                                                             "charge_level": charge, "charge_state": 0})

    def observer(self, remotes, homekit, matter):
        bed = SimpleNamespace()
        state = {"remotes": remotes}
        dut = SimpleNamespace(name="amity-dut", _testbed=bed, request=lambda path: state)
        return RemoteBattery(dut, Accessory(homekit), Accessory(matter), timeout=5), state

    def test_expect_waits_for_the_earliest_remote_then_both_accessories(self):
        keyboard = SimpleNamespace(identity={"address": "aa:bb:cc:dd:ee:ff"}, battery_level=55)
        expected = published(55)
        battery, state = self.observer([], [published(None, paired=False)["homekit"], expected["homekit"]],
                                       [expected["matter"]])
        reads = []

        def later():
            reads.append(1)
            if len(reads) == 3:
                state["remotes"] = [{"address": "AA:BB:CC:DD:EE:FF", "connected": True, "battery": 55}]
            return state

        battery.dut.request = lambda path: later()
        self.assertEqual(battery.expect(keyboard), expected)
        self.assertEqual(battery._record["checks"][-1]["percent"], 55)
        battery.holds(keyboard, seconds=1)
        self.assertGreater(battery.homekit.reads, 2)

    def test_records_reach_the_trace_without_shadowing_its_level(self):
        # The trace's keyword level is its logging level.
        battery, _ = self.observer([], [published(None, paired=False)["homekit"]],
                                   [published(None, paired=False)["matter"]])
        with self.assertLogs("amity_harness", level="INFO") as logs:
            battery.expect(None)
        self.assertTrue(any("remote_battery.published" in line for line in logs.output))
        keyboard = SimpleNamespace(identity={"address": "aa:bb:cc:dd:ee:ff"}, battery_level=None)
        battery.dut.request = lambda path: {"remotes": [{"address": "AA:BB:CC:DD:EE:FF", "connected": True,
                                                         "battery": -1}]}
        battery.homekit.values, battery.matter.values = [published(None)["homekit"]], [published(None)["matter"]]
        battery.expect(keyboard)
        self.assertEqual(battery._record["checks"][-1]["percent"], None)

    def test_an_asleep_remote_must_be_listed_disconnected_with_its_last_level(self):
        keyboard = SimpleNamespace(identity={"address": "aa:bb:cc:dd:ee:ff"}, battery_level=40)
        listed = {"address": "AA:BB:CC:DD:EE:FF", "connected": True, "battery": 40}
        battery, state = self.observer([listed], [published(40)["homekit"]], [published(40)["matter"]])
        with self.assertRaisesRegex(AssertionError, "earliest remote"):
            battery.expect(keyboard, connected=False)
        state["remotes"] = [dict(listed, connected=False)]
        self.assertEqual(battery.expect(keyboard, connected=False), published(40))
        self.assertEqual(battery._record["checks"][-1]["connected"], False)
        with self.assertRaisesRegex(AssertionError, "earliest remote"):
            battery.expect(keyboard)
        # Asleep, the UI still lists the level it last reported.
        state["remotes"] = [dict(listed, connected=False, battery=-1)]
        with self.assertRaisesRegex(AssertionError, "earliest remote"):
            battery.expect(keyboard, connected=False)

    def test_another_remotes_battery_or_a_late_earliest_remote_fails(self):
        first = SimpleNamespace(identity={"address": "aa:bb:cc:dd:ee:ff"}, battery_level=80)
        second = SimpleNamespace(identity={"address": "11:22:33:44:55:66"}, battery_level=30)
        remotes = [{"address": "11:22:33:44:55:66", "connected": True, "battery": 30},
                   {"address": "AA:BB:CC:DD:EE:FF", "connected": True, "battery": 80}]
        battery, _ = self.observer(remotes, [published(30)["homekit"]], [published(30)["matter"]])
        with self.assertRaisesRegex(AssertionError, "earliest remote"):
            battery.expect(first)
        battery.expect(second)
        battery.received(first)
        with self.assertRaisesRegex(AssertionError, "another remote"):
            battery.holds(first)


if __name__ == "__main__":
    unittest.main()
