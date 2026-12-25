"""A real BLE keyboard fixture paired through Amity's existing remote UI.

The Pi owns keyboard reports, fixture control, authentication and pair/unpair
operations through the shipping UI. Like the UI, pairing is untargeted: Amity
selects the first nearby supported remote, so the Pi keyboard must be the only
unpaired one advertising near the main. A test can pair one keyboard per Pi
Bluetooth adapter; each pairs while the others are already paired.
"""

from contextlib import contextmanager
from copy import deepcopy
import json
import logging
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
import threading
import time
from uuid import uuid4

from .activity import ActivityAction
from .ble_keyboard_worker import LINK_DROP_TIMEOUT, MAX_LINK_DROPS, MAX_POINTER_STEPS, _battery_level, _layout
from .dut import AmityHTTPError, _positive_seconds
from .keys import Key, _prepare_key
from .trace import event


# A DUT reports a new BLE link only after exchanging features and then its
# version with the peer, at least one 30 ms connection interval each. A drop
# sent within this bound of the connection provably lands before that report;
# later drops may too, but prove nothing.
MAX_LINK_DROP_REACTION_NS = 20_000_000

# A woken remote advertises at the fast HID rate, and a paired main listens for
# it continuously; the rest is encryption, discovery and UI polling.
RECONNECT_SECONDS = 30

# A main begins a search it was asked for as soon as it has nothing else to do
# for its remotes. The rest is the setup of a reconnected one.
NO_SEARCH_SECONDS = 5

# Keyboard usages the shipping remote translation maps to CEC keys
# (components/ble_remote/atomic_remote.cpp). Power selects Standby instead of
# sending a key; the remote has no Play, Pause, Stop or Play/Pause button.
REMOTE_USAGES = {Key.SELECT: 0x28, Key.UP: 0x52, Key.DOWN: 0x51, Key.LEFT: 0x50, Key.RIGHT: 0x4F,
                 0x09: 0x4A, 0x0D: 0x29, Key.POWER: 0x66, Key.VOLUME_UP: 0x80,
                 Key.VOLUME_DOWN: 0x81, Key.MUTE: 0x7F}


class KeyboardConflict(RuntimeError):
    """Pairing changed or an existing remote would need to be replaced."""


class PairingFailed(RuntimeError):
    """The DUT ended its pairing search without a bond; last_error says why."""

    def __init__(self, message, last_error):
        super().__init__(message)
        self.last_error = last_error


