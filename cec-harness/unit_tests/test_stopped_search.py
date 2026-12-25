"""A stopped search for a remote: held battery readings, page operations and the scenario without a bench."""

import asyncio
from contextlib import contextmanager, nullcontext
from pathlib import Path
import sys
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import assign_addresses
from amity_harness import ble_keyboard_worker
from amity_harness.ble_keyboard import KeyboardConflict, LocalKeyboard
from amity_harness.ble_keyboard_worker import BlueZKeyboard, KeyboardWorker, _interfaces
from amity_harness.config import RunConfig
from amity_harness.dut import AmityHTTPError
from functional_tests import stopped_search as scenarios
from unit_tests import test_matter_pairing
from unit_tests.virtual_time import use_virtual_time


class HeldBatteryTests(unittest.IsolatedAsyncioTestCase):
    async def test_a_held_reading_waits_until_it_is_released(self):
        owner = BlueZKeyboard("hci0", battery_level=70)
        await asyncio.wait_for(owner.battery_answer(), 1)  # Nothing is held back.
        with self.assertRaises(RuntimeError):
            owner.release_battery()
        owner.hold_battery()
        with self.assertRaises(RuntimeError):
            owner.hold_battery()
        self.assertFalse(owner.battery_waiting)
        reading = asyncio.create_task(owner.battery_answer())
        await asyncio.sleep(0)
        await asyncio.sleep(0)
        self.assertTrue(owner.battery_waiting)
        self.assertFalse(reading.done())
        self.assertTrue(owner.release_battery())
        await asyncio.wait_for(reading, 1)
        self.assertFalse(owner.battery_waiting)
        await asyncio.wait_for(owner.battery_answer(), 1)

    async def test_a_reading_is_answered_before_the_peer_gives_up(self):
        owner = BlueZKeyboard("hci0", battery_level=70)
        owner.hold_battery()
        with patch.object(ble_keyboard_worker, "BATTERY_HOLD_SECONDS", .01):
            await asyncio.wait_for(owner.battery_answer(), 1)
        # Later readings are answered at once, and the test learns that its time was over.
        await asyncio.wait_for(owner.battery_answer(), 1)
        self.assertFalse(owner.release_battery())

    async def test_only_the_battery_reading_is_held(self):
        dbus, service = ModuleType("dbus_next"), ModuleType("dbus_next.service")
        dbus.DBusError, dbus.PropertyAccess = RuntimeError, SimpleNamespace(READ=1)
        dbus.Variant = lambda signature, value: SimpleNamespace(value=value)
        service.ServiceInterface = type("Interface", (), {"__init__": lambda self, name: None})
        service.dbus_property = lambda **kwargs: property
        service.method = lambda **kwargs: lambda function: function
        owner = BlueZKeyboard("hci0", battery_level=70)
        with patch.dict(sys.modules, {"dbus_next": dbus, "dbus_next.service": service}):
            _interfaces(owner)

        async def known(options):
            return None

        with patch.object(owner, "observe_device", known):
            owner.hold_battery()
            reading = asyncio.create_task(owner.battery.ReadValue({}))
            self.assertEqual(await asyncio.wait_for(owner.characteristics[1].ReadValue({}), 1), bytes(8))
            await asyncio.sleep(0)
            self.assertTrue(owner.battery_waiting)
            self.assertTrue(owner.release_battery())
            self.assertEqual(await asyncio.wait_for(reading, 1), bytes((70,)))

    async def test_the_worker_holds_only_a_served_battery(self):
        owner = BlueZKeyboard("hci0", battery_level=70)

        async def nothing():
            return {}

        for backend, served in ((owner, True), (BlueZKeyboard("hci0"), False)):
            with self.subTest(served=served), patch.object(backend, "open", nothing), patch.object(backend, "close", nothing), \
                    patch.object(backend, "status", nothing):
                worker = KeyboardWorker(backend)
                await worker.dispatch("open", {"protocol_version": 1})
                if not served:
                    with self.assertRaisesRegex(RuntimeError, "no battery service"):
                        await worker.dispatch("hold_battery", {})
                    continue
                for operation in ("hold_battery", "battery_waiting", "release_battery"):
                    with self.assertRaises(ValueError):
                        await worker.dispatch(operation, {"unexpected": True})
                    self.assertEqual(await worker.dispatch(operation, {}), {"waiting": False})
                await worker.close()

    def test_local_keyboard_asks_its_worker(self):
        keyboard, asked = LocalKeyboard(battery_level=70), []
        with patch.object(keyboard, "_rpc", asked.append):
            keyboard.hold_battery()
            keyboard.battery_waiting()
            keyboard.release_battery()
        self.assertEqual(asked, ["hold_battery", "battery_waiting", "release_battery"])


