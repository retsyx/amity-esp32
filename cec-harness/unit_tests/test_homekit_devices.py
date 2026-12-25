"""A home's devices keep separate connections, and every lost one is reported."""

import asyncio
from importlib import import_module
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import MagicMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import homekit_devices
from amity_harness.homekit import HomeKitError
from amity_harness.homekit_devices import DeviceError, HomeDevice, HomeDevices
from amity_harness.homekit_home import HomeKitHome, switch_activity
from amity_harness.testbed import _CONTROL_OBSERVATION_FIELDS, _select
from functional_tests import homekit_devices as scenario
from functional_tests import homekit_stalled as stalled
from virtual_time import use_virtual_time

PAIRING = {"AccessoryIP": "192.168.7.20", "AccessoryIPs": ["192.168.7.20", "fd00::20"],
           "AccessoryPort": 51826, "iOSPairingId": "test-home"}
WATCHED = {"active": (1, 10), "current_input": (1, 11)}


class Accessory:
    """Accept ``limit`` connections; one more closes the oldest, as a small server does."""

    def __init__(self, limit=99, refuse=0):
        self.limit, self.refuse, self.connections, self.created, self.removed = limit, refuse, [], [], []

    def connection(self, owner, pairing_data):
        link = Link(self, owner, pairing_data)
        self.created.append(link)
        return link

    def admit(self, link):
        if self.refuse:
            self.refuse -= 1
            raise ConnectionError("refused")
        if len(self.connections) == self.limit:
            self.connections[0].drop()
        self.connections.append(link)


class Link:
    def __init__(self, accessory, owner, pairing_data):
        self.accessory, self.owner, self.pairing_data = accessory, owner, pairing_data
        self.connected_host, self.port = pairing_data["AccessoryIP"], pairing_data["AccessoryPort"]
        self.sent = []

    async def open(self):
        self.accessory.admit(self)

    def drop(self):
        self.accessory.connections.remove(self)
        self.owner.connection_lost()

    async def put_json(self, target, body):
        self.sent.append((target, body))
        return {}

    async def close(self):
        if self in self.accessory.connections:
            self.drop()


class HomeDevicesTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        for name, value in (("PAUSE_SECONDS", 0), ("RETRY_SECONDS", .01)):
            patched = patch.object(homekit_devices, name, value)
            patched.start()
            self.addCleanup(patched.stop)

    def home(self, accessory):
        async def remove(device, identifier):
            accessory.removed.append((device.number, identifier))

        patched = patch.object(HomeDevice, "remove_pairing", remove)
        patched.start()
        self.addCleanup(patched.stop)
        return HomeDevices(PAIRING, WATCHED, device=lambda number, data: HomeDevice(number, data, accessory.connection))

    @staticmethod
    def states(report):
        return {device["number"]: device["connected"] for device in report["devices"]}

    async def test_each_device_opens_one_connection_to_one_address_and_asks_for_changes(self):
        accessory = Accessory()
        report = await self.home(accessory).open(8)
        self.assertEqual(self.states(report), dict.fromkeys(range(1, 9), True))
        self.assertIsNone(report["failed"])
        self.assertEqual(len(accessory.created), 8)
        for link in accessory.created:
            self.assertEqual(link.pairing_data["AccessoryIPs"], [PAIRING["AccessoryIP"]])
            self.assertEqual(link.sent, [("/characteristics", {"characteristics": [
                {"aid": 1, "iid": 10, "ev": True}, {"aid": 1, "iid": 11, "ev": True}]})])

    async def test_a_disconnected_device_is_reported_and_never_reconnected(self):
        accessory = Accessory(limit=4)
        home = self.home(accessory)
        report = await home.open(8)
        self.assertEqual(self.states(report), {1: False, 2: True, 3: True, 4: True, 5: True})
        self.assertEqual(self.states(home.report()), self.states(report))
        self.assertEqual(len(accessory.created), 5)
        self.assertGreaterEqual(report["devices"][0]["lost_ns"], report["devices"][0]["opened_ns"])

    async def test_a_device_amity_does_not_admit_is_reported(self):
        accessory = Accessory()
        home = self.home(accessory)
        await home.open(2)
        accessory.refuse = 1
        report = await home.open(4)
        self.assertEqual(report["failed"], {"number": 3, "error_type": "ConnectionError"})
        self.assertEqual(self.states(report), {1: True, 2: True})

    async def test_a_returning_device_may_retry_but_not_for_ever(self):
        accessory = Accessory()
        home = self.home(accessory)
        await home.open(2)
        accessory.refuse = 2
        report = await home.reopen(2, 5)
        self.assertEqual(report["attempts"], 3)
        self.assertEqual(self.states(report), {1: True, 2: True})
        accessory.refuse = 99
        with self.assertRaises(DeviceError):
            await home.reopen(2, .03)

    async def test_notices_must_be_new_and_leave_the_device_with_the_value(self):
        home = self.home(Accessory())
        await home.open(4)
        change = lambda value: {"characteristics": [{"aid": 1, "iid": 11, "value": value}]}
        home.device(1).event_received(change(2))
        with patch.object(homekit_devices.time, "monotonic_ns", return_value=home.device(1).changes[0][0] - 1):
            home.device(2).event_received(change(2))    # Before the command.
        home.device(3).event_received(change(2))
        home.device(3).event_received(change(1))        # Not the last word.
        home.device(4).event_received({"characteristics": [{"aid": 1, "iid": 10, "value": 2}]})
        told = await home.notified("current_input", 2, home.device(1).changes[0][0], (1, 2, 3, 4), .06)
        self.assertEqual(told, {"1": 0.0, "2": None, "3": None, "4": None})

    async def test_removal_waits_for_amity_to_close_every_connection(self):
        accessory = Accessory()
        home = self.home(accessory)
        await home.open(3)
        links = list(accessory.connections)
        asyncio.get_running_loop().call_later(.02, lambda: [link.drop() for link in links[:2]])
        report = await home.remove(1, .2)
        self.assertEqual(self.states(report), {1: False, 2: False, 3: True})
        self.assertEqual(accessory.removed, [(1, "test-home")])
        await home.remove_pairing("test-home")
        self.assertEqual(accessory.removed, [(1, "test-home")])

    async def test_cleanup_removes_the_pairing_on_a_fresh_connection(self):
        accessory = Accessory(limit=4)
        home = self.home(accessory)
        await home.open(8)
        self.assertTrue(await home.remove_pairing("test-home"))
        self.assertEqual(accessory.removed, [(0, "test-home")])
        self.assertEqual(accessory.connections, [])

    async def test_idle_connections_go_only_to_the_verified_address_and_are_all_closed(self):
        accepted, closed = [], asyncio.Event()

        async def serve(reader, writer):
            accepted.append(writer)
            if len(accepted) == 2:
                writer.close()
            elif not await reader.read() and len(accepted) == 3:
                closed.set()
            writer.close()

        server = await asyncio.start_server(serve, "127.0.0.1", 0)
        self.addAsyncCleanup(server.wait_closed)
        self.addCleanup(server.close)
        home = self.home(Accessory())
        await home.open(1)
        connection = home.device(1).connection
        connection.connected_host, connection.port = server.sockets[0].getsockname()
        with patch.object(homekit_devices, "PAUSE_SECONDS", .02):
            report = await home.open_idle(3)
            self.assertEqual(report["idle"], {"open": 2, "closed": 1, "refused": 0})
            await home.close_idle()
        await asyncio.wait_for(closed.wait(), 2)
        self.assertEqual(home.report()["idle"], {"open": 0, "closed": 0, "refused": 0})
        self.assertEqual(len(accepted), 3)

    async def test_a_vanished_device_takes_only_the_start_of_an_answer(self):
        # The second is far more than a system keeps for a connection that nobody reads.
        first, second = b"x" * 50_000, b"x" * 40_000_000
        asked, delivered, ended = [], [], asyncio.Event()

        async def serve(reader, writer):
            writer.transport.set_write_buffer_limits(0)
            try:
                for answer in (first, second):
                    asked.append(await reader.read(100))
                    writer.write(answer)
                    await writer.drain()
                    delivered.append(len(answer))
            except ConnectionError:
                ended.set()
            writer.close()

        class Reader(asyncio.Protocol):
            """aiohomekit's connection: answers in turn, and none after a timeout."""

            transport = None

            async def open(self):
                self.pending, self.received = None, 0
                self.transport, _ = await asyncio.get_running_loop().create_connection(
                    lambda: self, *server.sockets[0].getsockname())

            def data_received(self, data):
                self.received += len(data)
                if self.received == len(first):
                    self.pending.set_result(SimpleNamespace(body=first))

            async def get(self, target):
                self.pending = asyncio.get_running_loop().create_future()
                self.transport.write(target.encode())
                try:
                    return await asyncio.wait_for(self.pending, .5)
                except BaseException:
                    self.transport.write_eof()
                    self.transport.close()
                    raise

            async def close(self):
                self.transport.close()

        server = await asyncio.start_server(serve, "127.0.0.1", 0)
        self.addAsyncCleanup(server.wait_closed)
        self.addCleanup(server.close)
        home = self.home(Accessory())
        await home.open(2)
        self.assertNotIn("taken_bytes", home.report()["devices"][1])
        home.device(2).connection = Reader()
        await home.device(2).connection.open()
        await home.vanish(2)
        for wait in (.2, .5):    # The second is after the request's timeout.
            await asyncio.sleep(wait)
            device = home.report()["devices"][1]
            self.assertEqual(device["answer_bytes"], len(first))
            self.assertGreater(device["taken_bytes"], 0)
            self.assertEqual((delivered, ended.is_set()), ([len(first)], False))
        self.assertEqual(asked, [b"/accessories"] * 2)
        report = await home.reopen(2, 5)
        await asyncio.wait_for(ended.wait(), 2)
        self.assertEqual(self.states(report), {1: True, 2: True})
        self.assertNotIn("taken_bytes", report["devices"][1])

    async def test_a_slow_request_sends_single_bytes_until_amity_closes_it(self):
        received, enough = [], asyncio.Event()

        async def serve(reader, writer):
            while len(received) < 5:
                received.append(await reader.read(100))
            writer.close()
            enough.set()

        server = await asyncio.start_server(serve, "127.0.0.1", 0)
        self.addAsyncCleanup(server.wait_closed)
        self.addCleanup(server.close)
        home = self.home(Accessory())
        await home.open(1)
        connection = home.device(1).connection
        connection.connected_host, connection.port = server.sockets[0].getsockname()
        with patch.object(homekit_devices, "SLOW_SECONDS", .02):
            report = await home.open_idle(1, slow=True)
            self.assertEqual(report["idle"], {"open": 1, "closed": 0, "refused": 0})
            await asyncio.wait_for(enough.wait(), 2)
            await asyncio.sleep(.1)
        self.assertEqual(received, [b"G", b"E", b"T", b" ", b"/"])
        self.assertEqual(home.report()["idle"], {"open": 0, "closed": 1, "refused": 0})
        # Neither a whole head nor a byte too late for one read.
        self.assertNotIn(b"\r\n\r\n", homekit_devices.SLOW_HEAD)
        self.assertLess(homekit_devices.SLOW_SECONDS, 5)

    async def test_answers_stay_unread_until_asked_and_only_amity_ends_the_connection(self):
        requests = homekit_devices.UNREAD_REQUEST * homekit_devices.UNREAD_REQUESTS
        # The answer is far more than a system keeps for a connection that nobody reads.
        for closes in (True, False):
            with self.subTest(closes=closes):
                delivered, gave_up = [], asyncio.Event()

                async def serve(reader, writer):
                    writer.transport.set_write_buffer_limits(0)
                    self.assertEqual(await reader.readexactly(len(requests)), requests)
                    writer.write(b"x" * 40_000_000)
                    try:
                        await asyncio.wait_for(writer.drain(), .5)
                        delivered.append(True)
                    except asyncio.TimeoutError:
                        gave_up.set()
                        if closes:
                            writer.transport.abort()
                        else:
                            await reader.read()
                    except ConnectionError:
                        pass
                    writer.close()

                server = await asyncio.start_server(serve, "127.0.0.1", 0)
                self.addAsyncCleanup(server.wait_closed)
                self.addCleanup(server.close)
                home = self.home(Accessory())
                await home.open(1)
                connection = home.device(1).connection
                connection.connected_host, connection.port = server.sockets[0].getsockname()
                report = await home.open_unread()
                self.assertEqual(report["idle"], {"open": 1, "closed": 0, "refused": 0})
                await asyncio.wait_for(gave_up.wait(), 2)
                self.assertEqual(delivered, [])
                report = await home.read_unread(.5)
                self.assertEqual(report["idle"], {"open": int(not closes), "closed": int(closes), "refused": 0})
                await home.close_idle()

    def test_unread_answers_exceed_what_the_connection_can_hold(self):
        answer = (b"HTTP/1.1 400 Bad Request\r\nContent-Type: application/hap+json\r\n"
                  b'Content-Length: 17\r\n\r\n{"status":-70401}')
        held = 5760 + 2 * homekit_devices.UNREAD_BUFFER
        served = held // len(answer) + 1
        self.assertLessEqual(served, 140)
        # What Amity has not served yet fills its own receive buffer as well.
        self.assertGreater((homekit_devices.UNREAD_REQUESTS - served) * len(homekit_devices.UNREAD_REQUEST), 5760)
        # Amity's server refuses whatever follows a request without any header.
        self.assertEqual(homekit_devices.UNREAD_REQUEST.count(b"\r\n"), 3)

    async def test_unanswered_idle_connections_are_counted_not_raised(self):
        home = self.home(Accessory())
        await home.open(1)
        with patch.object(asyncio.get_running_loop(), "create_connection", side_effect=ConnectionRefusedError):
            report = await home.open_idle(2)
        self.assertEqual(report["idle"], {"open": 0, "closed": 0, "refused": 2})