def _identifier(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{32}", value) is not None


def _generation(value):
    return isinstance(value, str) and value.isascii() and value.isdecimal()


def _keyboard_slots(value):
    if type(value) is not int or value not in (6, 10):
        raise ValueError("Choose six or ten keyboard slots")
    return value


def _reports(keyboard, consumer, keyboard_slots=6):
    _keyboard_slots(keyboard_slots)
    keyboard = tuple(keyboard)
    if (any(type(value) is not int or not 4 <= value <= 0xe7 for value in keyboard)
            or len(set(keyboard)) != len(keyboard)
            or sum(value < 0xe0 for value in keyboard) > keyboard_slots
            or type(consumer) is not int or not 0 <= consumer <= 65535):
        raise ValueError("Use at most " + str(keyboard_slots) + " ordinary keyboard usages, eight modifiers and one 16-bit consumer usage")
    return sorted(keyboard), consumer


class _RemoteAdministration:
    """One main's test keyboards and the remote generation they last confirmed.

    Every Pair or Unpair advances the main's single remote generation, so the
    keyboards of one test share their expectation of it. Each boot of the main
    counts its generations from the start.
    """

    def __init__(self):
        self.keyboards = []
        self.boot = self.generation = None


def _administration(bed, dut):
    if not hasattr(bed, "ble_remote_administration"):
        bed.ble_remote_administration = {}
    return bed.ble_remote_administration.setdefault(dut.identity.device_id, _RemoteAdministration())


class LocalKeyboard:
    """Bounded JSON IPC to the Pi's short-lived D-Bus keyboard worker."""

    def __init__(self, *, python=sys.executable, timeout=20, keyboard_slots=6, battery_level=None, layout=None):
        if not isinstance(python, str) or not python or "\x00" in python:
            raise ValueError("Choose the keyboard worker's Python executable")
        _positive_seconds(timeout, "Keyboard IPC timeout")
        self.python, self.timeout = python, timeout
        self.keyboard_slots = _keyboard_slots(keyboard_slots)
        self.battery_level = _battery_level(battery_level)
        self.layout = _layout(layout)
        self._process = self._stderr = None
        self._sequence = 0
        self._buffer = bytearray()
        self._lock = threading.Lock()

    def _command(self):
        battery = [] if self.battery_level is None else ["--battery-level", str(self.battery_level)]
        layout = [] if self.layout is None else ["--layout", self.layout]
        return [self.python, "-u", "-m", "amity_harness.ble_keyboard_worker",
                "--keyboard-slots", str(self.keyboard_slots), *battery, *layout]

    def _environment(self):
        return {**os.environ, "PYTHONPATH": str(Path(__file__).resolve().parents[1])}

    @staticmethod
    def _remaining(deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("BLE keyboard worker deadline expired")
        return remaining

    def _rpc(self, operation, arguments=None, *, timeout=None):
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        if not self._lock.acquire(timeout=self._remaining(deadline)):
            raise TimeoutError("BLE keyboard worker is busy")
        try:
            if self._process is None:
                raise RuntimeError("BLE keyboard worker is not open")
            self._sequence += 1
            request = {"id": self._sequence, "operation": operation, "arguments": arguments or {}}
            data = memoryview((json.dumps(request, separators=(",", ":")) + "\n").encode())
            while data:
                _, ready, _ = select.select([], [self._process.stdin], [], self._remaining(deadline))
                if ready:
                    data = data[os.write(self._process.stdin.fileno(), data):]
            while b"\n" not in self._buffer:
                ready, _, _ = select.select([self._process.stdout], [], [], self._remaining(deadline))
                if ready:
                    chunk = os.read(self._process.stdout.fileno(), 65536)
                    if not chunk:
                        raise RuntimeError("BLE keyboard worker ended unexpectedly")
                    self._buffer.extend(chunk)
                    if len(self._buffer) > 65536:
                        raise RuntimeError("BLE keyboard worker exceeded its reply bound")
            line, _, rest = self._buffer.partition(b"\n")
            self._buffer = bytearray(rest)
            reply = json.loads(line)
            if (not isinstance(reply, dict) or reply.get("id") != self._sequence
                    or type(reply.get("ok")) is not bool):
                raise RuntimeError("BLE keyboard worker returned an invalid reply identity")
            if reply["ok"] is not True:
                # The worker reports "Type: message"; keep only the exception
                # type, never arbitrary message text.
                error = reply.get("error")
                kind = re.match(r"([A-Za-z_][A-Za-z0-9_.]{0,127})(?::|$)", error) if isinstance(error, str) else None
                detail = " (" + kind[1] + ")" if kind else ""
                raise RuntimeError("BLE keyboard worker rejected " + operation + detail)
            if not isinstance(reply.get("result"), dict):
                raise RuntimeError("BLE keyboard worker returned an invalid result")
            return reply["result"]
        finally:
            self._lock.release()

    def open(self):
        if self._process is not None:
            raise RuntimeError("The BLE keyboard worker is already open")
        self._stderr = tempfile.TemporaryFile()
        try:
            self._process = subprocess.Popen(self._command(), stdin=subprocess.PIPE,
                                             stdout=subprocess.PIPE, stderr=self._stderr,
                                             env=self._environment(), bufsize=0)
            os.set_blocking(self._process.stdin.fileno(), False)
            os.set_blocking(self._process.stdout.fileno(), False)
            result = self._rpc("open", {"protocol_version": 1})
            if (result.get("protocol_version") != 1 or result.get("type") != 0
                    or not isinstance(result.get("name"), str) or not result["name"]
                    or not isinstance(result.get("address"), str)
                    or re.fullmatch(r"[0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5}", result["address"]) is None
                    or result.get("keyboard_slots", 6) != self.keyboard_slots
                    or result.get("battery_level") != self.battery_level
                    or result.get("layout") != self.layout):
                raise RuntimeError("BLE keyboard worker has no valid advertised identity")
            return result
        except BaseException:
            self._shutdown()
            raise

    def status(self):
        return self._rpc("status")

    def report(self, *, keyboard=(), consumer=0):
        keyboard, consumer = _reports(keyboard, consumer, self.keyboard_slots)
        return self._rpc("report", {"keyboard": keyboard, "consumer": consumer})

    def disconnect(self):
        return self._rpc("disconnect")

    def advertise(self):
        return self._rpc("advertise")

    def set_battery(self, level):
        return self._rpc("battery", {"level": level})

    def hold_battery(self):
        return self._rpc("hold_battery")

    def battery_waiting(self):
        return self._rpc("battery_waiting")

    def release_battery(self):
        return self._rpc("release_battery")

    def move_pointer(self, steps):
        # Two reports a step, 20 ms each; the reply follows the last.
        return self._rpc("move_pointer", {"steps": steps}, timeout=self.timeout + steps * .1)

    def forget_peer(self):
        return self._rpc("forget_peer")

    def forget_key(self, *, withhold):
        return self._rpc("forget_key", {"withhold": withhold})

    def restore_key(self):
        return self._rpc("restore_key")

    def return_without_key(self, usage):
        return self._rpc("return_without_key", {"usage": usage})

    def without_key(self):
        return self._rpc("without_key")

    def stop_without_key(self):
        return self._rpc("stop_without_key")

    def drop_links(self, count):
        # Each drop waits for the DUT's next link; the reply follows the last.
        return self._rpc("drop_links", {"count": count},
                         timeout=self.timeout + count * (LINK_DROP_TIMEOUT + 5))

    def _shutdown(self):
        process, self._process = self._process, None
        if process is not None:
            for stream in (process.stdin, process.stdout):
                if stream is not None:
                    stream.close()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=3)
        if self._stderr is not None:
            self._stderr.close()
            self._stderr = None
        self._buffer.clear()

    def close(self):
        if self._process is None:
            return
        try:
            self._rpc("close")
        finally:
            self._shutdown()


class PairedKeyboard:
    """Own a new test keyboard bond, never replacing an existing remote.

    Remotes the main already lists must be this test's other keyboards.
    """

    _cleanup_priority = 1
    _cleanup_retryable = True

    def __init__(self, dut, *, timeout=None, keyboard_slots=6, battery_level=None, layout=None):
        bed = getattr(dut, "_testbed", None)
        if (bed is None or not bed._entered or bed._closed or bed.session is None
                or not any(owner is dut for owner in bed.duts)
                or any(owner is dut for owner in (*bed.members, *bed.control_only))):
            raise RuntimeError("Pair the keyboard on an original main inside its active TestBed")
        self.dut, self.bed, self.session = dut, bed, bed.session
        self.keyboard_slots = _keyboard_slots(keyboard_slots)
        # None serves no Battery Service, so the main knows no battery level.
        self.battery_level = _battery_level(battery_level)
        # How the keyboard describes its reports; see LAYOUTS in the worker.
        self.layout = _layout(layout)
        self.timeout = dut._runtime.timeout if timeout is None else timeout
        _positive_seconds(self.timeout, "BLE keyboard pairing timeout")
        self.worker = None
        self.boot = self.group = self.identity = None
        self._created = self._closed = self._started = self._disconnected = False
        self._pair_pending = self._unpair_pending = None
        self._pair_generation = None
        self._restarting = self._restarted = False
        # Back on the air after forgetting its key; see lost_remote.py.
        self._without_key = False
        self._record = {"kind": "ble_keyboard", "device_id": dut.identity.device_id, "checks": []}
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self._record)
        self._administration = _administration(bed, dut)
        self._administration.keyboards.append(self)
        bed.add_cleanup(self.close)

    def _note(self, phase, **values):
        record = {"phase": phase, **values}
        self._record["checks"].append(record)
        del self._record["checks"][:-256]
        event("ble_keyboard." + phase, dut=self.dut.name, **values)
        return record

    @staticmethod
    def _remaining(deadline):
        return LocalKeyboard._remaining(deadline)

    def _pause(self, deadline):
        time.sleep(min(.1, self._remaining(deadline)))

    def _request(self, path, data=None, *, deadline):
        return self.dut.request(path, data, timeout=min(15, self._remaining(deadline)))

    def _system(self, *, check_health=True, _system=None):
        if (self.dut._testbed is not self.bed or self.bed._closed or not self.bed._entered
                or self.bed.session is not self.session):
            raise KeyboardConflict("The keyboard TestBed or CEC session changed")
        if check_health:
            self.session.assert_healthy()
        system = self.dut.get_system() if _system is None else _system
        membership = system.get("membership", {})
        if (system.get("octopus_id") != self.dut.identity.device_id
                or system.get("mode") != "coordinator" or membership.get("coordinator") is not True
                or membership.get("authority_ready") is not True or membership.get("member") is not False
                or not _identifier(system.get("boot_id")) or not _identifier(system.get("consortium_id"))):
            raise KeyboardConflict("The keyboard requires the proven original main's authority")
        if self.boot is not None and (system["boot_id"] != self.boot or system["consortium_id"] != self.group):
            if not self._restarting or system["consortium_id"] != self.group:
                raise KeyboardConflict("The original main restarted or changed identity")
            self.boot, self._restarting, self._restarted = system["boot_id"], False, True
            self._administration.boot = self.boot
            self._note("main_restarted", main_boot=self.boot)
        return system

    def _status(self, deadline, *, check_health=True, _system=None):
        self._system(check_health=check_health, _system=_system)
        state = self._request("/api/remotes", deadline=deadline)
        remotes = state.get("remotes") if isinstance(state, dict) else None
        if (not isinstance(state, dict) or state.get("boot_id") != self.boot
                or not _generation(state.get("remote_generation"))
                or any(type(state.get(name)) is not bool for name in ("ready", "connecting", "pairing", "scanning"))
                or not isinstance(remotes, list)
                or any(not isinstance(remote, dict) or not isinstance(remote.get("address"), str)
                       or any(type(remote.get(name)) is not bool for name in ("connected", "connecting", "unpairing"))
                       for remote in remotes)):
            raise KeyboardConflict("The remote UI returned invalid boot or pairing state")
        if self._restarted:
            # Each boot counts its remote generations from the start.
            self._administration.generation, self._restarted = state["remote_generation"], False
        return state

    def _keyboard_remote(self, state):
        """This keyboard's entry among the DUT's paired remotes, found by its address."""
        if self.identity is None:
            return None
        address = self.identity["address"].upper()
        return next((remote for remote in state["remotes"] if remote["address"].upper() == address), None)

    def _siblings(self):
        """This test's other keyboards on the same main that own or may own a bond."""
        return [keyboard for keyboard in self._administration.keyboards
                if keyboard is not self and keyboard.identity is not None
                and (keyboard._created or keyboard._pair_pending is not None
                     or keyboard._unpair_pending is not None)]

    def _foreign(self, state):
        """Paired remotes that are neither this keyboard nor another of this test's."""
        owned = {keyboard.identity["address"].upper() for keyboard in self._siblings()}
        mine = self._keyboard_remote(state)
        return [remote for remote in state["remotes"]
                if remote is not mine and remote["address"].upper() not in owned]

    def _expected_generation(self, state):
        """Reject administration by anything but this test's keyboards."""
        expected = self._administration.generation
        if expected is not None and state["remote_generation"] != expected:
            raise KeyboardConflict("Remote administration changed outside this test's keyboards")
        if any(keyboard._pair_pending is not None or keyboard._unpair_pending is not None
               for keyboard in self._siblings()):
            raise KeyboardConflict("Another test keyboard is still pairing or unpairing")

    def _post(self, operation, state, deadline):
        request_id = uuid4().hex
        # The UI's exact approval; Pair names no remote, Unpair names this keyboard.
        payload = {"request_id": request_id, "expected_boot_id": self.boot,
                   "expected_remote_generation": state["remote_generation"]}
        if operation == "unpair":
            payload["address"] = self._keyboard_remote(state)["address"]
        pending = {"request_id": request_id, "generation": str(int(state["remote_generation"]) + 1)}
        if operation == "pair":
            self._pair_pending = pending
        else:
            self._unpair_pending = pending
        self._note(operation + "_submit", request_id=request_id,
                   remote_generation=state["remote_generation"], main_boot=self.boot)
        try:
            response = self._request("/api/remotes/" + operation, payload, deadline=deadline)
        except AmityHTTPError as error:
            if error.status < 500:
                if operation == "pair":
                    self._pair_pending = None
                else:
                    self._unpair_pending = None
            raise
        if (not isinstance(response, dict) or response.get("saved") is not True
                or response.get("admitted") is not True or response.get("remote_generation") != pending["generation"]):
            raise KeyboardConflict("The remote operation was not confirmed admitted on its reviewed generation")
        pending["admitted"] = True
        self._administration.generation = pending["generation"]
        return pending

    def _paired_link(self, status, *, require_ready=True):
        if self.worker is None:
            raise KeyboardConflict("The keyboard worker ended before ownership could be verified")
        worker = self.worker.status()
        if any(type(worker.get(name)) is not bool for name in ("ready", "connected", "bonded", "peer_owned")):
            raise KeyboardConflict("The keyboard worker returned invalid connection proof")
        remote = self._keyboard_remote(status)
        connected = remote is not None and remote["connected"] and worker["connected"] and worker["bonded"]
        if connected and not worker["peer_owned"]:
            raise KeyboardConflict("The Pi Bluetooth bond is not fixture-owned")
        return connected and (worker["ready"] or not require_ready)

    def _ready(self, status):
        return self._paired_link(status)

    def _finish_pair(self, deadline, *, check_health=True, for_cleanup=False):
        pending = self._pair_pending
        too_far = other_remote = False
        try:
            while True:
                state = self._status(deadline, check_health=check_health)
                if state["remote_generation"] != pending["generation"]:
                    raise KeyboardConflict("Remote administration changed while pairing the keyboard")
                too_far = too_far or state.get("too_far") is True
                error = state.get("last_error")
                if (type(error) is int and error != 0 and self._keyboard_remote(state) is None
                        and not self._foreign(state) and not any(state[name] for name in ("connecting", "pairing"))):
                    self._pair_pending = None
                    self._note("pair_failed", main_boot=self.boot, remote_generation=pending["generation"],
                               last_error=error, bonded=False, connected=False, too_far=too_far)
                    raise PairingFailed("The DUT reported a failed pairing (error " + str(error) + ")"
                                        + (": the keyboard was below its pairing signal strength" if too_far else ""),
                                        error)
                if self._paired_link(state, require_ready=not for_cleanup):
                    self._created = True
                    self._pair_generation = self._administration.generation = pending["generation"]
                    self._pair_pending = None
                    self._note("pair_owned_for_cleanup" if for_cleanup else "paired",
                               main_boot=self.boot, remote_generation=self._pair_generation,
                               address=self.identity["address"], adapter=self.identity.get("adapter"),
                               connected=True, bonded=True)
                    return
                other_remote = bool(self._foreign(state))
                self._pause(deadline)
        except TimeoutError as error:
            if other_remote:
                # Untargeted pairing took another nearby remote. It is not
                # this fixture's bond, so cleanup never removes it.
                raise KeyboardConflict("The DUT paired a nearby remote other than the test keyboard") from error
            raise

    def open(self, *, _deadline=None):
        """Register one owned keyboard advertisement without pairing it."""
        if self._started or self._closed:
            raise RuntimeError("The BLE keyboard context cannot be reused")
        self._started = True
        deadline = time.monotonic() + self.timeout if _deadline is None else _deadline
        system = self._system()
        self.boot, self.group = system["boot_id"], system["consortium_id"]
        self._record["main_boot"] = self.boot
        if self._administration.boot != self.boot and not self._siblings():
            # The test restarted the main, by an upgrade for example, after its
            # earlier keyboards were unpaired.
            self._administration.boot, self._administration.generation = self.boot, None
        state = self._status(deadline)
        self._expected_generation(state)
        if self._foreign(state):
            raise KeyboardConflict("An existing remote is paired. This test never replaces its bond")
        if not state["ready"] or any(state[name] for name in ("pairing", "connecting", "scanning")):
            raise KeyboardConflict("Remote administration must be idle before pairing the test keyboard")
        factory = self.dut._runtime.keyboard_factory or LocalKeyboard
        options = {name: value for name, value, default in (("keyboard_slots", self.keyboard_slots, 6),
                                                            ("battery_level", self.battery_level, None),
                                                            ("layout", self.layout, None))
                   if value != default}
        self.worker = factory(**options)
        self.identity = self.worker.open()
        if self.identity.get("keyboard_slots", 6) != self.keyboard_slots:
            raise KeyboardConflict("The keyboard worker did not confirm its report capacity")
        if self.identity.get("battery_level") != self.battery_level:
            raise KeyboardConflict("The keyboard worker did not confirm its battery service")
        if self.identity.get("layout") != self.layout:
            raise KeyboardConflict("The keyboard worker did not confirm its layout")
        if any(keyboard.identity["address"].upper() == self.identity["address"].upper()
               for keyboard in self._administration.keyboards
               if keyboard is not self and keyboard.identity and not keyboard._closed):
            raise KeyboardConflict("Another test keyboard already uses this Bluetooth address")
        return self

    def _advertised(self):
        if not self._started or self._closed or self.worker is None:
            raise RuntimeError("Open the BLE keyboard before pairing")
        status = self.worker.status()
        if status.get("advertisement_registered") is not True:
            raise KeyboardConflict("The owned keyboard advertisement is no longer registered")
        return status

    def pair(self, *, _deadline=None):
        """Start the UI's untargeted pairing and require this keyboard's bond."""
        worker = self._advertised()
        if self._created or self._pair_pending is not None or self._unpair_pending is not None:
            raise RuntimeError("Unpair this keyboard before pairing it again")
        if worker.get("connected") is not False or worker.get("bonded") is not False:
            raise KeyboardConflict("The advertised keyboard already has a Bluetooth peer")
        deadline = time.monotonic() + self.timeout if _deadline is None else _deadline
        state = self._status(deadline)
        self._expected_generation(state)
        if (not state["ready"] or self._foreign(state) or self._keyboard_remote(state) is not None
                or any(state[name] for name in ("pairing", "connecting", "scanning"))):
            raise KeyboardConflict("Remote administration must be idle, with no other remote, before pairing")
        self._post("pair", state, deadline)
        self._finish_pair(deadline)
        self._disconnected = False
        return self

    def create(self):
        deadline = time.monotonic() + self.timeout
        self.open(_deadline=deadline)
        self.pair(_deadline=deadline)
        return self

    def assert_paired(self, *, _system=None):
        if not self._created or self._closed or self._disconnected:
            raise RuntimeError("This test has no connected keyboard to verify")
        state = self._status(time.monotonic() + self.timeout, _system=_system)
        if state["remote_generation"] != self._administration.generation or not self._ready(state):
            raise KeyboardConflict("The test keyboard is no longer the connected bonded remote")
        return self

    def set_battery(self, level):
        """Change this keyboard's served Battery Level; the main reads it over BLE."""
        if _battery_level(level) is None or self.battery_level is None:
            raise ValueError("Set a level on a keyboard that serves a Battery Service")
        if not self._started or self._closed or self.worker is None:
            raise RuntimeError("Open the BLE keyboard before changing its battery")
        receipt = self.worker.set_battery(level)
        if (not isinstance(receipt, dict) or receipt.get("level") != level
                or type(receipt.get("notifying")) is not bool):
            raise KeyboardConflict("The keyboard worker did not confirm its battery level")
        self.battery_level = level
        self._note("battery", level=level, notifying=receipt["notifying"])
        return receipt

    def move_pointer(self, steps):
        """Move this keyboard's pointer and let it rest, ``steps`` times; no key changes."""
        if type(steps) is not int or not 1 <= steps <= MAX_POINTER_STEPS or self.layout != "pointer":
            raise ValueError("Move the pointer of a keyboard that has one, up to "
                             + str(MAX_POINTER_STEPS) + " steps")
        self.assert_paired()
        receipt = self.worker.move_pointer(steps)
        if not isinstance(receipt, dict) or receipt.get("steps") != steps:
            raise KeyboardConflict("The keyboard worker did not confirm its pointer movement")
        self._note("pointer_moved", steps=steps)
        return self

    def assert_remotes_full(self):
        """With this test's keyboards in every remote slot, the UI's Pair must be refused.

        The main consumes the reviewed generation, starts no search and keeps
        every paired keyboard connected.
        """
        if not self._created or self._closed or self._disconnected:
            raise RuntimeError("Pair this test's keyboards before checking the remote limit")
        deadline = time.monotonic() + self.timeout
        keyboards = [self, *self._siblings()]

        def full(state):
            limit = state.get("max_remotes")
            return (type(limit) is int and limit >= 1 and len(keyboards) == limit
                    and len(state["remotes"]) == limit and not self._foreign(state)
                    and all(keyboard._ready(state) for keyboard in keyboards)
                    and not any(state[name] for name in ("pairing", "connecting", "scanning")))

        state = self._status(deadline)
        self._expected_generation(state)
        if not full(state):
            raise KeyboardConflict("Every remote slot must hold one of this test's connected keyboards")
        request_id = uuid4().hex
        payload = {"request_id": request_id, "expected_boot_id": self.boot,
                   "expected_remote_generation": state["remote_generation"]}
        consumed = str(int(state["remote_generation"]) + 1)
        self._note("pair_full_submit", request_id=request_id, remote_generation=state["remote_generation"],
                   main_boot=self.boot)
        failure = None
        try:
            self._request("/api/remotes/pair", payload, deadline=deadline)
        except AmityHTTPError as error:
            if error.status != 409:
                failure = error
        except Exception as error:
            failure = error
        else:
            failure = AssertionError("The main started pairing another remote with every slot taken")
        # The main consumes a reviewed generation even when it refuses the
        # operation. An unchanged generation means it rejected the review.
        state = self._status(deadline)
        if state["remote_generation"] == consumed:
            self._administration.generation = consumed
        if failure is not None:
            raise failure
        if state["remote_generation"] != consumed:
            raise KeyboardConflict("The main rejected the reviewed Pair instead of refusing another remote")
        if not full(state):
            raise AssertionError("A refused Pair changed the paired remotes or started a search")
        self._note("pair_refused", main_boot=self.boot, remote_generation=consumed,
                   remotes=[remote["address"] for remote in state["remotes"]])
        return self

    def assert_disconnected(self):
        """Prove link loss while retaining this test's DUT bond for cleanup."""
        if not self._created or self._closed or not self._disconnected:
            raise RuntimeError("Disconnect this test keyboard before checking link loss")
        deadline = time.monotonic() + self.timeout
        while True:
            state = self._status(deadline)
            worker = self.worker.status()
            remote = self._keyboard_remote(state)
            if state["remote_generation"] != self._administration.generation or remote is None:
                raise KeyboardConflict("The keyboard bond changed during its disconnect proof")
            if (remote["connected"] is False and worker.get("connected") is False
                    and worker.get("ready") is False):
                self._note("disconnected", main_boot=self.boot, bonded=True, connected=False)
                return self
            self._pause(deadline)

    def main_restarting(self):
        """Follow the one restart this test is about to request; the bond must survive it."""
        if not self._created or self._closed or self._siblings():
            raise RuntimeError("Only this test's single paired keyboard can follow a restart")
        self._restarting = True

    def _await(self, deadline, reached, message):
        """Poll the main's list of remotes until this still-paired keyboard satisfies ``reached``."""
        try:
            while True:
                state = self._status(deadline)
                remote = self._keyboard_remote(state)
                if state["remote_generation"] != self._administration.generation or remote is None:
                    raise KeyboardConflict("The keyboard bond changed while the remote slept or woke")
                if reached(state, remote):
                    return state
                self._pause(deadline)
        except TimeoutError as error:
            raise AssertionError(message) from error

    def sleep(self):
        """Disconnect and stop advertising, as an idle remote does, keeping the bond.

        Returns once the main lists the remote as waiting: its background
        connection is pending, which no radio observer can see.
        """
        if not self._created or self._closed or self._disconnected:
            raise RuntimeError("Only a connected test keyboard can fall asleep")
        self._release_before_unpair()
        receipt = self.worker.disconnect()
        self._disconnected = True
        if not isinstance(receipt, dict) or receipt.get("connected") is not False:
            raise KeyboardConflict("The keyboard link did not end")
        self._await(time.monotonic() + self.timeout,
                    lambda state, remote: remote["connected"] is False and remote.get("waiting") is True,
                    "The main did not start waiting for its sleeping remote")
        self._note("asleep", main_boot=self.boot, bonded=True, connected=False, waiting=True)
        return self

    def wake(self, *, timeout=RECONNECT_SECONDS):
        """Advertise again; the main must reconnect by itself, without another pairing."""
        if not self._created or self._closed or not self._disconnected:
            raise RuntimeError("Only a sleeping test keyboard can wake")
        self.worker.advertise()
        self._disconnected = False
        return self.assert_reconnected(timeout=timeout)

    @contextmanager
    def wake_slowly(self):
        """Wake, but leave the main without an answer when it reads the battery level.

        The main sets up a reconnected remote step by step, and does no other
        work for its remotes meanwhile. The body runs while it waits, for a few
        seconds at most. Then it gets its answer and must finish reconnecting.
        """
        if not self._created or self._closed or not self._disconnected or self.battery_level is None:
            raise RuntimeError("Only a sleeping test keyboard with a battery can wake slowly")
        self.worker.hold_battery()
        try:
            self.worker.advertise()
            self._disconnected = False
            deadline = time.monotonic() + RECONNECT_SECONDS
            while self.worker.battery_waiting()["waiting"] is not True:
                if time.monotonic() >= deadline:
                    raise RuntimeError("The main never read the waking remote's battery level, so nothing is proved")
                time.sleep(.1)
            self._note("main_waiting", main_boot=self.boot)
            yield self
        finally:
            waiting = self.worker.release_battery()["waiting"]
        if waiting is not True:
            raise RuntimeError("The main stopped waiting for the battery level too early, so nothing is proved")
        self.assert_reconnected()

    def start_and_stop_search(self):
        """Press Pair and at once Stop in the UI, as a user does who changes their mind."""
        deadline = time.monotonic() + self.timeout
        state = self._status(deadline)
        self._expected_generation(state)
        if not self._created or not state["ready"] or self._foreign(state) or self._searching(state):
            raise KeyboardConflict("Remote administration must be idle before a search is started and stopped")
        self._post("pair", state, deadline)
        response = self._request("/api/remotes/stop", {}, deadline=deadline)
        if not isinstance(response, dict) or response.get("ok") is not True:
            raise KeyboardConflict("The main did not confirm Stop")
        self._pair_pending = None
        self._note("search_stopped", main_boot=self.boot, remote_generation=self._administration.generation)
        return self

    @staticmethod
    def _searching(state):
        return any(state[name] for name in ("pairing", "connecting", "scanning"))

    def assert_no_search(self, *, seconds=NO_SEARCH_SECONDS):
        """Require for some seconds that the main does not search for a remote."""
        until = time.monotonic() + seconds
        while True:
            state = self._status(time.monotonic() + self.timeout)
            if self._searching(state):
                raise AssertionError("The main searches for a remote although the search was stopped")
            if time.monotonic() >= until:
                self._note("no_search", main_boot=self.boot, seconds=seconds)
                return self
            time.sleep(.1)

    def assert_reconnected(self, *, timeout=RECONNECT_SECONDS):
        """Require the main's own reconnection to this awake keyboard, without another pairing."""
        if not self._created or self._closed or self._disconnected:
            raise RuntimeError("Only an awake test keyboard can reconnect")
        _positive_seconds(timeout, "Remote reconnection timeout")
        started = time.monotonic()
        self._await(started + timeout, lambda state, remote: self._ready(state),
                    "The main did not reconnect to its awake paired remote")
        self._note("reconnected", main_boot=self.boot, connected=True,
                   reconnect_ms=round((time.monotonic() - started) * 1000))
        return self

    def checkpoint(self, *, kind="ble_report", _system=None):
        if not self._created or self._closed:
            raise RuntimeError("Pair this keyboard before sending input")
        system = self._system(_system=_system)
        scan = self.dut.last_scan
        if scan is None or scan.dut is not self.dut or scan._session is not self.session:
            raise RuntimeError("BLE keyboard input requires the current TestBed's HDMI scan")
        scan.validate_owners(scan.expected, _system=system)
        state = self.dut.get_state()
        if state.get("expected_boot_id") != self.boot:
            raise KeyboardConflict("The original main restarted before keyboard input")
        return ActivityAction(self.dut, self.session, time.monotonic_ns(), self.boot,
                              deepcopy(scan.initiators), kind, uuid4().hex, None,
                              state=state, scan=scan, testbed=self.bed,
                              owner_boots=dict(scan.owner_boots), owner_duts=dict(scan.owner_duts))

    def report(self, *, keyboard=(), consumer=0):
        keyboard, consumer = _reports(keyboard, consumer, self.keyboard_slots)
        if self._disconnected:
            raise RuntimeError("The disconnected keyboard cannot send input")
        action = self.checkpoint()
        return self._send_report(action, keyboard, consumer)

    def _send_report(self, action, keyboard, consumer):
        action.operation = self.worker.report(keyboard=keyboard, consumer=consumer)
        receipt = action.operation
        if (not isinstance(receipt, dict)
                or type(receipt.get("timestamp_monotonic_ns")) is not int or receipt["timestamp_monotonic_ns"] <= 0
                or not isinstance(receipt.get("keyboard_report"), str)
                or re.fullmatch(r"[0-9a-f]{" + str((2 + self.keyboard_slots) * 2) + "}", receipt["keyboard_report"]) is None
                or not isinstance(receipt.get("consumer_report"), str)
                or re.fullmatch(r"[0-9a-f]{4}", receipt["consumer_report"]) is None):
            raise KeyboardConflict("The keyboard report has no valid physical notification receipt")
        self._note("report", started_monotonic_ns=action.started_ns, keyboard=keyboard,
                   consumer=consumer, **action.operation)
        return action

    def all_up(self):
        return self.report()

    def reports(self):
        """Fence a group of real HID reports with one UI preflight and review."""
        return _KeyboardReports(self)

    def press(self, key, *, duration_ms=0):
        """Tap or hold one remote button; return its physical key evidence.

        The button's up report follows its down report after ``duration_ms``,
        without waiting for a CEC frame. Power selects Standby through the
        remote's own policy: check it with ``wait_for_standby()``.
        """
        if isinstance(key, bool) or not isinstance(key, int) or int(key) not in REMOTE_USAGES:
            raise ValueError("The BLE remote has no button for this key")
        if self._disconnected:
            raise RuntimeError("The disconnected keyboard cannot send input")
        usage = REMOTE_USAGES[int(key)]
        action = _prepare_key(self.dut, key, duration_ms)
        action.kind, action.complete_tap = "ble_key", False
        action.trace["interface"] = "ble"
        with self.reports() as reports:
            down = reports.report(keyboard=(usage,))
            # Wire freshness starts at the physical down, after HTTP preflight.
            action.started_ns = action.trace["started_monotonic_ns"] = down.started_ns
            hold_until = down.started_ns + duration_ms * 1_000_000
            while (remaining := (hold_until - time.monotonic_ns()) / 1e9) > 0:
                time.sleep(remaining)
            up = reports.all_up()
        action.input_completed_ns = action.trace["input_completed_monotonic_ns"] = up.started_ns
        event("key.pressed", dut=self.dut.name, key=int(key), duration_ms=duration_ms, interface="ble")
        return action

    def disconnect(self):
        if self._disconnected:
            raise RuntimeError("The keyboard is already disconnected")
        action = self.checkpoint(kind="ble_disconnect")
        action.operation = self.worker.disconnect()
        self._disconnected = True
        receipt = action.operation
        confirmed = receipt.get("disconnected_monotonic_ns") if isinstance(receipt, dict) else None
        if (not isinstance(receipt, dict) or receipt.get("connected") is not False or type(confirmed) is not int
                or not action.started_ns <= confirmed <= time.monotonic_ns()):
            raise KeyboardConflict("The keyboard disconnect has no confirmed link-loss timestamp")
        self._note("disconnect", started_monotonic_ns=action.started_ns, **action.operation)
        return action

    def drop_unreported_links(self, count=3):
        """Drop the main's next links before its Bluetooth host reports them.

        The Pi ends the current link, then each of the main's next count links
        as soon as its controller reports the connection. The main must give
        up each attempt and reconnect by itself afterward.
        """
        if type(count) is not int or not 1 <= count <= MAX_LINK_DROPS:
            raise ValueError("Choose one to five early link drops")
        if not self._created or self._closed or self._disconnected:
            raise RuntimeError("Connect this test keyboard before dropping its links")
        action = self.checkpoint(kind="ble_early_link_loss")
        action.operation = receipt = self.worker.drop_links(count)
        drops = receipt.get("drops") if isinstance(receipt, dict) else None
        fields = {"number": int, "handle": int, "reaction_ns": int, "link_ns": int,
                  "command_status": int, "reason": int, "encrypted": bool}
        if (type(receipt.get("completed") if isinstance(receipt, dict) else None) is not bool
                or not isinstance(drops, list) or len(drops) > count
                or any(not isinstance(drop, dict) or set(drop) != set(fields)
                       or any(type(drop[name]) is not kind for name, kind in fields.items())
                       for drop in drops)
                or receipt["completed"] is not (len(drops) == count)):
            raise KeyboardConflict("The keyboard link drops have no valid helper record")
        self._note("early_link_loss", started_monotonic_ns=action.started_ns, count=count,
                   completed=receipt["completed"], drops=drops)
        # Recovery is required whenever a drop landed; timing only decides
        # whether a pass proves anything.
        if not receipt["completed"]:
            raise AssertionError("The main stopped reconnecting after " + str(len(drops)) + " of "
                                 + str(count) + " early link drops")
        deadline = time.monotonic() + self.timeout
        try:
            while True:
                state = self._status(deadline)
                if (state["remote_generation"] != self._administration.generation
                        or self._keyboard_remote(state) is None):
                    raise KeyboardConflict("The keyboard bond changed while its links were dropped")
                if self._ready(state):
                    break
                self._pause(deadline)
        except TimeoutError as error:
            raise AssertionError("The main did not reconnect after its links were dropped early") from error
        self._note("reconnected", main_boot=self.boot, remote_generation=self._administration.generation)
        for drop in drops:
            if drop["encrypted"]:
                raise RuntimeError("The Pi dropped link " + str(drop["number"])
                                   + " after the main started encryption")
        if not any(drop["reaction_ns"] <= MAX_LINK_DROP_REACTION_NS for drop in drops):
            raise RuntimeError("No link was dropped within 20 ms of its connection, "
                               "so none provably ended before the main reported it")
        return action

    def _release_before_unpair(self):
        """Send a courtesy all-up on a live link; the DUT unpair never needs it.

        A failed or exited worker has already dropped its link, and the DUT
        releases held input on link loss. Removing the owned bond proceeds.
        """
        if self.worker is None or self._disconnected:
            return
        try:
            worker = self.worker.status()
            if worker.get("connected") is True and worker.get("ready") is True:
                self.worker.report(keyboard=(), consumer=0)
        except Exception as error:
            event("ble_keyboard.cleanup_all_up_failed", level=logging.WARNING, dut=self.dut.name,
                  error_type=type(error).__name__)

    def _unpair(self, deadline, *, check_health):
        if self._pair_pending is not None:
            # A lost POST reply is never resent. Only a fresh bonded link
            # to this worker can establish ownership for subsequent cleanup.
            self._finish_pair(deadline, check_health=check_health, for_cleanup=True)
        if self._created:
            def expected():
                # An admitted Unpair advanced the shared generation, which this
                # test's other keyboards may have advanced since. An uncertain
                # one is reconciled against its own reviewed generation.
                pending = self._unpair_pending
                if pending is None or pending.get("admitted"):
                    return self._administration.generation
                return pending["generation"]

            state = self._status(deadline, check_health=check_health)
            if state["remote_generation"] != expected():
                raise KeyboardConflict("Remote administration changed before keyboard cleanup")
            if self._keyboard_remote(state) is not None or self._unpair_pending is not None:
                if self._unpair_pending is None:
                    self._release_before_unpair()
                    self._post("unpair", state, deadline)
                while True:
                    state = self._status(deadline, check_health=check_health)
                    if state["remote_generation"] != expected():
                        raise KeyboardConflict("Remote administration changed during keyboard cleanup")
                    if self._keyboard_remote(state) is None and not any(state[name] for name in ("pairing", "connecting")):
                        break
                    self._pause(deadline)
            error = state.get("last_error")
            if type(error) is int and error != 0:
                raise KeyboardConflict("The DUT failed keyboard unpairing (error " + str(error) + ")")
            self._unpair_pending = None
            self._created = False
            self._administration.generation = state["remote_generation"]
            self._note("unpaired", main_boot=self.boot, remote_generation=state["remote_generation"],
                       bonded=False, connected=False)
            return state

    def unpair(self):
        """Remove this owned pair while retaining its advertisement for another pairing."""
        self._advertised()
        if not self._created or self._disconnected and not self._without_key:
            raise RuntimeError("Unpair a connected owned keyboard before reusing its advertisement")
        deadline = time.monotonic() + self.timeout
        completed = self._unpair(deadline, check_health=True)

        def review():
            state = self._status(deadline)
            error = state.get("last_error")
            if (state["remote_generation"] != completed["remote_generation"]
                    or not state["ready"] or self._foreign(state) or self._keyboard_remote(state) is not None
                    or any(state[name] for name in ("connecting", "pairing", "scanning"))
                    or type(error) is int and error != 0):
                raise KeyboardConflict("Remote administration changed while the Pi finished disconnecting")

        # DUT completion and BlueZ's property update are independent observers.
        # Wait for the owned link's actual disconnect, without resending Unpair.
        while True:
            review()
            self._remaining(deadline)
            worker = self._advertised()
            self._remaining(deadline)
            if type(worker.get("connected")) is not bool:
                raise KeyboardConflict("The Pi returned invalid keyboard disconnect state")
            if not worker["connected"]:
                review()
                break
            self._pause(deadline)
        self._remaining(deadline)
        result = self.worker.forget_peer()
        if not isinstance(result, dict) or result.get("cleared") is not True:
            raise KeyboardConflict("The Pi did not confirm removal of its owned disconnected peer")
        self._without_key = False
        self._advertised()
        return self

    def close(self):
        if self._closed:
            return
        deadline = time.monotonic() + self.timeout
        error = None
        try:
            self._unpair(deadline, check_health=False)
        except BaseException as failure:
            error = failure
        finally:
            if self.worker is not None:
                try:
                    self.worker.close()
                except BaseException as failure:
                    if error is None:
                        error = failure
                self.worker = None
                self._disconnected = True
        if error is not None:
            raise error
        self._closed = True

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, traceback):
        try:
            self.close()
        except Exception as cleanup_error:
            if exc is None:
                raise
            event("ble_keyboard.cleanup_failed", dut=self.dut.name,
                  error_type=type(cleanup_error).__name__, primary_error_type=type(exc).__name__)
            if hasattr(exc, "add_note"):
                exc.add_note("Keyboard cleanup failed; the registered TestBed cleanup will retry it")
        return False


