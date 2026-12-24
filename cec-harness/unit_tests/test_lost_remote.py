"""A paired remote without its key: link evidence, key handling, page reading and scenario order without a bench."""

import asyncio
from contextlib import contextmanager, nullcontext
import io
import json
from pathlib import Path
import struct
import sys
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import assign_addresses, ble_key_withhold, ble_link_watch
from amity_harness.ble_key_withhold import load_command, parse_keys, withhold
from amity_harness.ble_keyboard import KeyboardConflict
from amity_harness.ble_keyboard_worker import KEY_WITHHOLD_HELPER, LINK_WATCH_HELPER, KeyboardWorker
from amity_harness.ble_link_drop import hci_filter
from amity_harness.ble_link_watch import EVENTS, PACKETS, LinkWatch
from amity_harness.cec import Frame
from amity_harness.config import RunConfig
from amity_harness.lost_remote import RemoteWithoutKey
from amity_harness.remotes_page import PAIRING_LOST, RemotesPage
from functional_tests import lost_remote as scenarios
from unit_tests.test_ble_keyboard import SlotFixture
from unit_tests.test_ble_keyboard_worker import BlueZOwnershipTests, FakeBackend
from unit_tests.test_ble_link_drop import PEER, connected, disconnected, ltk_request
from unit_tests.test_matter_pairing import WakingWorker
from unit_tests.virtual_time import use_virtual_time


def data(handle, channel, *payload, flags=0b10):
    body = struct.pack("<HH", len(payload), channel) + bytes(payload)
    return bytes([0x02]) + struct.pack("<HH", handle | flags << 12, len(body)) + body


def encrypted(handle, *, status=0, enabled=1):
    return bytes([0x04, 0x08, 4, status]) + handle.to_bytes(2, "little") + bytes([enabled])


class LinkWatchTests(unittest.TestCase):
    def watch(self, *packets):
        times = iter(range(1, 100))
        watch = LinkWatch(PEER.lower(), clock=lambda: next(times))
        return watch, [dict(link) for packet in packets if (link := watch.packet(packet)) is not None]

    def test_filter_admits_links_encryption_and_data(self):
        types, low, high, opcode = struct.unpack("<IIIH2x", hci_filter(PACKETS, EVENTS))
        self.assertEqual((types, low, high, opcode), (1 << 4 | 1 << 2, 1 << 5 | 1 << 8, 1 << 16 | 1 << 30, 0))

    def test_a_refused_link_shows_the_key_request_and_no_pairing(self):
        watch, changes = self.watch(connected(0x40), data(0x40, 6, 0x0B, 1, flags=0), ltk_request(0x40),
                                    data(0x40, 4, 0x1B, 9, 0, flags=0), encrypted(0x40, status=6, enabled=0),
                                    disconnected(0x40, 0x13))
        self.assertEqual(len(changes), 4)
        self.assertEqual(watch.links, [{"number": 1, "connected_ns": 1, "security_requested_ns": 2,
                                        "key_requested_ns": 3, "pairing_requested_ns": None, "encrypted_ns": None,
                                        "disconnected_ns": 4, "notifications": 1, "reason": 0x13}])
        self.assertEqual(changes[-1], watch.links[0])

    def test_another_pairing_and_encryption_are_recorded_once(self):
        refresh = bytes([0x04, 0x30, 3, 0, 0x40, 0])
        for packet in (encrypted(0x40), refresh):
            watch, _ = self.watch(connected(0x40), ltk_request(0x40), data(0x40, 6, 0x01, 3), ltk_request(0x40),
                                  data(0x40, 6, 0x01, 3), packet, packet)
            self.assertEqual([watch.links[0][name] for name in ("key_requested_ns", "pairing_requested_ns",
                                                                "encrypted_ns")], [2, 3, 4])

    def test_other_links_and_partial_or_unrelated_packets_are_ignored(self):
        watch, changes = self.watch(connected(0x41, peer="AA:BB:CC:DD:EE:02"), connected(0x42, role=0),
                                    connected(0x43, status=0x3E), ltk_request(0x41), data(0x41, 6, 0x01),
                                    encrypted(0x41), disconnected(0x41), b"", b"\x02\x40\x20", b"\x04\x08\x04\x00")
        self.assertEqual((watch.links, changes), ([], []))
        # The start of one packet names its channel; its continuations do not.
        watch, changes = self.watch(connected(0x40), data(0x40, 6, 0x01, flags=0b01), data(0x40, 5, 0x01),
                                    disconnected(0x40, status=1))
        self.assertEqual(len(changes), 1)

    def test_helper_reports_each_change_until_its_input_closes(self):
        packets = [connected(0x40), ltk_request(0x40), data(0x40, 4, 0x1B, 9, 0)]
        source = SimpleNamespace(receive=lambda timeout: (packets.pop(0), None) if packets else None,
                                 close=lambda: packets.append("closed"))
        output = io.StringIO()
        with (patch.object(ble_link_watch, "HciSocket", return_value=source) as opened,
              patch.object(ble_link_watch.select, "select", lambda *args: ([] if packets else [1], [], [])),
              patch.object(sys, "stdout", output)):
            self.assertEqual(ble_link_watch.main(["--adapter", "hci1", "--peer", PEER]), 0)
        opened.assert_called_once_with(1, hci_filter(PACKETS, EVENTS))
        lines = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertEqual(lines[0], {"watching": True})
        self.assertEqual([line["link"]["key_requested_ns"] is None for line in lines[1:]], [True, False, False])
        self.assertEqual(lines[-1]["link"]["notifications"], 1)
        self.assertEqual(packets, ["closed"])