try:
    import_module("aiohomekit")
except ModuleNotFoundError as error:
    if error.name != "aiohomekit":
        raise
    installed = False
else:
    installed = True


@unittest.skipUnless(installed, "requires aiohomekit from the Pi harness runtime")
class InstalledConnectionTests(unittest.IsolatedAsyncioTestCase):
    async def test_a_lost_connection_is_not_reopened(self):
        device = HomeDevice(1, PAIRING)
        device.opened_ns = 1
        with patch.object(device.connection, "_start_connector") as reconnect:
            device.connection.transport = Mock()
            device.connection._connection_lost(None)
            await asyncio.sleep(0)
        reconnect.assert_not_called()
        self.assertFalse(device.connected)
        self.assertFalse(device.connection.is_connected)


class Worker:
    """Answer the home's operations with prepared results."""

    def __init__(self, dut):
        self.dut, self.process, self.replies, self.calls = dut, None, {}, []

    def start(self, identity):
        self.process = object()

    def rpc(self, operation, arguments=None):
        self.calls.append((operation, arguments))
        if operation == "open":
            self.dut.state.update(paired=True, pairing=False, controllers=1)
            return {"verified": True}
        if operation == "close":
            self.dut.state.update(paired=False, controllers=0)
            return {"closed": True}
        return self.replies.get(operation, 0)

    def stop(self):
        self.process = None


