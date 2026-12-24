"""The main's Matter setup advertisements, as another device nearby hears them.

A Pi Bluetooth adapter scans through BlueZ. A board opening Matter setup
broadcasts its discriminator, so other boards nearby are never mistaken for the
main. An open window seen only in the main's own UI proves nothing here.
"""

import asyncio
import re
import threading
import time

from .ble_keyboard_worker import _adapter_held, _plain
from .bluetooth import bluetooth_adapters
from .enrollment import MatterEnrollment, _adapter_lock
from .trace import event


MATTER_SERVICE = "0000fff6-0000-1000-8000-00805f9b34fb"
# Advertising starts at 20-60 ms and slows to at most 1.2 s after 30 s.
HEARD_SECONDS = 10
# An advertisement ending when setup closes may still be in the scanner.
STOP_SECONDS = 2
SILENT_SECONDS = 4


def setup_discriminator(service_data):
    """The discriminator in one advertisement's Matter setup payload, else None."""
    payload = service_data.get(MATTER_SERVICE) if isinstance(service_data, dict) else None
    # Opcode 0 is a commissionable device; the discriminator is the low 12 bits.
    if not isinstance(payload, (bytes, bytearray, list)) or len(payload) < 7 or payload[0] != 0:
        return None
    return (payload[1] | payload[2] << 8) & 0x0FFF


def observer_adapter():
    """The free adapter keyboards and enrollment choose last."""
    for adapter in reversed(bluetooth_adapters()):
        if not _adapter_held(adapter):
            return adapter
    raise RuntimeError("No Bluetooth adapter is free to observe Matter setup")