OTHER = "aa:bb:cc:dd:ee:02"
# The kernel's own listing: address, type, authenticated, key type, size, EDIV, Rand and value.
SECURE = PEER.lower() + " (type 0) 0 0x03 16 0000 0000000000000000 " + "a1" * 16
LEGACY = OTHER + " (type 1) 1 0x01 16 1234 0123456789abcdef " + "b2" * 16


class KeyWithholdTests(unittest.TestCase):
    def test_keys_load_back_exactly_as_the_kernel_listed_them(self):
        command = load_command(1, parse_keys(SECURE + "\n" + LEGACY + "\n"))
        self.assertEqual(struct.unpack_from("<HHHH", command), (0x0013, 1, 2 + 2 * 36, 2))
        self.assertEqual(command[8:44], bytes.fromhex("01eeddccbbaa" "01" "02" "00" "10") + bytes(10)
                         + bytes.fromhex("a1" * 16))
        self.assertEqual(command[44:], bytes.fromhex("02eeddccbbaa" "02" "01" "01" "10" "3412" "efcdab8967452301")
                         + bytes.fromhex("b2" * 16))

    def test_an_unknown_listing_is_never_loaded(self):
        for line in ("garbage", SECURE.replace("0x03", "0x04"), SECURE[:-2]):
            with self.subTest(line=line), self.assertRaises(ValueError):
                parse_keys(line)

    def run_helper(self, kernel, *, during=lambda kernel: None):
        loads, records = [], []

        def load(index, keys):
            loads.append([key["address"] for key in keys])
            kernel[:] = [line for line in (SECURE, LEGACY) if line.split()[0] in loads[-1]]

        withhold(0, PEER, lambda: "\n".join(kernel), load, lambda: during(kernel), records.append)
        return loads, records

    def test_only_the_peers_key_leaves_and_returns(self):
        loads, records = self.run_helper([SECURE, LEGACY])
        self.assertEqual(loads, [[OTHER], [OTHER, PEER.lower()]])
        self.assertEqual(records, [{"withheld": True}, {"restored": True}])

    def test_a_new_pairing_keeps_its_own_key(self):
        loads, records = self.run_helper([SECURE], during=lambda kernel: kernel.append(SECURE))
        self.assertEqual((loads, records[-1]), ([[]], {"restored": False}))

    def test_a_failure_while_withheld_still_restores_the_key(self):
        def fail(kernel):
            raise OSError("closed")
        kernel = [SECURE]
        with self.assertRaises(OSError):
            self.run_helper(kernel, during=fail)
        self.assertEqual(kernel, [SECURE])
        with self.assertRaisesRegex(RuntimeError, "no key"):
            self.run_helper([LEGACY])

    def test_kernel_replies_are_matched_and_refusals_reported(self):
        def management(*replies):
            channel = ble_key_withhold.Management.__new__(ble_key_withhold.Management)
            pending = [struct.pack("<HHHHB", *reply) for reply in replies]
            channel.socket = SimpleNamespace(send=lambda command: None, recv=lambda size: pending.pop(0))
            return channel, patch.object(ble_key_withhold.select, "select",
                                         lambda *args: ([1] if pending else [], [], []))
        other = (0x0001, 0, 3, 0x0012, 0)
        for replies, failure in (((other, (0x0001, 0, 3, 0x0013, 0)), None),
                                 ((other, (0x0002, 0, 3, 0x0013, 0x0D)), RuntimeError), ((other,), TimeoutError)):
            channel, ready = management(*replies)
            with self.subTest(replies=replies), ready, \
                    (nullcontext() if failure is None else self.assertRaises(failure)):
                channel.load(0, parse_keys(SECURE))


