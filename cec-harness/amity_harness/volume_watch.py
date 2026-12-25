"""The volume presses that Amity sends, as they pass on the CEC wires."""

import time

from .keys import Key

# Amity sends one volume press every 250 ms. After this long without another
# one, none is left to come.
SETTLED_SECONDS = 1.5
_KEYS = {bytes([key]): key for key in (Key.VOLUME_UP, Key.VOLUME_DOWN)}


class VolumeWatch:
    """Records every volume press; only ``receiver`` may get any.

    List the other equipment too, so that a press sent there is noticed. Enter
    the watch before the first volume step.
    """

    def __init__(self, receiver, *others):
        self.receiver, self.equipment = receiver, (receiver, *others)
        self._presses = []

    def __enter__(self):
        self._session = self.receiver._session
        with self._session._lock:
            for component in self.equipment:
                component._wire_observers.add(self._observe)
        return self

    def __exit__(self, exc_type, exc, traceback):
        with self._session._lock:
            for component in self.equipment:
                component._wire_observers.discard(self._observe)

    def _observe(self, component, frame, transport):
        # Fixture peers are virtual. What arrives from the wire is the DUT.
        if (transport == "wire" and frame.opcode == 0x44 and frame.operands in _KEYS
                and frame.destination == component.address.logical):
            self._presses.append((component, _KEYS[frame.operands], frame.timestamp_ns))

    def settled(self, *, since, timeout=60):
        """Wait for the last press; return each one after ``since`` as (key, wire timestamp)."""
        asked = time.monotonic_ns()
        while True:
            self._session.assert_healthy()
            with self._session._lock:
                presses = [press for press in self._presses if press[2] > since]
            now = time.monotonic_ns()
            if now - max([asked, *(stamp for _, _, stamp in presses)]) >= SETTLED_SECONDS * 1e9:
                break
            if now - asked >= timeout * 1e9:
                raise AssertionError(f"Volume presses still came after {timeout} seconds")
            time.sleep(.05)
        if any(component is not self.receiver for component, _, _ in presses):
            raise AssertionError("A volume press went to equipment other than the receiver")
        return [(key, stamp) for _, key, stamp in presses]
