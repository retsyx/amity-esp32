"""One TV or receiver whose HDMI ports carry two Amity adapters on one CEC wire.

All HDMI ports of a real TV, or of a real receiver, share one CEC wire, so two
adapters plugged into it hear each other. On the bench every DUT CEC pin has
its own wire. ``SharedWire`` joins two of those wires at frame level:

* The TV, receiver and other equipment on the wire answer on both pins with one
  state (``TvAttachment``, ``AvrAttachment``, ``PlaybackAttachment``,
  ``SwitchAttachment``).
* On each pin an ``AdapterStandIn`` holds the logical address of the adapter
  on the other pin. The kernel ACKs for it, and it transmits only frames which
  that adapter really sent, unchanged. It never answers a request by itself: a
  request reaches the real adapter, and the real reply comes back.

A relayed frame completes about one frame time after its original, where a
real wire delivers both at once. ``theater.OnCommand`` can place ordinary
traffic to make up for that. Bit-level effects (arbitration between the
two adapters, a NACK from one of them to a broadcast) are not modelled.
"""

from contextvars import copy_context
from dataclasses import dataclass
import http.client
import logging
import queue
import threading
import time
from urllib.error import HTTPError, URLError

from .cec import CecError
from .components import Component, PlaybackComponent, PowerState, SwitchComponent, TvComponent
from .connections import TentacleEndpoint
from .discovery import _identifier
from .dut import AmityHTTPError
from .enrollment import _unreachable
from .theater import views
from .topology import CecAddress
from .trace import event


class _DeviceField:
    """State of the one device behind several attachments."""

    def __init__(self, name):
        self.name = name

    def __get__(self, view, owner=None):
        if view is None:
            return self
        device = view.__dict__.get("_device")
        return getattr(device, self.name) if device is not None else view.__dict__[self.name]

    def __set__(self, view, value):
        device = view.__dict__.get("_device")
        if device is None:
            view.__dict__[self.name] = value
        else:
            setattr(device, self.name, value)


class _DeviceAttachment:
    """The same device answering at another DUT pin, with its own wire evidence."""

    def _join(self, device):
        if getattr(device, "_device", None) is not None:
            raise TypeError("An attachment needs its original component")
        if self.gpio == device.gpio:
            raise ValueError("The component already has an attachment on that CEC wire")
        self._device = device
        views = getattr(device, "_cec_views", None)
        if views is None:
            device._cec_views = views = [device]
        self._cec_views = views
        views.append(self)


_SHARED_FIELDS = ("_power", "_power_revision", "_power_calls", "_power_condition", "pressed_key",
                  "_active_input", "_input_revision", "_input_calls", "_selected_input",
                  "_switch_input_revision", "_switch_input_calls")


class TvAttachment(_DeviceAttachment, TvComponent):
    """The same TV seen by the adapter plugged into another of its inputs."""

    def __init__(self, tv, endpoint, *, hooks=None):
        if type(tv) is not TvComponent:
            raise TypeError("A TV attachment needs its original TV component")
        super().__init__(endpoint, tv.name, power=tv.power, vendor_id=tv.vendor_id, hooks=hooks)
        self._join(tv)


class PlaybackAttachment(_DeviceAttachment, PlaybackComponent):
    """The same player seen by another adapter on the player's shared wire."""

    def __init__(self, player, endpoint, *, address, hooks=None):
        if not isinstance(player, PlaybackComponent) or isinstance(player, PlaybackAttachment):
            raise TypeError("A player attachment needs its original player component")
        super().__init__(endpoint, player.name, address=address, address_type=player.address_type,
                         power=player.power, vendor_id=player.vendor_id, hooks=hooks)
        self._join(player)


class SwitchAttachment(_DeviceAttachment, SwitchComponent):
    """The same switch seen by the adapter plugged into one of its inputs."""

    def __init__(self, switch, endpoint, *, address, hooks=None):
        if type(switch) is not SwitchComponent:
            raise TypeError("A switch attachment needs its original switch component")
        super().__init__(endpoint, switch.name, address=address, vendor_id=switch.vendor_id, hooks=hooks)
        self._join(switch)


