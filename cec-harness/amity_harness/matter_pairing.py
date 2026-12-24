"""Open, use and close Matter pairing on the enrolled main through its admin page.

The admin page's Start pairing, Stop pairing, Remove and Restart operations are
the only controls. Whether setup is really open is proved elsewhere: by the
advertisement another device hears, or by a controller that joins through it.
"""

from contextlib import contextmanager
import logging
import time
from urllib.error import HTTPError

from .dut import AmityHTTPError, _positive_seconds
from .enrollment import MatterEnrollment, _authenticated_system, _unreachable
from .matter_advertisements import observer_adapter
from .trace import event


# The admin page waits for Start pairing's answer.
OPEN_SECONDS = 15
RESTART_SECONDS = 120
# Answers of a web server whose main is still starting.
_BOOTING_STATUSES = frozenset((408, 429, 500, 502, 503, 504))


class MatterPairing:
    """One test's Matter pairing windows, and the main's saved pairings to restore.

    On exit any open window is closed, any controller the test added is removed,
    and a bench controller is paired again if the test removed the last pairing.
    Enter it before pairing a remote, so remotes are gone when it restores them.
    """

    # After the test's remotes, which TestBed also cleans up.
    _cleanup_priority = 2
    _cleanup_retryable = True

    def __init__(self, main):
        bed = main._testbed
        if bed is None or not bed._entered or bed._closed or main.name != main._runtime.main_dut:
            raise RuntimeError("Matter pairing needs the enrolled main inside its active TestBed")
        self.main, self.bed = main, bed
        self._entered = self._closed = self._removed = self._opened = False
        self._saved = ()
        self._record = {"kind": "matter_pairing", "device_id": main.identity.device_id, "checks": []}
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self._record)

    def _note(self, phase, **values):
        self._record["checks"].append({"phase": phase, "monotonic_ns": time.monotonic_ns(), **values})
        event("matter_pairing." + phase, dut=self.main.name, **values)

    def _state(self):
        """The admin page's Matter tab, without its pairing codes."""
        state = self.main.request("/api/matter")
        fabrics = state.get("fabrics") if isinstance(state, dict) else None
        if (not isinstance(state, dict) or state.get("started") is not True
                or type(state.get("commissioning")) is not bool or not isinstance(fabrics, list)
                or any(not isinstance(fabric, dict) or type(fabric.get("index")) is not int for fabric in fabrics)):
            raise AssertionError("The main returned no valid Matter pairing state")
        return state["commissioning"], tuple(fabric["index"] for fabric in fabrics)

    def __enter__(self):
        if self._entered or self._closed:
            raise RuntimeError("Matter pairing evidence cannot be reused")
        commissioning, fabrics = self._state()
        if commissioning or len(fabrics) != 1:
            raise AssertionError("The main must start with only the bench's Matter pairing and setup closed")
        self._saved = fabrics
        self._entered = True
        self.bed.add_cleanup(self.close)
        self._note("saved", pairings=len(fabrics))
        return self

    def _log_in(self):
        """Regain the session a restart that failed part-way took, once the main has returned."""
        deadline = time.monotonic() + RESTART_SECONDS
        while True:
            try:
                return self.main.authenticate()
            except Exception as error:
                if not _restarting(error) or time.monotonic() >= deadline:
                    raise
            self.main.close()
            time.sleep(.25)

    @contextmanager
    def paired_keyboard(self):
        """Pair a test remote; after a failure, close setup before the remote is unpaired.

        The main cannot remove a remote's bond while it advertises setup.
        """
        with self.main.pair_ble_keyboard() as remote:
            try:
                yield remote
            except BaseException as error:
                try:
                    self._log_in()
                    if self._state()[0]:
                        self.stop()
                except Exception as cleanup_error:
                    error.add_note("Matter setup was not closed before unpairing: " + type(cleanup_error).__name__)
                raise

    def reported_open(self):
        """Whether the admin page says that setup is open."""
        commissioning, _ = self._state()
        self._note("reported", open=commissioning)
        return commissioning

    def open(self):
        """Press Start pairing once; return the time just before it."""
        started = time.monotonic_ns()
        self._opened = True
        try:
            self.main.request("/api/matter/open", {}, timeout=OPEN_SECONDS)
        except AmityHTTPError as error:
            self._note("open_refused", since_monotonic_ns=started, http_status=error.status,
                       duration_ms=round((time.monotonic_ns() - started) / 1e6))
            raise AssertionError("The main refused to start Matter pairing (HTTP " + str(error.status) + ")") from error
        self._note("opened", since_monotonic_ns=started,
                   duration_ms=round((time.monotonic_ns() - started) / 1e6))
        return started

    def stop(self):
        """Press Stop pairing."""
        self.main.request("/api/matter/close", {}, timeout=OPEN_SECONDS)
        self._opened = False
        self._note("stopped")

    def _enrollment(self):
        # Test remotes and their observer hold the other adapters.
        adapter = int(observer_adapter().removeprefix("hci"))
        return (self.main._runtime.enrollment_factory or MatterEnrollment)(ble_controller=adapter)

    def add_controller(self):
        """Pair a second real controller over Bluetooth; return its pairing's index."""
        _, before = self._state()
        self._enrollment().add_controller(self.main)
        commissioning, after = self._state()
        added = set(after) - set(before)
        if len(added) != 1 or not set(before) <= set(after):
            raise AssertionError("The second controller did not add exactly one Matter pairing")
        if commissioning:
            raise AssertionError("Matter setup stayed open after a controller joined")
        self._opened = False
        self._note("controller_added", pairings=len(after))
        return added.pop()

    def remove(self, index):
        """Press Remove for one pairing."""
        _, before = self._state()
        if index not in before:
            raise ValueError("Remove a Matter pairing the main has saved")
        if before == (index,):
            self._removed = True
        self.main.request("/api/matter/remove", {"index": index})
        deadline = time.monotonic() + OPEN_SECONDS
        while index in self._state()[1]:
            if time.monotonic() >= deadline:
                raise AssertionError("The main kept a removed Matter pairing")
            time.sleep(.25)
        self._note("removed", pairings=len(before) - 1)

    def remove_last(self):
        """Remove the bench's own pairing; close() pairs a new bench controller."""
        self.remove(*self._saved)

    def restore(self):
        """Pair the bench's controller again through the window that is already open."""
        if not self._removed or self._state()[1]:
            raise RuntimeError("Only a main without Matter pairings needs its bench pairing restored")
        self._enrollment().replace_controller(self.main)
        commissioning, fabrics = self._state()
        if commissioning or len(fabrics) != 1:
            raise AssertionError("The main did not save exactly the bench's new Matter pairing")
        self._saved, self._removed, self._opened = fabrics, False, False
        self._note("restored", pairings=1)

    def restart(self, *, remotes=(), timeout=RESTART_SECONDS):
        """Press Restart; return the time at which the new boot answered as ready."""
        return restart_main(self.main, remotes=remotes, timeout=timeout, note=self._note)

    def close(self):
        if self._closed or not self._entered:
            return
        self._log_in()
        commissioning, fabrics = self._state()
        if self._removed and not fabrics:
            if not commissioning:
                self.open()
            self.restore()
        elif commissioning and self._opened:
            self.stop()
        for index in sorted(set(self._state()[1]) - set(self._saved)):
            self.remove(index)
        if self._state() != (False, self._saved):
            raise AssertionError("The main's Matter pairings were not restored")
        self._closed = True
        self._note("closed", pairings=len(self._saved))

    def __exit__(self, exc_type, exc, traceback):
        try:
            self.close()
        except Exception as error:
            if exc is None:
                raise
            event("matter_pairing.cleanup_failed", level=logging.ERROR, dut=self.main.name,
                  error_type=type(error).__name__)
            exc.add_note("Matter pairing cleanup failed; the registered TestBed cleanup will retry it")
        return False


