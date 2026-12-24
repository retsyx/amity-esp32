"""Matter pairing with sleeping remotes: evidence, cleanup and scenario order without a bench."""

from contextlib import contextmanager, nullcontext
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import URLError

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import assign_addresses
from amity_harness.ble_keyboard import KeyboardConflict
from amity_harness.config import RunConfig
from amity_harness.dut import AmityHTTPError
from amity_harness.matter_advertisements import (MATTER_SERVICE, BlueZScan, MatterAdvertisements, observer_adapter,
                                                 setup_discriminator)
from amity_harness.matter_pairing import MatterPairing, restart_main
from amity_harness.silent_device import SilentMatterDevice
from functional_tests import matter_pairing as scenarios, matter_setup_after_add
from unit_tests.test_ble_keyboard import SlotFixture, SlotWorker
from unit_tests.virtual_time import use_virtual_time


DISCRIMINATOR = 0x5A3
SETUP = bytes((0, 0xA3, 0x05, 0xF1, 0xFF, 0x00, 0x80, 0))
OTHER = bytes((0, 0xA4, 0x05, 0xF1, 0xFF, 0x00, 0x80, 0))
STARTUP_SECONDS = 5


class WakingWorker(SlotWorker):
    """The main reconnects a woken keyboard, except while Matter setup is open."""

    def disconnect(self):
        self.advertisement_registered = False
        return super().disconnect()

    def advertise(self):
        assert not self.advertisement_registered
        self.advertisement_registered = True
        self.fixture.worker_calls.append(("advertise", self.adapter))
        return {"advertising_monotonic_ns": 1}

    def status(self):
        if self.advertisement_registered and self.bonded and not self.fixture.window and not self.fixture.device:
            self.connected = self.ready = True
            self.fixture.reconnected()
        return super().status()