class LosingBackend(FakeBackend):
    async def forget_key(self, *, withhold):
        self.events.append(("forget_key", withhold))

    async def restore_key(self):
        return True

    async def watch_links(self):
        self.events.append(("watch",))

    def links(self):
        return [{"number": 1}]

    async def stop_watching(self):
        self.events.append(("stop_watching",))
        return [{"number": 1}, {"number": 2}]


class WorkerTests(unittest.IsolatedAsyncioTestCase):
    async def opened(self):
        backend = LosingBackend()
        worker = KeyboardWorker(backend)
        await worker.dispatch("open", {"protocol_version": 1})
        return worker, backend

    async def test_a_returned_keyboard_taps_unheard_until_stopped_and_released(self):
        with patch("amity_harness.ble_keyboard_worker.REPEATED_PRESS_SECONDS", .001):
            worker, backend = await self.opened()
            await worker.dispatch("disconnect", {})
            self.assertEqual(await worker.dispatch("forget_key", {"withhold": False}), {"forgotten": True})
            with self.assertRaisesRegex(RuntimeError, "has not returned"):
                await worker.dispatch("without_key", {})
            await worker.dispatch("return_without_key", {"usage": 0x4F})
            self.assertEqual(backend.events[1:5], [("disconnect",), ("forget_key", False), ("watch",), ("advertise",)])
            await asyncio.sleep(.02)
            state = await worker.dispatch("without_key", {})
            self.assertGreaterEqual(state["presses"], 2)
            self.assertEqual(state["links"], [{"number": 1}])
            for operation, arguments in (("report", {"keyboard": [], "consumer": 0}),
                                         ("return_without_key", {"usage": 0x4F})):
                with self.subTest(operation=operation), self.assertRaises(RuntimeError):
                    await worker.dispatch(operation, arguments)
            stopped = await worker.dispatch("stop_without_key", {})
        self.assertEqual(len(stopped["links"]), 2)
        reports = [event[2] for event in backend.events if event[0] == "publish"]
        self.assertEqual(reports[:3], ["00004f0000000000", "0000000000000000", "00004f0000000000"])
        self.assertEqual(reports[-1], "0000000000000000")
        self.assertEqual(await worker.dispatch("restore_key", {}), {"restored": True})
        await worker.close()

    async def test_a_failed_press_is_reported_and_close_stops_pressing(self):
        for close in (False, True):
            worker, backend = await self.opened()
            await worker.dispatch("return_without_key", {"usage": 0x4F})
            await asyncio.sleep(0)
            backend.fail_publish = True
            worker._pressing.cancel() if close else None
            with self.subTest(close=close), self.assertRaises(RuntimeError):
                if close:
                    await worker.close()
                else:
                    await asyncio.sleep(.2)
                    await worker.dispatch("without_key", {})
            self.assertIsNone(worker._pressing)

    async def test_arguments_are_checked(self):
        worker, backend = await self.opened()
        for operation, arguments in (("forget_key", {}), ("forget_key", {"withhold": 1}),
                                     ("return_without_key", {"usage": 0}), ("restore_key", {"now": True})):
            with self.subTest(operation=operation), self.assertRaises(ValueError):
                await worker.dispatch(operation, arguments)
        self.assertEqual(backend.events, [("open",)])


