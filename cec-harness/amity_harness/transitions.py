"""Physical command ordering and shared-device preservation during a handoff.

Linux RX timestamps describe completed frames. This checks their completion
order across an owner's isolated wires; it does not measure the first edge of
a frame or qualify electrical timing between wires.
"""

import math
import threading
import time

from .components import AvrComponent, PlaybackComponent, TvComponent


class _WireObservation:
    def __init__(self, components):
        self.components = tuple(dict.fromkeys(components))
        if not self.components:
            raise ValueError("An activity wire observation needs equipment")
        self._session = None
        self._condition = threading.Condition()
        self._frames = []
        self._invalid_clock = False
        self._checked = self._closed = False

    def _validate(self, boundary):
        contexts = [component._wire_context(boundary) for component in self.components]
        session = contexts[0][0]
        if any(context[0] is not session for context in contexts):
            raise AssertionError("Activity observation equipment belongs to different CEC sessions")
        if self._session is not None and self._session is not session:
            raise AssertionError("The activity observation CEC session changed")
        session.assert_healthy()
        if session._stop.is_set():
            raise AssertionError("The CEC session ended during the activity observation")
        return session, {component: context[2] for component, context in zip(self.components, contexts)}

    def __enter__(self):
        if self._session is not None or self._closed:
            raise RuntimeError("An activity wire observation cannot be reused")
        marker = time.monotonic_ns()
        self._session, self._initiators = self._validate(marker)
        with self._session._lock:
            self._started = time.monotonic_ns()
            for component in self.components:
                component._wire_observers.add(self._observe)
        return self

    def _observe(self, component, frame, transport):
        if transport != "wire" or frame.source != self._initiators[component]:
            return
        with self._condition:
            if type(frame.timestamp_ns) is not int or frame.timestamp_ns <= 0:
                self._invalid_clock = True
            elif frame.timestamp_ns >= self._started:
                self._frames.append((component, frame))
            self._condition.notify_all()

    @staticmethod
    def _power(component, frame):
        if frame.destination not in (component.address.logical, 15):
            return None
        if frame.opcode == 0x36 and not frame.operands:
            return "standby"
        if frame.destination != component.address.logical:
            return None
        if frame.opcode in (0x04, 0x0d) and not frame.operands:
            return "on"
        if frame.opcode == 0x44 and len(frame.operands) == 1:
            return {0x6d: "on", 0x6c: "off", 0x40: "toggle", 0x6b: "toggle"}.get(frame.operands[0])
        return None

    def _complete(self, since, *, through=None):
        if self._session is None or self._closed or self._checked:
            raise RuntimeError("Assert one active activity wire observation")
        session, initiators = self._validate(since)
        started = since if type(since) is int else getattr(since, "started_ns", None)
        if type(started) is not int or started < self._started or initiators != self._initiators:
            raise AssertionError("The activity action predates its wire observation")
        ended = max(time.monotonic_ns(), through or 0)
        deadline = max(time.monotonic(), ended / 1e9) + min(component._power_timeout for component in self.components)
        wires = {component.gpio for component in self.components}
        while True:
            session.assert_healthy()
            if session._stop.is_set() or any(component._session is not session for component in self.components):
                raise AssertionError("The CEC session ended during the activity observation")
            with session._lock:
                drained = all(session._wire_idle_since_ns.get(gpio, 0) >= ended for gpio in wires)
            if drained and time.monotonic_ns() >= ended:
                break
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("Activity wire receive coverage did not drain")
            with self._condition:
                self._condition.wait(min(remaining, 0.02))
        self._validate(since)
        with self._condition:
            if self._invalid_clock:
                raise AssertionError("Activity observation received a physical frame without a wire timestamp")
            frames = [(component, frame) for component, frame in self._frames
                      if started <= frame.timestamp_ns <= ended]
        return session, started, ended, wires, frames

    def __exit__(self, exc_type, exc, traceback):
        if self._session is not None:
            with self._session._lock:
                for component in self.components:
                    component._wire_observers.discard(self._observe)
        self._closed = True
        if exc_type is None and not self._checked:
            raise RuntimeError("The activity wire observation was not asserted")