def _restarting(error):
    """Whether this is how a restarting main fails to answer."""
    status = (error.status if isinstance(error, AmityHTTPError)
              else error.code if isinstance(error, HTTPError) else None)
    return _unreachable(error) if status is None else status in _BOOTING_STATUSES


def restart_main(main, *, remotes=(), timeout=RESTART_SECONDS, note=None):
    """Restart the main from its admin page and authenticate to the new boot.

    ``remotes`` are this test's paired keyboards, whose bonds must survive.
    """
    _positive_seconds(timeout, "Restart timeout")
    before = main.get_system()
    password = main._read_password(main._runtime.credentials_for(main.name))
    for remote in remotes:
        remote.main_restarting()
    deadline = time.monotonic() + timeout
    main.request("/api/reboot", {})
    main._token = None
    main.close()
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("The main did not return after its restart")
        try:
            ready = main.probe_ready(timeout=min(3, remaining))
            if ready.get("device_id") != main.identity.device_id:
                raise AssertionError("Another board answered after the main's restart")
            if ready.get("ready") is True and ready.get("boot_id") != before["boot_id"]:
                system = _authenticated_system(main, password, min(15, max(1, deadline - time.monotonic())))
                if system.get("consortium_id") != before.get("consortium_id"):
                    raise AssertionError("The restart changed the main's identity")
                if (system.get("ready") is True
                        and (system.get("membership") or {}).get("authority_ready") is True):
                    break
        except Exception as error:
            if not _restarting(error):
                raise
            main.close()
        time.sleep(.25)
    returned = time.monotonic_ns()
    if note is not None:
        note("restarted", old_boot=before["boot_id"], main_boot=system["boot_id"])
    return returned