class _KeyboardReports:
    """Send immediate HID changes while activities may legitimately transition.

    Reports carry fresh host boundaries and the preflight UI snapshot. The
    worker checks its physical bonded connection for every report; existing UI
    reads fence configuration and physical owners before and after the group.
    """

    def __init__(self, keyboard):
        self.keyboard = keyboard
        self._entered = self._closed = False

    def __enter__(self):
        if self._entered or self._closed:
            raise RuntimeError("A keyboard report context cannot be reused")
        keyboard = self.keyboard
        system = keyboard._system()
        keyboard.assert_paired(_system=system)
        self.preflight = keyboard.checkpoint(_system=system)
        self.worker, self.identity = keyboard.worker, deepcopy(keyboard.identity)
        self.generation, self.boot, self.group = keyboard._administration.generation, keyboard.boot, keyboard.group
        self.scan, self.bed, self.session = self.preflight.scan, keyboard.bed, keyboard.session
        self._state = deepcopy(self.preflight.state)
        if any(not _generation(self._state.get(field)) for field in
               ("expected_config_revision", "expected_presentation_revision")):
            raise KeyboardConflict("Keyboard reports need current saved configuration revisions")
        self._components = tuple(self.scan.expected)
        self._owner_boots, self._owner_duts = dict(self.preflight.owner_boots), dict(self.preflight.owner_duts)
        self._initiators = dict(self.preflight.initiators)
        self._entered = True
        self._validate()
        return self

    def _owned_worker(self):
        keyboard = self.keyboard
        if (not self._entered or self._closed or not keyboard._created or keyboard._closed
                or keyboard._disconnected or keyboard.worker is not self.worker
                or keyboard.identity != self.identity or keyboard._administration.generation != self.generation
                or keyboard.boot != self.boot or keyboard.group != self.group):
            raise KeyboardConflict("The paired keyboard changed during its report context")

    def _validate(self):
        self._owned_worker()
        keyboard = self.keyboard
        stopped = getattr(self.session, "_stop", None)
        if (keyboard.dut._testbed is not self.bed or keyboard.bed is not self.bed
                or not self.bed._entered or self.bed._closed or self.bed.session is not self.session
                or keyboard.session is not self.session or stopped is not None and stopped.is_set()
                or keyboard.dut.last_scan is not self.scan or self.scan._session is not self.session
                or tuple(self.scan.expected) != self._components
                or self.scan.initiators != self._initiators or self.scan.owner_boots != self._owner_boots
                or self.scan.owner_duts != self._owner_duts
                or any(component._session is not self.session or component.dut._testbed is not self.bed
                       for component in self._components)):
            raise KeyboardConflict("Keyboard reports lost their proven TestBed, scan or owners")
        # CEC workers publish failure before setting _stop. Do not acquire
        # their responder lock between physical HID reports; a CEC response
        # can still be transmitting while independent BLE input is due.

    def _boundary(self):
        keyboard = self.keyboard
        return ActivityAction(keyboard.dut, self.session, time.monotonic_ns(), self.boot,
                              dict(self._initiators), "ble_report", uuid4().hex, None,
                              state=deepcopy(self._state), scan=self.scan, testbed=self.bed,
                              owner_boots=dict(self._owner_boots), owner_duts=dict(self._owner_duts))

    def report(self, *, keyboard=(), consumer=0):
        keyboard, consumer = _reports(keyboard, consumer, self.keyboard.keyboard_slots)
        self._validate()
        return self.keyboard._send_report(self._boundary(), keyboard, consumer)

    def all_up(self):
        return self.report()

    def _confirm(self):
        self.session.assert_healthy()
        self._validate()
        system = self.keyboard._system()
        self.keyboard.assert_paired(_system=system)
        after = self.keyboard.checkpoint(_system=system)
        if (after.scan is not self.scan or after.boot != self.boot
                or after.owner_boots != self._owner_boots or after.owner_duts != self._owner_duts
                or after.initiators != self._initiators
                or any(after.state.get(field) != self._state.get(field) for field in
                       ("expected_boot_id", "expected_config_revision", "expected_presentation_revision"))):
            raise KeyboardConflict("Keyboard reports changed configuration, boot or physical owners")
        self._validate()

    def __exit__(self, exc_type, exc, traceback):
        failures = []
        try:
            # Release our actual HID state before slower HTTP confirmation,
            # including when the test body or its scan proof failed.
            self._owned_worker()
            self.keyboard._send_report(self._boundary(), [], 0)
        except BaseException as error:
            failures.append(error)
        try:
            self._confirm()
        except BaseException as error:
            failures.append(error)
        self._closed = True
        if failures:
            if exc is None:
                raise failures[0]
            if hasattr(exc, "add_note"):
                exc.add_note("Keyboard report cleanup or identity review failed: "
                             + ", ".join(type(error).__name__ for error in failures))
        return False