for _view, _names in ((TvAttachment, ("volume", "muted")), (PlaybackAttachment, ("active", "playing")),
                      (SwitchAttachment, ())):
    for _name in (*_SHARED_FIELDS, *_names):
        setattr(_view, _name, _DeviceField(_name))


_FRONT_ADDRESSES, _BACK_ADDRESSES = (4, 8, 11, 12, 13), (0, 14)


def adapter_address(endpoint, session):
    """Return the logical address the DUT adapter ACKs on its own pin, or None.

    A poll from a fixture device is the only traffic. Addresses which fixture
    devices hold on this wire cannot belong to the DUT.
    """
    present = [component for component in session.components if component.gpio == endpoint.gpio]
    poller = next(component for component in present
                  if not isinstance(component, AdapterStandIn) and component.power != PowerState.OFF)
    held = {component.address.logical for component in present}
    found = [logical for logical in (_FRONT_ADDRESSES if endpoint.direction == "front" else _BACK_ADDRESSES)
             if logical not in held and poller.send(logical).ok]
    if len(found) > 1:
        raise AssertionError("A DUT adapter pin answers at more than one logical address")
    return found[0] if found else None


class AdapterStandIn(Component):
    """What one DUT pin sees of the Amity adapter on another pin."""

    def __init__(self, endpoint, adapter, logical, *, relay):
        front = adapter.direction == "front"
        # Real adapters are Playback toward the TV or receiver and TV toward
        # their sources. The kernel allocates the logical address by that type.
        self.device_type, self.logical_address_type = (4, 3) if front else (0, 0)
        self.all_device_types = 0x10 if front else 0x80
        self.logical_addresses = _FRONT_ADDRESSES if front else _BACK_ADDRESSES
        # The physical address is nominal: the real adapter reports its own.
        super().__init__(endpoint, f"Amity {adapter.tentacle} {adapter.direction}",
                         address=CecAddress(logical, adapter.tv_input << 12 if front else 0), power=PowerState.ON)
        self.adapter = adapter
        self._relay = relay

    def announce(self):
        """Announce nothing: only the real adapter's own frames are relayed."""

    def receive(self, frame, *, transport="wire"):
        """Tap this pin for the other one. The kernel has already ACKed."""
        self._relay(self, frame, transport)


@dataclass(frozen=True)
class _Pin:
    adapter: TentacleEndpoint
    devices: tuple