class Worker(test_matter_pairing.WakingWorker):
    """A keyboard whose battery reading keeps the main busy while it is held back."""

    held = waiting = False

    def hold_battery(self):
        self.held = True
        return {"waiting": False}

    def battery_waiting(self):
        self.waiting = self.held and self.fixture.reads_battery and self.advertisement_registered
        return {"waiting": self.waiting}

    def release_battery(self):
        waiting = self.waiting and self.fixture.clock.monotonic() < self.fixture.gives_up
        self.held = self.waiting = False
        self.fixture.free()
        return {"waiting": waiting}

    def status(self):
        return test_matter_pairing.SlotWorker.status(self) if self.held else super().status()


class Board(test_matter_pairing.Board):
    """A main that does nothing for its remotes while one leaves it waiting.

    With ``searches_late`` it still starts the search that was asked for and
    stopped meanwhile, for 20 seconds.
    """

    def __init__(self, clock, *, searches_late=False, reads_battery=True, gives_up=1e9, ignores_stop=False):
        super().__init__(clock)
        self.searches_late, self.reads_battery, self.gives_up = searches_late, reads_battery, gives_up
        self.ignores_stop = ignores_stop
        self.asked = self.pairing = False
        self.searching_until = 0
        self.main._runtime = RunConfig(timeout=30, keyboard_factory=self.factory)

    def factory(self, battery_level=None):
        worker = Worker(self, self.ADDRESSES[len(self.workers)], "hci" + str(len(self.workers)))
        opened = worker.open
        worker.open = lambda: {**opened(), "battery_level": battery_level}
        self.workers.append(worker)
        return worker

    def busy(self):
        return any(worker.held for worker in self.workers)

    def free(self):
        if self.asked and self.searches_late:
            self.searching_until = self.clock.monotonic() + 20
        self.asked = False

    def view(self):
        view = super().view()
        view["scanning"] = self.pairing or self.clock.monotonic() < self.searching_until
        view["pairing"] = self.pairing
        return view

    def request(self, path, data=None, **kwargs):
        if path == "/api/remotes/stop":
            assert data == {}
            self.calls.append((path, data))
            self.pairing = self.ignores_stop
            return {"ok": True}
        if path == "/api/remotes/pair" and self.busy():
            self.calls.append((path, data))
            assert data["expected_boot_id"] == self.boot and data["expected_remote_generation"] == str(self.generation)
            self.generation += 1
            self.asked = self.pairing = True
            return {"saved": True, "admitted": True, "duplicate": False, "remote_generation": str(self.generation)}
        if path == "/api/remotes/pair" and self.clock.monotonic() < self.searching_until:
            raise AmityHTTPError(409, "The remote could not be changed. Try again.")
        return super().request(path, data, **kwargs)


class StoppedSearchTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def run_scenario(self, **options):
        self.board = board = Board(self.clock, **options)

        @contextmanager
        def playing(main, player):
            yield lambda remote: (remote.assert_paired(), board.taps.append(remote.identity["adapter"]))

        def bed(main, player):
            assign_addresses([player])
            return nullcontext(board.bed)

        try:
            with patch.multiple(scenarios, DUT=lambda name: board.main, _playing=playing, TestBed=bed):
                scenarios.test_stopped_search()
        finally:
            self.assertEqual(board.remotes, [])

    def test_a_main_that_forgets_the_stopped_search_passes(self):
        self.run_scenario()
        self.assertEqual(self.board.taps, ["hci0", "hci0", "hci1", "hci0"])
        paths = [path for path, _ in self.board.calls if path != "/api/remotes"]
        self.assertEqual(paths, ["/api/remotes/pair", "/api/remotes/pair", "/api/remotes/stop", "/api/remotes/pair",
                                 "/api/remotes/unpair", "/api/remotes/unpair"])

    def test_a_main_that_starts_the_stopped_search_late_fails(self):
        with self.assertRaisesRegex(AssertionError, "although the search was stopped"):
            self.run_scenario(searches_late=True)
        self.assertEqual(self.board.taps, ["hci0"])

    def test_a_main_that_was_not_kept_busy_proves_nothing(self):
        with self.assertRaisesRegex(RuntimeError, "never read"):
            self.run_scenario(reads_battery=False)
        with self.assertRaisesRegex(RuntimeError, "too early"):
            self.run_scenario(gives_up=0)

    def test_slow_wake_and_stopped_search_need_an_owned_idle_remote(self):
        board = Board(self.clock)
        with board.main.pair_ble_keyboard(battery_level=70) as remote, board.main.pair_ble_keyboard() as plain:
            with self.assertRaisesRegex(RuntimeError, "sleeping test keyboard"):
                with remote.wake_slowly():
                    self.fail("A connected keyboard cannot wake")
            plain.sleep()
            with self.assertRaisesRegex(RuntimeError, "with a battery"):
                with plain.wake_slowly():
                    self.fail("A keyboard without a battery has no reading to hold back")
            plain.wake()
            board.searching_until = self.clock.monotonic() + 5
            with self.assertRaisesRegex(KeyboardConflict, "must be idle"):
                remote.start_and_stop_search()
            board.searching_until = 0
            board.generation += 1
            with self.assertRaisesRegex(KeyboardConflict, "outside this test"):
                remote.start_and_stop_search()
            board.generation -= 1


if __name__ == "__main__":
    unittest.main()