class Board(SlotFixture):
    """A main with one Matter pairing; ``blocked`` cannot open setup while a remote sleeps.

    Without a Matter pairing it opens setup at boot only if no remote is paired.
    ``boot_setup`` makes it wrongly open setup beside a paired remote: "always",
    or after a "reconnect", or only if the remote was "awake" at the restart.
    ``open_unpair`` is what Unpair does while setup is open: it "works", "fails"
    with an error, or "returns" the remote after a restart. ``keeps_device``
    leaves a silent device connected after setup has closed, and ``drops_after``
    is when, in seconds, the main ends such a connection by itself.
    """

    device = None

    def __init__(self, clock, *, blocked=False, boot_setup=None, open_unpair="fails", keeps_device=False,
                 drops_after=None):
        super().__init__()
        self.keeps_device, self.drops_after = keeps_device, drops_after
        self.open_unpair, self.returning = open_unpair, []
        self.clock, self.blocked, self.boot_setup = clock, blocked, boot_setup
        self.boot_pending, self.unpair_error = False, 0
        self.fabrics, self.next_fabric, self.window = [1], 2, False
        self.boots, self.down_until = 1, 0
        self.system["ready"] = True
        self.stuck_window = self.keeps_fabric = False
        self.controllers, self.taps = [], []
        self.bed.control_observations = []
        self.main._runtime = RunConfig(timeout=30, keyboard_factory=self.factory, default_credentials="/private",
                                       enrollment_factory=lambda **options: self.enrollment(**options))
        self.main._token = "session"
        self.main.probe_ready = self.ready
        self.main._read_password = lambda path: "password"
        self.main.authenticate = self.authenticate
        self.main.last_scan.validate_owners = lambda expected, **kwargs: None

    def factory(self):
        worker = WakingWorker(self, self.ADDRESSES[len(self.workers)], "hci" + str(len(self.workers)))
        self.workers.append(worker)
        return worker

    def view(self):
        view = super().view()
        for remote in view["remotes"]:
            remote["waiting"] = not remote["connected"] and not self.window
        view["last_error"] = self.unpair_error
        return view

    def reconnected(self):
        if self.boot_pending and self.boot_setup == "reconnect":
            self.boot_pending, self.window = False, True

    def restart(self):
        self.down_until = self.clock.now + STARTUP_SECONDS
        self.boots += 1
        self.boot = self.system["boot_id"] = self.activity["expected_boot_id"] = f"{self.boots:032x}"
        self.generation, self.boot_pending = 0, not self.fabrics
        awake = not self.asleep()
        for remote in self.remotes:
            remote["worker"].connected = remote["worker"].ready = False
        self.remotes, self.returning = self.remotes + self.returning, []
        self.window = self.boot_pending and (not self.remotes or self.boot_setup == "always"
                                             or self.boot_setup == "awake" and awake)
        self.boot_pending = self.boot_pending and not self.window

    def asleep(self):
        return any(not remote["worker"].connected for remote in self.remotes)

    def enrollment(self, ble_controller=None):
        def join(operation, expected):
            def run(main):
                assert self.window and bool(self.fabrics) is expected
                self.controllers.append((operation, ble_controller, self.asleep()))
                self.fabrics.append(self.next_fabric)
                self.next_fabric += 1
                self.window = False
            return run
        return SimpleNamespace(discriminator=lambda: DISCRIMINATOR, add_controller=join("add", True),
                               replace_controller=join("replace", False))

    def request(self, path, data=None, **kwargs):
        if path == "/api/matter":
            return {"started": True, "commissioning": self.window,
                    "fabrics": [{"index": index, "label": "", "vendor": 0xFFF1} for index in self.fabrics]}
        if path == "/api/matter/open":
            if self.blocked and self.asleep():
                raise AmityHTTPError(500, "Matter pairing could not be changed. Try again.")
            self.window = True
        elif path == "/api/matter/close":
            self.window = self.stuck_window
            if not self.window and not self.keeps_device:
                self.drop_device()
        elif path == "/api/matter/remove":
            if not self.keeps_fabric:
                self.fabrics.remove(data["index"])
        elif path == "/api/reboot":
            self.restart()
        elif path == "/api/system":
            return self.system
        elif path == "/api/login":
            return {"token": "session"}
        elif path == "/api/remotes/unpair":
            # Failing, the main forgets the remote but not its bond.
            self.unpair_error = 12 if self.window and self.open_unpair == "fails" else 0
            if self.window and self.open_unpair == "returns":
                self.returning = [{"address": data["address"], "worker": None}]
            return super().request(path, data, **kwargs)
        else:
            return super().request(path, data, **kwargs)
        return {}

    def central(self, adapter, discriminator, changed):
        assert (adapter, discriminator) == ("hci1", DISCRIMINATOR)

        def connect():
            assert self.window and self.device is None
            self.device = changed
            changed(True, self.clock.monotonic_ns())
            if self.drops_after is not None:
                self.clock.Thread(target=lambda: (self.clock.sleep(self.drops_after), self.drop_device()),
                                  daemon=True).start()

        return SimpleNamespace(start=lambda: None, connect=connect, stop=self.drop_device)

    def drop_device(self):
        changed, self.device = self.device, None
        if changed is not None:
            changed(False, self.clock.monotonic_ns())

    def authenticate(self):
        self.ready(timeout=1)
        self.main._token = "session"

    def ready(self, *, timeout):
        if self.clock.now < self.down_until:
            raise URLError(ConnectionRefusedError())
        return {"device_id": self.main.identity.device_id, "boot_id": self.boot, "ready": True}


class AddingBoard(Board):
    """A main that can search for a new Amity, which ends Matter setup.

    ``stranded`` leaves setup reported as open without its advertisement, and
    ``stops`` makes the search end by itself.
    """

    def __init__(self, clock, *, stranded=False, stops=False):
        super().__init__(clock)
        self.stranded, self.stops = stranded, stops
        self.reported, self.search = False, {"scan_id": None, "phase": "idle"}

    def request(self, path, data=None, **kwargs):
        if path == "/api/membership/scan":
            self.reported, self.window = self.stranded and self.window, False
            self.search = {"scan_id": data["request_id"], "phase": "failed" if self.stops else "scanning"}
            return {"operation_id": data["request_id"], "stage": "complete"}
        if path == "/api/membership/admission":
            return dict(self.search)
        if path == "/api/membership/cancel":
            assert data["scan_id"] == self.search["scan_id"]
            self.search["phase"] = "cancelled"
            return {"operation_id": data["request_id"], "stage": "complete"}
        if path == "/api/matter/open" and self.reported:
            return {}
        if path == "/api/matter/close":
            self.reported = False
        result = super().request(path, data, **kwargs)
        if path == "/api/matter":
            result["commissioning"] = self.window or self.reported
        return result