class DUT:
    name, url = "amity-dut", "https://amity.local"
    identity = SimpleNamespace(device_id="a" * 32, mac="68:EE:8F:50:2B:44")
    _runtime = SimpleNamespace(main_dut="amity-dut", timeout=1)

    def __init__(self):
        self._testbed = SimpleNamespace()
        self.state = {"available": True, "started": True, "pairing": False, "busy": False,
                      "paired": False, "controllers": 0}

    def request(self, path, body=None):
        if path == "/api/homekit/open":
            self.state.update(pairing=True, manual_code="123-45-679")
        elif path == "/api/homekit/close":
            self.state.update(pairing=False)
        return {"ok": True, **self.state}


def devices(*connected, **fields):
    return {"devices": [{"number": number, "connected": state, "opened_ns": 1, "lost_ns": None if state else 2}
                        for number, state in enumerate(connected, 1)],
            "idle": {"open": 0, "closed": 0, "refused": 0}, **fields}


class HomeKitHomeTests(unittest.TestCase):
    def home(self, count=0):
        dut = DUT()
        worker = Worker(dut)
        home = HomeKitHome(dut, worker_factory=Mock(return_value=worker))
        home.__enter__()
        self.addCleanup(home.close)
        if count:
            worker.replies["home_open"] = devices(*[True] * count, failed=None)
            home.open_devices(count)
        return dut, worker, home

    def assert_fails(self, home, reason, function, *arguments, **options):
        with self.assertRaisesRegex(AssertionError, reason):
            function(*arguments, **options)
        # The run's report carries no exception text.
        observation = _select(home.dut._testbed.control_observations[-1], _CONTROL_OBSERVATION_FIELDS)
        self.assertEqual(observation["checks"][-1]["kind"], "failed")
        self.assertRegex(observation["checks"][-1]["reason"], reason)

    def test_devices_must_all_be_connected_at_once(self):
        _, worker, home = self.home()
        worker.replies["home_open"] = devices(False, True, True, True, True, failed=None)
        self.assert_fails(home, "disconnected home device 1 when device 5 connected", home.open_devices, 8)
        worker.replies["home_open"] = devices(True, True, failed={"number": 3, "error_type": "ConnectionError"})
        self.assert_fails(home, "did not admit home device 3", home.open_devices, 8)
        worker.replies["home_open"] = devices(True, True, failed=None)
        self.assert_fails(home, "did not admit home device 3", home.open_devices, 8)

    def test_commands_use_the_named_device(self):
        _, worker, home = self.home(8)
        self.assertEqual(home.device(8).send_key(7), 0)
        self.assertEqual(home.device(1).select_input(2), 0)
        self.assertEqual(home.device(2).set_power(False), 0)
        self.assertEqual(worker.calls[-3:], [("send_key", {"value": 7, "device": 8}),
                                             ("select_input", {"value": 2, "device": 1}),
                                             ("power", {"value": 0, "device": 2})])
        with self.assertRaises(ValueError):
            home.device(1).set_power(1)

    def test_later_losses_are_attributed_to_what_happened(self):
        _, worker, home = self.home(2)
        for operation, reason, function, arguments in (
                ("home_open_idle", "for connections that never proved a pairing", home.open_idle, (3,)),
                ("home_reopen", "when device 2 came back", home.reopen, (2,)),
                ("home_close_idle", "as idle connections closed", home.close_idle, ()),
                ("home_report", "during use", home.assert_connected, ("during use",))):
            with self.subTest(operation=operation):
                worker.replies[operation] = devices(True, False)
                self.assert_fails(home, "disconnected home device 2 " + reason, function, *arguments)

    def test_idle_connections_amity_closes_or_refuses_are_accepted(self):
        _, worker, home = self.home(2)
        worker.replies["home_open_idle"] = {**devices(True, True), "idle": {"open": 1, "closed": 1, "refused": 1}}
        home.open_idle(3)
        with self.assertRaises(HomeKitError):
            home.open_idle(4)

    def test_a_slow_request_must_not_delay_or_disconnect_a_device(self):
        _, worker, home = self.home(1)
        opened = devices(True) | {"idle": {"open": 1, "closed": 0, "refused": 0}}
        worker.replies["home_open_idle"] = opened
        home.open_slow_request()
        self.assertEqual(worker.calls[-1], ("home_open_idle", {"count": 1, "slow": True}))
        worker.replies["home_report"] = opened
        self.assert_fails(home, "kept a connection whose request", home.assert_slow_request_closed)
        worker.replies["home_report"] = devices(True) | {"idle": {"open": 0, "closed": 1, "refused": 0}}
        home.assert_slow_request_closed()
        worker.replies["home_open_idle"] = devices(False)
        self.assert_fails(home, "disconnected home device 1 for a request", home.open_slow_request)
        worker.replies["home_open_idle"] = devices(True) | {"idle": {"open": 0, "closed": 0, "refused": 1}}
        with self.assertRaises(HomeKitError):
            home.open_slow_request()

    def test_a_connection_that_reads_no_answers_must_be_closed(self):
        _, worker, home = self.home(1)
        opened = devices(True) | {"idle": {"open": 1, "closed": 0, "refused": 0}}
        worker.replies["home_open_unread"] = opened
        home.open_unread_requests()
        self.assertEqual(worker.calls[-1], ("home_open_unread", None))
        worker.replies["home_read_unread"] = opened
        self.assert_fails(home, "kept a connection that did not read", home.assert_unread_requests_closed)
        self.assertEqual(worker.calls[-1], ("home_read_unread", {"seconds": 10}))
        worker.replies["home_read_unread"] = devices(True) | {"idle": {"open": 0, "closed": 1, "refused": 0}}
        home.assert_unread_requests_closed()
        worker.replies["home_open_unread"] = devices(False)
        self.assert_fails(home, "disconnected home device 1 for requests", home.open_unread_requests)
        worker.replies["home_open_unread"] = devices(True)
        with self.assertRaises(HomeKitError):
            home.open_unread_requests()

    def test_a_vanished_device_must_not_have_taken_the_whole_answer(self):
        _, worker, home = self.home(2)
        worker.replies["home_vanish"] = devices(True, True)
        home.vanish(2)
        self.assertEqual(worker.calls[-1], ("home_vanish", {"number": 2}))
        worker.replies["home_report"] = report = devices(True, True)
        report["devices"][1].update(answer_bytes=15600, taken_bytes=4000)
        home.assert_answer_unsent(2)
        report["devices"][1]["taken_bytes"] = 10000
        with self.assertRaisesRegex(HomeKitError, "took the whole answer"):
            home.assert_answer_unsent(2)

    def test_a_key_must_be_answered_in_time(self):
        clock = use_virtual_time(self)
        _, worker, home = self.home(1)
        self.assertEqual(home.send_key_in_time(1, 7, 2, "in time"), 0)
        self.assertEqual(worker.calls[-1], ("send_key", {"value": 7, "device": 1}))

        def late(operation, arguments=None):
            clock.sleep(4)
            return 0

        def unanswered(operation, arguments=None):
            raise HomeKitError("failed")

        for answer, reason in ((late, r"answered home device 1 only after 4\.0 seconds beside another"),
                               (unanswered, "did not answer home device 1 beside another")):
            with self.subTest(reason=reason), patch.object(worker, "rpc", answer):
                self.assert_fails(home, reason, home.send_key_in_time, 1, 7, 2, "beside another")

    def test_every_device_but_the_sender_must_be_told(self):
        _, worker, home = self.home(3)
        worker.replies["home_notified"] = {"1": 12.5, "3": 14.0}
        home.assert_notified("current_input", 4, since=SimpleNamespace(started_ns=77), sender=2)
        self.assertEqual(worker.calls[-1][1] | {"seconds": 0}, {
            "name": "current_input", "value": 4, "since_ns": 77, "numbers": [1, 3], "seconds": 0})
        for told in ({"1": 12.5, "3": None}, {"1": 12.5}):
            worker.replies["home_notified"] = told
            self.assert_fails(home, "device 3 was not told", home.assert_notified, "current_input", 4,
                              since=SimpleNamespace(started_ns=77), sender=2)

    def test_removal_must_close_every_connection_and_unpair(self):
        dut, worker, home = self.home(3)
        worker.replies["home_remove"] = devices(False, False, True)
        self.assert_fails(home, "kept home device 3 connected", home.remove)
        worker.replies["home_remove"] = devices(False, False, False)
        home.remove()
        self.assertFalse(dut.state["paired"])
        self.assertIsNone(worker.process)
        self.assertEqual(home.report["checks"][-1]["kind"], "removed")

    def test_a_selection_is_judged_on_the_wires_before_its_notices(self):
        order = []
        home = Mock(unsafe=True)
        home.device.return_value.select_input.return_value = 0
        home.assert_notified.side_effect = lambda *arguments, **options: order.append("notified")
        activity, action = SimpleNamespace(), SimpleNamespace(started_ns=5)
        with patch("amity_harness.homekit_home._boundary", return_value=action), \
                patch("amity_harness.homekit_home._settled", side_effect=lambda *arguments: order.append("settled")):
            switch_activity(home, 3, object(), activity, 9, lambda boundary: order.append(boundary))
            self.assertEqual(order, [action, "notified", "settled"])
            home.device.assert_called_with(3)
            self.assertTrue(activity._needs_standby)
            home.device.return_value.select_input.return_value = -70402
            with self.assertRaisesRegex(AssertionError, "rejected"):
                switch_activity(home, 3, object(), activity, 9, order.append)
        self.assertEqual(len(order), 3)