class ActivityHandoff(_WireObservation):
    """Observe original wire traffic before submitting a local activity change.

    Ordinary power/input assertions still prove that the commands were applied.
    This observation additionally rejects out-of-order commands and transient
    power commands to shared equipment, even when a responder hook hides them.
    """

    def __init__(self, previous, selected, *, shared, receiver, source):
        self.previous, self.selected = previous, selected
        self.shared = tuple(shared)
        self.receiver, self.source = receiver, source
        super().__init__((previous, selected, *self.shared, receiver, source))
        if previous is selected or not self.shared:
            raise ValueError("A handoff needs different displays and shared equipment")
        if any(component.dut is not previous.dut for component in self.components):
            raise ValueError("Handoff ordering applies independently within one Amity")

    def assert_ordered(self, *, since):
        """Require old Standby, selected power-on, then source routing.

        Observe shared equipment throughout the submitted action, and drain
        each receiver through the assertion boundary before accepting absence.
        No fixed quiet period is added to firmware activity execution.
        """
        session, started, ended, wires, frames = self._complete(since)
        with self._condition:
            for component, frame in frames:
                if component in self.shared and self._power(component, frame) is not None:
                    raise AssertionError("Shared equipment received a power command during handoff")
            old = [frame for component, frame in frames if component is self.previous
                   and frame.destination == component.address.logical and self._power(component, frame) == "standby"]
            new = [frame for component, frame in frames if component is self.selected
                   and self._power(component, frame) == "on"]
            route = [frame for component, frame in frames if component is self.receiver
                     and frame.destination == 15 and frame.opcode == 0x86
                     and frame.operands == self.source.address.physical.to_bytes(2, "big")]
            if not old or not new or not route:
                raise AssertionError("Handoff lacks fresh physical Standby, power-on or source routing")
            if (max(frame.timestamp_ns for frame in old) >= min(frame.timestamp_ns for frame in new)
                    or max(frame.timestamp_ns for frame in new) >= min(frame.timestamp_ns for frame in route)):
                raise AssertionError("Handoff physical commands completed out of order")
            proof = {"kind": "wire_handoff", "timestamp_ns": time.monotonic_ns(),
                     "since_monotonic_ns": started, "observation_end_monotonic_ns": ended,
                     "previous": self.previous.name, "selected": self.selected.name,
                     "shared": [component.name for component in self.shared],
                     "standby_wire_timestamp_ns": max(frame.timestamp_ns for frame in old),
                     "power_on_wire_timestamp_ns": min(frame.timestamp_ns for frame in new),
                     "routing_wire_timestamp_ns": min(frame.timestamp_ns for frame in route),
                     "idle_receive_since_ns": {str(gpio): session._wire_idle_since_ns[gpio] for gpio in wires},
                     "observed_wires": sorted(wires), "timestamp_kind": "frame_completion"}
            self.receiver._routing_checks.append(proof)
            self.receiver._trace("component.handoff.assert_passed", **proof)
            self._checked = True
        return self