class Air:
    """Another board always advertises; the main does while its setup is open."""

    board = None

    def __init__(self, adapter, heard):
        self.adapter, self.heard, self.error = adapter, heard, None

    def start(self):
        clock = self.board.clock
        self.stopped = clock.Event()
        self.thread = clock.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while not self.stopped.wait(.1):
            self.heard(setup_discriminator({MATTER_SERVICE: OTHER}), self.board.clock.monotonic_ns())
            if self.board.window:
                self.heard(setup_discriminator({MATTER_SERVICE: SETUP}), self.board.clock.monotonic_ns())

    def stop(self):
        self.stopped.set()
        self.thread.join()


class PairingTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        for name, value in (("matter_advertisements.BlueZScan", Air),
                            ("matter_advertisements.observer_adapter", lambda: "hci1"),
                            ("matter_advertisements._adapter_lock", lambda adapter: nullcontext()),
                            ("silent_device.observer_adapter", lambda: "hci1"),
                            ("silent_device._adapter_lock", lambda adapter: nullcontext())):
            patcher = patch("amity_harness." + name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        patcher = patch("amity_harness.matter_pairing.observer_adapter", lambda: "hci1")
        patcher.start()
        self.addCleanup(patcher.stop)

    def board(self, **options):
        Air.board = board = Board(self.clock, **options)
        return board

    def checks(self, board, kind):
        return [check["phase"] for record in board.bed.control_observations if record["kind"] == kind
                for check in record["checks"]]

    def run_scenario(self, board, scenario):
        @contextmanager
        def playing(main, player):
            yield lambda remote: (remote.assert_paired(), board.taps.append(remote.identity["adapter"]))

        def bed(main, player):
            assign_addresses([player])
            return nullcontext(board.bed)

        with patch.multiple(scenarios, DUT=lambda name: board.main, _playing=playing, TestBed=bed,
                            SilentMatterDevice=lambda main: SilentMatterDevice(main, central=board.central)):
            scenario()

    def assert_restored(self, board):
        self.assertFalse(board.window)
        self.assertEqual(len(board.fabrics), 1)
        self.assertEqual((board.remotes, board.unpair_error), ([], 0))
        self.assertFalse([worker for worker in board.workers if worker.bonded])

    def test_scenarios_pass_on_a_correct_main(self):
        for scenario, taps, controllers in (
                (scenarios.test_matter_pairing_remote_asleep, ["hci0"] * 4, [("add", 1, True)]),
                (scenarios.test_matter_pairing_one_remote_asleep, ["hci0", "hci1", "hci0", "hci1", "hci0"], []),
                (scenarios.test_matter_setup_at_boot_paired_remote, ["hci0"] * 3, [("replace", 1, True)])):
            with self.subTest(scenario=scenario.__name__):
                board = self.board()
                self.run_scenario(board, scenario)
                self.assertEqual(board.taps, taps)
                # The controller joined while the remote was still asleep.
                self.assertEqual(board.controllers, controllers)
                self.assert_restored(board)
                self.assertNotIn(str(DISCRIMINATOR), repr(board.bed.control_observations))

    def test_scenarios_fail_after_their_controls_when_a_sleeping_remote_blocks_setup(self):
        for scenario, taps, heard, controllers in (
                (scenarios.test_matter_pairing_remote_asleep, ["hci0"] * 2, 1, []),
                (scenarios.test_matter_pairing_one_remote_asleep, ["hci0", "hci1"], 0, []),
                # Cleanup removes the remote, then pairs the bench again.
                (scenarios.test_matter_setup_at_boot_paired_remote, ["hci0"] * 2, 1, [("replace", 1, False)])):
            with self.subTest(scenario=scenario.__name__):
                board = self.board(blocked=True)
                with self.assertRaisesRegex(AssertionError, "did not hear the main advertise Matter setup"):
                    self.run_scenario(board, scenario)
                self.assertEqual(board.taps, taps)
                phases = self.checks(board, "matter_advertisements")
                self.assertEqual((phases.count("heard"), phases[-1]), (heard, "missing"))
                self.assertEqual(board.controllers, controllers)
                self.assert_restored(board)

    def test_setup_that_opens_at_boot_beside_a_paired_remote_fails(self):
        # Each wrong main is caught at its restart: before, while or after the remote works again.
        for boot_setup, boots, taps in (("always", 3, 0), ("reconnect", 3, 1), ("awake", 4, 1)):
            with self.subTest(boot_setup=boot_setup):
                board = self.board(boot_setup=boot_setup)
                with self.assertRaisesRegex(AssertionError, "advertised Matter setup that nobody started"):
                    self.run_scenario(board, scenarios.test_matter_setup_at_boot_paired_remote)
                self.assertEqual((board.boots, len(board.taps)), (boots, taps))
                self.assertEqual(self.checks(board, "matter_advertisements")[-1], "unexpected")
                self.assertEqual([controller[0] for controller in board.controllers], ["replace"])
                self.assert_restored(board)

    def test_unpair_beside_open_setup_must_leave_no_error_and_no_remote(self):
        board = self.board(open_unpair="works")
        self.run_scenario(board, scenarios.test_matter_pairing_unpair_remote)
        self.assertEqual((board.taps, board.boots), (["hci0", "hci0", "hci1"], 2))
        self.assertEqual(self.checks(board, "matter_advertisements").count("heard"), 3)
        self.assert_restored(board)
        board = self.board(open_unpair="fails")
        with self.assertRaisesRegex(KeyboardConflict, r"failed keyboard unpairing \(error 12\)"):
            self.run_scenario(board, scenarios.test_matter_pairing_unpair_remote)
        self.assertEqual((board.taps, board.boots, board.window), (["hci0"], 1, False))
        board = self.board(open_unpair="returns")
        with self.assertRaisesRegex(KeyboardConflict, "An existing remote is paired"):
            self.run_scenario(board, scenarios.test_matter_pairing_unpair_remote)
        self.assertEqual((board.taps, board.boots, board.window), (["hci0", "hci0"], 2, False))

    def test_a_silent_device_must_not_outlast_setup_nor_be_dropped_during_it(self):
        board = self.board()
        self.run_scenario(board, scenarios.test_matter_pairing_silent_device)
        self.assertEqual(board.taps, ["hci0", "hci0"])
        self.assertEqual(self.checks(board, "silent_bluetooth_device"), ["ready", "connected", "kept"])
        self.assert_restored(board)
        for options, phases, message in (
                ({"keeps_device": True}, ["kept", "kept"], "^The main kept a silent Bluetooth device for 4.* seconds"),
                ({"drops_after": 10}, ["dropped"], "dropped a Bluetooth device after 10.0 seconds while Matter")):
            with self.subTest(**options):
                board = self.board(**options)
                with self.assertRaisesRegex(AssertionError, message):
                    self.run_scenario(board, scenarios.test_matter_pairing_silent_device)
                self.assertEqual((board.taps, board.device), (["hci0"], None))
                self.assertEqual(self.checks(board, "silent_bluetooth_device"), ["ready", "connected", *phases])
                self.assert_restored(board)

    def test_a_failure_closes_setup_and_logs_in_before_it_unpairs_the_remote(self):
        for restarting in (False, True):
            with self.subTest(restarting=restarting):
                board = self.board()
                with self.assertRaises(KeyboardInterrupt) as raised, MatterPairing(board.main) as pairing:
                    with pairing.paired_keyboard() as remote:
                        pairing.open()
                        if restarting:
                            remote.main_restarting()
                            board.main.request("/api/reboot", {})
                            board.main._token = None
                            board.window = True
                        raise KeyboardInterrupt
                self.assertFalse(getattr(raised.exception, "__notes__", None))
                self.assertEqual(board.main._token, "session")
                self.assert_restored(board)

    def test_setup_must_stay_closed_for_as_long_as_the_control_may_take(self):
        board = self.board()
        with MatterPairing(board.main) as pairing, board.main.pair_ble_keyboard() as remote, \
                MatterAdvertisements(board.main) as radio:
            pairing.remove_last()
            remote.sleep()

            @contextmanager
            def playing(main, player):
                yield lambda remote: None
                # A last attempt just before the control's limit still counts.
                opened = self.clock.Thread(target=lambda: (self.clock.sleep(late), setattr(board, "window", True)),
                                           daemon=True)
                opened.start()

            with patch.object(scenarios, "_playing", playing):
                late, before = 1000, self.clock.now
                scenarios._assert_boots_closed(pairing, radio, None, remote, remote.wake)
                self.assertGreaterEqual(self.clock.now - before, STARTUP_SECONDS + scenarios.BOOT_SETUP_SECONDS)
                late = scenarios.BOOT_SETUP_SECONDS - 2
                with self.assertRaisesRegex(AssertionError, "nobody started"):
                    scenarios._assert_boots_closed(pairing, radio, None, remote, remote.assert_reconnected)
            pairing.stop()
        self.assert_restored(board)

    def test_refusal_and_advertisement_are_judged_separately(self):
        board = self.board()
        with MatterPairing(board.main) as pairing, MatterAdvertisements(board.main) as radio:
            def refuse_but_open(path, data=None, **options):
                if path == "/api/matter/open":
                    board.window = True
                    raise AmityHTTPError(500, "private detail")
                return Board.request(board, path, data, **options)

            board.main.request = refuse_but_open
            with self.assertRaisesRegex(AssertionError, r"refused to start Matter pairing \(HTTP 500\)"):
                scenarios._assert_opens(pairing, radio)
            # An accepted request that never reaches the air fails too.
            board.main.request = lambda path, data=None, **options: (
                {} if path == "/api/matter/open" else Board.request(board, path, data, **options))
            board.window = False
            with self.assertRaisesRegex(AssertionError, "did not hear the main"):
                scenarios._assert_opens(pairing, radio)
        self.assert_restored(board)

    def run_setup_after_add(self, **options):
        Air.board = board = AddingBoard(self.clock, **options)
        with patch.multiple(matter_setup_after_add, DUT=lambda name: board.main,
                            TestBed=lambda main: nullcontext(board.bed)):
            try:
                matter_setup_after_add.test_matter_setup_after_add()
            finally:
                self.assertEqual(board.search["phase"], "cancelled")
                self.assert_restored(board)
                self.assertFalse(board.reported)
        return board

    def test_setup_opens_again_after_a_cancelled_add(self):
        board = self.run_setup_after_add()
        self.assertEqual(self.checks(board, "matter_advertisements"),
                         ["listening", "silent", "heard", "silent", "heard", "silent"])

    def test_setup_that_an_add_leaves_open_without_its_advertisement_fails(self):
        with self.assertRaisesRegex(AssertionError, r"did not hear the main .* \(0 advertisements\)"):
            self.run_setup_after_add(stranded=True)
        checks = [check for record in Air.board.bed.control_observations for check in record["checks"]]
        self.assertEqual([check["open"] for check in checks if check["phase"] == "reported"], [True])

    def test_an_add_that_ends_by_itself_proves_nothing(self):
        with self.assertRaisesRegex(AssertionError, "did not keep searching"):
            self.run_setup_after_add(stops=True)

    def test_other_boards_and_a_window_that_stays_open_are_not_mistaken(self):
        board = self.board()
        with MatterAdvertisements(board.main) as radio:
            radio.assert_silent()
            self.assertEqual(radio.count(0), 0)
            board.window = True
            with self.assertRaisesRegex(AssertionError, "already advertising"):
                radio.assert_silent()
            with self.assertRaisesRegex(AssertionError, "kept advertising"):
                radio.assert_silent(after_stop=True)
            radio.assert_heard(since=self.clock.monotonic_ns())
            radio._scan.error = RuntimeError("adapter reset")
            with self.assertRaisesRegex(RuntimeError, "stopped scanning"):
                radio.assert_silent()

    def test_only_a_sleeping_remotes_adapter_can_be_borrowed(self):
        board = self.board()
        with board.main.pair_ble_keyboard() as remote:
            with self.assertRaisesRegex(ValueError, "sleeping remote"):
                MatterAdvertisements(board.main, keyboard=remote).__enter__()
            remote.sleep()
            with MatterAdvertisements(board.main, keyboard=remote) as radio:
                self.assertEqual(radio._scan.adapter, "hci0")

    def test_preconditions_and_failed_operations(self):
        for change in (lambda board: setattr(board, "window", True), lambda board: board.fabrics.append(7),
                       lambda board: board.fabrics.clear()):
            board = self.board()
            change(board)
            with self.assertRaisesRegex(AssertionError, "only the bench's Matter pairing"):
                MatterPairing(board.main).__enter__()
        board = self.board()
        pairing = MatterPairing(board.main)
        with self.assertRaisesRegex(AssertionError, "kept a removed Matter pairing"), pairing:
            board.keeps_fabric = True
            pairing.remove_last()
        # Cleanup accepts the pairing the main never removed.
        self.assertEqual(board.fabrics, [1])

    def test_cleanup_closes_setup_and_removes_an_added_controller(self):
        board = self.board()
        with self.assertRaisesRegex(RuntimeError, "interrupted"), MatterPairing(board.main) as pairing:
            pairing.open()
            pairing.add_controller()
            self.assertEqual(board.fabrics, [1, 2])
            pairing.open()
            raise RuntimeError("interrupted")
        self.assert_restored(board)
        self.assertEqual(board.fabrics, [1])

    def test_failed_restoration_is_reported_and_retried_by_the_testbed(self):
        board = self.board()
        pairing = MatterPairing(board.main)
        with self.assertRaisesRegex(RuntimeError, "interrupted") as raised, pairing:
            pairing.remove_last()
            board.main.authenticate = lambda: (_ for _ in ()).throw(URLError(ConnectionRefusedError()))
            raise RuntimeError("interrupted")
        self.assertIn("cleanup failed", raised.exception.__notes__[0])
        self.assertEqual(board.fabrics, [])
        board.main.authenticate = lambda: None
        self.assertIn(pairing.close, board.cleanups)
        pairing.close()
        self.assert_restored(board)
        self.assertEqual(board.controllers, [("replace", 1, False)])

    def test_restart_requires_a_new_boot_of_the_same_main(self):
        board = self.board()
        before = self.clock.now
        restart_main(board.main)
        self.assertGreaterEqual(self.clock.now - before, STARTUP_SECONDS)
        self.assertEqual(board.main._token, "session")
        request = board.main.request
        board.main.request = lambda path, data=None, **options: (
            {} if path == "/api/reboot" else request(path, data, **options))
        with self.assertRaisesRegex(TimeoutError, "did not return"):
            restart_main(board.main, timeout=10)

    def test_a_keyboard_follows_only_the_requested_restart(self):
        board = self.board()
        with board.main.pair_ble_keyboard() as remote:
            remote.sleep()
            with self.assertRaisesRegex(RuntimeError, "asleep"):
                remote.sleep()
            restart_main(board.main, remotes=(remote,))
            remote.assert_disconnected()
            with self.assertRaisesRegex(RuntimeError, "awake"):
                remote.assert_reconnected()
            remote.wake()
            remote.assert_paired()
            # An awake one loses its link to the restart and is reconnected.
            restart_main(board.main, remotes=(remote,))
            self.assertFalse(board.workers[0].connected)
            remote.assert_reconnected()
            with self.assertRaisesRegex(KeyboardConflict, "restarted"):
                restart_main(board.main)
                remote.assert_paired()
            remote.main_restarting()
        self.assertEqual(board.remotes, [])
        self.assertEqual([path for path, _ in board.calls].count("/api/remotes/pair"), 1)

    def test_a_remote_that_never_reconnects_or_never_waits_fails(self):
        board = self.board()
        with board.main.pair_ble_keyboard() as remote:
            remote.sleep()
            board.window = True
            with self.assertRaisesRegex(AssertionError, "did not reconnect"):
                remote.wake()
            board.window = False
            board.workers[0].status()
            remote.assert_paired()
            board.window = True
            with self.assertRaisesRegex(AssertionError, "did not start waiting"):
                remote.sleep()
            board.window = False


class AdvertisementTests(unittest.TestCase):
    def test_only_commissionable_matter_payloads_have_a_discriminator(self):
        self.assertEqual(setup_discriminator({MATTER_SERVICE: SETUP}), DISCRIMINATOR)
        # The advertisement version shares the discriminator's high byte.
        self.assertEqual(setup_discriminator({MATTER_SERVICE: SETUP[:2] + b"\x15" + SETUP[3:]}), DISCRIMINATOR)
        for data in ({}, None, {MATTER_SERVICE: b"\x01" + SETUP[1:]}, {MATTER_SERVICE: SETUP[:6]},
                     {"0000fe2c-0000-1000-8000-00805f9b34fb": SETUP}):
            self.assertIsNone(setup_discriminator(data))

    def test_observer_takes_the_last_free_adapter(self):
        for held, expected in ((set(), "hci0"), ({"hci0"}, "hci1")):
            with patch("amity_harness.matter_advertisements.bluetooth_adapters", return_value=["hci1", "hci0"]), \
                    patch("amity_harness.matter_advertisements._adapter_held", held.__contains__):
                self.assertEqual(observer_adapter(), expected)
        with patch("amity_harness.matter_advertisements.bluetooth_adapters", return_value=["hci0"]), \
                patch("amity_harness.matter_advertisements._adapter_held", return_value=True), \
                self.assertRaisesRegex(RuntimeError, "No Bluetooth adapter"):
            observer_adapter()

    def test_bluez_signals_count_only_received_matter_advertisements(self):
        heard = []
        scan = BlueZScan("hci1", lambda discriminator, timestamp: heard.append(discriminator))
        scan._stop = SimpleNamespace(is_set=lambda: False)
        device, foreign = scan.adapter + "/dev_AA", "/org/bluez/hci0/dev_AA"
        value = lambda data: SimpleNamespace(value=data)

        def changed(path, interface, properties):
            scan._signal(SimpleNamespace(member="PropertiesChanged", path=path, body=[interface, properties, []]))

        # A remembered device is not an advertisement until it is received.
        scan._remember(device, {"ServiceData": {MATTER_SERVICE: SETUP}})
        changed(device, "org.bluez.Device1", {"Connected": value(False)})
        changed(foreign, "org.bluez.Device1", {"RSSI": value(-40)})
        changed(scan.adapter + "/dev_BB", "org.bluez.Device1", {"RSSI": value(-40)})
        self.assertEqual(heard, [])
        changed(device, "org.bluez.Device1", {"RSSI": value(-40)})
        changed(device, "org.bluez.Device1", {"ServiceData": value({MATTER_SERVICE: value(SETUP)})})
        scan._signal(SimpleNamespace(member="InterfacesAdded", path="/", body=[scan.adapter + "/dev_CC", {
            "org.bluez.Device1": {"RSSI": value(-50), "ServiceData": value({MATTER_SERVICE: value(OTHER)})}}]))
        self.assertEqual(heard, [DISCRIMINATOR, DISCRIMINATOR, DISCRIMINATOR + 1])
        scan._signal(SimpleNamespace(member="InterfacesRemoved", path="/", body=[device, ["org.bluez.Device1"]]))
        changed(device, "org.bluez.Device1", {"RSSI": value(-40)})
        self.assertEqual(len(heard), 3)
        changed(scan.adapter, "org.bluez.Adapter1", {"Discovering": value(False)})
        self.assertIn("ended Bluetooth scanning", str(scan.error))


if __name__ == "__main__":
    unittest.main()