class Helper:
    """A helper process: its records, then its end once standard input closes."""

    def __init__(self, *records, final=(), status=0):
        self.lines = [json.dumps(record).encode() + b"\n" for record in records]
        self.final = [json.dumps(record).encode() + b"\n" for record in final]
        self.status, self.closed, self.killed = status, asyncio.Event(), False
        self.stdin = SimpleNamespace(close=self.closed.set)
        self.stdout = SimpleNamespace(readline=self.readline, read=self.read)

    async def readline(self):
        if self.lines:
            return self.lines.pop(0)
        await self.closed.wait()
        return self.final.pop(0) if self.final else b""

    async def read(self):
        await self.closed.wait()
        return b"".join(self.lines + self.final)

    async def wait(self):
        await self.closed.wait()
        return self.status

    def kill(self):
        self.killed = True
        self.closed.set()


class BlueZKeyTests(unittest.IsolatedAsyncioTestCase):
    def asleep(self, **changes):
        owner, events = BlueZOwnershipTests.fixture(self)
        owner._advertising = False
        self.objects = {owner.peer: {"org.bluez.Device1": {"Connected": False, "Adapter": owner.adapter,
                                                          "Address": PEER, "Bonded": True, **changes}}}
        call = owner._call

        async def objects():
            return self.objects

        async def remove(path, interface, member, signature="", body=None):
            if member == "RemoveDevice":
                self.objects.pop(body[0])
            return await call(path, interface, member, signature, body)

        owner._objects, owner._call = objects, remove
        return owner, [events, []]

    def launching(self, *helpers):
        self.launched, helpers = [], list(helpers)

        async def launch(*command, **options):
            self.launched.append(command)
            return helpers.pop(0)
        return patch("amity_harness.ble_keyboard_worker.asyncio.create_subprocess_exec", new=launch)

    async def test_a_forgotten_bond_leaves_the_keyboard_able_to_advertise_and_clean_up(self):
        owner, (events, _) = self.asleep()
        await owner.forget_key(withhold=False)
        self.assertEqual([event[0] for event in events], ["RemoveDevice"])
        self.assertEqual((await owner.status())["bonded"], False)
        await owner.advertise()
        self.assertTrue(owner._advertising)
        # The peer never paired again, so there is no bond left to remove.
        await owner.close()
        self.assertEqual([event[0] for event in events].count("RemoveDevice"), 1)

    async def test_a_peer_that_paired_again_is_still_removed_at_the_end(self):
        owner, (events, _) = self.asleep()
        peer, bonded = owner.peer, dict(self.objects)
        await owner.forget_key(withhold=False)
        self.objects.update(bonded)
        await owner.close()
        self.assertEqual([event[2] for event in events if event[0] == "RemoveDevice"], [[peer], [peer]])

    async def test_only_a_sleeping_keyboard_with_its_own_bond_forgets(self):
        for changes, advertising in (({"Connected": True}, False), ({"Bonded": False}, False), ({}, True)):
            owner, (events, _) = self.asleep(**changes)
            owner._advertising = advertising
            with self.subTest(changes=changes), self.assertRaisesRegex(RuntimeError, "sleeping keyboard"):
                await owner.forget_key(withhold=False)
            self.assertEqual(events, [])

    async def test_a_withheld_key_returns_before_the_bond_is_removed(self):
        owner, (events, _) = self.asleep()
        helper = Helper({"withheld": True}, final=({"restored": True},))
        close = helper.stdin.close
        helper.stdin.close = lambda: (events.append(("restore",)), close())
        with self.launching(helper):
            await owner.forget_key(withhold=True)
        self.assertEqual(self.launched[0][:6], ("sudo", "-n", "unshare", "--mount", "--propagation", "private"))
        self.assertEqual(self.launched[0][7:], ("-I", str(KEY_WITHHOLD_HELPER), "--adapter", "hci0", "--peer", PEER))
        await owner.close()
        names = [event[0] for event in events]
        self.assertLess(names.index("restore"), names.index("RemoveDevice"))

    async def test_a_key_replaced_or_never_withheld_is_reported(self):
        owner, _ = self.asleep()
        with self.launching(Helper({"withheld": True}, final=({"restored": False},)), Helper(status=1)):
            await owner.forget_key(withhold=True)
            self.assertIs(await owner.restore_key(), False)
            with self.assertRaisesRegex(RuntimeError, "not withheld"):
                await owner.restore_key()
            helper = owner.forget_key(withhold=True)
            asyncio.get_running_loop().call_later(.01, lambda: owner._withheld.kill())
            with self.assertRaises(RuntimeError):
                await helper
        self.assertIsNone(owner._withheld)

    async def test_links_are_followed_until_the_watch_stops(self):
        owner, _ = self.asleep()
        await owner.forget_key(withhold=False)
        first = {"number": 1, "key_requested_ns": None}
        helper = Helper({"watching": True}, {"link": first}, {"link": {**first, "key_requested_ns": 5}},
                        final=({"link": {"number": 2, "key_requested_ns": 9}},))
        with self.launching(helper):
            await owner.watch_links()
        await asyncio.sleep(0)
        await asyncio.sleep(0)
        self.assertEqual(self.launched[0][1:], ("-I", str(LINK_WATCH_HELPER), "--adapter", "hci0", "--peer", PEER))
        self.assertEqual(owner.links(), [{"number": 1, "key_requested_ns": 5}])
        self.assertEqual([link["key_requested_ns"] for link in await owner.stop_watching()], [5, 9])
        self.assertEqual(await owner.stop_watching(), [])
        with self.assertRaisesRegex(RuntimeError, "ended"):
            owner.links()


