"""Linux CEC wire access and lifetime management for dynamic Python fixtures.

The ioctl layout follows Linux's stable include/uapi/linux/cec.h ABI:
https://docs.kernel.org/userspace-api/media/cec/cec-header.html
The kernel handles signalling, ACKs and address claiming; Python handles device
responses in exclusive passthrough mode. No cec-follower process is used.
"""

from collections import deque
from contextlib import contextmanager
import ctypes
from dataclasses import dataclass
from contextvars import copy_context
import errno
import fcntl
import glob
import logging
import os
import select
import sys
import threading
import time

from .trace import event


def rc_profile(device_type):
    """CEC 2.0 Report Features RC Profile: TVs use the TV profile (None),
    every other device a source profile (bit 6) with no listed menus."""
    return 0x00 if device_type == 0 else 0x40


class CecError(RuntimeError):
    pass


@dataclass(frozen=True)
class Frame:
    source: int
    destination: int
    opcode: int | None = None
    operands: bytes = b""
    timestamp_ns: int = 0

    def __post_init__(self):
        if not 0 <= self.source <= 15 or not 0 <= self.destination <= 15:
            raise ValueError("CEC source and destination must fit four bits")
        object.__setattr__(self, "operands", bytes(self.operands))
        if self.opcode is not None and not 0 <= self.opcode <= 255:
            raise ValueError("CEC opcode must fit one byte")
        if self.opcode is None and self.operands:
            raise ValueError("A CEC poll cannot have operands")
        if len(self.raw) > 16:
            raise ValueError("A CEC frame cannot exceed 16 bytes")

    @property
    def raw(self):
        header = bytes([(self.source << 4) | self.destination])
        return header if self.opcode is None else header + bytes([self.opcode]) + self.operands

    @classmethod
    def from_bytes(cls, raw, *, timestamp_ns=0):
        raw = bytes(raw)
        if not 1 <= len(raw) <= 16:
            raise ValueError("A CEC frame needs 1 through 16 bytes")
        return cls(raw[0] >> 4, raw[0] & 15, raw[1] if len(raw) > 1 else None,
                   raw[2:], timestamp_ns)


@dataclass(frozen=True)
class TxResult:
    frame: Frame
    status: int
    timestamp_ns: int = 0
    transport: str = "wire"

    @property
    def ok(self):
        return bool(self.status & 1)


class _Caps(ctypes.Structure):
    _fields_ = [("driver", ctypes.c_char * 32), ("name", ctypes.c_char * 32),
                ("available_log_addrs", ctypes.c_uint32), ("capabilities", ctypes.c_uint32),
                ("version", ctypes.c_uint32)]


class _LogAddrs(ctypes.Structure):
    _fields_ = [("log_addr", ctypes.c_uint8 * 4), ("log_addr_mask", ctypes.c_uint16),
                ("cec_version", ctypes.c_uint8), ("num_log_addrs", ctypes.c_uint8),
                ("vendor_id", ctypes.c_uint32), ("flags", ctypes.c_uint32),
                ("osd_name", ctypes.c_char * 15), ("primary_device_type", ctypes.c_uint8 * 4),
                ("log_addr_type", ctypes.c_uint8 * 4), ("all_device_types", ctypes.c_uint8 * 4),
                ("features", (ctypes.c_uint8 * 12) * 4)]


class _Message(ctypes.Structure):
    _fields_ = [("tx_ts", ctypes.c_uint64), ("rx_ts", ctypes.c_uint64),
                ("len", ctypes.c_uint32), ("timeout", ctypes.c_uint32),
                ("sequence", ctypes.c_uint32), ("flags", ctypes.c_uint32),
                ("msg", ctypes.c_uint8 * 16), ("reply", ctypes.c_uint8),
                ("rx_status", ctypes.c_uint8), ("tx_status", ctypes.c_uint8),
                ("tx_arb_lost_cnt", ctypes.c_uint8), ("tx_nack_cnt", ctypes.c_uint8),
                ("tx_low_drive_cnt", ctypes.c_uint8), ("tx_error_cnt", ctypes.c_uint8)]