class HomeScenarioTests(unittest.TestCase):
    def test_every_device_controls_amity_before_and_after_the_idle_connections(self):
        for count, idle in scenario.HOMES:
            with self.subTest(devices=count):
                calls = []
                home, theater = Mock(unsafe=True), Mock()
                home.__enter__ = Mock(return_value=home)
                home.__exit__ = Mock(return_value=False)
                for name in ("open_devices", "open_idle", "reopen", "close_idle", "remove"):
                    getattr(home, name).side_effect = lambda *arguments, name=name: calls.append((name, *arguments))
                for name in ("switch", "press", "standby"):
                    getattr(theater, name).side_effect = (
                        lambda used, number, name=name: calls.append((name, number)))
                with patch.object(scenario, "HomeKitHome", return_value=home), \
                        patch.object(scenario, "_input_slots", return_value={}):
                    scenario._use(theater, count, idle)
                everyone = set(range(1, count + 1))
                before, after = calls[:calls.index(("open_idle", idle))], calls[calls.index(("open_idle", idle)):]
                self.assertEqual(before[0], ("open_devices", count))
                self.assertEqual({number for name, number in before if name == "switch"}, everyone)
                self.assertEqual({number for name, number in before if name == "press"}, everyone)
                used = after[:after.index(("close_idle",))]
                self.assertEqual({number for name, number in used if name == "press"}, everyone)
                self.assertEqual({number for name, number in used if name == "switch"}, {1, count})
                self.assertLess(used.index(("reopen", count)), used.index(("switch", 1)))
                self.assertEqual(after[-1], ("remove",))
        self.assertIn(8, [count for count, _ in scenario.HOMES])


