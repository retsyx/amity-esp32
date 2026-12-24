"""A nearby Bluetooth device that connects to a board waiting for another one, and says nothing.

A Pi Bluetooth adapter finds the board's own advertisement, for Add or for
Matter setup, and connects to it through BlueZ, as a phone or computer nearby
can. BlueZ then looks up the board's services by itself; nothing is ever written
to them. The start and end of the connection are BlueZ's, never what a board
says about it.
"""

import asyncio
import threading
import time

from .ble_keyboard_worker import _plain
from .enrollment import MatterEnrollment, _adapter_lock
from .matter_advertisements import MATTER_SERVICE, BlueZScan, observer_adapter, setup_discriminator
from .trace import event


ADD_SERVICE = "d6357cd0-0116-4681-a7b5-cb9d090ca311"
# A waiting board advertises about ten times a second.
HEARD_SECONDS = 15
# Finding the board again, connecting, and BlueZ's own look at its services.
CONNECT_SECONDS = 20
CONNECT_ATTEMPTS = 3


class BlueZCentral(BlueZScan):
    """Connect one adapter to the named advertiser of a service, on request."""

    purpose = "connect over Bluetooth"
    advertiser = "the board waiting to be added"

    def __init__(self, adapter, service, name, changed):
        super().__init__(adapter, None)
        self.service, self.name, self.changed = service, name, changed
        self._devices, self._heard = {}, set()
        self._found = self._device = None

    def connect(self):
        """Hear the board's advertisement, then connect to it. ``changed`` tells when the link starts and ends."""
        return asyncio.run_coroutine_threadsafe(self._connect(), self._loop).result(HEARD_SECONDS + CONNECT_SECONDS + 15)

    def _filter(self):
        """BlueZ's discovery filter besides the transport: names, types and values."""
        return {"UUIDs": ("as", [self.service])}

    def _wanted(self, device):
        return device.get("Name") == self.name and self.service in device.get("UUIDs", ())

    async def _scan(self):
        from dbus_next import BusType
        from dbus_next.aio import MessageBus
        self._loop, self._stop = asyncio.get_running_loop(), asyncio.Event()
        bus = self._bus = await asyncio.wait_for(MessageBus(bus_type=BusType.SYSTEM).connect(), 5)
        try:
            for member in ("PropertiesChanged", "InterfacesAdded", "InterfacesRemoved"):
                await self._call(bus, "org.freedesktop.DBus", "AddMatch", "s",
                                 ["type='signal',sender='org.bluez',member='" + member + "'"],
                                 path="/org/freedesktop/DBus", destination="org.freedesktop.DBus")
            objects = await self._call(bus, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", path="/")
            for path, interfaces in _plain(objects[0]).items():
                self._remember(path, interfaces.get("org.bluez.Device1", {}))
            bus.add_message_handler(self._signal)
            self._ready.set()
            await self._stop.wait()
        finally:
            bus.remove_message_handler(self._signal)
            try:
                if self._device is not None:
                    # This also ends a link that the board has kept.
                    await self._call(bus, "org.bluez.Adapter1", "RemoveDevice", "o", [self._device])
            finally:
                bus.disconnect()

    async def _connect(self):
        from dbus_next import Variant
        self._heard.clear()
        self._found = self._loop.create_future()
        # BlueZ connects more reliably while it is not scanning.
        await self._call(self._bus, "org.bluez.Adapter1", "SetDiscoveryFilter", "a{sv}",
                         [{"Transport": Variant("s", "le"), "DuplicateData": Variant("b", True),
                           **{name: Variant(*option) for name, option in self._filter().items()}}])
        await self._call(self._bus, "org.bluez.Adapter1", "StartDiscovery")
        try:
            self._device = await asyncio.wait_for(self._found, HEARD_SECONDS)
        except asyncio.TimeoutError:
            raise AssertionError("The Pi did not hear " + self.advertiser + " within "
                                 + str(HEARD_SECONDS) + " seconds") from None
        finally:
            self._found = None
            await self._call(self._bus, "org.bluez.Adapter1", "StopDiscovery")
        await self._call(self._bus, "org.bluez.Device1", "Connect", path=self._device, timeout=CONNECT_SECONDS)

    def _remember(self, path, properties):
        if path.startswith(self.adapter + "/dev_"):
            self._devices.setdefault(path, {}).update(properties)

    def _signal(self, message):
        now = time.monotonic_ns()
        if message.member == "InterfacesRemoved":
            self._devices.pop(message.body[0], None)
            return
        if message.member == "InterfacesAdded":
            path, changed = message.body[0], _plain(message.body[1]).get("org.bluez.Device1", {})
        elif message.member == "PropertiesChanged" and message.body[0] == "org.bluez.Device1":
            path, changed = message.path, _plain(message.body[1])
        else:
            return
        if not path.startswith(self.adapter + "/dev_"):
            return
        self._remember(path, changed)
        if "RSSI" in changed:
            # Only a received advertisement has a signal strength.
            self._heard.add(path)
        device = self._devices[path]
        if (self._found is not None and not self._found.done() and path in self._heard
                and self._wanted(device)):
            self._found.set_result(path)
        if path == self._device and type(changed.get("Connected")) is bool:
            self.changed(changed["Connected"], now)


class BlueZMatterCentral(BlueZCentral):
    """Connect one adapter to the board whose Matter setup has this discriminator."""

    advertiser = "the main advertise Matter setup"

    def __init__(self, adapter, discriminator, changed):
        super().__init__(adapter, MATTER_SERVICE, None, changed)
        self.discriminator = discriminator

    def _filter(self):
        # BlueZ filters by listed services. Matter only sends data for its own.
        return {}

    def _wanted(self, device):
        return setup_discriminator(device.get("ServiceData")) == self.discriminator


class SilentBluetoothDevice:
    """Hold a silent connection to a board whose Add window is open, and time its end.

    It takes the free Pi adapter that a test's own keyboards choose last.
    """

    board, harm = "The board waiting to be added", "so no Amity could find it"

    def __init__(self, candidate, *, central=None):
        self.candidate = candidate
        self._central_factory = central
        self._condition = threading.Condition()
        self._began = self._ended = None
        self._entered = self._closed = False
        self._central = self._lock = None
        self._record = {"kind": "silent_bluetooth_device", "device_id": candidate.identity.device_id, "checks": []}
        bed = candidate._testbed
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self._record)

    def __enter__(self):
        if self._entered or self._closed:
            raise RuntimeError("A silent Bluetooth device cannot be reused")
        adapter = observer_adapter()
        self._lock = _adapter_lock(int(adapter.removeprefix("hci")))
        self._lock.__enter__()
        try:
            self._central = self._new_central(adapter)
            self._central.start()
        except BaseException:
            self._lock.__exit__(None, None, None)
            raise
        self._entered = True
        self._note("ready", adapter=adapter)
        return self

    def __exit__(self, exc_type, exc, traceback):
        self._closed = True
        try:
            self._central.stop()
        except Exception as error:
            if exc is None:
                raise
            exc.add_note("Silent Bluetooth device cleanup failed: " + type(error).__name__)
        finally:
            self._lock.__exit__(None, None, None)
        return False

    def _new_central(self, adapter):
        return (self._central_factory or BlueZCentral)(
            adapter, ADD_SERVICE, "A-" + self.candidate.identity.device_id[-6:], self._changed)

    def _note(self, phase, **values):
        self._record["checks"].append({"phase": phase, "monotonic_ns": time.monotonic_ns(), **values})
        event("silent_device." + phase, dut=self.candidate.name, **values)

    def _changed(self, connected, timestamp_ns):
        with self._condition:
            if connected:
                self._began, self._ended = timestamp_ns, None
            elif self._began is not None and self._ended is None:
                self._ended = timestamp_ns
            self._condition.notify_all()

    def _board(self):
        return self.board[0].lower() + self.board[1:]

    def connect(self):
        """Find the waiting board and connect to it; return when the link began (monotonic ns)."""
        if not self._entered or self._closed:
            raise RuntimeError("Use the silent Bluetooth device inside its context")
        attempt = 1
        while True:
            with self._condition:
                self._began = self._ended = None
            try:
                self._central.connect()
                break
            except (RuntimeError, TimeoutError) as error:
                # The first packets of a link can be lost on the air.
                self._note("connect_failed", attempt=attempt, error_type=type(error).__name__)
                if attempt == CONNECT_ATTEMPTS:
                    raise RuntimeError("The Pi could not connect to " + self._board()) from error
            attempt += 1
        with self._condition:
            if self._began is None:
                self._condition.wait(1)
            began = self._began
        if began is None:
            raise RuntimeError("BlueZ never reported its connection to " + self._board())
        self._note("connected", began_monotonic_ns=began)
        return began

    def seconds(self):
        """How long the link lasted, or has lasted so far."""
        with self._condition:
            return ((self._ended or time.monotonic_ns()) - self._began) / 1e9

    def assert_dropped(self, *, within, after=0):
        """Require the board to end the link ``after`` to ``within`` seconds after it began."""
        with self._condition:
            while self._ended is None:
                remaining = within - (time.monotonic_ns() - self._began) / 1e9
                if remaining <= 0:
                    break
                self._condition.wait(remaining)
            ended = self._ended
        lasted = self.seconds()
        self._note("dropped" if ended is not None else "kept", seconds=round(lasted, 3))
        if ended is None:
            raise AssertionError(self.board + " kept a silent Bluetooth device for "
                                 + format(lasted, ".1f") + " seconds, " + self.harm)
        if not after <= lasted <= within:
            raise AssertionError("The board dropped the silent device after " + format(lasted, ".1f")
                                 + " seconds, not " + str(after) + " to " + str(within))
        return self


class SilentMatterDevice(SilentBluetoothDevice):
    """Hold a silent connection to the main while its Matter setup is open, and after it."""

    board, harm = "The main", "also after Matter setup had closed, so its Bluetooth stayed taken"

    def __init__(self, main, *, central=None):
        if main.name != main._runtime.main_dut:
            raise ValueError("Connect to the selected main's Matter setup")
        super().__init__(main, central=central)

    def _new_central(self, adapter):
        discriminator = (self.candidate._runtime.enrollment_factory or MatterEnrollment)().discriminator()
        return (self._central_factory or BlueZMatterCentral)(adapter, discriminator, self._changed)

    def assert_kept(self, seconds):
        """Require the main to leave the link alone until ``seconds`` after it began."""
        with self._condition:
            while self._ended is None:
                remaining = seconds - (time.monotonic_ns() - self._began) / 1e9
                if remaining <= 0:
                    break
                self._condition.wait(remaining)
            ended = self._ended
        self._note("kept" if ended is None else "dropped", seconds=round(self.seconds(), 3))
        if ended is not None:
            raise AssertionError("The main dropped a Bluetooth device after " + format(self.seconds(), ".1f")
                                 + " seconds while Matter setup was open, as it would drop a slow phone")
        return self
