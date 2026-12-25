"""Pi-only BLE HID peripheral; authenticated DUT administration stays on the host.

The optional dbus-next dependency is loaded only when opening the physical
adapter. Run through the harness client, using a dedicated temporary GATT
application and advertisement on the existing BlueZ daemon.
"""

import argparse
import asyncio
import fcntl
import json
import os
from pathlib import Path
import re
import signal
import sys
import tempfile
import time

from .bluetooth import bluetooth_adapters


PROTOCOL_VERSION = 1
NAME = "Amity Test Keyboard"
# A HID keyboard awaiting a connection advertises at the HOGP fast-connection
# rate. BlueZ keeps advertising after a connection; a connected keyboard uses
# the adapter's 1.28 s default instead.
FAST_ADVERTISING_MS = (20, 30)
CONNECTED_ADVERTISING_MS = (1280, 1280)
# The CAP_NET_RAW interpreter harness setup installs beside the runtime Python
# runs the link-drop helper. A DUT retries a failed link after a few seconds.
LINK_DROP_HELPER = Path(__file__).resolve().with_name("ble_link_drop.py")
LINK_DROP_TIMEOUT = 20
MAX_LINK_DROPS = 5
# Helpers for a keyboard that returns without its key: the same interpreter
# watches its links, and root takes its key from the kernel for a while.
LINK_WATCH_HELPER = LINK_DROP_HELPER.with_name("ble_link_watch.py")
KEY_WITHHOLD_HELPER = LINK_DROP_HELPER.with_name("ble_key_withhold.py")
# Down and up time of a button pressed over and over: a tap, not a held key.
REPEATED_PRESS_SECONDS = .15
# A battery reading that is held back is answered after this long at the latest:
# a DUT gives up on its request after ten seconds.
BATTERY_HOLD_SECONDS = 8
# How a keyboard describes itself, other than in the ordinary way: with every
# usage before the page it belongs to, or with a pointer beside its keys.
LAYOUTS = ("page_last", "pointer")
POINTER_REPORT = 3
MAX_POINTER_STEPS = 500
# A mouse reports about this often while it moves.
POINTER_REPORT_SECONDS = .02


def _adapter_lock(adapter):
    return Path(tempfile.gettempdir()) / ("amity-ble-" + adapter + ".lock")


def _adapter_held(adapter):
    """Whether another keyboard worker holds this adapter."""
    try:
        descriptor = os.open(_adapter_lock(adapter), os.O_RDWR | os.O_NOFOLLOW)
    except FileNotFoundError:
        return False
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        return True
    finally:
        # Closing also releases a lock this probe acquired.
        os.close(descriptor)
    return False


def _keyboard_slots(value):
    if type(value) is not int or value not in (6, 10):
        raise ValueError("Choose six or ten keyboard slots")
    return value


def _battery_level(value):
    if value is not None and (type(value) is not int or not 0 <= value <= 100):
        raise ValueError("A battery level is a percentage from 0 through 100")
    return value


def _layout(value):
    if value is not None and value not in LAYOUTS:
        raise ValueError("Choose one of the keyboard layouts " + ", ".join(LAYOUTS))
    return value


def report_map(keyboard_slots=6, layout=None):
    slots = _keyboard_slots(keyboard_slots)
    if _layout(layout) == "page_last":
        # The same reports. A short usage belongs to the page in force at its
        # Input item; the generic desktop page is in force where it is given.
        return bytes.fromhex(
            "05 01 09 06 a1 01 85 01 "
            "19 e0 29 e7 05 07 15 00 25 01 75 01 95 08 81 02 "
            "95 01 75 08 81 01 "
            f"05 01 19 00 29 e7 05 07 95 {slots:02x} 75 08 15 00 26 e7 00 81 00 c0 "
            "05 0c 09 01 a1 01 85 02 05 01 19 00 2a ff ff 05 0c 15 00 26 ff ff "
            "75 10 95 01 81 00 c0"
        )
    # Three mouse buttons, then the relative X, Y and wheel movement.
    pointer = (
        "05 01 09 02 a1 01 85 03 09 01 a1 00 "
        "05 09 19 01 29 03 15 00 25 01 75 01 95 03 81 02 95 05 81 01 "
        "05 01 09 30 09 31 09 38 15 81 25 7f 75 08 95 03 81 06 c0 c0"
    ) if layout == "pointer" else ""
    return bytes.fromhex(
        "05 01 09 06 a1 01 85 01 "
        "05 07 19 e0 29 e7 15 00 25 01 75 01 95 08 81 02 "
        "95 01 75 08 81 01 "
        f"95 {slots:02x} 75 08 15 00 26 e7 00 19 00 29 e7 81 00 c0 "
        "05 0c 09 01 a1 01 85 02 15 00 26 ff ff 19 00 2a ff ff "
        "75 10 95 01 81 00 c0" + pointer
    )


REPORT_MAP = report_map()


def encode_reports(keyboard, consumer, keyboard_slots=6):
    """Build independent keyboard and consumer reports, without report-ID bytes."""
    _keyboard_slots(keyboard_slots)
    if (not isinstance(keyboard, list) or len(keyboard) > keyboard_slots + 8
            or any(type(key) is not int or not 4 <= key <= 0xe7 for key in keyboard)
            or len(set(keyboard)) != len(keyboard)):
        raise ValueError("Keyboard usages must be unique integers from 4 through 231")
    keys = sorted(key for key in keyboard if key < 0xe0)
    if len(keys) > keyboard_slots:
        raise ValueError("A keyboard report exceeds its ordinary-key capacity")
    if type(consumer) is not int or not 0 <= consumer <= 0xffff:
        raise ValueError("Consumer usage must be an integer from zero through 65535")
    modifiers = sum(1 << (key - 0xe0) for key in keyboard if key >= 0xe0)
    return {1: bytes((modifiers, 0, *keys, *([0] * (keyboard_slots - len(keys))))),
            2: consumer.to_bytes(2, "little")}


