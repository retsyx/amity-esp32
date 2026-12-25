"""A HomeKit home whose devices keep their connections to Amity at the same time."""

import logging
import time

from .homekit import HomeKitAccessory, HomeKitError, _integer
from .homekit_input import _boundary, _settled
from .trace import event


# Amity compares its state with the last notified values every second.
NOTIFY_SECONDS = 10
# Amity may keep a connection that never proves a pairing for a while, but a
# phone that comes home must not stay locked out by one.
RETURN_SECONDS = 30
REMOVE_SECONDS = 10
# For the end of a connection that Amity closed, behind what it sent before.
CLOSED_SECONDS = 10
# What Amity can send ahead without waiting for the device, rounded up.
SENT_AHEAD_BYTES = 6000


class HomeDeviceControl:
    """What one person's device sends to Amity, on that device's own connection."""

    def __init__(self, home, number):
        self.home, self.number = home, number

    def select_input(self, index):
        return self.home._operation("select_input", _integer(index, 0xffffffff, "Input index"), device=self.number)

    def send_key(self, key):
        return self.home._operation("send_key", _integer(key, 255, "Remote key"), device=self.number)

    def set_power(self, on):
        if type(on) is not bool:
            raise ValueError("Power must be a boolean")
        return self.home._operation("power", int(on), device=self.number)