class LosingWorker(WakingWorker):
    """A keyboard that can return without its key to a main that does what Board says."""

    withheld = returned = False
    presses = 0
    links = ()

    def forget_key(self, *, withhold):
        assert not self.advertisement_registered and self.bonded
        self.withheld, self.bonded, self.kept_key = withhold, withhold, withhold
        self.fixture.losses.append((self.adapter, withhold))
        return {"forgotten": True}

    def status(self):
        # Without its key the keyboard is reachable but cannot be the main's remote.
        if self.returned or not self.kept_key:
            return super(WakingWorker, self).status()
        return super().status()

    kept_key = True

    def return_without_key(self, usage):
        self.advertisement_registered, self.returned, self.links = True, True, []
        self.usage, self.since = usage, self.fixture.clock.now
        return {"advertising_monotonic_ns": 1}

    def without_key(self):
        assert self.returned
        board, now = self.fixture, self.fixture.clock.monotonic_ns()
        self.presses += 1
        if board.ignores:
            return {"presses": self.presses, "links": []}
        link = dict.fromkeys(("security_requested_ns", "pairing_requested_ns", "encrypted_ns", "disconnected_ns"))
        if board.declined:
            link["pairing_requested_ns"] = now
        link.update(number=len(self.links) + 1, connected_ns=now, key_requested_ns=now, notifications=0, reason=None)
        if self.withheld:
            link["security_requested_ns"] = now - 1
        if board.repairs and not self.links:
            link.update(pairing_requested_ns=now, encrypted_ns=now)
            self.kept_key = self.bonded = True
        elif board.trusts:
            link["encrypted_ns"] = now
        if len(self.links) < 3:
            self.links.append(link)
        board.lost.add(self.address)
        if board.obeys or board.repairs and self.fixture.clock.now - self.since > 3:
            board.press(0x04)
        return {"presses": self.presses, "links": [dict(link) for link in self.links]}

    def stop_without_key(self):
        self.returned = False
        return {"presses": self.presses, "links": []}

    def restore_key(self):
        assert self.withheld and not self.advertisement_registered
        self.withheld = False
        return {"restored": not self.fixture.repairs}

    def forget_peer(self):
        self.kept_key = True
        return super().forget_peer()