class ActivityDisplayStandby(_WireObservation):
    """Allow only the previous display's directed Standby during a handoff."""

    def __init__(self, display):
        if not isinstance(display, TvComponent) or display.direction != "front":
            raise ValueError("Display Standby observation needs one front TV")
        self.display = display
        super().__init__((display,))

    def assert_standby_only(self, *, since):
        session, started, ended, wires, frames = self._complete(since)
        controls = frozenset((0x04, 0x0d, 0x36, 0x44, 0x45, 0x80, 0x81, 0x82, 0x86, 0x9d))
        standby = []
        for component, frame in frames:
            if frame.opcode == 0x36 and frame.destination == component.address.logical and not frame.operands:
                standby.append(frame)
            elif frame.opcode in controls:
                raise AssertionError("The previous display received control beyond directed Standby")
        if not standby:
            raise AssertionError("Display handoff lacks fresh physical directed Standby")
        last = max(standby, key=lambda frame: frame.timestamp_ns)
        proof = {"kind": "wire_display_standby_only", "power": "standby", "command": "standby",
                 "timestamp_ns": time.monotonic_ns(), "since_monotonic_ns": started,
                 "observation_end_monotonic_ns": ended, "observed_wires": sorted(wires),
                 "idle_receive_since_ns": {str(gpio): session._wire_idle_since_ns[gpio] for gpio in wires},
                 "frame": last.raw.hex(":"), "source": last.source, "destination": last.destination,
                 "wire_timestamp_ns": last.timestamp_ns}
        with self.display._power_condition:
            self.display._power_checks.append(proof)
        self.display._trace("component.display_standby.assert_passed", **proof)
        self._checked = True
        return self


class _NoStandby(_WireObservation):
    def assert_preserved(self, *, since):
        """Reject physical Standby, power-off or toggle during a repair."""
        return self._assert_preserved(self._complete(since), context="activity repair")

    def assert_preserved_after(self, announcement, *, within=0.250):
        """Observe the full response window after a selected source announces."""
        if (isinstance(within, bool) or not isinstance(within, (int, float))
                or not math.isfinite(within) or not 0 < within <= 0.250):
            raise ValueError("Source announcement observation needs a positive window of at most 250 ms")
        started = None
        for component in self.components:
            try:
                started = component._activation_timestamp(announcement, exact_component=True)
                break
            except AssertionError:
                continue
        if started is None:
            raise AssertionError("No-Standby observation needs a physical Active Source from observed equipment")
        timing = {"trigger_wire_timestamp_ns": started,
                  "trigger_frame": announcement.frame.raw.hex(":"),
                  "max_elapsed_ns": int(within * 1e9)}
        completed = self._complete(started, through=started + timing["max_elapsed_ns"])
        return self._assert_preserved(completed, context="source announcement", timing=timing)

    def _assert_preserved(self, completed, *, context, timing=None):
        session, started, ended, wires, frames = completed
        if any(self._power(component, frame) in ("standby", "off", "toggle") for component, frame in frames):
            raise AssertionError(f"Selected equipment received Standby during {context}")
        proof = {"kind": "wire_no_standby", "timestamp_ns": time.monotonic_ns(),
                 "since_monotonic_ns": started, "observation_end_monotonic_ns": ended,
                 "idle_receive_since_ns": {str(gpio): session._wire_idle_since_ns[gpio] for gpio in wires},
                 "observed_wires": sorted(wires), **(timing or {})}
        for component in self.components:
            with component._power_condition:
                component._power_checks.append(dict(proof))
            component._trace("component.repair_power.assert_passed", **proof)
        self._checked = True
        return self


def observe_no_standby(*components):
    """Observe selected equipment before a repair or source announcement."""
    return _NoStandby(components)


