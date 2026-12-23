"""Judge one user action by everything Amity then sends to a theater."""

from contextvars import copy_context
import logging
import threading
import time

from .components import PowerState
from .trace import event


class TheaterFailure(AssertionError):
    """What the equipment of a theater went through, step by step."""


def views(component):
    """Every pin attachment of the one device ``component`` represents."""
    return tuple(getattr(component, "_cec_views", (component,)))


class OnCommand:
    """Run ``action`` once, ``delay`` seconds after a device hears ``opcode``.

    Places ordinary equipment traffic at a chosen point of an activity start.
    The delay counts from the harness reading the DUT's complete frame, a few
    milliseconds after its last bit. What ``action`` transmits then waits for
    the wire like any other device. Frames of the DUT itself cannot be timed.
    """

    def __init__(self, listener, opcode, action, *, delay=0):
        self.listener, self.opcode, self.action, self.delay = listener, opcode, action, delay
        self._session = self._thread = self._error = None

    def __enter__(self):
        self._session = self.listener._session
        with self._session._lock:
            self.listener._wire_observers.add(self._heard)
        return self

    def _heard(self, component, frame, transport):
        if transport == "wire" and frame.opcode == self.opcode and self._thread is None:
            self._thread = threading.Thread(target=copy_context().run, args=(self._act, frame.timestamp_ns),
                                            daemon=True, name="on-command")
            self._thread.start()

    def _act(self, heard_ns):
        try:
            if self.delay:
                time.sleep(self.delay)
            started = time.monotonic_ns()
            self.action()
            event("theater.traffic", component=self.listener.name, opcode=self.opcode, command_wire_timestamp_ns=heard_ns,
                  started_ms=round((started - heard_ns) / 1e6, 1),
                  finished_ms=round((time.monotonic_ns() - heard_ns) / 1e6, 1))
        except BaseException as error:
            self._error = error

    def __exit__(self, exc_type, exc, traceback):
        with self._session._lock:
            self.listener._wire_observers.discard(self._heard)
        if self._thread is not None:
            self._thread.join(self.delay + 10)
        if exc is None and self._error is not None:
            raise self._error


def _power_command(component, frame):
    """Classify a DUT frame's power effect on ``component``, if any."""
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


# Frames that change what equipment does. Questions and answers do not.
_COMMANDS = frozenset((0x04, 0x0d, 0x36, 0x41, 0x42, 0x44, 0x45, 0x69, 0x70, 0x82, 0x86, 0x9d))


def _input_port(component, physical):
    """The HDMI input of ``component`` that leads to ``physical``, if any."""
    own, shift = component.address.physical, 12
    while shift >= 0 and (own >> shift) & 15:
        shift -= 4
    if shift < 0 or physical >> (shift + 4) != own >> (shift + 4):
        return None
    return (physical >> shift) & 15 or None