class HomeKitHome(HomeKitAccessory):
    """Pair Amity once, then use it from several devices of that home.

    The run's report keeps each connection's history. Exception texts do not
    reach that report, so a failed expectation is recorded there as well.
    """

    def __init__(self, dut, **options):
        super().__init__(dut, **options)
        self.report = {"kind": "homekit_home", "checks": []}
        self.controls = ()

    def __enter__(self):
        super().__enter__()
        bed = self.dut._testbed
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self.report)
        return self

    def _note(self, kind, *, level=logging.INFO, **fields):
        self.report["checks"].append({"kind": kind, **fields})
        event("homekit.home." + kind, level=level, dut=self.dut.name, **fields)

    def _step(self, name, operation, arguments=None):
        if self._closed or not self._paired:
            raise HomeKitError("HomeKit has no active fixture pairing")
        started = time.monotonic_ns()
        result = self.worker.rpc(operation, arguments)
        self._note(name, started_monotonic_ns=started, **result)
        return result

    def _fail(self, reason, **fields):
        self._note("failed", level=logging.ERROR, reason=reason, **fields)
        raise AssertionError(reason)

    def _require_connected(self, step, when):
        devices = step["devices"]
        lost = [device["number"] for device in devices if not device["connected"]]
        if lost:
            self._fail(f"Amity disconnected home device {', '.join(map(str, lost))} {when}",
                       lost=lost, connected=len(devices) - len(lost))

    def device(self, number):
        return self.controls[number - 1]

    def open_devices(self, count):
        """Connect devices one after another until ``count`` are connected at once."""
        step = self._step("devices_opened", "home_open", {"count": count})
        self._require_connected(step, f"when device {len(step['devices'])} connected")
        if step["failed"] is not None or len(step["devices"]) != count:
            self._fail(f"Amity did not admit home device {len(step['devices']) + 1}", failed=step["failed"])
        self.controls = tuple(HomeDeviceControl(self, number) for number in range(1, count + 1))

    def send_key_in_time(self, number, key, seconds, when):
        """Send a key from one device; Amity must answer it within ``seconds``."""
        started = time.monotonic()
        try:
            status = self.device(number).send_key(key)
        except HomeKitError:
            self._fail(f"Amity did not answer home device {number} {when}")
        took = round(time.monotonic() - started, 3)
        self._note("answered", number=number, seconds=took)
        if took > seconds:
            self._fail(f"Amity answered home device {number} only after {took:.1f} seconds {when}")
        return status

    def assert_connected(self, when):
        self._require_connected(self._step("checked", "home_report"), when)

    def open_idle(self, count):
        """Open connections that never prove a pairing; Amity may close or refuse them."""
        step = self._step("idle_opened", "home_open_idle", {"count": count})
        self._require_connected(step, "for connections that never proved a pairing")
        if step["idle"]["open"] + step["idle"]["closed"] + step["idle"]["refused"] != count:
            raise HomeKitError("The harness did not open its idle connections")

    def open_slow_request(self):
        """Open one more connection, whose request arrives a byte at a time and never proves a pairing."""
        step = self._step("slow_request_opened", "home_open_idle", {"count": 1, "slow": True})
        self._require_connected(step, "for a request that arrives slowly")
        if step["idle"]["open"] != 1:
            raise HomeKitError("The harness did not open its slow connection")

    def assert_slow_request_closed(self):
        if self._step("checked", "home_report")["idle"]["closed"] != 1:
            self._fail("Amity kept a connection whose request did not arrive in time")

    def open_unread_requests(self):
        """Open one more connection, which sends many requests without a pairing and reads no answer."""
        step = self._step("unread_requests_opened", "home_open_unread")
        self._require_connected(step, "for requests whose answers nobody reads")
        if step["idle"]["open"] != 1:
            raise HomeKitError("The harness did not open its connection that reads no answers")

    def assert_unread_requests_closed(self):
        """Amity must have closed that connection before this reads the answers."""
        if self._step("unread_requests_read", "home_read_unread", {"seconds": CLOSED_SECONDS})["idle"]["closed"] != 1:
            self._fail("Amity kept a connection that did not read its answers")

    def close_idle(self):
        self._require_connected(self._step("idle_closed", "home_close_idle"), "as idle connections closed")

    def reopen(self, number):
        """One device leaves and comes back."""
        step = self._step("device_returned", "home_reopen", {"number": number, "seconds": RETURN_SECONDS})
        self._require_connected(step, f"when device {number} came back")

    def vanish(self, number):
        """One device leaves the network while Amity sends it a long answer."""
        self._step("device_vanished", "home_vanish", {"number": number})

    def assert_answer_unsent(self, number):
        """Check the harness itself: Amity had to wait only if it could not send its whole answer."""
        device = self._step("checked", "home_report")["devices"][number - 1]
        if device["taken_bytes"] + SENT_AHEAD_BYTES >= device["answer_bytes"]:
            raise HomeKitError("The harness took the whole answer for its vanished device")

    def assert_notified(self, name, value, *, since, sender):
        """Every device but the sender must hear of the change on its own connection."""
        others = [control.number for control in self.controls if control.number != sender]
        told = self.worker.rpc("home_notified", {"name": name, "value": value, "since_ns": since.started_ns,
                                                 "numbers": others, "seconds": NOTIFY_SECONDS})
        self._note("notified", characteristic=name, value=value, sender=sender, after_ms=told)
        missed = [number for number in others if told.get(str(number)) is None]
        if missed:
            self._fail(f"Home device {', '.join(map(str, missed))} was not told of a change", missed=missed)

    def remove(self):
        """Remove Amity from the home on device 1; it must close every connection."""
        step = self._step("removed", "home_remove", {"number": 1, "seconds": REMOVE_SECONDS})
        kept = [device["number"] for device in step["devices"] if device["connected"]]
        if kept:
            self._fail(f"Amity kept home device {', '.join(map(str, kept))} connected after its removal", kept=kept)
        self.close()


def switch_activity(home, number, scan, activity, slot, expect):
    """Select an activity on one device; its equipment and every other device must follow.

    ``expect`` checks the selection's fresh CEC commands on the wires.
    """
    action = _boundary(home.dut, scan, "homekit_input")
    activity._needs_standby, activity._last_start_terminal = True, False
    if home.device(number).select_input(slot) != 0:
        raise AssertionError("HomeKit rejected a published input")
    expect(action)
    home.assert_notified("current_input", slot, since=action, sender=number)
    # Only a precondition of the next command: its key check needs settled state.
    return _settled(action, activity)