def _keys(value, names):
    if not isinstance(value, dict) or set(value) != set(names):
        raise ValueError("Unexpected BLE keyboard RPC fields")


def _plain(value):
    if hasattr(value, "value"):
        return _plain(value.value)
    if isinstance(value, dict):
        return {key: _plain(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [_plain(item) for item in value]
    return value


class KeyboardWorker:
    """Strict RPC state and report encoding, independently testable without D-Bus."""

    def __init__(self, backend):
        self.backend = backend
        self.keyboard_slots = _keyboard_slots(getattr(backend, "keyboard_slots", 6))
        self.opened = self.closed = False
        self.reports = encode_reports([], 0, self.keyboard_slots)
        self._pressing, self.presses = None, 0

    async def _press_repeatedly(self, usage):
        """Tap one button until cancelled, whether or not anyone listens."""
        while True:
            for keys in ([usage], []):
                report = encode_reports(keys, 0, self.keyboard_slots)[1]
                await self.backend.publish(1, report)
                self.reports[1] = report
                self.presses += bool(keys)
                await asyncio.sleep(REPEATED_PRESS_SECONDS)

    async def _stop_pressing(self):
        task, self._pressing = self._pressing, None
        if task is None:
            return
        task.cancel()
        result, = await asyncio.gather(task, return_exceptions=True)
        released = encode_reports([], 0, self.keyboard_slots)[1]
        if self.reports[1] != released:
            await self.backend.publish(1, released)
            self.reports[1] = released
        if isinstance(result, Exception):
            raise result

    async def dispatch(self, operation, arguments):
        if operation == "open":
            _keys(arguments, ("protocol_version",))
            if type(arguments["protocol_version"]) is not int or arguments["protocol_version"] != PROTOCOL_VERSION:
                raise ValueError("Unsupported BLE keyboard RPC version")
            if self.opened or self.closed:
                raise RuntimeError("The BLE keyboard worker cannot be reopened")
            result = await self.backend.open()
            self.opened = True
            return {"protocol_version": PROTOCOL_VERSION, "keyboard_slots": self.keyboard_slots, **result}
        if operation == "close":
            _keys(arguments, ())
            await self.close()
            return {"closed": True}
        if not self.opened or self.closed:
            raise RuntimeError("The BLE keyboard has not been opened")
        if operation == "status":
            _keys(arguments, ())
            return await self.backend.status()
        if operation == "disconnect":
            _keys(arguments, ())
            await self.backend.disconnect()
            disconnected = time.monotonic_ns()
            status = await self.backend.status()
            if status.get("connected") is not False:
                raise RuntimeError("The keyboard link did not disconnect")
            # BlueZ can take seconds to finish its asynchronous Disconnect.
            # Timestamp completed link teardown before the separate status
            # read; its latency must not extend the physical CEC budget.
            return {**status, "disconnected_monotonic_ns": disconnected}
        if operation == "advertise":
            _keys(arguments, ())
            await self.backend.advertise()
            return {"advertising_monotonic_ns": time.monotonic_ns()}
        if operation == "battery":
            _keys(arguments, ("level",))
            level = _battery_level(arguments["level"])
            if level is None:
                raise ValueError("Choose a battery level")
            if getattr(self.backend, "battery_level", None) is None:
                raise RuntimeError("This keyboard has no battery service")
            return await self.backend.set_battery(level)
        if operation == "hold_battery":
            _keys(arguments, ())
            if getattr(self.backend, "battery_level", None) is None:
                raise RuntimeError("This keyboard has no battery service")
            self.backend.hold_battery()
            return {"waiting": False}
        if operation == "battery_waiting":
            _keys(arguments, ())
            return {"waiting": self.backend.battery_waiting}
        if operation == "release_battery":
            _keys(arguments, ())
            return {"waiting": self.backend.release_battery()}
        if operation == "move_pointer":
            _keys(arguments, ("steps",))
            steps = arguments["steps"]
            if type(steps) is not int or not 1 <= steps <= MAX_POINTER_STEPS:
                raise ValueError("Choose one to " + str(MAX_POINTER_STEPS) + " pointer steps")
            if getattr(self.backend, "layout", None) != "pointer":
                raise RuntimeError("This keyboard has no pointer")
            if (await self.backend.status()).get("ready") is not True:
                raise RuntimeError("The bonded keyboard's reports are not subscribed")
            for _ in range(steps):
                # A slow pointer moves in some reports and rests in the others.
                for report in (bytes((0, 3, 2, 0)), bytes(4)):
                    await self.backend.publish(POINTER_REPORT, report)
                    await asyncio.sleep(POINTER_REPORT_SECONDS)
            return {"steps": steps}
        if operation == "forget_peer":
            _keys(arguments, ())
            await self.backend.forget_peer()
            self.reports = encode_reports([], 0, self.keyboard_slots)
            return {"cleared": True}
        if operation == "forget_key":
            _keys(arguments, ("withhold",))
            if type(arguments["withhold"]) is not bool:
                raise ValueError("Choose whether the key returns")
            if self.reports != encode_reports([], 0, self.keyboard_slots):
                raise RuntimeError("Release every key before forgetting the bond")
            await self.backend.forget_key(withhold=arguments["withhold"])
            return {"forgotten": True}
        if operation == "restore_key":
            _keys(arguments, ())
            return {"restored": await self.backend.restore_key()}
        if operation == "return_without_key":
            _keys(arguments, ("usage",))
            encode_reports([arguments["usage"]], 0, self.keyboard_slots)
            if self._pressing is not None:
                raise RuntimeError("The keyboard has already returned without its key")
            await self.backend.watch_links()
            await self.backend.advertise()
            self.presses = 0
            self._pressing = asyncio.create_task(self._press_repeatedly(arguments["usage"]))
            return {"advertising_monotonic_ns": time.monotonic_ns()}
        if operation == "without_key":
            _keys(arguments, ())
            if self._pressing is None:
                raise RuntimeError("The keyboard has not returned without its key")
            if self._pressing.done():
                await self._stop_pressing()
                raise RuntimeError("The keyboard stopped pressing its button")
            return {"presses": self.presses, "links": self.backend.links()}
        if operation == "stop_without_key":
            _keys(arguments, ())
            await self._stop_pressing()
            return {"presses": self.presses, "links": await self.backend.stop_watching()}
        if operation == "drop_links":
            _keys(arguments, ("count",))
            count = arguments["count"]
            if type(count) is not int or not 1 <= count <= MAX_LINK_DROPS:
                raise ValueError("Choose one to five early link drops")
            if self.reports != encode_reports([], 0, self.keyboard_slots):
                raise RuntimeError("Release every key before dropping the keyboard link")
            status = await self.backend.status()
            if status.get("ready") is not True or not isinstance(status.get("peer_address"), str):
                raise RuntimeError("The bonded keyboard must be connected and subscribed")
            return await self.backend.drop_links(status["peer_address"], count)
        if operation != "report":
            raise ValueError("Unsupported BLE keyboard RPC operation")
        if self._pressing is not None:
            raise RuntimeError("The keyboard is already pressing a button")
        _keys(arguments, ("keyboard", "consumer"))
        reports = encode_reports(arguments["keyboard"], arguments["consumer"], self.keyboard_slots)
        status = await self.backend.status()
        if status.get("ready") is not True:
            raise RuntimeError("The bonded keyboard and consumer reports are not subscribed")
        changed = [number for number in (1, 2) if reports[number] != self.reports[number]]
        timestamp = time.monotonic_ns()
        for number in changed:
            await self.backend.publish(number, reports[number])
            self.reports[number] = reports[number]
        return {"timestamp_monotonic_ns": timestamp, "keyboard_report": reports[1].hex(),
                "consumer_report": reports[2].hex(), "changed": changed}

    async def close(self):
        if self.closed:
            return
        errors = []
        try:
            released = encode_reports([], 0, self.keyboard_slots)
            try:
                await self._stop_pressing()
            except Exception as error:
                errors.append(error)
            if self.opened:
                try:
                    status = await self.backend.status()
                except Exception as error:
                    errors.append(error)
                    status = {}
                if status.get("connected") is True and status.get("bonded") is True:
                    for number in (1, 2):
                        name = "keyboard" if number == 1 else "consumer"
                        if (self.reports[number] != released[number]
                                and status.get("notifying", {}).get(name) is True):
                            try:
                                await self.backend.publish(number, released[number])
                                self.reports[number] = released[number]
                            except Exception as error:
                                errors.append(error)
        finally:
            try:
                await self.backend.close()
            except Exception as error:
                errors.append(error)
            finally:
                self.closed = True
        if errors:
            raise RuntimeError("BLE keyboard cleanup failed: " + ", ".join(type(error).__name__ for error in errors))


class BlueZKeyboard:
    """One temporary peripheral using BlueZ's existing system D-Bus service."""

    def __init__(self, adapter="hci0", name=NAME, *, keyboard_slots=6, battery_level=None, layout=None):
        # None takes the first adapter, in bluetooth_adapters() order, that no
        # other keyboard holds, so concurrent keyboards never share one.
        if adapter is not None and (not isinstance(adapter, str) or not re.fullmatch(r"hci[0-9]+", adapter)):
            raise ValueError("Choose a BlueZ hci adapter")
        if not isinstance(name, str) or not 1 <= len(name.encode("utf-8")) <= 26 or any(ord(c) < 32 for c in name):
            raise ValueError("The BLE keyboard name must contain 1–26 printable UTF-8 bytes")
        self._requested = adapter
        self.adapter = None if adapter is None else "/org/bluez/" + adapter
        self.name = name
        self.keyboard_slots = _keyboard_slots(keyboard_slots)
        # A Battery Service is served only when a level is given.
        self.battery_level = _battery_level(battery_level)
        self.battery = None
        # While battery readings are held back, and whether the peer waits for one.
        self._battery_release, self.battery_waiting = None, False
        self.layout = _layout(layout)
        self.path = "/org/amity/keyboard/worker" + str(os.getpid())
        self.bus = self._lock = None
        self._application = self._advertising = self._agent = self._pairable_changed = False
        self._connected_advertising = False
        self._exports, self.characteristics = [], {}
        self.peer = None
        self._before_devices = {}
        self._before_connected = set()
        self._closed = False
        self._bond_forgotten = False
        self._watch = self._watching = self._withheld = None
        self._links = {}

    async def _call(self, path, interface, member, signature="", body=None):
        from dbus_next import Message, MessageType
        response = await asyncio.wait_for(self.bus.call(Message(
            destination="org.bluez", path=path, interface=interface, member=member,
            signature=signature, body=[] if body is None else body)), 5)
        if response.message_type == MessageType.ERROR:
            raise RuntimeError("BlueZ rejected " + member + " (" + response.error_name + ")")
        return response.body

    async def _objects(self):
        return _plain((await self._call("/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects"))[0])

    async def _set_pairable(self, value):
        from dbus_next import Variant
        await self._call(self.adapter, "org.freedesktop.DBus.Properties", "Set", "ssv",
                         ["org.bluez.Adapter1", "Pairable", Variant("b", value)])

    async def claim_peer(self, device):
        if not isinstance(device, str) or not device.startswith(self.adapter + "/dev_"):
            raise RuntimeError("The keyboard peer belongs to another adapter")
        if self.peer is not None and self.peer != device:
            raise RuntimeError("The keyboard already has a different peer")
        if device in self._before_connected:
            raise RuntimeError("An existing active Bluetooth connection is not fixture-owned")
        previous = self._before_devices.get(device, {})
        if previous.get("Bonded") is True or previous.get("Paired") is True:
            raise RuntimeError("An existing Bluetooth bond is not fixture-owned")
        objects = await self._objects()
        peer = objects.get(device, {}).get("org.bluez.Device1", {})
        if peer.get("Adapter") != self.adapter or peer.get("Connected") is not True:
            raise RuntimeError("The keyboard peer is not connected to this adapter")
        self.peer = device

    async def authorize_other_keyboard(self, device):
        """Approve a new peer on another test keyboard's adapter, as its agent would.

        BlueZ asks only its newest default agent, whichever adapter a pairing
        uses. The keyboard on that adapter still proves and claims its own peer.
        """
        match = re.fullmatch(r"/org/bluez/(hci[0-9]+)/dev_[0-9A-F]{2}(?:_[0-9A-F]{2}){5}", device)
        if match is None or not _adapter_held(match[1]):
            raise RuntimeError("No test keyboard holds the peer's adapter")
        peer = (await self._objects()).get(device, {}).get("org.bluez.Device1", {})
        if (peer.get("Adapter") != "/org/bluez/" + match[1] or peer.get("Connected") is not True
                or peer.get("Bonded") is True or peer.get("Paired") is True):
            raise RuntimeError("The peer is not a new connection on that adapter")

    async def observe_device(self, options):
        device = _plain(options).get("device")
        if device is not None:
            await self.claim_peer(device)

    def _claim_adapter(self):
        adapters = [self._requested] if self._requested is not None else bluetooth_adapters()
        if not adapters:
            raise RuntimeError("The Pi has no Bluetooth adapter")
        for adapter in adapters:
            descriptor = os.open(_adapter_lock(adapter), os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
            try:
                fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                os.close(descriptor)
                if self._requested is not None:
                    raise
                continue
            self._lock, self.adapter = descriptor, "/org/bluez/" + adapter
            return
        raise RuntimeError("Every Bluetooth adapter already has a test keyboard")

    async def open(self):
        if self._closed or self.bus is not None:
            raise RuntimeError("The BLE peripheral adapter cannot be reopened")
        from dbus_next.aio import MessageBus
        from dbus_next import BusType
        self._claim_adapter()
        try:
            self.bus = await asyncio.wait_for(MessageBus(bus_type=BusType.SYSTEM).connect(), 5)
            objects = await self._objects()
            interfaces = objects.get(self.adapter, {})
            adapter = interfaces.get("org.bluez.Adapter1", {})
            if adapter.get("Powered") is not True:
                raise RuntimeError("The Bluetooth adapter must already be powered")
            if ("org.bluez.GattManager1" not in interfaces
                    or "org.bluez.LEAdvertisingManager1" not in interfaces):
                raise RuntimeError("The adapter does not support a BLE GATT peripheral")
            active = interfaces["org.bluez.LEAdvertisingManager1"].get("ActiveInstances")
            if type(active) is not int or active != 0:
                raise RuntimeError("The adapter already has an active advertisement")
            if adapter.get("AddressType", "public") != "public":
                raise RuntimeError("The keyboard requires the adapter's stable public identity")
            self.address = adapter["Address"].lower()
            self._before_devices = {path: values["org.bluez.Device1"] for path, values in objects.items()
                                    if values.get("org.bluez.Device1", {}).get("Adapter") == self.adapter}
            self._before_connected = {path for path, values in self._before_devices.items()
                                      if values.get("Connected") is True}
            application, advertisement, agent = _interfaces(self)
            for path, interface in self._exports:
                self.bus.export(path, interface)
            await self._call("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent", "os",
                             [agent, "NoInputNoOutput"])
            self._agent = True
            await self._call("/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent", "o", [agent])
            if adapter.get("Pairable") is not True:
                self._pairable_changed = True
                await self._set_pairable(True)
            await self._call(self.adapter, "org.bluez.GattManager1", "RegisterApplication", "oa{sv}",
                             [application, {}])
            self._application = True
            await self._call(self.adapter, "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement", "oa{sv}",
                             [advertisement, {}])
            self._advertising = True
            return {"address": self.address, "type": 0, "name": self.name,
                    "adapter": self.adapter.rsplit("/", 1)[-1], "battery_level": self.battery_level,
                    "layout": self.layout}
        except BaseException as error:
            try:
                await self.close()
            except Exception as cleanup_error:
                error.add_note("BLE keyboard setup cleanup also failed: " + type(cleanup_error).__name__)
            raise

    async def status(self):
        objects = await self._objects()
        if self.peer is None:
            candidates = []
            for path, interfaces in objects.items():
                device = interfaces.get("org.bluez.Device1", {})
                previous = self._before_devices.get(path, {})
                if (device.get("Adapter") == self.adapter and device.get("Connected") is True
                        and path not in self._before_connected
                        and previous.get("Bonded") is not True and previous.get("Paired") is not True):
                    candidates.append(path)
            if len(candidates) > 1:
                raise RuntimeError("Multiple new Bluetooth connections cannot identify the keyboard peer")
            if candidates:
                # Just Works can complete before any Agent or GATT callback.
                # Keep that exact connection's identity for failure cleanup.
                await self.claim_peer(candidates[0])
        peer = objects.get(self.peer, {}).get("org.bluez.Device1", {}) if self.peer else {}
        connected = peer.get("Connected") is True
        if self._advertising and connected != self._connected_advertising:
            await self._readvertise(connected)
        bonded = peer.get("Bonded", peer.get("Paired", False)) is True
        previous = self._before_devices.get(self.peer, {})
        owned = (self.peer is not None and peer.get("Adapter") == self.adapter
                 and self.peer not in self._before_connected
                 and previous.get("Bonded") is not True and previous.get("Paired") is not True)
        notifying = {name: self.characteristics.get(number) is not None
                     and self.characteristics[number].notifying
                     for name, number in (("keyboard", 1), ("consumer", 2),
                                          *((("pointer", POINTER_REPORT),) if self.layout == "pointer" else ()))}
        return {"connected": connected, "bonded": bonded,
                "peer_owned": owned,
                "ready": owned and connected and bonded and all(notifying.values()),
                "advertisement_registered": self._advertising and self._application,
                "notifying": notifying, "peer_address": peer.get("Address")}

    async def set_battery(self, level):
        """Change the served Battery Level; a subscribed peer is notified."""
        self.battery_level = level
        self.battery.value = bytes((level,))
        self.battery.emit_properties_changed({"Value": self.battery.value})
        await asyncio.sleep(0)
        return {"level": level, "notifying": self.battery.notifying}

    def hold_battery(self):
        """Hold back the answer to the peer's next battery reading."""
        if self._battery_release is not None:
            raise RuntimeError("The battery reading is already held back")
        self._battery_release = asyncio.Event()

    def release_battery(self):
        """Answer again; return whether the peer was still waiting."""
        if self._battery_release is None:
            raise RuntimeError("No battery reading is held back")
        release, self._battery_release = self._battery_release, None
        release.set()
        return self.battery_waiting

    async def battery_answer(self):
        """Wait until the peer's battery reading may be answered."""
        release = self._battery_release
        if release is None or release.is_set():
            return
        self.battery_waiting = True
        try:
            await asyncio.wait_for(release.wait(), BATTERY_HOLD_SECONDS)
        except TimeoutError:
            release.set()
        finally:
            self.battery_waiting = False

    async def publish(self, number, value):
        self.characteristics[number].value = bytes(value)
        self.characteristics[number].emit_properties_changed({"Value": bytes(value)})
        await asyncio.sleep(0)

    async def _stop_advertising(self):
        if self._advertising:
            await self._call(self.adapter, "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
                             "o", [self.path + "/advertisement"])
            self._advertising = False

    async def _readvertise(self, connected):
        # BlueZ reads an advertisement's interval only when it is registered.
        await self._stop_advertising()
        self._connected_advertising = connected
        await self._call(self.adapter, "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement", "oa{sv}",
                         [self.path + "/advertisement", {}])
        self._advertising = True

    async def drop_links(self, peer_address, count):
        """End the connected peer's link, then its next links as soon as they exist.

        The advertisement stays registered so the peer reconnects into the
        armed helper. The helper never touches the link after its last drop.
        """
        if not self._advertising or self.peer is None:
            raise RuntimeError("An advertised keyboard with an owned peer is required")
        helper = await asyncio.create_subprocess_exec(
            str(Path(sys.executable).with_name("python-hci")), "-I", str(LINK_DROP_HELPER),
            "--adapter", self.adapter.rsplit("/", 1)[-1], "--peer", peer_address,
            "--count", str(count), "--timeout", str(LINK_DROP_TIMEOUT),
            stdin=asyncio.subprocess.DEVNULL, stdout=asyncio.subprocess.PIPE)

        async def record(timeout):
            line = await asyncio.wait_for(helper.stdout.readline(), timeout)
            value = json.loads(line) if line else None
            if not isinstance(value, dict):
                raise RuntimeError("The link-drop helper ended without a record")
            return value

        drops, finished = [], False
        try:
            if await record(5) != {"armed": True}:
                raise RuntimeError("The link-drop helper did not arm")
            # Switch to the unconnected advertising rate first: the peer
            # reconnects at once, and advertising changes then would delay the
            # helper's view of the new link.
            await self._readvertise(False)
            await self._call(self.peer, "org.bluez.Device1", "Disconnect")
            disconnected = time.monotonic_ns()
            while len(drops) < count:
                value = await record(LINK_DROP_TIMEOUT + 5)
                if set(value) == {"error", "drops"}:
                    break
                if set(value) != {"drop"} or not isinstance(value["drop"], dict):
                    raise RuntimeError("The link-drop helper returned an invalid record")
                drops.append(value["drop"])
            finished = True
        finally:
            # After its final record the helper exits by itself.
            if helper.returncode is None and not finished:
                helper.kill()
            try:
                await asyncio.wait_for(helper.wait(), 5)
            except TimeoutError:
                helper.kill()
                await helper.wait()
        return {"disconnected_monotonic_ns": disconnected, "drops": drops, "completed": len(drops) == count}

    async def disconnect(self):
        await self._stop_advertising()
        if self.peer:
            objects = await self._objects()
            if objects.get(self.peer, {}).get("org.bluez.Device1", {}).get("Connected") is True:
                await self._call(self.peer, "org.bluez.Device1", "Disconnect")

    async def advertise(self):
        """Resume the advertisement disconnect() ended, as a waking remote does."""
        if self._advertising or not self._application or self.peer is None:
            raise RuntimeError("Only a disconnected keyboard with an owned peer can wake")
        await self._readvertise(False)

    async def forget_key(self, *, withhold):
        """Lose the sleeping peer's key: for good, or withheld until restore_key().

        Without withhold, BlueZ removes the bond as a remote with an empty
        memory would. The peer still belongs to this keyboard either way.
        """
        objects = await self._objects()
        peer = objects.get(self.peer, {}).get("org.bluez.Device1", {}) if self.peer else {}
        if (self._advertising or self._withheld is not None or peer.get("Adapter") != self.adapter
                or peer.get("Connected") is not False or peer.get("Bonded") is not True
                or self._before_devices.get(self.peer, {}).get("Bonded") is True):
            raise RuntimeError("Only a sleeping keyboard with its own bond can forget its key")
        self._peer_address = peer["Address"]
        if not withhold:
            await self._call(self.adapter, "org.bluez.Adapter1", "RemoveDevice", "o", [self.peer])
            self._bond_forgotten = True
            return
        # sudo grants harness runs unshare; see setup.py.
        self._withheld = await asyncio.create_subprocess_exec(
            "sudo", "-n", "unshare", "--mount", "--propagation", "private", sys.executable, "-I",
            str(KEY_WITHHOLD_HELPER), "--adapter", self.adapter.rsplit("/", 1)[-1], "--peer", self._peer_address,
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
        line = await asyncio.wait_for(self._withheld.stdout.readline(), 10)
        if not line or json.loads(line) != {"withheld": True}:
            await self.restore_key()
            raise RuntimeError("The kernel kept the keyboard's key")

    async def restore_key(self):
        """End forget_key(withhold=True); False if the peer has paired again meanwhile."""
        helper, self._withheld = self._withheld, None
        if helper is None:
            raise RuntimeError("The keyboard's key is not withheld")
        helper.stdin.close()
        output = await asyncio.wait_for(helper.stdout.read(), 10)
        status = await asyncio.wait_for(helper.wait(), 5)
        records = [json.loads(line) for line in output.splitlines()]
        if status or not records or type(records[-1].get("restored")) is not bool:
            raise RuntimeError("The kernel did not confirm the keyboard's restored key")
        return records[-1]["restored"]

    async def watch_links(self):
        """Record what the peer does on each of its next links, until stop_watching()."""
        if self._watch is not None or self.peer is None:
            raise RuntimeError("Watch a keyboard's own peer once")
        self._links = {}
        self._watch = await asyncio.create_subprocess_exec(
            str(Path(sys.executable).with_name("python-hci")), "-I", str(LINK_WATCH_HELPER),
            "--adapter", self.adapter.rsplit("/", 1)[-1], "--peer", self._peer_address,
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
        line = await asyncio.wait_for(self._watch.stdout.readline(), 5)
        if not line or json.loads(line) != {"watching": True}:
            raise RuntimeError("The link watch did not start")
        self._watching = asyncio.create_task(self._read_links(self._watch.stdout))

    async def _read_links(self, output):
        while line := await output.readline():
            link = json.loads(line)["link"]
            self._links[link["number"]] = link

    def links(self):
        if self._watching is None or self._watching.done():
            raise RuntimeError("The link watch ended")
        return list(self._links.values())

    async def stop_watching(self):
        helper, self._watch = self._watch, None
        reading, self._watching = self._watching, None
        if helper is None:
            return []
        helper.stdin.close()
        try:
            if reading is not None:
                await asyncio.wait_for(reading, 5)
            status = await asyncio.wait_for(helper.wait(), 5)
        except BaseException:
            helper.kill()
            await helper.wait()
            raise
        if status:
            raise RuntimeError("The link watch failed")
        return list(self._links.values())

    async def _remove_peer(self):
        # A keyboard that forgot its bond may never have paired again.
        if self._bond_forgotten and self.peer not in await self._objects():
            return
        await self._call(self.adapter, "org.bluez.Adapter1", "RemoveDevice", "o", [self.peer])

    async def forget_peer(self):
        """Forget only this fixture's disconnected peer, retaining all registrations."""
        if not self._advertising or not self._application or self.peer is None:
            raise RuntimeError("An advertised keyboard with an owned peer is required")
        previous = self._before_devices.get(self.peer, {})
        if (self.peer in self._before_connected or previous.get("Bonded") is True
                or previous.get("Paired") is True):
            raise RuntimeError("A preexisting Bluetooth peer cannot be removed")
        objects = await self._objects()
        peer = objects.get(self.peer, {}).get("org.bluez.Device1")
        if peer is not None:
            if peer.get("Adapter") != self.adapter or peer.get("Connected") is not False:
                raise RuntimeError("The owned keyboard peer must be disconnected before removal")
            await self._call(self.adapter, "org.bluez.Adapter1", "RemoveDevice", "o", [self.peer])
        self.peer, self._bond_forgotten = None, False
        released = {**encode_reports([], 0, self.keyboard_slots), POINTER_REPORT: bytes(4)}
        for number, characteristic in self.characteristics.items():
            # BlueZ owns subscription lifetime, including retained CCC state.
            # Only its StartNotify/StopNotify callbacks change Notifying.
            characteristic.value = released[number]

    async def close(self):
        if self._closed:
            return
        errors = []

        async def attempt(action):
            try:
                await action()
            except Exception as error:
                errors.append(error)

        try:
            if self.bus is not None:
                await attempt(self.disconnect)
                await attempt(self.stop_watching)
                if self._withheld is not None:
                    # Before its bond is removed, so no key outlives it.
                    await attempt(self.restore_key)
                if self.peer:
                    previous = self._before_devices.get(self.peer, {})
                    if previous.get("Bonded") is not True and previous.get("Paired") is not True:
                        await attempt(self._remove_peer)
                if self._application:
                    await attempt(lambda: self._call(self.adapter, "org.bluez.GattManager1", "UnregisterApplication", "o", [self.path]))
                if self._pairable_changed:
                    await attempt(lambda: self._set_pairable(False))
                if self._agent:
                    await attempt(lambda: self._call("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", "o", [self.path + "/agent"]))
                for path, interface in reversed(self._exports):
                    self.bus.unexport(path, interface)
                self.bus.disconnect()
        finally:
            self._closed = True
            if self._lock is not None:
                os.close(self._lock)
                self._lock = None
        if errors:
            raise RuntimeError("BLE keyboard cleanup failed: " + ", ".join(type(error).__name__ for error in errors))


def _interfaces(owner):
    """Define the D-Bus service only on the Pi, after loading the optional dependency."""
    from dbus_next import DBusError, PropertyAccess, Variant
    from dbus_next.service import ServiceInterface, dbus_property, method

    uuid = lambda value: "0000" + value + "-0000-1000-8000-00805f9b34fb"
    service_path = owner.path + "/service0"
    managed = {}

    class Application(ServiceInterface):
        def __init__(self):
            super().__init__("org.freedesktop.DBus.ObjectManager")

        @method()
        def GetManagedObjects(self) -> 'a{oa{sa{sv}}}':
            return managed

    class Service(ServiceInterface):
        def __init__(self, code):
            super().__init__("org.bluez.GattService1")
            self.code = code

        @dbus_property(access=PropertyAccess.READ)
        def UUID(self) -> 's':
            return uuid(self.code)

        @dbus_property(access=PropertyAccess.READ)
        def Primary(self) -> 'b':
            return True

        @dbus_property(access=PropertyAccess.READ)
        def Includes(self) -> 'ao':
            return []

    class Characteristic(ServiceInterface):
        def __init__(self, code, value, flags, number=None, service=service_path):
            super().__init__("org.bluez.GattCharacteristic1")
            self.code, self.value, self.flags, self.number = code, bytes(value), flags, number
            self.service = service
            self.notifying = False

        @dbus_property(access=PropertyAccess.READ)
        def UUID(self) -> 's':
            return uuid(self.code)

        @dbus_property(access=PropertyAccess.READ)
        def Service(self) -> 'o':
            return self.service

        @dbus_property(access=PropertyAccess.READ)
        def Flags(self) -> 'as':
            return self.flags

        @dbus_property(access=PropertyAccess.READ)
        def Value(self) -> 'ay':
            return self.value

        @dbus_property(access=PropertyAccess.READ)
        def Notifying(self) -> 'b':
            return self.notifying

        @method()
        async def ReadValue(self, options: 'a{sv}') -> 'ay':
            await owner.observe_device(options)
            if self is owner.battery:
                await owner.battery_answer()
            offset = _plain(options).get("offset", 0)
            if not 0 <= offset <= len(self.value):
                raise DBusError("org.bluez.Error.InvalidOffset", "Invalid report offset")
            return self.value[offset:]

        @method()
        async def WriteValue(self, value: 'ay', options: 'a{sv}'):
            await owner.observe_device(options)
            if self.code not in ("2a4c", "2a4e") or len(value) != 1 or value[0] not in (0, 1):
                raise DBusError("org.bluez.Error.NotSupported", "Unsupported keyboard write")
            self.value = bytes(value)

        @method()
        def StartNotify(self):
            if self.number is None and "notify" not in self.flags:
                raise DBusError("org.bluez.Error.NotSupported", "Not an input report")
            self.notifying = True
            self.emit_properties_changed({"Notifying": True})

        @method()
        def StopNotify(self):
            self.notifying = False
            self.emit_properties_changed({"Notifying": False})

    class Reference(ServiceInterface):
        def __init__(self, characteristic, number):
            super().__init__("org.bluez.GattDescriptor1")
            self.characteristic, self.number = characteristic, number

        @dbus_property(access=PropertyAccess.READ)
        def UUID(self) -> 's':
            return uuid("2908")

        @dbus_property(access=PropertyAccess.READ)
        def Characteristic(self) -> 'o':
            return self.characteristic

        @dbus_property(access=PropertyAccess.READ)
        def Flags(self) -> 'as':
            return ["read", "encrypt-read"]

        @method()
        async def ReadValue(self, options: 'a{sv}') -> 'ay':
            await owner.observe_device(options)
            return bytes((self.number, 1))

    class Advertisement(ServiceInterface):
        def __init__(self):
            super().__init__("org.bluez.LEAdvertisement1")

        @dbus_property(access=PropertyAccess.READ)
        def Type(self) -> 's':
            return "peripheral"

        @dbus_property(access=PropertyAccess.READ)
        def Discoverable(self) -> 'b':
            return True

        @dbus_property(access=PropertyAccess.READ)
        def ServiceUUIDs(self) -> 'as':
            return [uuid("1812")]

        @dbus_property(access=PropertyAccess.READ)
        def LocalName(self) -> 's':
            return owner.name

        @dbus_property(access=PropertyAccess.READ)
        def Appearance(self) -> 'q':
            return 0x03c1

        # BlueZ applies these only when bluetoothd runs with --experimental
        # (see setup.py).
        @dbus_property(access=PropertyAccess.READ)
        def MinInterval(self) -> 'u':
            return (CONNECTED_ADVERTISING_MS if owner._connected_advertising else FAST_ADVERTISING_MS)[0]

        @dbus_property(access=PropertyAccess.READ)
        def MaxInterval(self) -> 'u':
            return (CONNECTED_ADVERTISING_MS if owner._connected_advertising else FAST_ADVERTISING_MS)[1]

        @method()
        def Release(self):
            owner._advertising = False

    class Agent(ServiceInterface):
        def __init__(self):
            super().__init__("org.bluez.Agent1")

        @method()
        def Release(self):
            owner._agent = False

        async def _authorize(self, device):
            try:
                if not isinstance(device, str) or not device.startswith(owner.adapter + "/"):
                    await owner.authorize_other_keyboard(device)
                    return
                if not owner._advertising:
                    raise RuntimeError("The fixture is not advertising")
                await owner.claim_peer(device)
            except RuntimeError:
                raise DBusError("org.bluez.Error.Rejected", "Not this keyboard's peer")

        @method()
        async def RequestAuthorization(self, device: 'o'):
            await self._authorize(device)

        @method()
        async def AuthorizeService(self, device: 'o', service: 's'):
            if service not in (uuid("1812"), uuid("1800"), uuid("180a"), uuid("180f")):
                raise DBusError("org.bluez.Error.Rejected", "Not a keyboard service")
            await self._authorize(device)

        @method()
        def RequestPinCode(self, device: 'o') -> 's':
            raise DBusError("org.bluez.Error.Rejected", "Only Just Works pairing is supported")

        @method()
        def RequestPasskey(self, device: 'o') -> 'u':
            raise DBusError("org.bluez.Error.Rejected", "Only Just Works pairing is supported")

        @method()
        def RequestConfirmation(self, device: 'o', passkey: 'u'):
            raise DBusError("org.bluez.Error.Rejected", "Only Just Works pairing is supported")

        @method()
        def Cancel(self):
            pass

    owner._exports.append((owner.path, Application()))
    owner._exports.append((service_path, Service("1812")))
    managed[service_path] = {"org.bluez.GattService1": {
        "UUID": Variant("s", uuid("1812")), "Primary": Variant("b", True), "Includes": Variant("ao", [])}}
    definitions = (("2a4a", b"\x11\x01\x00\x02", ["read", "encrypt-read"], None),
                   ("2a4b", report_map(owner.keyboard_slots, owner.layout), ["read", "encrypt-read"], None),
                   ("2a4c", b"\x00", ["write-without-response", "encrypt-write"], None),
                   ("2a4e", b"\x01", ["read", "write-without-response", "encrypt-read", "encrypt-write"], None),
                   ("2a4d", bytes(2 + owner.keyboard_slots), ["read", "notify", "encrypt-read"], 1),
                   ("2a4d", bytes(2), ["read", "notify", "encrypt-read"], 2),
                   *((("2a4d", bytes(4), ["read", "notify", "encrypt-read"], POINTER_REPORT),)
                     if owner.layout == "pointer" else ()))
    for index, (code, value, flags, number) in enumerate(definitions):
        path = service_path + "/char" + str(index)
        characteristic = Characteristic(code, value, flags, number)
        owner._exports.append((path, characteristic))
        managed[path] = {"org.bluez.GattCharacteristic1": {
            "UUID": Variant("s", uuid(code)), "Service": Variant("o", service_path), "Flags": Variant("as", flags)}}
        if number is not None:
            owner.characteristics[number] = characteristic
            descriptor = path + "/reference"
            owner._exports.append((descriptor, Reference(path, number)))
            managed[descriptor] = {"org.bluez.GattDescriptor1": {
                "UUID": Variant("s", uuid("2908")), "Characteristic": Variant("o", path),
                "Flags": Variant("as", ["read", "encrypt-read"])}}
    if owner.battery_level is not None:
        battery_path = owner.path + "/service1"
        owner._exports.append((battery_path, Service("180f")))
        managed[battery_path] = {"org.bluez.GattService1": {
            "UUID": Variant("s", uuid("180f")), "Primary": Variant("b", True), "Includes": Variant("ao", [])}}
        flags = ["read", "notify", "encrypt-read"]
        owner.battery = Characteristic("2a19", (owner.battery_level,), flags, service=battery_path)
        owner._exports.append((battery_path + "/char0", owner.battery))
        managed[battery_path + "/char0"] = {"org.bluez.GattCharacteristic1": {
            "UUID": Variant("s", uuid("2a19")), "Service": Variant("o", battery_path), "Flags": Variant("as", flags)}}
    advertisement, agent = owner.path + "/advertisement", owner.path + "/agent"
    owner._exports.extend(((advertisement, Advertisement()), (agent, Agent())))
    return owner.path, advertisement, agent


async def serve(reader, writer, backend, stop=None):
    worker = KeyboardWorker(backend)
    try:
        while stop is None or not stop.is_set():
            request_id = None
            operation = None
            try:
                read = asyncio.create_task(reader.readline())
                if stop is not None:
                    stopping = asyncio.create_task(stop.wait())
                    done, _ = await asyncio.wait((read, stopping), return_when=asyncio.FIRST_COMPLETED)
                    if stopping in done:
                        read.cancel()
                        await asyncio.gather(read, return_exceptions=True)
                        break
                    stopping.cancel()
                    await asyncio.gather(stopping, return_exceptions=True)
                line = await read
                if not line:
                    break
                if len(line) > 4096:
                    raise ValueError("BLE keyboard RPC line is too long")
                request = json.loads(line)
                _keys(request, ("id", "operation", "arguments"))
                request_id = request["id"]
                if type(request_id) is not int or not 1 <= request_id < 2**53:
                    raise ValueError("Invalid BLE keyboard request identity")
                operation = request["operation"]
                result = await worker.dispatch(operation, request["arguments"])
                response = {"id": request_id, "ok": True, "result": result}
            except Exception as error:
                response = {"id": request_id, "ok": False, "error": type(error).__name__ + ": " + str(error)}
                writer.write(json.dumps(response, separators=(",", ":")) + "\n")
                writer.flush()
                break
            writer.write(json.dumps(response, separators=(",", ":")) + "\n")
            writer.flush()
            if operation == "close":
                break
    finally:
        await worker.close()


async def _main(args):
    reader = asyncio.StreamReader(limit=4096)
    await asyncio.get_running_loop().connect_read_pipe(lambda: asyncio.StreamReaderProtocol(reader), sys.stdin)
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        loop.add_signal_handler(signum, stop.set)
    await serve(reader, sys.stdout, BlueZKeyboard(args.adapter, args.name, keyboard_slots=args.keyboard_slots,
                                                  battery_level=args.battery_level, layout=args.layout), stop)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Temporary BlueZ BLE keyboard stdio worker")
    parser.add_argument("--adapter", help="BlueZ adapter; by default the first free one, built-in first")
    parser.add_argument("--name", default=NAME)
    parser.add_argument("--keyboard-slots", type=int, choices=(6, 10), default=6)
    parser.add_argument("--battery-level", type=int, help="Serve a Battery Service at this percentage")
    parser.add_argument("--layout", choices=LAYOUTS, help="Describe the reports in this way instead of the ordinary one")
    args = parser.parse_args(argv)
    asyncio.run(_main(args))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