class Source:
    """Equipment on one wire, observed for the main's commands."""

    gpio, name = 23, "Lost Remote"

    def __init__(self):
        self._wire_observers = set()


class Board(SlotFixture):
    """A main that refuses a remote without its key, unless told to do something wrong."""

    def __init__(self, clock, *, repairs=False, trusts=False, obeys=False, ignores=False, silent=False,
                 declined=False):
        super().__init__()
        self.clock, self.window, self.device = clock, False, None
        self.repairs, self.trusts, self.obeys, self.ignores = repairs, trusts, obeys, ignores
        self.silent, self.declined = silent, declined
        self.losses, self.taps, self.lost, self.read = [], [], set(), []
        self.bed.control_observations = []
        self.session._lock = threading.Lock()
        self.component = Source()
        self.main.last_scan.expected = (self.component,)
        self.main._runtime = RunConfig(timeout=30, keyboard_factory=self.factory)

    def factory(self):
        worker = LosingWorker(self, self.ADDRESSES[len(self.workers)], "hci" + str(len(self.workers)))
        self.workers.append(worker)
        return worker

    def view(self):
        view = super().view()
        for remote in view["remotes"]:
            remote["waiting"] = not remote["connected"]
        return view

    def reconnected(self):
        self.lost -= {worker.address for worker in self.workers if worker.connected}

    def press(self, *key):
        frame = Frame(4, 4, 0x44, bytes(key), timestamp_ns=self.clock.monotonic_ns())
        for observe in tuple(self.component._wire_observers):
            observe(self.component, frame, "wire")

    def request(self, path, data=None, **kwargs):
        if path == "/api/remotes/unpair":
            self.lost.discard(data["address"])
        return super().request(path, data, **kwargs)


class ScenarioTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def run_scenario(self, board, scenario):
        class Page(RemotesPage):
            def __enter__(page):
                page.page = SimpleNamespace(wait_for_timeout=lambda ms: self.clock.sleep(ms / 1000))
                return page

            def _close(page):
                pass

            def statements(page):
                board.read.append(set(board.lost))
                return {remote["address"].upper(): "Amity Test Keyboard Unpair"
                        + (" Pairing lost" if remote["address"] in board.lost and not board.silent else "")
                        for remote in board.remotes}

        @contextmanager
        def playing(main, player):
            def controls(*remotes):
                for remote in remotes:
                    remote.assert_paired()
                    board.taps.append(remote.identity["adapter"])
            yield main.last_scan, controls

        def bed(main, player):
            assign_addresses([player])
            return nullcontext(board.bed)

        with patch.multiple(scenarios, DUT=lambda name: board.main, _playing=playing, TestBed=bed, RemotesPage=Page):
            scenario()

    def assert_clean(self, board):
        self.assertEqual(board.remotes, [])
        self.assertFalse([worker for worker in board.workers if worker.bonded or worker.withheld])
        self.assertFalse(board.component._wire_observers)

    def record(self, board):
        return next(record["checks"][0] for record in board.bed.control_observations
                    if record["kind"] == "remote_without_key")

    def test_scenarios_pass_on_a_correct_main(self):
        for scenario, losses, taps in (
                (scenarios.test_remote_forgot_pairing, [("hci0", False)], ["hci0"] * 4),
                (scenarios.test_remote_imitated, [("hci0", True)], ["hci0"] * 2),
                (scenarios.test_two_remotes_one_forgot_pairing, [("hci1", False), ("hci0", False)],
                 ["hci0", "hci1", "hci0", "hci0", "hci1", "hci0", "hci1", "hci1", "hci0", "hci1"])):
            with self.subTest(scenario=scenario.__name__):
                board = Board(self.clock)
                self.run_scenario(board, scenario)
                self.assertEqual((board.losses, board.taps), (losses, taps))
                self.assertTrue(self.record(board)["passed"])
                self.assertGreater(self.record(board)["presses"], 10)
                self.assert_clean(board)

    def test_scenarios_fail_on_a_main_that_pairs_the_remote_again(self):
        for scenario, taps in ((scenarios.test_remote_forgot_pairing, 2), (scenarios.test_remote_imitated, 1),
                               (scenarios.test_two_remotes_one_forgot_pairing, 4)):
            with self.subTest(scenario=scenario.__name__):
                board = Board(self.clock, repairs=True)
                with self.assertRaisesRegex(AssertionError, "controlled the equipment after the main paired it again"):
                    self.run_scenario(board, scenario)
                self.assertEqual(len(board.taps), taps)
                record = self.record(board)
                self.assertEqual((record["links_pairing"], record["links_encrypted"], record["passed"]), ([1], [1], False))
                self.assertTrue(record["commands"])
                self.assert_clean(board)

    def test_each_wrong_main_is_named(self):
        for wrong, message in (("obeys", "controlled the equipment$"), ("trusts", "encrypted a link"),
                               ("declined", "started another pairing by itself"),
                               ("ignores", "did not ask the returning remote"),
                               ("silent", "does not say which remote lost its pairing")):
            with self.subTest(wrong=wrong):
                board = Board(self.clock, **{wrong: True})
                with self.assertRaisesRegex(AssertionError, message):
                    self.run_scenario(board, scenarios.test_remote_forgot_pairing)
                self.assert_clean(board)

    def test_a_refused_press_that_spoils_another_check_is_named_as_its_cause(self):
        board = Board(self.clock, obeys=True)
        with board.main.pair_ble_keyboard() as remote:
            remote.sleep()
            with self.assertRaisesRegex(AssertionError, "controlled the equipment") as raised:
                with RemoteWithoutKey(remote, board.main.last_scan) as returned:
                    returned.assert_key_requested()
                    raise AssertionError("Another remote's tap failed")
            self.assertEqual(str(raised.exception.__cause__), "Another remote's tap failed")
        self.assert_clean(board)

    def test_other_commands_are_allowed_only_beside_another_remote(self):
        for alone in (True, False):
            board = Board(self.clock)
            with self.subTest(alone=alone), board.main.pair_ble_keyboard() as remote:
                remote.sleep()
                with (nullcontext() if not alone else self.assertRaisesRegex(AssertionError, "sent CEC commands")), \
                        RemoteWithoutKey(remote, board.main.last_scan) as returned:
                    board.press(0x00)
                    returned.assert_refused(alone=alone)
                self.assertEqual(self.record(board)["passed"], not alone)

    def test_only_a_sleeping_remote_with_its_key_can_lose_it(self):
        board = Board(self.clock)
        with board.main.pair_ble_keyboard() as remote:
            with self.assertRaisesRegex(RuntimeError, "sleeping paired"):
                RemoteWithoutKey(remote, board.main.last_scan)
            remote.sleep()
            with self.assertRaisesRegex(ValueError, "current scan"):
                RemoteWithoutKey(remote, SimpleNamespace(dut=board.main, _session=board.session))
            with RemoteWithoutKey(remote, board.main.last_scan):
                pass
            with self.assertRaisesRegex(RuntimeError, "sleeping paired"):
                RemoteWithoutKey(remote, board.main.last_scan)
            remote.unpair()
            remote.pair().assert_paired()

    def test_an_imitated_remote_whose_key_was_replaced_fails(self):
        board = Board(self.clock, repairs=True)
        with board.main.pair_ble_keyboard() as remote:
            remote.sleep()
            with self.assertRaisesRegex(KeyboardConflict, "own key was replaced"), \
                    RemoteWithoutKey(remote, board.main.last_scan, imitated=True):
                pass
        self.assert_clean(board)

    def test_security_requests_before_the_key_request_are_counted(self):
        links = [{"security_requested_ns": first, "key_requested_ns": second}
                 for first, second in ((1, 2), (2, 1), (None, 1), (1, None))]
        self.assertEqual(RemoteWithoutKey.security_first(links), 1)
        board = Board(self.clock)
        for imitated in (True, False):
            with self.subTest(imitated=imitated), board.main.pair_ble_keyboard() as remote:
                remote.sleep()
                with RemoteWithoutKey(remote, board.main.last_scan, imitated=imitated) as returned, \
                        (nullcontext() if imitated else self.assertRaisesRegex(RuntimeError, "never asked for security")):
                    returned.assert_key_requested().assert_security_first()


class PageTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def page(self, *readings):
        main = SimpleNamespace(name="amity-dut", identity=SimpleNamespace(device_id="d"), _testbed=SimpleNamespace())
        page = RemotesPage(main)
        page.page = SimpleNamespace(wait_for_timeout=lambda ms: self.clock.sleep(ms / 1000))
        readings = list(readings)
        page.statements = lambda: readings.pop(0) if len(readings) > 1 else readings[0]
        return page

    def test_statements_join_each_row_with_its_diagnostics(self):
        page = self.page({})
        del page.statements
        clicks, rows, entries = [], [["aa:01", "Remote (1)\nUnpair"], ["aa:02", "Remote (2)\nUnpair"]], ["(1) · Waiting", "(2)\t· Lost"]
        located = SimpleNamespace(wait_for=lambda state: None, evaluate_all=lambda script: rows,
                                  evaluate=lambda script: entries)
        page.page.locator = lambda selector: located
        page.page.get_by_role = lambda role, name, exact: SimpleNamespace(click=lambda: clicks.append(name))
        self.assertEqual(page.statements(), {"AA:01": "Remote (1) Unpair (1) · Waiting",
                                             "AA:02": "Remote (2) Unpair (2) · Lost"})
        self.assertEqual(clicks, ["Remotes", "Advanced"])
        entries.pop()
        self.assertEqual(page.statements(), {})

    def test_the_lost_remote_and_only_it_must_be_named_in_time(self):
        lost, kept = (SimpleNamespace(identity={"address": address}) for address in ("aa:01", "aa:02"))
        right = {"AA:01": "Remote · Lost its pairing", "AA:02": "Remote · Connected"}
        self.page({"AA:01": "Remote", "AA:02": "Remote"}, {}, right).assert_pairing_lost(lost, paired=(kept,))
        self.page(right, {"AA:01": "Remote", "AA:02": "Remote"}).assert_paired(lost, kept)
        for reading in ({"AA:01": "Remote", "AA:02": "Remote"}, {"AA:01": right["AA:01"]},
                        dict.fromkeys(right, right["AA:01"])):
            with self.subTest(reading=reading), self.assertRaisesRegex(AssertionError, "which remote lost its pairing"):
                self.page(reading).assert_pairing_lost(lost, paired=(kept,))
        with self.assertRaisesRegex(AssertionError, "working remote lost its pairing"):
            self.page(right).assert_paired(lost, kept)

    def test_wording(self):
        for text in ("Pairing lost", "Pairing was lost. Unpair it.", "This remote lost its pairing", "PAIRING LOST"):
            self.assertRegex(text, PAIRING_LOST)
        for text in ("Connection failed (error 518)", "Pairing failed. Connection lost.", "Unpair", "Waiting for remote"):
            self.assertNotRegex(text, PAIRING_LOST)


if __name__ == "__main__":
    unittest.main()
