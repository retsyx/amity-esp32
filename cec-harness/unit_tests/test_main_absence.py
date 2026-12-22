"""A member is judged by its own search for a silent main, and only if the Pi would hear it."""

from copy import deepcopy
import io
import json
from pathlib import Path
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import AvrComponent, CecAddress, DUT, PlaybackComponent
from amity_harness import main_absence
from amity_harness.config import RunConfig, use_config
from amity_harness.main_absence import BenchNetworkError, LanWatch, MainAbsence, neighbour
from unit_tests.virtual_time import use_virtual_time

OLD, NEW, NONE = "192.168.7.20", "192.168.7.31", "0.0.0.0"


def record(board, sender, target, at=0, answered=False):
    return {"kind": "arp", "board": board, "sender": sender, "target": target, "answered": answered, "monotonic_ns": at}


class NeighbourTests(unittest.TestCase):
    def read(self, rows):
        with tempfile.TemporaryDirectory() as directory:
            table = Path(directory) / "arp"
            table.write_text("IP address HW type Flags HW address Mask Device\n" + rows, encoding="ascii")
            return neighbour(OLD, table)

    def test_complete_entry_names_the_interface_and_mac(self):
        self.assertEqual(self.read(f"192.168.7.2 0x1 0x2 02:00:00:00:00:02 * wlan0\n{OLD} 0x1 0x2 "
                                   "68:ee:8f:50:2b:44 * wlan0\n"), ("wlan0", "68:EE:8F:50:2B:44"))

    def test_absent_or_incomplete_entry_is_a_bench_error(self):
        for rows in ("", f"{OLD} 0x1 0x0 00:00:00:00:00:00 * wlan0\n"):
            with self.subTest(rows=rows), self.assertRaises(BenchNetworkError):
                self.read(rows)


class Process:
    """A helper that prints its lines and exits when its input closes."""

    def __init__(self, lines, *, stays=False):
        self.stdin, self.killed, self.waits = io.StringIO(), False, []
        self._exit = threading.Event()
        self._lines, self._stays = lines, stays
        self.stdout = self

    def __iter__(self):
        yield from self._lines
        if self._stays:
            while not self.stdin.closed and not self._exit.is_set():
                time.sleep(.001)

    def wait(self, timeout=None):
        self.waits.append(timeout)
        return 0

    def kill(self):
        self.killed = True
        self._exit.set()

    def close(self):
        pass


class LanWatchClientTests(unittest.TestCase):
    def start(self, lines, *, stays=True, **options):
        self.commands = []
        self.process = Process(lines, stays=stays)

        def popen(command, **kwargs):
            self.commands.append(command)
            return self.process

        return LanWatch("wlan0", {"main": "68:EE:8F:50:2B:44"}, python="/bench/python-hci", popen=popen, **options)

    def test_command_names_the_boards_and_runs_isolated(self):
        with self.start(['{"listening":true}\n', json.dumps(record("main", NONE, OLD, 5)) + "\n"],
                        seconds=90) as watch:
            deadline = time.monotonic() + 5
            while not watch.frames() and time.monotonic() < deadline:
                time.sleep(.001)
            self.assertEqual(watch.frames(), (record("main", NONE, OLD, 5),))
        command = self.commands[0]
        self.assertEqual(command[:2], ["/bench/python-hci", "-I"])
        self.assertEqual(command[3:], ["--interface", "wlan0", "--seconds", "90", "--board", "main=68:EE:8F:50:2B:44"])
        self.assertNotIn("sudo", command)
        self.assertTrue(self.process.stdin.closed)

    def test_a_helper_that_cannot_start_is_a_bench_error_and_is_reaped(self):
        for lines in ([], ["not json\n"]):
            with self.subTest(lines=lines), self.assertRaises(BenchNetworkError):
                self.start(lines, stays=False).__enter__()
            self.assertTrue(self.process.stdin.closed)
            self.assertTrue(self.process.waits)

    def test_a_helper_that_dies_during_the_test_cannot_pass_as_silence(self):
        watch = self.start(['{"listening":true}\n'], stays=False).__enter__()
        try:
            watch._reader.join(5)
            with self.assertRaises(BenchNetworkError):
                watch.frames()
        finally:
            watch.close()
        self.assertEqual(watch.frames(), ())

    def test_interruption_stops_the_helper(self):
        with self.assertRaises(KeyboardInterrupt):
            with self.start(['{"listening":true}\n']):
                raise KeyboardInterrupt
        self.assertTrue(self.process.stdin.closed)