class SharedWire:
    """Join the pins of two DUT adapters attached to one TV or receiver.

    ``devices`` lists the wire's equipment as (component on the first adapter's
    pin, its attachment on the second adapter's pin) pairs. The first adapter
    claims its logical address first. Its stand-in must hold that address on
    the second pin while the second adapter claims, as on a real wire:

    1. ``reserve()`` while the second adapter is not yet claiming.
    2. Let the second adapter claim (its Amity boots or joins the group).
    3. ``join()`` proves both real addresses and starts relaying.
    """

    def __init__(self, first, second, devices):
        if first.gpio == second.gpio or first.direction == second.direction == "back":
            raise ValueError("A shared wire joins two different adapters of one TV or receiver")
        devices = tuple(devices)
        if not devices or any(view_a.gpio != first.gpio or view_b.gpio != second.gpio or view_b not in views(view_a)
                              for view_a, view_b in devices):
            raise ValueError("Every device on a shared wire needs one attachment on each adapter's pin")
        self.first = _Pin(first, tuple(view for view, _ in devices))
        self.second = _Pin(second, tuple(view for _, view in devices))
        self.first_stand_in = self.second_stand_in = None
        self._attached, self._workers, self._queues = [], [], {}
        self._session = None
        self._joined = False

    def reserve(self, session, logical):
        """Hold the first adapter's address on the second adapter's pin."""
        if self._session is not None:
            raise RuntimeError("A shared wire cannot be reused")
        self._session = session
        self.first_stand_in = AdapterStandIn(self.second.adapter, self.first.adapter, logical, relay=self._heard)
        self._attach(self.first_stand_in)

    def _attach(self, stand_in):
        self._attached.append(stand_in)
        try:
            self._session.attach(stand_in)
        except BaseException:
            if stand_in._session is None:
                self._attached.remove(stand_in)
            raise

    def join(self, *, timeout=30):
        """Prove both adapters' distinct addresses, then relay between the pins.

        A joining or restarting Amity claims once it has scanned its sources,
        so wait for both adapters to answer.
        """
        if self.first_stand_in is None or self._joined:
            raise RuntimeError("Reserve the first adapter's address before joining a shared wire")
        deadline = time.monotonic() + timeout
        while True:
            first = adapter_address(self.first.adapter, self._session)
            second = adapter_address(self.second.adapter, self._session)
            if None not in (first, second) or time.monotonic() >= deadline:
                break
            time.sleep(0.1)
        event("shared_wire.addresses", first_gpio=self.first.adapter.gpio, first_address=first,
              second_gpio=self.second.adapter.gpio, second_address=second)
        if first != self.first_stand_in.address.logical or second is None:
            raise AssertionError("The adapters did not claim their logical addresses as on one shared wire")
        self.second_stand_in = AdapterStandIn(self.first.adapter, self.second.adapter, second, relay=self._heard)
        self._attach(self.second_stand_in)
        # One FIFO per destination pin keeps each wire's order, and a slow
        # transmission on one pin never delays the other direction.
        for stand_in in self._attached:
            self._queues[stand_in.gpio] = pending = queue.Queue()
            worker = threading.Thread(target=copy_context().run, args=(self._run, pending), daemon=True,
                                      name=f"shared-wire@{stand_in.gpio}")
            self._workers.append((worker, pending))
            worker.start()
        self._joined = True

    def _heard(self, stand_in, frame, transport):
        """Queue what the other pin must see. Runs under the session lock."""
        if not self._joined or frame.opcode is None:
            return
        here, there, other = ((self.first, self.second, self.first_stand_in)
                              if stand_in is self.second_stand_in else
                              (self.second, self.first, self.second_stand_in))
        if transport == "wire":
            # The only wire peer is this pin's DUT adapter; its stand-in on
            # the other pin repeats it.
            if frame.destination not in (15, stand_in.address.logical):
                return
            if frame.source == 15:
                event("shared_wire.unregistered", level=logging.WARNING, gpio=stand_in.gpio,
                      frame=frame.raw.hex(":"))
                return
            if frame.source != other.address.logical:
                self._session.fail(CecError("A DUT adapter changed its logical address on a shared wire"))
                return
            sender = other
        elif frame.destination == 15:
            # Equipment heard on one pin is heard on the other one too.
            source = next((device for device in here.devices if device.address.logical == frame.source), None)
            if source is None:
                return
            sender = there.devices[here.devices.index(source)]
        else:
            return
        self._queues[sender.gpio].put((sender, frame))

    def _run(self, pending):
        try:
            while (item := pending.get()) is not None:
                self._session.relay(*item)
        except BaseException as error:
            event("shared_wire.relay_failed", level=logging.ERROR, error_type=type(error).__name__)
            self._session.fail(error)

    def close(self):
        """Stop relaying and release the stand-ins' addresses."""
        self._joined = False
        workers, self._workers = self._workers, []
        for _, pending in workers:
            pending.put(None)
        for worker, _ in workers:
            worker.join(10)
            if worker.is_alive():
                raise CecError("A shared wire relay did not stop")
        attached, self._attached = self._attached, []
        if attached:
            self._session.detach(*attached)


