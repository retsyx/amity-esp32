"""The remote battery the main publishes through HomeKit and Matter.

Both accessories publish one battery: the earliest paired remote's, never
another's. Its level is the last one that remote reported, also while it sleeps
disconnected, and full until it reports one. Without a paired remote they
publish a full battery that is not charging.
"""

import time

from .trace import event


# The main reads a remote's battery when the remote connects and on each
# notification, and polls it every 30 seconds.
SETTLE_SECONDS = 40
# Hold an unchanged observation this long after another remote's change.
HOLD_SECONDS = 3

# Matter Power Source enumerations.
STATUS_UNSPECIFIED, STATUS_ACTIVE = 0, 1
LEVEL_OK, LEVEL_WARNING, LEVEL_CRITICAL = 0, 1, 2
CHARGE_UNKNOWN, CHARGE_NOT_CHARGING = 0, 3


def published(level, *, paired=True):
    """HomeKit and Matter battery for the earliest remote's level; paired=False for no remote."""
    if not paired:
        return {"homekit": {"level": 100, "low": 0, "charging": 0},
                "matter": {"status": STATUS_UNSPECIFIED, "percent_remaining": 200,
                           "charge_level": LEVEL_OK, "charge_state": CHARGE_NOT_CHARGING}}
    if level is None:
        level = 100
    # A test keyboard reports no charging state, and a sleeping remote has none.
    return {"homekit": {"level": level, "low": int(level <= 20), "charging": None},
            "matter": {"status": STATUS_ACTIVE, "percent_remaining": 2 * level,
                       "charge_level": LEVEL_CRITICAL if level <= 10 else LEVEL_WARNING if level <= 20 else LEVEL_OK,
                       "charge_state": CHARGE_UNKNOWN}}


class RemoteBattery:
    """Observe the published battery against the main's own list of paired remotes."""

    def __init__(self, dut, homekit, matter, *, timeout=SETTLE_SECONDS):
        self.dut, self.homekit, self.matter, self.timeout = dut, homekit, matter, timeout
        bed = dut._testbed
        self._record = {"kind": "remote_battery", "checks": []}
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self._record)

    def read(self):
        return {"homekit": self.homekit.read_battery(), "matter": self.matter.read_battery()}

    def _remotes(self):
        state = self.dut.request("/api/remotes")
        remotes = state.get("remotes") if isinstance(state, dict) else None
        if not isinstance(remotes, list) or any(not isinstance(remote, dict) for remote in remotes):
            raise AssertionError("The remote UI returned no valid list of paired remotes")
        return remotes

    @staticmethod
    def _address(keyboard):
        return keyboard.identity["address"].upper()

    def _listed(self, keyboard, level, *, earliest, connected=True):
        remotes = self._remotes()
        if keyboard is None:
            return not remotes
        matches = remotes[:1] if earliest else remotes
        # The UI lists a level only once the remote has reported one.
        return any(remote.get("address", "").upper() == self._address(keyboard)
                   and remote.get("connected") is connected
                   and remote.get("battery") == (-1 if level is None else level) for remote in matches)

    def _wait(self, condition, message):
        deadline = time.monotonic() + self.timeout
        while True:
            result = condition()
            if result is not None:
                return result
            if time.monotonic() >= deadline:
                raise AssertionError(message)
            time.sleep(.25)

    def received(self, keyboard):
        """Wait until the main lists ``keyboard`` with its current level."""
        level = keyboard.battery_level
        self._wait(lambda: True if self._listed(keyboard, level, earliest=False) else None,
                   "The main did not receive the remote's battery level")
        self._record["checks"].append({"phase": "received", "address": self._address(keyboard), "percent": level})

    def expect(self, keyboard, *, connected=True):
        """Wait until ``keyboard`` (None: no remote) is earliest and both accessories publish its battery.

        connected=False expects the main to list it as disconnected, asleep.
        """
        level = None if keyboard is None else keyboard.battery_level
        expected = published(level, paired=keyboard is not None)
        last = {}

        def matched():
            if not self._listed(keyboard, level, earliest=True, connected=connected):
                return None
            last["observed"] = observed = self.read()
            return observed if observed == expected else None

        try:
            observed = self._wait(matched, "The published remote battery does not match the earliest remote")
        except AssertionError as error:
            error.add_note("Expected " + repr(expected) + ", last observed " + repr(last.get("observed")))
            raise
        check = {"phase": "published", "address": None if keyboard is None else self._address(keyboard),
                 "percent": level, "connected": connected and keyboard is not None, "observed": observed}
        self._record["checks"].append(check)
        event("remote_battery.published", dut=self.dut.name, **check)
        return observed

    def holds(self, keyboard, seconds=HOLD_SECONDS):
        """Require ``keyboard``'s battery to stay published, unchanged, for ``seconds``."""
        level = None if keyboard is None else keyboard.battery_level
        expected = published(level, paired=keyboard is not None)
        until = time.monotonic() + seconds
        reads = 0
        while True:
            observed = self.read()
            reads += 1
            if observed != expected:
                raise AssertionError("The main published another remote's battery: " + repr(observed))
            if time.monotonic() >= until:
                break
            time.sleep(.25)
        self._record["checks"].append({"phase": "held", "percent": level, "seconds": seconds, "reads": reads})