class FakeWatch:
    def __init__(self, fixture, interface, boards, *, decline=None):
        self.fixture, self.interface, self.boards, self.decline = fixture, interface, boards, decline
        self.closed = False

    def __enter__(self):
        self.fixture.events.append("watch")
        if self.fixture.interrupt_watch:
            raise KeyboardInterrupt
        return self

    def frames(self):
        now = time.monotonic_ns()
        return tuple(row for row in self.fixture.frames if row["monotonic_ns"] <= now)

    def close(self):
        self.closed = True


class AbsenceFixture:
    """One main and one member behind the shipping UI, on a scripted LAN."""

    def __init__(self, *, member_follows=True, name_follows=True, advertised=True, offered=OLD, declines=False,
                 searches_after=22, announces=True, url="https://amity.local"):
        with use_config(RunConfig(insecure=True, default_url=url)):
            self.main, self.candidate = DUT("amity-dut"), DUT("amity-dut-2")
        self.main_id, self.member_id = self.main.identity.device_id, self.candidate.identity.device_id
        self.member_follows, self.name_follows, self.advertised = member_follows, name_follows, advertised
        self.offered, self.declines = offered, declines
        self.searches_after, self.announces = searches_after, announces
        self.events, self.callbacks, self.frames, self.pins, self.watches = [], [], [], [], []
        self.main_boot, self.member_boot, self.group = "1" * 32, "2" * 32, "4" * 32
        self.address, self.moved_at, self.member_reboots, self.boot_numbers = OLD, None, 0, 5
        self.member_comes_back = True
        self.member_saved, self.wire_frames = OLD, ()
        self.interrupt_watch = False
        self.config = {"config_revision": "7", "presentation_revision": "8", "activities": [{"activity_id": "9" * 32}]}
        self.avr = AvrComponent(self.candidate.tentacle(0).front, "AVR", address=CecAddress(5, 0x1000))
        self.player = PlaybackComponent(self.candidate.tentacle(0).back, "Player", address=CecAddress(4, 0x1000))
        self.session = SimpleNamespace(records=[], assert_healthy=lambda: None)
        self.bed = SimpleNamespace(_entered=True, _closed=False, session=self.session,
                                   components=(self.avr, self.player), _member_proofs={},
                                   add_cleanup=self.callbacks.append)
        self.main._testbed = self.candidate._testbed = self.bed
        self.member = SimpleNamespace(main=self.main, candidate=self.candidate, session=self.session,
                                      device_id=self.member_id, group=self.group, boot=self.main_boot,
                                      member_boot=self.member_boot, _created=True, _closed=False,
                                      _initial_system={"boot_id": self.main_boot},
                                      reset_if_offline=lambda: self.events.append("reset_if_offline"))
        self.bed._member_proofs[self.member_id] = self.member
        self.activity = SimpleNamespace(dut=self.main, session=self.session, activity_id="9" * 32, boot=self.main_boot,
                                        _created=True, _closed=False, scan=None,
                                        refresh_scan=lambda scan: self.events.append("refresh"),
                                        _action=self.action)
        self.main.authenticate = lambda: None
        self.main.request = self.request
        self.main.usb_reboot = self.reboot_main
        self.candidate.usb_reboot = self.reboot_member
        self.main.reconnect_address = self.pins.append
        self.main.scan_hdmi = lambda timeout: SimpleNamespace(assert_contains=lambda *all: None,
                                                              assert_contains_only=lambda *all: None)

    def boot(self):
        self.boot_numbers += 1
        return f"{self.boot_numbers:x}" * 32

    def reboot_main(self):
        self.events.append("reboot_main")
        now = time.monotonic_ns()
        name = self.main.name
        # A restart also ends whatever its last boot was about to send.
        self.frames = [row for row in self.frames if row["board"] != name or row["monotonic_ns"] <= now]
        if self.moved_at is None and self.searches_after is not None:
            self.frames.append({"kind": "mdns", "board": self.candidate.name, "searches": True,
                                "monotonic_ns": now + self.searches_after * 1_000_000_000})
        self.main_boot, self.moved_at = self.boot(), now + 14_000_000_000
        self.frames.append(record(name, NONE, OLD, now + 3_000_000_000, self.declines))
        if self.offered == OLD:
            self.frames.append(record(name, OLD, "192.168.7.1", now + 4_000_000_000))
        else:
            self.frames.append(record(name, NONE, self.offered, now + 13_000_000_000))
        if self.announces:
            self.frames.append({"kind": "mdns", "board": name, "searches": False,
                                "monotonic_ns": now + 14_500_000_000})
        self.address = self.offered

    def reboot_member(self):
        self.events.append("reboot_member")
        self.member_reboots += 1
        self.member_boot = self.boot() if self.member_comes_back else None
        self.frames += [{"kind": "dhcp", "board": self.candidate.name, "monotonic_ns": time.monotonic_ns() + 1},
                        record(self.candidate.name, "192.168.7.50", self.member_saved, time.monotonic_ns() + 1)]

    def main_up(self):
        return self.moved_at is None or time.monotonic_ns() >= self.moved_at

    def ready_at(self, address):
        if address != self.address or not self.main_up():
            return None
        return {"device_id": self.main_id, "boot_id": self.main_boot}

    def request(self, path, data=None, **kwargs):
        if data is not None:
            raise AssertionError("An address change must not mutate the shipping UI state")
        if not self.main_up():
            raise ConnectionRefusedError("The main is still booting")
        if path == "/api/config":
            return deepcopy(self.config)
        if path != "/api/system":
            raise AssertionError("Unexpected shipping endpoint: " + path)
        online = self.member_boot is not None and (self.address == OLD or self.member_follows)
        return {"octopus_id": self.main_id, "consortium_id": self.group, "boot_id": self.main_boot, "ready": True,
                "configuration_pending": False, "mode": "coordinator",
                "membership": {"authority_ready": True, "peers": [
                    {"octopus_id": self.member_id, "enrolled": True, "ready": online,
                     "boot_id": self.member_boot if online else None}]}}

    def action(self, kind, *, check_health, pending):
        self.events.append(("action", kind, check_health, pending))
        for frame in self.wire_frames:
            self.session.records.append({**frame, "wire_timestamp_ns": time.monotonic_ns()})

    def names(self):
        return [self.address if self.name_follows else OLD]

    def absence(self, kind=MainAbsence, **options):
        absence = kind(self.member, self.activity, timeout=300, **options)
        absence._ready_at = self.ready_at
        absence._named_addresses = self.names
        absence._own_address = lambda: "192.168.7.2"
        return absence

    def patches(self):
        def watch(*args, **kwargs):
            self.watches.append(FakeWatch(self, *args, **kwargs))
            return self.watches[-1]
        return (patch.object(main_absence, "LanWatch", watch),
                patch.object(main_absence, "neighbour", lambda address: ("wlan0", self.main.identity.mac.upper())))