class TheaterWatch:
    """Judge one user action by the DUT commands on every wire of a theater.

    List each device once; all its pin attachments are watched. Enter the watch
    before the action. ``violations`` waits until the equipment reaches its
    expected state, observes the wires for ``hold`` more seconds, and returns
    everything that went wrong since the start, including a Standby which a
    later power-on repaired.
    """

    def __init__(self, session, equipment, *, hold, timeout=None):
        self.session, self.equipment, self.hold = session, tuple(equipment), hold
        self.timeout = max(component._power_timeout for component in self.equipment) if timeout is None else timeout
        self._frames, self._entered = [], False

    def __enter__(self):
        with self.session._lock:
            self._started = time.monotonic_ns()
            self._before = {component: component.power for component in self.equipment}
            for component in self.equipment:
                for view in views(component):
                    view._wire_observers.add(self._observe)
            self._entered = True
        return self

    def __exit__(self, exc_type, exc, traceback):
        with self.session._lock:
            for component in self.equipment:
                for view in views(component):
                    view._wire_observers.discard(self._observe)
            self._entered = False

    def _observe(self, view, frame, transport):
        # Fixture peers are virtual. What arrives from the wire is the DUT.
        if transport == "wire" and frame.timestamp_ns >= self._started:
            self._frames.append((view, frame))

    def _reached(self, on, inputs):
        return (all((component.power == PowerState.ON) == (component in on) for component in self.equipment)
                and all(component.active_input is not None
                        and _input_port(component, component.active_input) == port
                        for component, port in inputs.items()))

    def violations(self, step, *, on, inputs=None, quiet=False, replaced=()):
        """Return what went wrong for the user, empty when nothing did.

        ``on`` is the equipment that must be on; all other equipment must be
        in Standby. ``inputs`` maps a TV or receiver to its expected HDMI input.
        With ``quiet`` Amity must not send any command at all. ``replaced`` is
        the equipment of a choice that the user replaced while it was starting.
        It may have been turned on, and inputs selected for it, so for that
        equipment and for all inputs only the end counts.
        """
        if not self._entered:
            raise RuntimeError("Judge an action inside its active watch")
        on, inputs, replaced = frozenset(on), dict(inputs or {}), frozenset(replaced)
        deadline = time.monotonic() + self.timeout
        while time.monotonic() < deadline:
            self.session.assert_healthy()
            with self.session._lock:
                if self._reached(on, inputs):
                    break
            time.sleep(0.01)
        ended = time.monotonic_ns() + int(self.hold * 1_000_000_000)
        gpios = {view.gpio for component in self.equipment for view in views(component)}
        deadline = ended / 1e9 + 5
        while True:
            self.session.assert_healthy()
            with self.session._lock:
                if all(self.session._wire_idle_since_ns.get(gpio, 0) >= ended for gpio in gpios):
                    break
            if time.monotonic() >= deadline:
                raise TimeoutError("CEC receive coverage did not drain after the observation window")
            time.sleep(0.02)
        with self.session._lock:
            frames = sorted(self._frames, key=lambda item: item[1].timestamp_ns)
            found = self._judge(frames, on, inputs, replaced)
            if quiet:
                found += [f"{row['frame']} from {row['adapter']} after {row['ms']:.0f} ms, but no command was expected"
                          for row in self._evidence([item for item in frames if item[1].opcode in _COMMANDS])]
        event("theater.step", step=step, level=logging.ERROR if found else logging.INFO,
              since_monotonic_ns=self._started, observation_end_monotonic_ns=ended, violations=found,
              frames=self._evidence(frames))
        return [f"{step}: {text}" for text in found]

    def _evidence(self, frames):
        seen, rows = set(), []
        for view, frame in frames:
            key = view.gpio, frame.timestamp_ns, frame.raw
            if key not in seen:
                seen.add(key)
                rows.append({"ms": round((frame.timestamp_ns - self._started) / 1e6, 1), "gpio": view.gpio,
                             "adapter": f"{view.dut.name} {view.tentacle} {view.direction}", "frame": frame.raw.hex(":")})
        return rows

    def _judge(self, frames, on, inputs, replaced):
        found = []

        def sent(view, frame):
            return (f"{frame.raw.hex(':')} from {view.dut.name} adapter {view.tentacle} {view.direction} "
                    f"after {(frame.timestamp_ns - self._started) / 1e6:.0f} ms")

        for component in self.equipment:
            name = f"{component.name} ({component.dut.name} adapter {component.tentacle})"
            seen = [(view, frame) for view, frame in frames if view in views(component)]
            commands = [(_power_command(view, frame), view, frame) for view, frame in seen]
            if component in on:
                found += [f"{name} must be on but received {sent(view, frame)}"
                          for command, view, frame in commands if command in ("standby", "off", "toggle")]
                if component.power != PowerState.ON:
                    found.append(f"{name} ended off")
            else:
                if (self._before[component] == PowerState.ON
                        and not any(command == "standby" for command, _, _ in commands)):
                    found.append(f"{name} never received Standby")
                found += [f"{name} must be off but received {sent(view, frame)}"
                          for command, view, frame in commands
                          if command in ("on", "toggle") and component not in replaced]
                if component.power != PowerState.STANDBY:
                    found.append(f"{name} ended on")
            if component in inputs:
                routes = [(_input_port(view, int.from_bytes(frame.operands, "big")), view, frame)
                          for view, frame in seen if frame.destination == 15 and frame.opcode in (0x82, 0x86)
                          and len(frame.operands) == 2]
                first = next((index for index, (port, _, _) in enumerate(routes) if port == inputs[component]), None)
                if first is not None and not replaced:
                    found += [f"{name} was on input {inputs[component]} but was switched away by {sent(view, frame)}"
                              for port, view, frame in routes[first + 1:] if port not in (None, inputs[component])]
                actual = None if component.active_input is None else _input_port(component, component.active_input)
                if actual != inputs[component]:
                    found.append(f"{name} ended on input {actual}, expected {inputs[component]}")
        return found