def _restart_main(dut, *, claimed, before_claim):
    """Restart the main from its UI and return once its saved setup runs again.

    ``claimed()`` reports whether an adapter still answers at its old address.
    ``before_claim()`` runs when it no longer does, before the new boot claims.
    """
    before = dut.get_system()
    configuration = dut.request("/api/config")
    if dut.request("/api/reboot", {}).get("ok") is not True:
        raise AssertionError("The main did not accept its restart")
    dut._token = None
    dut.close()
    deadline = time.monotonic() + dut._runtime.timeout

    def remaining():
        budget = deadline - time.monotonic()
        if budget <= 0:
            raise TimeoutError("The main did not become ready after its restart")
        return budget

    while claimed():
        remaining()
    event("shared_wire.main_down", dut=dut.name)
    before_claim()
    while True:
        try:
            ready = dut.probe_ready(timeout=min(3, remaining()))
            if ready.get("device_id") != dut.identity.device_id:
                raise AssertionError("The main's readiness check returned another device")
            if ready.get("ready") is True and _identifier(ready.get("boot_id")) and ready["boot_id"] != before["boot_id"]:
                dut.authenticate()
                system = dut.get_system()
                config = dut.request("/api/config")
                if any(config.get(key) != configuration.get(key) for key in ("config_revision", "presentation_revision")):
                    raise AssertionError("The main's restart changed its saved configuration")
                if (system.get("boot_id") == ready["boot_id"] and system.get("ready") is True
                        and system.get("configuration_pending") is False
                        and system.get("applied_config_revision") == config.get("config_revision")
                        and system.get("applied_presentation_revision") == config.get("presentation_revision")):
                    event("shared_wire.main_ready", dut=dut.name, old_boot=before["boot_id"], new_boot=system["boot_id"])
                    return
        except (OSError, URLError, http.client.HTTPException, AmityHTTPError) as error:
            if isinstance(error, (HTTPError, AmityHTTPError)):
                if (error.code if isinstance(error, HTTPError) else error.status) not in {408, 429, 500, 502, 503, 504}:
                    raise
            elif not _unreachable(error):
                raise
        time.sleep(min(0.25, remaining()))


class SharedWires:
    """The shared wires of one theater, owned by a TestBed.

    Adapters keep their logical address until they restart, and on separate
    bench wires both adapters of a pair hold the same one. ``restart_main``
    lets a main's own adapters claim again next to each other and restores
    their original addresses at cleanup. A member needs no restart: it claims
    when it joins the group, so ``reserve`` before Add and ``join`` after it.
    """

    # After activities, settings and members: those cleanups still use CEC.
    _cleanup_priority = 3

    def __init__(self, bed, *wires):
        self.bed, self.session, self.wires = bed, bed.session, wires
        self._restarted = None
        bed.add_cleanup(self.close)

    def reserve(self):
        for wire in self.wires:
            logical = adapter_address(wire.first.adapter, self.session)
            if logical is None:
                raise AssertionError("The first adapter of a shared wire holds no logical address")
            wire.reserve(self.session, logical)
        return self

    def join(self):
        for wire in self.wires:
            wire.join()
        self.session.assert_healthy()
        return self

    def _addresses(self, *, timeout=30):
        """Every adapter's address, once a restarted Amity has claimed them all."""
        adapters = dict.fromkeys(pin.adapter for wire in self.wires for pin in (wire.first, wire.second))
        deadline = time.monotonic() + timeout
        while True:
            addresses = {adapter: adapter_address(adapter, self.session) for adapter in adapters}
            if None not in addresses.values() or time.monotonic() >= deadline:
                return addresses
            time.sleep(0.1)

    def restart_main(self, dut):
        """Let the main's adapters claim their addresses on the shared wires."""
        original = self._addresses()
        if None in original.values():
            raise AssertionError("Every adapter of a shared wire needs a logical address before the restart")
        last = self.wires[0].second.adapter
        self._restarted = dut, original

        def reserve():
            for wire in self.wires:
                wire.reserve(self.session, original[wire.first.adapter])

        _restart_main(dut, claimed=lambda: adapter_address(last, self.session) is not None, before_claim=reserve)
        return self.join()

    def close(self):
        errors = []
        for wire in self.wires:
            try:
                wire.close()
            except BaseException as error:
                errors.append(error)
        restarted, self._restarted = self._restarted, None
        if restarted is not None:
            dut, original = restarted
            last = self.wires[0].second.adapter
            # A failed CEC session can no longer poll, but the main must still
            # return to its original addresses.
            polling = not self.session._stop.is_set()
            # The first scan after a restart chooses each adapter's HDMI
            # address. Hide the sources, so this theater leaves none behind.
            sources = [component for component in self.bed.components
                       if polling and any(view.direction == "back" for view in views(component))]
            for component in sources:
                component.power_off()
            dut.authenticate()
            _restart_main(dut, claimed=lambda: polling and adapter_address(last, self.session) is not None,
                          before_claim=lambda: None)
            for component in sources:
                component.standby()
            if polling and self._addresses() != original:
                raise AssertionError("The main's adapters did not return to their original logical addresses")
        if errors:
            raise errors[0]
