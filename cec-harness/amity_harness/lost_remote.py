"""A paired remote that comes back without its key, and proof that the main refuses it.

Its button is pressed over and over the whole time. The main's CEC wires show
whether a press controls anything, and the Pi's Bluetooth controller shows what
the main did on each link: asked for the saved key, paired again, encrypted.
"""

import threading
import time

from .ble_keyboard import RECONNECT_SECONDS, REMOTE_USAGES, KeyboardConflict
from .keys import Key
from .trace import event


# From the main's first request for the key: long enough for another pairing,
# full discovery of the keyboard and several presses, and for several retries.
REFUSED_SECONDS = 15


class RemoteWithoutKey:
    """One of the test's sleeping remotes, back on the air without its key.

    By default the remote has forgotten its bond for good: Unpair and Pair it
    again afterwards. With ``imitated=True`` it stands for another device with
    the remote's address. The remote itself sleeps meanwhile, still has its key
    and can wake afterwards.
    """

    def __init__(self, keyboard, scan, *, key=Key.RIGHT, imitated=False):
        if not keyboard._created or keyboard._closed or not keyboard._disconnected or keyboard._without_key:
            raise RuntimeError("Only a sleeping paired test remote can lose its key")
        if scan.dut is not keyboard.dut or scan is not keyboard.dut.last_scan or scan._session is not keyboard.session:
            raise ValueError("A remote without its key needs this main's current scan")
        self.keyboard, self.scan, self.key, self.imitated = keyboard, scan, key, imitated
        self.components = tuple(dict.fromkeys(scan.expected))
        self._initiators = dict(scan.initiators)
        self._lock = threading.Lock()
        self._frames, self._seen = [], set()
        self._entered = self._closed = False
        self._started = self._key_requested = None
        self._record = {"address": keyboard.identity["address"], "key": int(key), "imitated": imitated,
                        "passed": False}
        if not hasattr(keyboard.bed, "control_observations"):
            keyboard.bed.control_observations = []
        keyboard.bed.control_observations.append({
            "kind": "remote_without_key", "device_id": keyboard.dut.identity.device_id, "checks": [self._record]})

    def _observe(self, component, frame, transport):
        if transport != "wire" or frame.source != self._initiators.get(component.gpio):
            return
        with self._lock:
            identity = component.gpio, frame.timestamp_ns, frame.raw
            if identity not in self._seen:
                self._seen.add(identity)
                self._frames.append(identity)

    def commands(self):
        """The main's (gpio, wire time, frame) commands since the remote returned, without polls."""
        with self._lock:
            return [frame for frame in self._frames
                    if self._started is not None and frame[1] > self._started and len(frame[2]) > 1]

    def _pressed(self):
        """Commands that this remote's button causes."""
        return [frame for frame in self.commands() if frame[2][1:] == bytes((0x44, self.key))]

    def __enter__(self):
        if self._entered or self._closed:
            raise RuntimeError("A remote can return without its key once")
        keyboard = self.keyboard
        keyboard.worker.forget_key(withhold=self.imitated)
        keyboard._without_key = True
        self._entered = True
        try:
            with keyboard.session._lock:
                for component in self.components:
                    component._wire_observers.add(self._observe)
            self._started = time.monotonic_ns()
            keyboard.worker.return_without_key(REMOTE_USAGES[self.key])
        except BaseException:
            self._stop(None)
            raise
        event("lost_remote.returned", dut=keyboard.dut.name, address=keyboard.identity["address"],
              key=int(self.key), imitated=self.imitated)
        return self

    def _links(self):
        """What the main did on each link since the remote returned."""
        self.keyboard.session.assert_healthy()
        state = self.keyboard.worker.without_key()
        self._record.update(presses=state["presses"], links=state["links"])
        return state["links"]

    def assert_key_requested(self, *, timeout=RECONNECT_SECONDS):
        """Require the main to connect and ask for the saved key; without that nothing is proved."""
        deadline = time.monotonic() + timeout
        while self._key_requested is None:
            requested = [link["key_requested_ns"] for link in self._links() if link["key_requested_ns"] is not None]
            if requested:
                self._key_requested = min(requested)
                break
            if time.monotonic() >= deadline:
                raise AssertionError("The main did not ask the returning remote for its key")
            time.sleep(.1)
        return self

    def assert_refused(self, *, alone=True):
        """Keep pressing; the button must do nothing and the main must not pair again.

        With ``alone``, no other remote is in use and the main may send nothing.
        """
        self.assert_key_requested()
        until = self._key_requested + int(REFUSED_SECONDS * 1e9)
        while time.monotonic_ns() < until:
            self._links()
            if self._pressed():
                break
            time.sleep(.1)
        failure = self._failure()
        if failure is not None:
            raise failure
        if alone and self.commands():
            raise AssertionError("The main sent CEC commands while only a refused remote pressed a button")
        self._record["passed"] = True
        return self

    def _failure(self):
        """What the main has done wrong so far, or None; keeps the evidence."""
        links, commands, pressed = self._links(), self.commands(), self._pressed()
        pairing = [link["number"] for link in links if link["pairing_requested_ns"] is not None]
        encrypted = [link["number"] for link in links if link["encrypted_ns"] is not None]
        self._record.update(observed_until_monotonic_ns=time.monotonic_ns(), pressed=len(pressed),
                            links_pairing=pairing, links_encrypted=encrypted,
                            security_first=self.security_first(links),
                            commands=[{"gpio": gpio, "wire_timestamp_ns": timestamp, "frame": raw.hex(":")}
                                      for gpio, timestamp, raw in commands[:64]])
        event("lost_remote.observed", dut=self.keyboard.dut.name, address=self.keyboard.identity["address"],
              links=len(links), commands=len(commands),
              **{name: self._record[name] for name in ("presses", "pressed", "links_pairing", "links_encrypted",
                                                       "security_first")})
        # The main alone starts a pairing; a completed one leaves the link encrypted.
        again = bool(set(pairing) & set(encrypted))
        if pressed:
            return AssertionError("A remote that came back without its key controlled the equipment"
                                  + (" after the main paired it again by itself" if again else ""))
        if again:
            return AssertionError("The main paired a remote that came back without its key again by itself")
        if pairing:
            return AssertionError("The main started another pairing by itself with a remote that came back without its key")
        if encrypted:
            return AssertionError("The main encrypted a link to a remote without its key")
        return None

    def assert_security_first(self):
        """Require a link on which the remote asked for security before the main asked for its key."""
        if not self.security_first(self._links()):
            raise RuntimeError("The Pi never asked for security first, so that order was not tested")
        return self

    @staticmethod
    def security_first(links):
        """On how many links the remote asked for security before the main asked for the key."""
        return sum(link["security_requested_ns"] is not None and link["key_requested_ns"] is not None
                   and link["security_requested_ns"] < link["key_requested_ns"] for link in links)

    def _stop(self, primary):
        self._closed = True
        keyboard, errors = self.keyboard, []

        def attempt(action):
            try:
                return action()
            except Exception as error:
                errors.append(error)

        with keyboard.session._lock:
            for component in self.components:
                component._wire_observers.discard(self._observe)
        attempt(keyboard.worker.stop_without_key)
        if self.imitated:
            # The other device leaves; the sleeping remote still has its key.
            attempt(keyboard.worker.disconnect)
            restored = attempt(keyboard.worker.restore_key)
            if restored is not None and restored.get("restored") is not True:
                errors.append(KeyboardConflict("The imitated remote's own key was replaced"))
            if not errors:
                keyboard._without_key = False
        if errors:
            if primary is None:
                raise errors[0]
            primary.add_note("Ending the remote without its key failed: "
                             + ", ".join(type(error).__name__ for error in errors))

    def __exit__(self, exc_type, exc, traceback):
        failure = None
        if isinstance(exc, Exception) and not self._record["passed"]:
            # The refused remote's presses also spoil other checks; name that cause.
            try:
                failure = self._failure()
            except Exception as error:
                exc.add_note("The refused remote's evidence is incomplete: " + type(error).__name__)
        primary = exc if failure is None else failure
        self._stop(primary)
        if failure is not None and str(failure) != str(exc):
            raise failure from exc
        return False