class StalledConnectionScenarioTests(unittest.TestCase):
    """The steps of the scenario against prepared answers of the home and the equipment."""

    def run_with(self, test, **failing):
        calls = []

        def record(name):
            def call(*arguments, **options):
                calls.append((name, *arguments))
                if name in failing:
                    raise failing[name]
            return call

        home = Mock(unsafe=True)
        home.__enter__ = Mock(return_value=home)
        home.__exit__ = Mock(return_value=False)
        for name in ("open_devices", "open_slow_request", "assert_slow_request_closed", "assert_connected",
                     "send_key_in_time", "vanish", "assert_answer_unsent", "reopen", "open_unread_requests",
                     "assert_unread_requests_closed"):
            getattr(home, name).side_effect = record(name)
        activity = MagicMock(activity_id="one")
        activity.__enter__.return_value = activity
        main = MagicMock()
        main.create_activity.return_value = activity
        main.scan_hdmi.return_value = Mock(unsafe=True)
        with patch.multiple(stalled, DUT=Mock(return_value=main), TestBed=MagicMock(), TvComponent=MagicMock(),
                            PlaybackComponent=MagicMock(), HomeKitHome=Mock(return_value=home),
                            _input_slots=Mock(return_value={"one": 3}), _select=Mock(side_effect=record("select")),
                            _key=lambda *arguments: arguments[-1](), _standby=Mock(side_effect=record("standby"))), \
                patch.object(stalled, "time", SimpleNamespace(sleep=record("sleep"))):
            try:
                test()
            finally:
                home.__exit__.assert_called_once()
        return [call for call in calls if call[0] not in ("select", "standby")], calls

    def test_a_key_is_pressed_beside_the_slow_request_and_after_a_quiet_period(self):
        steps, calls = self.run_with(stalled.test_homekit_slow_request)
        self.assertEqual(calls[0][0], "select")
        self.assertEqual(calls[-1][0], "standby")
        self.assertEqual([step[:4] for step in steps], [
            ("open_devices", 1), ("send_key_in_time", 1, stalled.RIGHT, 2), ("open_slow_request",),
            ("send_key_in_time", 1, stalled.RIGHT, 7), ("sleep", 6), ("assert_slow_request_closed",),
            ("send_key_in_time", 1, stalled.RIGHT, 2), ("assert_connected", "while another connection stalled")])

    def test_a_key_is_pressed_while_and_after_amity_waits_for_the_vanished_device(self):
        steps, _ = self.run_with(stalled.test_homekit_vanished_device)
        self.assertEqual([step[:4] for step in steps], [
            ("open_devices", 2), ("send_key_in_time", 1, stalled.RIGHT, 2), ("vanish", 2),
            ("send_key_in_time", 1, stalled.RIGHT, 22), ("assert_answer_unsent", 2),
            ("send_key_in_time", 1, stalled.RIGHT, 2), ("reopen", 2),
            ("assert_connected", "while another connection stalled")])

    def test_a_key_is_pressed_beside_and_after_the_connection_that_reads_no_answers(self):
        steps, _ = self.run_with(stalled.test_homekit_unread_answers)
        self.assertEqual([step[:4] for step in steps], [
            ("open_devices", 1), ("send_key_in_time", 1, stalled.RIGHT, 2), ("open_unread_requests",),
            ("send_key_in_time", 1, stalled.RIGHT, 14), ("sleep", 14), ("assert_unread_requests_closed",),
            ("send_key_in_time", 1, stalled.RIGHT, 2), ("assert_connected", "while another connection stalled")])

    def test_an_unanswered_key_ends_the_scenario(self):
        with self.assertRaisesRegex(AssertionError, "not answered"):
            self.run_with(stalled.test_homekit_slow_request, send_key_in_time=AssertionError("not answered"))


if __name__ == "__main__":
    unittest.main()