class MainAbsenceTests(unittest.TestCase):
    def setUp(self):
        use_virtual_time(self)

    def fixture(self, **options):
        fixture = AbsenceFixture(**options)
        for item in fixture.patches():
            item.start()
            self.addCleanup(item.stop)
        return fixture

    def reason(self, absence):
        return [row["reason"] for row in absence.report["checks"] if row["kind"] == "failed"]

    def test_member_that_searches_for_its_silent_main_passes(self):
        f = self.fixture()
        with f.absence() as absence:
            absence.reboot_member(within=60)
            absence.require_search(within=60)
            absence.assert_member_returned(within=60)
        self.assertEqual(self.reason(absence), [])
        # The main restarted often enough never to join Wi-Fi before the search.
        self.assertEqual(f.events.count("reboot_main"), 6)
        searched = next(row for row in absence.report["checks"] if row["kind"] == "member_searched")
        self.assertAlmostEqual(searched["elapsed_ms"], 22_000, delta=200)
        self.assertEqual((f.member.boot, f.activity.boot, f.member.member_boot),
                         (f.main_boot, f.main_boot, f.member_boot))
        self.assertTrue(f.watches[0].closed)

    def test_the_watch_can_only_listen(self):
        f = self.fixture()
        with f.absence() as absence:
            absence.reboot_member(within=60)
        self.assertEqual([(watch.interface, watch.decline) for watch in f.watches], [("wlan0", None)])
        self.assertEqual(f.watches[0].boards, {f.main.name: f.main.identity.mac,
                                               f.candidate.name: f.candidate.identity.mac})

    def test_member_that_never_searches_fails_after_the_main_is_back(self):
        f = self.fixture(searches_after=None)
        absence = f.absence()
        absence.reboot_member(within=60)
        with self.assertRaises(AssertionError) as raised:
            absence.require_search(within=60)
        self.assertNotIsInstance(raised.exception, BenchNetworkError)
        self.assertEqual(self.reason(absence), ["member_never_searched"])
        failed = absence.report["checks"][-1]
        self.assertEqual((failed["member_audible"], failed["main_announced"]), (True, True))
        self.assertEqual(f.member.boot, f.main_boot)
        absence.close()

    def test_a_search_before_the_main_went_away_is_no_evidence(self):
        f = self.fixture(searches_after=None)
        absence = f.absence()
        absence.reboot_member(within=60)
        f.frames.append({"kind": "mdns", "board": f.candidate.name, "searches": True,
                         "monotonic_ns": time.monotonic_ns()})
        with self.assertRaises(AssertionError):
            absence.require_search(within=60)
        absence.close()

    def test_a_search_by_another_board_or_for_another_service_is_no_evidence(self):
        f = self.fixture(searches_after=None)
        absence = f.absence()
        absence.reboot_member(within=60)
        later = time.monotonic_ns() + 10_000_000_000
        f.frames += [{"kind": "mdns", "board": "other", "searches": True, "monotonic_ns": later},
                     {"kind": "mdns", "board": f.candidate.name, "searches": False, "monotonic_ns": later}]
        with self.assertRaises(AssertionError):
            absence.require_search(within=60)
        self.assertEqual(self.reason(absence), ["member_never_searched"])
        absence.close()

    def test_silence_is_a_bench_error_unless_the_pi_hears_both_boards(self):
        for announces, audible in ((False, True), (True, False)):
            with self.subTest(announces=announces, audible=audible):
                f = self.fixture(searches_after=None, announces=announces)
                absence = f.absence()
                absence.reboot_member(within=60)
                if not audible:
                    f.frames = [row for row in f.frames if row["board"] != f.candidate.name]
                with self.assertRaises(BenchNetworkError):
                    absence.require_search(within=60)
                self.assertEqual(self.reason(absence), ["lan_not_heard"])
                absence.close()

    def test_member_that_stays_away_after_the_main_returned_fails(self):
        f = self.fixture()
        absence = f.absence()
        absence.reboot_member(within=60)
        absence.require_search(within=60)
        member_boot, f.member_boot = f.member_boot, None
        with self.assertRaises(AssertionError):
            absence.assert_member_returned(within=60)
        self.assertEqual(self.reason(absence), ["member_not_back"])
        f.member_boot = member_boot
        absence.close()

    def test_a_member_restart_is_not_a_reconnection(self):
        f = self.fixture()
        absence = f.absence()
        absence.reboot_member(within=60)
        absence.require_search(within=60)
        f.member_boot = f.boot()
        with self.assertRaisesRegex(AssertionError, "restarted"):
            absence.assert_member_returned(within=60)
        absence.close()

    def test_cleanup_waits_for_a_member_that_is_still_reconnecting(self):
        f = self.fixture(searches_after=None)
        absence = f.absence()
        absence.reboot_member(within=60)
        with self.assertRaises(AssertionError):
            absence.require_search(within=60)
        member_boot, f.member_boot = f.member_boot, None
        started = time.monotonic()
        absence.close()  # Bounded: its removal can reset an offline member.
        self.assertAlmostEqual(time.monotonic() - started, 60, delta=1)
        self.assertEqual(f.member.member_boot, member_boot)

    def test_member_that_never_boots_again_fails_and_leaves_its_reset_to_removal(self):
        f = self.fixture()
        f.member_comes_back = False
        absence = f.absence()
        with self.assertRaises(AssertionError):
            absence.reboot_member(within=60)
        self.assertEqual(self.reason(absence), ["member_reboot"])
        absence.close()
        self.assertIn("reset_if_offline", f.events)

    def test_interruption_while_the_main_is_away_adopts_its_new_boot(self):
        f = self.fixture()
        absence = f.absence()
        absence.reboot_member(within=60)
        restart = f.main.usb_reboot

        def interrupted():
            restart()
            raise KeyboardInterrupt

        f.main.usb_reboot = interrupted
        with self.assertRaises(KeyboardInterrupt):
            with absence:
                absence.require_search(within=60)
        self.assertTrue(f.watches[0].closed)
        self.assertIs(f.callbacks[0].__self__, absence)
        f.callbacks[0]()
        self.assertEqual((f.member.boot, f.activity.boot), (f.main_boot, f.main_boot))

    def test_another_mac_at_the_mains_address_stops_before_any_reboot(self):
        f = self.fixture()
        absence = f.absence()
        with patch.object(main_absence, "neighbour", lambda address: ("wlan0", "02:00:00:00:00:09")):
            with self.assertRaises(BenchNetworkError):
                absence.reboot_member(within=60)
        self.assertEqual(self.reason(absence), ["main_mac"])
        self.assertEqual((f.watches, f.events), ([], ["reset_if_offline"]))
        absence.close()

    def test_only_a_member_that_owns_all_of_the_equipment_is_accepted(self):
        f = self.fixture()
        f.bed.components = (*f.bed.components, AvrComponent(f.main.tentacle(0).front, "Other"))
        with self.assertRaises(ValueError):
            f.absence()


if __name__ == "__main__":
    unittest.main()