_CEC_EVENT_LOST_MSGS = 2  # linux/cec.h


class _Event(ctypes.Structure):
    _fields_ = [("timestamp_ns", ctypes.c_uint64), ("event", ctypes.c_uint32),
                ("flags", ctypes.c_uint32), ("raw", ctypes.c_uint32 * 16)]


def _request(direction, number, structure):
    # asm-generic/ioctl.h, used by the Raspberry Pi's aarch64 Linux ABI.
    return (direction << 30) | (ctypes.sizeof(structure) << 16) | (ord("a") << 8) | number


def _ioctl(fd, direction, number, value):
    buffer = bytearray(bytes(value))
    fcntl.ioctl(fd, _request(direction, number, type(value)), buffer, True)
    return type(value).from_buffer_copy(buffer)


class LinuxCecBackend:
    """Own one stable cec-gpio adapter, shared by components on that wire.

    Uses CEC 2.0 for its permitted one-address or TV/audio-system plus
    playback/recording configurations. Other supported combinations use CEC 1.4,
    up to the adapter's capacity and the four-address ioctl limit. Linux rejects
    duplicate allocation types and recording plus playback in either version.
    The selected version is exposed as ``cec_version`` after a successful claim.
    Kernel address allocation chooses addresses by type; the exact result is
    checked against the test's requested addresses. Closing clears all dynamic
    addresses and disables this adapter; it never reinstalls a static profile.
    """

    def __init__(self, gpio):
        self.gpio = gpio
        self.fd = None
        self.path = None
        self.cec_version = None
        self._monitor_fd = None
        self._pin_monitor = None
        self._last_pin_diagnostic = None

    def open_monitor(self):
        """Observe original pin edges without changing the responder descriptor."""
        if self.fd is None or self._monitor_fd is not None:
            raise CecError("Open one monitor on an active CEC backend")
        if not self.caps.capabilities & (1 << 7):
            raise CecError("This CEC adapter cannot monitor physical pin edges")
        self._last_pin_diagnostic = None
        fd = os.open(self.path, os.O_RDONLY | os.O_CLOEXEC | os.O_NONBLOCK)
        try:
            _ioctl(fd, 1, 9, ctypes.c_uint32(0xd0))  # CEC_MODE_MONITOR_PIN
        except PermissionError:
            os.close(fd)
            from .cec_monitor import privileged_monitor_fd
            fd = privileged_monitor_fd(self.path, self.gpio)
        except BaseException:
            os.close(fd)
            raise
        try:
            from .cec_pin import PinMonitor
            self._pin_monitor = PinMonitor(fd)
            self._monitor_fd = fd
        except BaseException:
            os.close(fd)
            raise

    def receive_monitor(self, timeout=0.05):
        """Return decoded physical edges, including aborted NACKed headers.

        Pin monitoring includes both this adapter and external transmitters.
        Callers must match the independently observed DUT initiator address.
        """
        if self._pin_monitor is None:
            raise CecError("The CEC monitor is not open")
        try:
            return self._pin_monitor.receive(timeout)
        except BaseException as error:
            self._remember_pin_diagnostic(error)
            raise

    def _remember_pin_diagnostic(self, error):
        from .cec_pin import pin_diagnostic
        diagnostic = pin_diagnostic(error)
        if diagnostic is not None:
            self._last_pin_diagnostic = diagnostic

    @property
    def last_pin_diagnostic(self):
        if self._last_pin_diagnostic is None:
            return None
        from .cec_pin import validate_pin_diagnostic
        return validate_pin_diagnostic(self._last_pin_diagnostic)

    def close_monitor(self):
        fd, self._monitor_fd = self._monitor_fd, None
        monitor, self._pin_monitor = self._pin_monitor, None
        try:
            if monitor is not None:
                monitor.close()
        except BaseException as error:
            self._remember_pin_diagnostic(error)
            raise
        finally:
            if fd is not None:
                os.close(fd)

    def open(self):
        if sys.platform != "linux":
            raise CecError("Real CEC fixtures must run on the Linux Pi harness")
        if self.fd is not None:
            raise CecError("CEC adapter is already open")
        errors = []
        for path in sorted(glob.glob("/dev/cec*")):
            fd = None
            try:
                fd = os.open(path, os.O_RDWR | os.O_CLOEXEC)
                caps = _ioctl(fd, 3, 0, _Caps())
                if caps.driver.decode() != "cec-gpio" or caps.name.decode() != f"cec@{self.gpio}":
                    continue
                # This advisory lock protects against other framework processes;
                # exclusive kernel modes also fence cec-follower/cec-ctl users.
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                _ioctl(fd, 1, 9, ctypes.c_uint32(0x32))
                required = 0x0f  # userspace PA/LA, transmission and passthrough
                if caps.capabilities & required != required:
                    raise CecError(f"{path} lacks CEC configuration/transmit/passthrough support")
                self.fd, self.path, self.caps = fd, path, caps
                fd = None
                return self
            except (OSError, CecError) as exc:
                errors.append(f"{path}: {exc}")
            finally:
                if fd is not None:
                    os.close(fd)
        raise CecError(f"Cannot acquire cec-gpio cec@{self.gpio}; stop old follower services. "
                       + "; ".join(errors))

    def configure(self, components):
        if self.fd is None:
            raise CecError("CEC adapter is not open")
        components = list(components)
        if len(components) > min(self.caps.available_log_addrs, 4):
            raise CecError("This Linux CEC adapter cannot claim that many component addresses")
        types = [component.logical_address_type for component in components]
        if any(type(value) is not int or not 0 <= value <= 5 for value in types):
            raise CecError("Components need a registered Linux logical-address type")
        if len(set(types)) != len(types):
            raise CecError("Linux cannot emulate two components of the same logical-address type on one GPIO")
        if {1, 3} <= set(types):
            raise CecError("Linux cannot combine recording and playback allocation types on one GPIO")
        if any(type(c.device_type) is not int or c.device_type not in (0, 1, 3, 4, 5, 6, 7)
               for c in components):
            raise CecError("Invalid CEC primary device type")
        version = 6 if len(types) <= 1 or (len(types) == 2 and set(types) & {0, 4}
                                           and set(types) & {1, 3}) else 5
        _ioctl(self.fd, 3, 4, _LogAddrs())
        self.cec_version = None
        if not components:
            _ioctl(self.fd, 1, 2, ctypes.c_uint16(0xffff))
            return
        # Linux remaps the TV role to Specific Use at a nonzero adapter PA.
        # A TV+playback fixture therefore uses the TV's PA regardless of the
        # caller's component ordering; Python still replies with each own PA.
        physical = next((c.address.physical for c in components if c.device_type == 0),
                        components[0].address.physical)
        _ioctl(self.fd, 1, 2, ctypes.c_uint16(physical))
        addresses = _LogAddrs()
        addresses.cec_version = version
        addresses.num_log_addrs = len(components)
        addresses.vendor_id = 0xffffffff  # Python supplies each device's vendor
        addresses.osd_name = b"Amity fixture"
        for index, component in enumerate(components):
            addresses.primary_device_type[index] = component.device_type
            addresses.log_addr_type[index] = component.logical_address_type
            addresses.all_device_types[index] = component.all_device_types
            # RC profile followed by device features 0, both end bits clear.
            addresses.features[index][0] = rc_profile(component.device_type)
            addresses.features[index][1] = 0
        actual = _ioctl(self.fd, 3, 4, addresses)
        wanted = [component.address.logical for component in components]
        claimed = list(actual.log_addr[:actual.num_log_addrs])
        if (actual.cec_version != version or claimed != wanted
                or actual.log_addr_mask != sum(1 << la for la in wanted)):
            _ioctl(self.fd, 3, 4, _LogAddrs())
            raise CecError(f"cec@{self.gpio} requested logical addresses {wanted}, claimed {claimed}; "
                           "a DUT/peer may occupy an address or the kernel chose a different type address")
        self.cec_version = version

    def transmit(self, frame):
        message = _Message()
        message.len = len(frame.raw)
        message.msg[:message.len] = frame.raw
        result = _ioctl(self.fd, 3, 5, message)
        return TxResult(frame, result.tx_status, result.tx_ts)

    def _events(self):
        """Drain pending core events; a lost-message event voids RX coverage.

        The responder descriptor blocks, so dequeue only while the kernel
        reports a pending event (POLLPRI, select's exceptional condition).
        """
        while select.select([], [], [self.fd], 0)[2]:
            notice = _ioctl(self.fd, 3, 7, _Event())
            if notice.event == _CEC_EVENT_LOST_MSGS:
                raise CecError(f"cec@{self.gpio} receive queue overflowed and lost messages")

    def receive(self, timeout=0.05):
        ready, _, pending = select.select([self.fd], [], [self.fd], timeout)
        if pending:
            self._events()
        if not ready:
            return None
        message = _Message()
        message.timeout = 1
        try:
            result = _ioctl(self.fd, 3, 6, message)
        except OSError as exc:
            if exc.errno in (errno.ETIMEDOUT, errno.EAGAIN):
                return None
            raise
        if not result.rx_status & 1 or not result.len:
            return None
        return Frame.from_bytes(bytes(result.msg[:result.len]), timestamp_ns=result.rx_ts)

    def close(self):
        self.cec_version = None
        errors = []
        try:
            self.close_monitor()
        except BaseException as exc:
            errors.append(exc)
        if self.fd is not None:
            fd, self.fd = self.fd, None
            for direction, number, value in ((3, 4, _LogAddrs()),
                                              (1, 2, ctypes.c_uint16(0xffff))):
                try:
                    _ioctl(fd, direction, number, value)
                except BaseException as exc:
                    errors.append(exc)
            try:
                os.close(fd)
            except BaseException as exc:
                errors.append(exc)
        if errors:
            raise errors[0]