class BlueZScan:
    """Report each Matter setup advertisement one adapter receives, until stopped."""

    purpose = "scan for Matter setup"

    def __init__(self, adapter, heard):
        if re.fullmatch(r"hci[0-9]+", adapter) is None:
            raise ValueError("Choose a BlueZ hci adapter")
        self.adapter, self.heard = "/org/bluez/" + adapter, heard
        self.error = None
        self._payloads = {}
        self._ready, self._loop, self._stop = threading.Event(), None, None
        self._thread = threading.Thread(target=self._run, name="matter-scan", daemon=True)

    def start(self):
        self._thread.start()
        if not self._ready.wait(15):
            self.error = self.error or TimeoutError("Bluetooth scanning did not start")
        if self.error is not None:
            self.stop()
            raise RuntimeError("The Pi could not " + self.purpose) from self.error

    def stop(self):
        if self._loop is not None and self._thread.is_alive():
            try:
                self._loop.call_soon_threadsafe(self._stop.set)
            except RuntimeError:
                pass  # The loop has already closed.
        self._thread.join(15)
        if self._thread.is_alive():
            raise RuntimeError("Bluetooth scanning did not stop")

    def _run(self):
        try:
            asyncio.run(self._scan())
        except BaseException as error:
            self.error = self.error or error
        finally:
            self._ready.set()

    async def _call(self, bus, interface, member, signature="", body=(), *, path=None, destination="org.bluez",
                    timeout=5):
        from dbus_next import Message, MessageType
        reply = await asyncio.wait_for(bus.call(Message(
            destination=destination, path=path or self.adapter, interface=interface, member=member,
            signature=signature, body=list(body))), timeout)
        if reply.message_type == MessageType.ERROR:
            raise RuntimeError("BlueZ rejected " + member + " (" + reply.error_name + ")")
        return reply.body

    async def _scan(self):
        from dbus_next import BusType, Variant
        from dbus_next.aio import MessageBus
        self._loop, self._stop = asyncio.get_running_loop(), asyncio.Event()
        bus = await asyncio.wait_for(MessageBus(bus_type=BusType.SYSTEM).connect(), 5)
        scanning = False
        try:
            for member in ("PropertiesChanged", "InterfacesAdded", "InterfacesRemoved"):
                await self._call(bus, "org.freedesktop.DBus", "AddMatch", "s",
                                 ["type='signal',sender='org.bluez',member='" + member + "'"],
                                 path="/org/freedesktop/DBus", destination="org.freedesktop.DBus")
            objects = await self._call(bus, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", path="/")
            for path, interfaces in _plain(objects[0]).items():
                # BlueZ remembers earlier advertisers; that is not hearing one.
                self._remember(path, interfaces.get("org.bluez.Device1", {}))
            bus.add_message_handler(self._signal)
            # Report every received advertisement, not only changed ones.
            await self._call(bus, "org.bluez.Adapter1", "SetDiscoveryFilter", "a{sv}",
                             [{"Transport": Variant("s", "le"), "DuplicateData": Variant("b", True)}])
            await self._call(bus, "org.bluez.Adapter1", "StartDiscovery")
            scanning = True
            self._ready.set()
            await self._stop.wait()
        finally:
            bus.remove_message_handler(self._signal)
            try:
                if scanning and self.error is None:
                    await self._call(bus, "org.bluez.Adapter1", "StopDiscovery")
            finally:
                bus.disconnect()

    def _remember(self, path, properties):
        if path.startswith(self.adapter + "/dev_") and "ServiceData" in properties:
            self._payloads[path] = setup_discriminator(properties["ServiceData"])

    def _signal(self, message):
        now = time.monotonic_ns()
        if message.member == "InterfacesAdded":
            path, interfaces = message.body[0], _plain(message.body[1])
            changed = interfaces.get("org.bluez.Device1", {})
        elif message.member == "InterfacesRemoved":
            self._payloads.pop(message.body[0], None)
            return
        elif message.member == "PropertiesChanged" and len(message.body) >= 2:
            path, changed = message.path, _plain(message.body[1])
            if path == self.adapter and message.body[0] == "org.bluez.Adapter1":
                if changed.get("Discovering") is False and not self._stop.is_set():
                    self.error = RuntimeError("Another client or a reset ended Bluetooth scanning")
                return
            if message.body[0] != "org.bluez.Device1":
                return
        else:
            return
        if not isinstance(path, str) or not path.startswith(self.adapter + "/dev_"):
            return
        self._remember(path, changed)
        # Each received advertisement changes RSSI or repeats its data.
        if self._payloads.get(path) is not None and ("RSSI" in changed or "ServiceData" in changed):
            self.heard(self._payloads[path], now)


class MatterAdvertisements:
    """Prove when the main's Matter setup is, and is not, on the air.

    By default this owns a free Pi adapter. ``keyboard`` instead borrows the
    adapter of one of the test's sleeping remotes, which is not using it.
    """

    def __init__(self, main, *, keyboard=None, scan=None):
        if main.name != main._runtime.main_dut:
            raise ValueError("Observe the selected main's Matter setup")
        self.main, self.keyboard = main, keyboard
        self._scan_factory = scan or BlueZScan
        self._condition = threading.Condition()
        self._times, self._others = [], set()
        self._entered = self._closed = False
        self._scan = self._lock = None
        self._record = {"kind": "matter_advertisements", "device_id": main.identity.device_id, "checks": []}
        bed = main._testbed
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self._record)

    def __enter__(self):
        if self._entered or self._closed:
            raise RuntimeError("Matter advertisement evidence cannot be reused")
        self._discriminator = (self.main._runtime.enrollment_factory or MatterEnrollment)().discriminator()
        if self.keyboard is None:
            adapter = observer_adapter()
            self._lock = _adapter_lock(int(adapter.removeprefix("hci")))
            self._lock.__enter__()
        else:
            if self.keyboard.dut is not self.main or not self.keyboard._disconnected or self.keyboard._closed:
                raise ValueError("Borrow the Bluetooth adapter of this test's sleeping remote")
            adapter = self.keyboard.identity["adapter"]
        try:
            self._scan = self._scan_factory(adapter, self._heard)
            self._scan.start()
        except BaseException:
            self._unlock()
            raise
        self._entered = True
        self._note("listening", adapter=adapter)
        return self

    def _unlock(self):
        lock, self._lock = self._lock, None
        if lock is not None:
            lock.__exit__(None, None, None)

    def __exit__(self, exc_type, exc, traceback):
        self._closed = True
        try:
            self._scan.stop()
        except Exception as error:
            if exc is None:
                raise
            exc.add_note("Bluetooth scanning cleanup failed: " + type(error).__name__)
        finally:
            self._unlock()
        return False

    def _heard(self, discriminator, timestamp_ns):
        with self._condition:
            if discriminator == self._discriminator:
                self._times.append(timestamp_ns)
            else:
                self._others.add(discriminator)
            self._condition.notify_all()

    def _note(self, phase, **values):
        with self._condition:
            values["other_boards"] = len(self._others)
        self._record["checks"].append({"phase": phase, "monotonic_ns": time.monotonic_ns(), **values})
        event("matter_advertisements." + phase, dut=self.main.name, **values)

    def _live(self):
        if not self._entered or self._closed:
            raise RuntimeError("Matter advertisement evidence is not being collected")
        if self._scan.error is not None:
            raise RuntimeError("The Pi stopped scanning for Matter setup") from self._scan.error

    def _since(self, since_ns):
        with self._condition:
            return [timestamp for timestamp in self._times if timestamp > since_ns]

    def count(self, since_ns):
        """How many of the main's setup advertisements arrived after ``since_ns``."""
        self._live()
        return len(self._since(since_ns))

    def assert_heard(self, *, since, timeout=HEARD_SECONDS):
        """Require the main's setup advertisement, repeated, after ``since`` (monotonic ns)."""
        deadline = time.monotonic() + timeout
        while True:
            self._live()
            heard = self._since(since)
            # A window that closed at once can leave one advertisement behind.
            if len(heard) >= 3 and heard[-1] - heard[0] >= 1_000_000_000:
                break
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                self._note("missing", since_monotonic_ns=since, heard=len(heard))
                raise AssertionError("The Pi did not hear the main advertise Matter setup within "
                                     + str(timeout) + " seconds (" + str(len(heard)) + " advertisements)")
            with self._condition:
                self._condition.wait(min(remaining, .1))
        self._note("heard", since_monotonic_ns=since, first_monotonic_ns=heard[0], heard=len(heard))
        return self

    def assert_not_heard(self, *, since, until=0):
        """Require no setup advertisement from the main after ``since``, listening until ``until``.

        Both are monotonic ns; without ``until`` this judges only what was already heard.
        """
        while True:
            self._live()
            heard = self._since(since)
            if heard:
                self._note("unexpected", since_monotonic_ns=since, first_monotonic_ns=heard[0], heard=len(heard))
                raise AssertionError("The main advertised Matter setup that nobody started")
            remaining = (until - time.monotonic_ns()) / 1e9
            if remaining <= 0:
                break
            with self._condition:
                self._condition.wait(min(remaining, .1))
        self._note("not_heard", since_monotonic_ns=since)
        return self

    def assert_silent(self, *, after_stop=False, seconds=SILENT_SECONDS):
        """Require no setup advertisement from the main for ``seconds``."""
        if after_stop:
            time.sleep(STOP_SECONDS)
        since = time.monotonic_ns()
        until = time.monotonic() + seconds
        while (remaining := until - time.monotonic()) > 0:
            self._live()
            if self._since(since):
                self._note("unexpected", since_monotonic_ns=since)
                raise AssertionError("The main kept advertising Matter setup after it closed" if after_stop else
                                     "A board with the main's discriminator is already advertising Matter setup")
            with self._condition:
                self._condition.wait(min(remaining, .1))
        self._note("silent", since_monotonic_ns=since, seconds=seconds)
        return self
