"""Two paired remotes: shared keys, per-remote link loss and one input gate."""

from contextlib import contextmanager
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
import sys
import threading
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import AvrComponent, CecSession, DUT, Frame, PlaybackComponent, PowerState, TvComponent
from amity_harness.activity import ActivityAction
from amity_harness.ble_activity_input import BLEActivityEvidence
from amity_harness.ble_input import BLEInputEvidence
from amity_harness.keys import Key
from unit_tests.test_ble_input import KeyWire
from unit_tests.virtual_time import use_virtual_time


USAGES = {0x28: Key.SELECT, 0x52: Key.UP, 0x51: Key.DOWN, 0x50: Key.LEFT, 0x4F: Key.RIGHT}
SHORTCUTS = {0x3A: 0, 0x3B: 1, 0x3C: 2, 0x3D: 3}


class Main:
    """The main's input policy for two remotes, transmitting on the fixture's wires.

    A logical key is pressed while any remote holds it, unsuppressed and
    admitted through the gate; its recipient is released once it has no
    pressed key. Held keys repeat. Faults model plausible regressions.
    """

    def __init__(self, f, fault=None):
        self.f, self.fault = f, fault
        self.lock = threading.RLock()
        self.held = {0: {}, 1: {}}
        self.shortcuts = {0: set(), 1: set()}
        self.pressed = []
        self.gate = self.setup = False
        self.fallback_at = None
        self.selector = None
        self.stop = threading.Event()
        self.repeater = threading.Thread(target=self._repeat)
        self.repeater.start()

    def close(self):
        self.stop.set()
        self.repeater.join()

    def emit(self, target, opcode, operands=b""):
        destination = 15 if opcode == 0x86 else target.address.logical
        frame = Frame(self.f.scan.initiators[target.gpio], destination, opcode, operands,
                      timestamp_ns=time.monotonic_ns())
        for component in self.f.components:
            if component.gpio == target.gpio:
                component.receive(frame, transport="wire")

    def recipient(self, key):
        return self.f.avr if key in (Key.VOLUME_UP, Key.VOLUME_DOWN, Key.MUTE) else self.f.source

    def _repeat(self):
        while not self.stop.wait(.003):
            with self.lock:
                self._expire()
                for key in self.pressed:
                    self.emit(self.recipient(key), 0x44, bytes([key]))

    def _expire(self):
        if self.gate and self.fallback_at is not None and time.monotonic_ns() >= self.fallback_at:
            self.gate, self.fallback_at = False, None
            if self.fault == "replay_after_fallback":
                # Regression: the swallowed hold transmits once more.
                self.emit(self.f.source, 0x44, bytes([Key.DOWN]))
                self.emit(self.f.source, 0x45)

    def reconcile(self, *, setup_started=False):
        if self.fault == "late_cancel" and self.setup and not setup_started:
            return  # Regression: old holds end only once setup transmits.
        active = [key for held in self.held.values() for key, entry in held.items()
                  if not entry["suppressed"] and not entry["blocked"]]
        for key in [key for key in self.pressed if key not in active]:
            self.pressed.remove(key)
            target = self.recipient(key)
            if not any(self.recipient(other) is target for other in self.pressed):
                self.emit(target, 0x45)
        for key in active:
            if key not in self.pressed:
                self.pressed.append(key)
                self.emit(self.recipient(key), 0x44, bytes([key]))

    def report(self, remote, keyboard, consumer):
        with self.lock:
            self._expire()
            keys = {USAGES[usage] for usage in keyboard if usage in USAGES}
            if consumer == 0xE9:
                keys.add(Key.VOLUME_UP)
            held = self.held[remote]
            for key in [key for key in held if key not in keys]:
                del held[key]
                if self.fault == "unshared" and key in self.pressed:
                    # Regression: one remote's release ends the shared key.
                    self.pressed.remove(key)
                    self.emit(self.recipient(key), 0x45)
            for key in keys:
                if key not in held:
                    held[key] = {"suppressed": self.setup, "blocked": self.gate}
            shortcuts = {SHORTCUTS[usage] for usage in keyboard if usage in SHORTCUTS}
            for target in self.shortcuts[remote] - shortcuts:
                self._select(remote, target)
            self.shortcuts[remote] = shortcuts
            if self.gate and not self.setup and not any(self.held.values()):
                self.gate, self.fallback_at = False, None
            self.reconcile()

    def single_press(self, key):
        """A home app's press and release: part of the hold while a button holds the key."""
        with self.lock:
            if key not in self.pressed:
                self.emit(self.recipient(key), 0x44, bytes([key]))
                self.emit(self.recipient(key), 0x45)
            elif self.fault == "single_press_ends_hold":
                self.pressed.remove(key)
                self.emit(self.recipient(key), 0x45)
            elif self.fault == "single_press_stops_repeat":
                self.pressed.remove(key)
        return 0

    def disconnect(self, remote):
        with self.lock:
            for number in ((0, 1) if self.fault == "global_cancel" else (remote,)):
                self.held[number].clear()
                self.shortcuts[number].clear()
            self.reconcile()

    def _select(self, remote, target):
        for held in self.held.values():
            for entry in held.values():
                entry["suppressed"] = True
        self.gate, self.setup, self.selector = True, True, remote
        self.reconcile()
        self.f.state["activity_settling"] = True
        timer = threading.Timer(.02, self._setup, args=(target,))
        self.f.timers.append(timer)
        timer.start()

    def _setup(self, target):
        with self.lock:
            source = self.f.sources[target]
            self.f.source = source
            self.emit(source, 0x44, b"\x6d")
            self.emit(source, 0x45)
            if self.fault == "late_cancel":
                self.reconcile(setup_started=True)
            self.emit(self.f.avr, 0x86, source.address.physical.to_bytes(2, "big"))
            self.setup = False
            self.f.state.update(current_activity=target, activity_settling=False)
            # Regression per_remote_gate: only the selecting remote's buttons count.
            considered = ([self.held[self.selector]] if self.fault == "per_remote_gate"
                          else list(self.held.values()))
            if any(considered):
                self.fallback_at = time.monotonic_ns() + 1_000_000_000
            else:
                self.gate = False