class CecSession:
    """Context manager running per-test component responders in a background task.

    Components on an isolated GPIO wire also share a virtual bus. Directed
    traffic between those components stays in Python; broadcasts reach both
    virtual peers and the physical DUT. ``records`` labels each transport so
    internal exchanges cannot be mistaken for physical DUT traffic.
    Fault hooks operate above kernel signalling/ACK/address claiming. At startup
    the kernel announces its shared adapter physical address; Python follows
    with correct per-component announcements before the context becomes ready.
    """

    def __init__(self, components, *, backend_factory=LinuxCecBackend, max_records=10000):
        self.components = list(components)
        self.backend_factory = backend_factory
        if max_records < 1:
            raise ValueError("max_records must be positive")
        self._records = deque(maxlen=max_records)
        self._lock = threading.RLock()
        # Each wire is its own bus. A physical transmission waits on this
        # condition, which releases the lock while the kernel sends the frame,
        # so other wires keep receiving and answering within CEC's reply time.
        self._condition = threading.Condition(self._lock)
        self._stop = threading.Event()
        self._closing = False
        self._backends = {}
        self._threads = []
        self._wire_idle_since_ns = {}
        # Each wire sends one frame at a time, in request order: per-wire
        # tickets and the ticket now allowed to use the wire.
        self._wire_tickets = {}
        self._wire_turn = {}
        self._wire_owner = {}
        # Received frames whose handling, including replies, is in progress.
        self._handling = 0
        # When the latest physical transmission returned.
        self._transmitted_ns = 0
        self._error = None
        self._started = False
        self._virtual_depth = 0

    @property
    def records(self):
        with self._lock:
            return tuple(dict(record) for record in self._records)

    def _record(self, component, direction, frame, *, transport="wire", **extra):
        with self._lock:
            record = {"timestamp": time.monotonic(), "direction": direction,
                      "component": component.name, "gpio": component.gpio,
                      "frame": frame.raw.hex(":"), "source": frame.source,
                      "destination": frame.destination, "opcode": frame.opcode,
                      "transport": transport,
                      "wire_timestamp_ns": frame.timestamp_ns if transport == "wire" else 0,
                      **extra}
            self._records.append(record)
            # Emit every record independently of the bounded evidence ring.
            # Arbitrary backend exception text is deliberately excluded.
            event("cec.frame", level=logging.DEBUG,
                  dut=getattr(getattr(component, "dut", None), "name", None),
                  tentacle=getattr(component, "tentacle", None),
                  side=getattr(component, "direction", None),
                  **{key: record[key] for key in (
                      "timestamp", "direction", "component", "gpio", "frame", "source",
                      "destination", "opcode", "transport", "wire_timestamp_ns", "status",
                      "ok", "recipient", "recipients", "dropped", "handled_frame",
                      "handled_timestamp_ns", "relayed") if key in record})

    def __enter__(self):
        from .topology import assign_addresses
        if self._started:
            raise CecError("A CEC session cannot be reused")
        self._started = True
        event("cec.session.start", components=[getattr(component, "name", None)
                                               for component in self.components])
        assign_addresses(self.components)
        try:
            for component in self.components:
                if component._session is not None:
                    raise CecError("Component already belongs to an active session")
                component._session = self
                component._active_since_ns = time.monotonic_ns()
                if component.gpio not in self._backends:
                    backend = self.backend_factory(component.gpio)
                    self._backends[component.gpio] = backend
                    backend.open()
                    event("cec.adapter.open", dut=getattr(getattr(component, "dut", None), "name", None),
                          gpio=component.gpio, tentacle=getattr(component, "tentacle", None),
                          side=getattr(component, "direction", None))
            for gpio, backend in self._backends.items():
                self._configure(gpio)
                # Answer on this wire while the next one is configured: the
                # DUT queries each component as soon as it announces itself.
                # The thread retains the originating test label even if
                # cleanup fails and a delayed worker logs after the runner
                # advances.
                thread = threading.Thread(target=copy_context().run,
                                          args=(self._run, gpio, backend), daemon=True,
                                          name=f"cec@{gpio}")
                self._threads.append(thread)
                thread.start()
            self.assert_healthy()
            event("cec.session.ready", wires=sorted(self._backends),
                  components=len(self.components))
            return self
        except BaseException as error:
            event("cec.session.failed", level=logging.ERROR, error_type=type(error).__name__)
            self.close()
            raise

    def _configure(self, gpio):
        active = [c for c in self.components if c.gpio == gpio and c.power.value != "off"]
        backend = self._backends[gpio]
        backend.configure(active)
        version = getattr(backend, "cec_version", None)
        version = version if type(version) is int and version in (5, 6) else 6
        # Wires configured earlier already answer, so component state changes
        # under the lock. Only the kernel's address claim above runs outside.
        with self._lock:
            for component in self.components:
                if component.gpio == gpio:
                    component.cec_version = version
            event("cec.adapter.configured", gpio=gpio, cec_version=version,
                  components=[{"dut": getattr(getattr(component, "dut", None), "name", None),
                               "component": getattr(component, "name", None),
                               "tentacle": getattr(component, "tentacle", None),
                               "side": getattr(component, "direction", None),
                               "logical_address": getattr(getattr(component, "address", None), "logical", None),
                               "physical_address": getattr(getattr(component, "address", None), "physical", None)}
                              for component in active])
            # Kernel-generated announcements carry the adapter's shared PA.
            # Correct each component's identity before beginning a scan or
            # other scenario.
            for component in active:
                component.announce()

    def _run(self, gpio, backend):
        try:
            while not self._stop.is_set():
                polled_ns = time.monotonic_ns()
                frame = backend.receive(0.05)
                if frame is None:
                    with self._lock:
                        # Publish an idle poll's start only after it completes.
                        # This proves the receive FIFO drained after that
                        # boundary even when the worker is scheduled late.
                        self._wire_idle_since_ns[gpio] = polled_ns
                    continue
                with self._lock:
                    # close() marks the session closing under this lock. A
                    # frame read after that point arrived during teardown:
                    # components can no longer reply, so it is not delivered.
                    if self._closing or self._stop.is_set():
                        break
                    self._handling += 1
                    try:
                        for component in self.components:
                            if component.gpio == gpio:
                                component.receive(frame)
                    finally:
                        self._handling -= 1
                        self._condition.notify_all()
        except BaseException as exc:
            with self._lock:
                self._error = exc
                self._stop.set()
                event("cec.worker.failed", level=logging.ERROR, gpio=gpio,
                      error_type=type(exc).__name__)

    def _wires_busy(self):
        return any(self._wire_turn.get(gpio, 0) != ticket for gpio, ticket in self._wire_tickets.items())

    @contextmanager
    def _wire(self, gpio):
        """Use ``gpio`` alone, after the work it already queued. Holds the lock.

        Re-entrant: what the using thread sends while it reconfigures the
        wire runs at once.
        """
        me = threading.current_thread()
        if self._wire_owner.get(gpio) is me:
            yield
            return
        ticket = self._wire_tickets.get(gpio, 0)
        self._wire_tickets[gpio] = ticket + 1
        try:
            self._condition.wait_for(lambda: self._wire_turn.get(gpio, 0) == ticket)
            self._wire_owner[gpio] = me
            yield
        finally:
            self._wire_owner.pop(gpio, None)
            self._wire_turn[gpio] = ticket + 1
            self._condition.notify_all()

    def _send_on_wire(self, gpio, frame):
        """Send one frame while other wires keep working. Holds the lock.

        The kernel's transmission blocks until the frame and its ACK are on the
        wire, up to hundreds of milliseconds. It runs on a helper thread while
        this thread waits on the condition, which releases the lock even when a
        frame handler holds it. Other wires then keep receiving and answering.
        """
        backend = self._backends[gpio]
        with self._wire(gpio):
            caller, outcome = threading.current_thread(), {}

            def send():
                # The helper uses the wire for its caller, so whatever the
                # backend sends from inside the transmission runs at once.
                with self._condition:
                    self._wire_owner[gpio] = threading.current_thread()
                try:
                    outcome["result"] = backend.transmit(frame)
                except BaseException as exc:
                    outcome["error"] = exc
                with self._condition:
                    self._wire_owner[gpio] = caller
                    outcome["done"] = True
                    self._condition.notify_all()

            threading.Thread(target=copy_context().run, args=(send,), daemon=True,
                             name=f"cec-tx@{gpio}").start()
            self._condition.wait_for(lambda: "done" in outcome)
        if "error" in outcome:
            raise outcome["error"]
        return outcome["result"]

    def assert_healthy(self):
        with self._lock:
            if self._error is not None:
                raise CecError("CEC responder failed") from self._error

    def fail(self, error):
        """Fence the session after a fixture worker's failure."""
        with self._lock:
            if self._error is None:
                self._error = error
            self._stop.set()

    def _change_components(self, components, gpios):
        """Install a new component list and reclaim the affected wires. Holds the lock."""
        # Frame delivery may be iterating the previous list while it waits for
        # a reply's transmission, so never change that list in place.
        self.components = components
        try:
            for gpio in dict.fromkeys(gpios):
                with self._wire(gpio):
                    self._configure(gpio)
        except BaseException as exc:
            # The kernel's ACK mask no longer matches the component list.
            self.fail(exc)
            event("cec.adapter.configure_failed", level=logging.ERROR, gpios=sorted(set(gpios)),
                  error_type=type(exc).__name__)
            raise

    def attach(self, *components):
        """Add addressed components to wires that this running session owns.

        The kernel claims every address of an affected wire again, so the
        wire's existing components announce themselves once more.
        """
        with self._lock:
            self.assert_healthy()
            if self._stop.is_set() or self._closing:
                raise CecError("CEC session is stopping")
            used = {(component.gpio, component.address.logical) for component in self.components}
            for component in components:
                if component._session is not None:
                    raise CecError("Component already belongs to an active session")
                if component.gpio not in self._backends or component.address is None:
                    raise CecError("An attached component needs an address on a wire of this session")
                wire = component.gpio, component.address.logical
                if wire in used:
                    raise CecError("Logical address collision on an isolated CEC wire")
                used.add(wire)
            for component in components:
                component._session = self
                component._active_since_ns = time.monotonic_ns()
            self._change_components([*self.components, *components],
                                    [component.gpio for component in components])

    def detach(self, *components):
        """Release attached components' addresses while the session runs on."""
        with self._lock:
            self.assert_healthy()
            removed = {id(component) for component in components}
            if len(removed) != len(components) or any(component not in self.components for component in components):
                raise CecError("Component does not belong to this CEC session")
            self._change_components([component for component in self.components if id(component) not in removed],
                                    [component.gpio for component in components])
            for component in components:
                component._session = None

    def relay(self, component, frame):
        """Send a frame heard on another wire unchanged, from ``component``.

        A relayed frame goes to the physical wire only. Components of this
        session already handled it where it was first heard. Returns None once
        the session is closing.
        """
        with self._lock:
            self.assert_healthy()
            if self._closing or self._stop.is_set():
                return None
            if component not in self.components or component._session is not self:
                raise CecError("Component does not belong to this CEC session")
            if frame.source != component.address.logical:
                raise CecError("Component source does not match its logical address")
            try:
                result = self._send_on_wire(component.gpio, frame)
            finally:
                self._transmitted_ns = time.monotonic_ns()
            self._record(component, "tx", frame, wire_timestamp_ns=result.timestamp_ns,
                         status=result.status, ok=result.ok, relayed=True)
            return result

    def _deliver_virtual(self, frame, recipients):
        """Synchronous delivery with normal RX hooks and bounded reply nesting."""
        if self._virtual_depth >= 32:
            raise CecError("Virtual CEC response loop exceeded 32 nested deliveries")
        self._virtual_depth += 1
        try:
            for peer in recipients:
                peer.receive(frame, transport="virtual")
        finally:
            self._virtual_depth -= 1

    def _transmit_virtual(self, component, frame, recipient):
        # Keep an Off component's address local: it must NACK rather than
        # accidentally sending the frame to a different physical recipient.
        accepted = recipient is not component and recipient.power.value != "off"
        now = time.monotonic_ns()
        result = TxResult(frame, 1 if accepted else 4, now, transport="virtual")
        self._record(component, "tx", frame, transport="virtual",
                     status=result.status, ok=result.ok, recipient=recipient.name)
        if accepted and frame.opcode is not None:
            received = Frame.from_bytes(frame.raw, timestamp_ns=now)
            self._deliver_virtual(received, [recipient])
        # Polls resolve presence without invoking a component opcode handler.
        return result

    def _broadcast_virtual(self, component, frame):
        recipients = [peer for peer in self.components
                      if peer is not component and peer.gpio == component.gpio
                      and peer.power.value != "off"]
        if recipients:
            self._record(component, "tx", frame, transport="virtual", status=1, ok=True,
                         recipients=tuple(peer.name for peer in recipients))
            received = Frame.from_bytes(frame.raw, timestamp_ns=time.monotonic_ns())
            self._deliver_virtual(received, recipients)

    def transmit(self, component, frame):
        with self._lock:
            self.assert_healthy()
            if self._stop.is_set():
                raise CecError("CEC session is stopping")
            if component not in self.components or component._session is not self:
                raise CecError("Component does not belong to this CEC session")
            if frame.source != component.address.logical:
                raise CecError("Component source does not match its logical address")
            if component.power.value == "off":
                raise CecError("An unpowered component cannot transmit")
            if frame.destination != 15:
                recipient = next((peer for peer in self.components
                                  if peer.gpio == component.gpio
                                  and peer.address.logical == frame.destination), None)
                if recipient is not None:
                    return self._transmit_virtual(component, frame, recipient)

            # External destinations and broadcasts still use the physical
            # adapter. Preserve wire ordering before peer replies, but make
            # internal broadcast delivery independent of wire success.
            try:
                result = self._send_on_wire(component.gpio, frame)
            except Exception as wire_error:
                event("cec.transmit.failed", level=logging.ERROR,
                      dut=getattr(getattr(component, "dut", None), "name", None), component=component.name,
                      gpio=component.gpio, tentacle=getattr(component, "tentacle", None),
                      side=getattr(component, "direction", None),
                      frame=frame.raw.hex(":"), error_type=type(wire_error).__name__)
                self._record(component, "tx", frame, status=0, ok=False,
                             error=f"{type(wire_error).__name__}: {wire_error}")
                if frame.destination == 15:
                    try:
                        self._broadcast_virtual(component, frame)
                    except Exception as virtual_error:
                        raise wire_error from virtual_error
                raise
            finally:
                self._transmitted_ns = time.monotonic_ns()
            self._record(component, "tx", frame, wire_timestamp_ns=result.timestamp_ns,
                         status=result.status, ok=result.ok)
            if frame.destination == 15:
                self._broadcast_virtual(component, frame)
            return result

    def power_changed(self, component, previous):
        with self._lock:
            self.assert_healthy()
            if (previous.value == "off") != (component.power.value == "off"):
                views = [view for view in getattr(component, "_cec_views", (component,))
                         if view._session is self]
                for view in views:
                    view._active_since_ns = time.monotonic_ns()
                try:
                    for gpio in dict.fromkeys(view.gpio for view in views):
                        with self._wire(gpio):
                            self._configure(gpio)
                except BaseException as exc:
                    # A failed reconfiguration may have cleared the old ACK
                    # mask. Fence the session instead of continuing with a
                    # Python power state that no longer matches the wire.
                    self._error = exc
                    self._stop.set()
                    event("cec.adapter.configure_failed", level=logging.ERROR,
                          gpio=component.gpio, component=component.name,
                          error_type=type(exc).__name__)
                    raise

    def close(self):
        event("cec.session.close", wires=sorted(self._backends))
        with self._lock:
            # Deliver no new frame, then wait for frames being handled,
            # including replies whose transmission released the lock.
            self._closing = True
            self._condition.wait_for(lambda: not self._handling and not self._wires_busy(), timeout=10)
            self._stop.set()
        for thread in self._threads:
            # Frame handling has finished; a worker now only completes its
            # 50 ms receive poll. The bound catches a wedged kernel call
            # before its descriptor would be closed underneath it.
            thread.join(5)
            if thread.is_alive():
                event("cec.worker.stop_failed", level=logging.ERROR, worker=thread.name)
                raise CecError("CEC worker did not stop; adapter is still in use")
        errors = []
        for gpio, backend in reversed(list(self._backends.items())):
            try:
                backend.close()
                event("cec.adapter.closed", gpio=gpio)
            except BaseException as exc:
                errors.append(exc)
                event("cec.adapter.close_failed", level=logging.ERROR,
                      gpio=gpio, error_type=type(exc).__name__)
        self._backends.clear()
        for component in self.components:
            if component._session is self:
                component._session = None
        if errors:
            raise CecError("Could not clear a dynamic CEC fixture") from errors[0]
        event("cec.session.closed")

    def __exit__(self, exc_type, exc, traceback):
        self.close()
        if exc is None:
            self.assert_healthy()