class _NoWake(_WireObservation):
    @classmethod
    def _wakes(cls, component, frame):
        """Whether ``frame`` would bring ``component`` out of Standby.

        Image/Text View On and the Power, Power Toggle and Power On Function
        keys count for all equipment, and a toggle counts whatever the current
        state. The equipment models also wake a player on Play, a Play key or
        a Set Stream Path to its address, and an AVR on System Audio Mode Request.
        """
        if cls._power(component, frame) in ("on", "toggle"):
            return True
        opcode, operands = frame.opcode, frame.operands
        if isinstance(component, PlaybackComponent):
            if frame.destination == 15:
                return opcode == 0x86 and operands == component.address.physical.to_bytes(2, "big")
            return frame.destination == component.address.logical and (
                opcode == 0x41 and len(operands) == 1 or opcode == 0x44 and operands in (b"\x44", b"\x60"))
        return (isinstance(component, AvrComponent) and frame.destination == component.address.logical
                and opcode == 0x70 and len(operands) == 2)

    def assert_never_woken(self, *, since, hold):
        """Reject any waking command from ``since`` until ``hold`` seconds from now."""
        if (isinstance(hold, bool) or not isinstance(hold, (int, float))
                or not math.isfinite(hold) or hold <= 0):
            raise ValueError("A no-wake hold needs a positive finite duration")
        session, started, ended, wires, frames = self._complete(
            since, through=time.monotonic_ns() + int(hold * 1_000_000_000))
        for component, frame in frames:
            if self._wakes(component, frame):
                raise AssertionError(f"{component.name} received waking command {frame.raw.hex(':')} "
                                     "while other equipment was in use")
        proof = {"kind": "wire_never_woken", "power": "standby", "timestamp_ns": time.monotonic_ns(),
                 "since_monotonic_ns": started, "hold_ns": int(hold * 1_000_000_000),
                 "observation_end_monotonic_ns": ended, "observed_wires": sorted(wires),
                 "idle_receive_since_ns": {str(gpio): session._wire_idle_since_ns[gpio] for gpio in wires}}
        for component in self.components:
            with component._power_condition:
                component._power_checks.append(dict(proof))
            component._trace("component.never_woken.assert_passed", **proof)
        self._checked = True
        return self

    def assert_no_wake_after(self, announcement, *, standby, hold):
        """Reject wake-ups from a source's announcement through a Standby hold.

        ``standby`` is the source's wait_for_power proof of the Standby frame
        that answered the announcement. The hold lasts ``hold`` seconds from
        that frame's wire timestamp, and every observed wire is drained
        through its end. Any frame that ``_wakes`` observed equipment fails;
        Standby, directed or broadcast, is allowed.
        """
        if (isinstance(hold, bool) or not isinstance(hold, (int, float))
                or not math.isfinite(hold) or hold <= 0):
            raise ValueError("A Standby hold needs a positive finite duration")
        source = trigger = None
        for component in self.components:
            try:
                trigger = component._activation_timestamp(announcement, exact_component=True)
            except AssertionError:
                continue
            source = component
            break
        if source is None:
            raise AssertionError("No-wake observation needs a physical Active Source from observed equipment")
        standby_ns = standby.get("wire_timestamp_ns") if isinstance(standby, dict) else None
        if (type(standby_ns) is not int or standby_ns < trigger or standby.get("kind") != "wire_command"
                or standby.get("command") != "standby" or standby.get("power") != "standby"):
            raise AssertionError("The Standby hold needs the source's fresh physical Standby proof")
        hold_ns = int(hold * 1_000_000_000)
        session, started, ended, wires, frames = self._complete(trigger, through=standby_ns + hold_ns)
        if not any(component is source and frame.timestamp_ns == standby_ns
                   and frame.raw.hex(":") == standby.get("frame") and self._power(component, frame) == "standby"
                   for component, frame in frames):
            raise AssertionError("The source's Standby proof does not match an observed physical frame")
        for component, frame in frames:
            if self._wakes(component, frame):
                raise AssertionError(f"{component.name} received waking command {frame.raw.hex(':')} "
                                     "while equipment should remain in Standby")
        proof = {"kind": "wire_no_wake", "power": "standby", "timestamp_ns": time.monotonic_ns(),
                 "since_monotonic_ns": started, "trigger_wire_timestamp_ns": trigger,
                 "trigger_frame": announcement.frame.raw.hex(":"),
                 "standby_wire_timestamp_ns": standby_ns, "hold_ns": hold_ns,
                 "observation_end_monotonic_ns": ended, "observed_wires": sorted(wires),
                 "idle_receive_since_ns": {str(gpio): session._wire_idle_since_ns[gpio] for gpio in wires}}
        for component in self.components:
            with component._power_condition:
                component._power_checks.append(dict(proof))
            component._trace("component.no_wake.assert_passed", **proof)
        self._checked = True
        return self


def observe_no_wake(*components):
    """Observe equipment that must stay in Standby, before the action that must not wake it."""
    return _NoWake(components)