class Remote:
    """One paired test keyboard driving the simulated main."""

    def __init__(self, f, number):
        self.f, self.number = f, number
        self.disconnected = False
        self.commands = []

    def assert_paired(self):
        if self.disconnected:
            raise AssertionError("Keyboard disconnected")
        return self

    def _action(self, kind):
        f = self.f
        return ActivityAction(f.main, f.session, time.monotonic_ns(), f.scan._boot, dict(f.scan.initiators),
                              kind, "d" * 32, None, state=deepcopy(f.state), scan=f.scan, testbed=f.bed,
                              owner_boots=dict(f.scan.owner_boots), owner_duts=dict(f.scan.owner_duts))

    def report(self, *, keyboard=(), consumer=0):
        if self.disconnected:
            raise RuntimeError("The disconnected keyboard cannot send input")
        self.commands.append((tuple(keyboard), consumer))
        action = self._action("ble_report")
        self.f.firmware.report(self.number, tuple(keyboard), consumer)
        return action

    def all_up(self):
        return self.report()

    @contextmanager
    def reports(self):
        try:
            yield self
        finally:
            if not self.disconnected:
                self.all_up()

    def disconnect(self):
        action = self._action("ble_disconnect")
        self.disconnected = True
        self.f.firmware.disconnect(self.number)
        action.operation = {"connected": False, "disconnected_monotonic_ns": time.monotonic_ns()}
        return action

    def assert_disconnected(self):
        if not self.disconnected:
            raise AssertionError("The UI did not confirm BLE link loss")


class TwoRemoteEvidenceTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    @contextmanager
    def fixture(self, *, fault=None, current=0):
        main = DUT("amity-dut")
        connection = main.tentacle(0)
        tv = TvComponent(connection.front, "Two TV")
        avr = AvrComponent(connection.back, "Two AVR")
        player = PlaybackComponent(avr, "Two Player", port=1)
        next_player = PlaybackComponent(avr, "Two Next", port=2, address_type="tuner")
        components = (tv, avr, player, next_player)
        with CecSession(components, backend_factory=KeyWire) as session:
            main._runtime = SimpleNamespace(cec_timeout=.05, timeout=2)
            bed = SimpleNamespace(session=session, _entered=True, _closed=False, duts=(main,))
            main._testbed = bed
            boot = "b" * 32
            scan = SimpleNamespace(dut=main, _session=session, _testbed=bed, expected=components, _boot=boot,
                                   owner_boots={main.identity.device_id: boot},
                                   owner_duts={main.identity.device_id: main},
                                   initiators={tv.gpio: 4, avr.gpio: 0},
                                   validate_owners=lambda components, **kwargs: None)
            main.last_scan = scan
            state = {"expected_boot_id": boot, "current_activity": current, "activity_settling": False,
                     "activity_error": "", "expected_config_revision": "1", "expected_presentation_revision": "1"}
            main.get_system = lambda: {}
            main.get_state = lambda: deepcopy(state)
            main.get_configuration = lambda: {"activities": [{"activity_id": "1" * 32}, {"activity_id": "2" * 32}]}

            def request(path, *args, **kwargs):
                self.assertEqual(path, "/api/activity-editor/status")
                return {name: deepcopy(state[name]) for name in
                        ("current_activity", "activity_settling", "activity_error")}

            main.request = request
            for component in components:
                session._wire_idle_since_ns[component.gpio] = time.monotonic_ns() + 10**12
            f = SimpleNamespace(main=main, tv=tv, avr=avr, player=player, next_player=next_player,
                                components=components, session=session, bed=bed, scan=scan, state=state,
                                sources=(player, next_player), source=(player, next_player)[current], timers=[])
            f.activity = SimpleNamespace(activity_id="2" * 32, timeout=2, _needs_standby=False,
                                         _last_start_request="previous", _last_start_terminal=True)
            f.firmware = Main(f, fault)
            f.first, f.second = Remote(f, 0), Remote(f, 1)
            try:
                yield f
            finally:
                f.firmware.close()
                for timer in f.timers:
                    timer.join()

    def test_cross_remote_overlap_shared_key_and_link_loss_isolation(self):
        with self.fixture() as f:
            with BLEInputEvidence(f.main, f.scan) as evidence:
                evidence.assert_overlapping_buttons(f.first, volume=f.avr, navigation=f.player,
                                                    navigation_keyboard=f.second)
                evidence.assert_shared_key(f.first, f.second, f.player)
                evidence.assert_disconnect_isolation(f.first, f.second, volume=f.avr, navigation=f.player)
            checks = f.bed.control_observations[-1]["checks"]
            self.assertEqual([check["kind"] for check in checks],
                             ["overlapping_remotes", "shared_key", "disconnect_isolation"])
            self.assertTrue(all(check["passed"] for check in checks))
            self.assertIn(((0x4F,), 0), f.second.commands)
            self.assertNotIn(((0x4F,), 0xE9), f.first.commands)
            self.assertGreater(checks[1]["continuing_press_wire_timestamp_ns"], checks[1]["first_up_monotonic_ns"])
            self.assertGreater(checks[2]["kept_continuing_press_wire_timestamp_ns"],
                               checks[2]["lost_release_wire_timestamp_ns"])
            self.assertTrue(f.first.disconnected)
            self.assertFalse(f.second.disconnected)
            self.assertEqual(f.second.commands[-1], ((), 0))
            self.assertIsNone(f.avr.pressed_key)
            self.assertIsNone(f.player.pressed_key)

    def test_one_remotes_release_cannot_end_a_key_the_other_holds(self):
        with self.fixture(fault="unshared") as f:
            with self.assertRaisesRegex(AssertionError, "other remote still held|one final CEC release"):
                with BLEInputEvidence(f.main, f.scan) as evidence:
                    evidence.assert_shared_key(f.first, f.second, f.player)
            self.assertEqual(f.first.commands[-1], ((), 0))
            self.assertEqual(f.second.commands[-1], ((), 0))

    def test_single_presses_of_a_held_key_leave_the_hold_to_its_own_button(self):
        with self.fixture() as f:
            presses = {name: lambda: f.firmware.single_press(Key.VOLUME_UP) for name in ("HomeKit", "Matter")}
            with BLEInputEvidence(f.main, f.scan) as evidence:
                evidence.assert_hold_outlasts_presses(f.first, f.avr, key=Key.VOLUME_UP, consumer_usage=0xE9,
                                                      presses=presses)
            check, = f.bed.control_observations[-1]["checks"]
            self.assertTrue(check["passed"])
            self.assertEqual([row["client"] for row in check["single_presses"]], ["HomeKit", "Matter"])
            self.assertLess(check["single_presses"][-1]["continuing_press_wire_timestamp_ns"],
                            check["release_wire_timestamp_ns"])
        for fault, error, message in (
                ("single_press_ends_hold", AssertionError, "from HomeKit ended a button that is still held"),
                ("single_press_stops_repeat", TimeoutError, "No fresh physical BLE key press")):
            with self.subTest(fault=fault), self.fixture(fault=fault) as f, self.assertRaisesRegex(error, message):
                with BLEInputEvidence(f.main, f.scan) as evidence:
                    evidence.assert_hold_outlasts_presses(
                        f.first, f.player, key=Key.RIGHT, keyboard_usage=0x4F,
                        presses={"HomeKit": lambda: f.firmware.single_press(Key.RIGHT)})
        with self.fixture() as f, self.assertRaisesRegex(AssertionError, "Matter rejected"):
            with BLEInputEvidence(f.main, f.scan) as evidence:
                evidence.assert_hold_outlasts_presses(f.first, f.player, key=Key.RIGHT, keyboard_usage=0x4F,
                                                      presses={"Matter": lambda: 1})

    def test_one_remotes_link_loss_cannot_end_the_other_remotes_hold(self):
        with self.fixture(fault="global_cancel") as f:
            with self.assertRaises((AssertionError, TimeoutError)):
                with BLEInputEvidence(f.main, f.scan) as evidence:
                    evidence.assert_disconnect_isolation(f.first, f.second, volume=f.avr, navigation=f.player)
            self.assertEqual(f.second.commands[-1], ((), 0))

    def test_cross_remote_checks_need_two_distinct_remotes(self):
        with self.fixture() as f:
            with BLEInputEvidence(f.main, f.scan) as evidence:
                with self.assertRaises(ValueError):
                    evidence.assert_shared_key(f.first, f.first, f.player)
                with self.assertRaises(ValueError):
                    evidence.assert_disconnect_isolation(f.first, f.first, volume=f.avr, navigation=f.player)
                with self.assertRaises(ValueError):
                    evidence.assert_overlapping_buttons(f.first, volume=f.avr, navigation=f.player,
                                                        navigation_keyboard=f.first)
                evidence.assert_tap(f.second, f.player)

    def test_reselection_gate_waits_for_the_other_remotes_held_button(self):
        with self.fixture(current=1) as f:
            with BLEActivityEvidence(f.main, f.scan) as evidence:
                evidence.assert_gate_waits_for_every_remote(f.first, f.second, source=f.next_player,
                                                            routing=f.avr, activity=f.activity)
            check = f.bed.control_observations[-1]["checks"][-1]
            self.assertEqual(check["kind"], "activity_gate_other_remote")
            self.assertTrue(check["passed"])
            self.assertLess(check["old_release_wire_timestamp_ns"], check["power_on_wire_timestamp_ns"])
            self.assertLess(check["probe_up_monotonic_ns"], check["fallback_lower_bound_monotonic_ns"])
            self.assertGreater(check["fresh_press_wire_timestamp_ns"], check["fallback_observation_end_monotonic_ns"])
            self.assertEqual(f.second.commands, [((0x51,), 0), ((), 0), ((), 0)])
            self.assertIn(((0x50,), 0), f.first.commands)
            self.assertTrue(f.activity._last_start_terminal)
            self.assertIsNone(f.next_player.pressed_key)

    def test_reselection_gate_faults_are_reported(self):
        for fault, message in (("per_remote_gate", "crossed the reselection"),
                               ("replay_after_fallback", "crossed the reselection"),
                               ("late_cancel", "before setup")):
            with self.subTest(fault=fault), self.fixture(current=1, fault=fault) as f:
                with self.assertRaisesRegex(AssertionError, message):
                    with BLEActivityEvidence(f.main, f.scan) as evidence:
                        evidence.assert_gate_waits_for_every_remote(f.first, f.second, source=f.next_player,
                                                                    routing=f.avr, activity=f.activity)
                self.assertEqual(f.first.commands[-1], ((), 0))
                self.assertEqual(f.second.commands[-1], ((), 0))

    def test_reselection_gate_needs_the_current_activity_and_two_remotes(self):
        with self.fixture(current=0) as f:
            with BLEActivityEvidence(f.main, f.scan) as evidence:
                with self.assertRaisesRegex(AssertionError, "reselects the current activity"):
                    evidence.assert_gate_waits_for_every_remote(f.first, f.second, source=f.next_player,
                                                                routing=f.avr, activity=f.activity)
                with self.assertRaises(ValueError):
                    evidence.assert_gate_waits_for_every_remote(f.first, f.first, source=f.next_player,
                                                                routing=f.avr, activity=f.activity)
                evidence.assert_tap(f.first, f.player)


if __name__ == "__main__":
    unittest.main()
