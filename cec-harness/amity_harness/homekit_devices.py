"""The devices of one HomeKit home, each with its own verified connection.

The phones, tablets and home hubs of a home share its pairing, and each keeps
one connection to Amity. aiohomekit reconnects by itself, which would hide a
connection that Amity closed, so a device here keeps the connection it opened
and records its loss. This module runs inside the private HomeKit worker.
"""

import asyncio
import socket
import time


# A connection attempt that Amity leaves unanswered counts as not accepted.
CONNECT_SECONDS = 2
# Connections are opened one after another, with this pause between them.
PAUSE_SECONDS = .25
# A device that left tries again this often, as a phone would.
RETRY_SECONDS = 1
# A slow request sends its next byte before a server's usual time limit for one
# read, and goes on for longer than a home device waits for an answer.
SLOW_HEAD = b"GET /accessories HTTP/1.1\r\n"
SLOW_SECONDS = 2
# Amity answers this request, which needs no pairing, with about 100 bytes. It
# can send 5760 bytes ahead, and Linux doubles this receive buffer to 8192. So
# at most 140 answers have room, and Amity still has many requests to serve.
UNREAD_REQUEST = b"POST /identify HTTP/1.1\r\nHost: amity\r\n\r\n"
UNREAD_REQUESTS = 400
UNREAD_BUFFER = 4096


class DeviceError(RuntimeError):
    """A home device could not use its own connection."""


def _secure_connection(owner, pairing_data):
    from aiohomekit.controller.ip.connection import SecureHomeKitConnection

    class Connection(SecureHomeKitConnection):
        def _connection_lost(self, exception):
            # aiohomekit would reconnect here.
            self._drop_transport()
            owner.connection_lost()

        async def open(self):
            await self._connect_once()

    return Connection(owner, pairing_data)


class HomeDevice:
    """One device: a single verified connection and the changes it was told of."""

    # aiohomekit follows an advertised address only through a description.
    description = None

    def __init__(self, number, pairing_data, connection=_secure_connection):
        self.number, self.name = number, f"home device {number}"
        self.opened_ns = self.lost_ns = None
        self.changes = []
        self.unread = self.answer = None
        self.connection = connection(self, pairing_data)

    @property
    def connected(self):
        return self.opened_ns is not None and self.lost_ns is None

    async def connection_made(self, secure):
        """aiohomekit reports each stage of its connection here."""

    def connection_lost(self):
        if self.lost_ns is None:
            self.lost_ns = time.monotonic_ns()

    def event_received(self, document):
        received = time.monotonic_ns()
        self.changes.extend((received, (row["aid"], row["iid"]), row["value"])
                            for row in document.get("characteristics", []) if "value" in row)

    async def open(self, watched):
        """Verify the pairing on a new connection and ask for change notifications."""
        await self.connection.open()
        self.opened_ns = time.monotonic_ns()
        watched = [{"aid": aid, "iid": iid, "ev": True} for aid, iid in watched]
        if watched and await self._put(watched):
            raise DeviceError("Amity refused change notifications")

    async def _put(self, rows):
        reply = await self.connection.put_json("/characteristics", {"characteristics": rows})
        return {(row["aid"], row["iid"]): {"status": row["status"]} for row in reply.get("characteristics", [])}

    async def put_characteristics(self, values):
        return await self._put([{"aid": aid, "iid": iid, "value": value} for aid, iid, value in values])

    async def remove_pairing(self, identifier):
        from aiohomekit.protocol.tlv import TLV

        reply = dict(await self.connection.post_tlv("/pairings", [
            (TLV.kTLVType_State, TLV.M1), (TLV.kTLVType_Method, TLV.RemovePairing),
            (TLV.kTLVType_Identifier, identifier.encode())]))
        if reply.get(TLV.kTLVType_State) != TLV.M2 or TLV.kTLVType_Error in reply:
            raise DeviceError("Amity did not remove the pairing")

    async def vanish(self):
        """Ask for everything Amity offers, but take only the start of the answer.

        For Amity the device leaves the network in the middle of that answer.
        This keeps the socket open after aiohomekit has given up the request.
        """
        self.answer = len((await self.connection.get("/accessories")).body)
        transport = self.connection.transport
        transport.pause_reading()
        self.unread = transport.get_extra_info("socket").dup()
        # The least the system allows. More would hold the whole answer.
        self.unread.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1)
        self.request = asyncio.ensure_future(self.connection.get("/accessories"))

    def taken(self):
        """Count the bytes that arrived and nobody read."""
        try:
            return len(self.unread.recv(2 * self.answer, socket.MSG_PEEK))
        except OSError:
            return 0

    async def close(self):
        if self.unread is not None:
            self.unread.close()
            self.unread = None
            self.request.cancel()
            await asyncio.gather(self.request, return_exceptions=True)
        await self.connection.close()

    def report(self):
        return {"number": self.number, "connected": self.connected,
                "opened_ns": self.opened_ns, "lost_ns": self.lost_ns,
                **({"answer_bytes": self.answer, "taken_bytes": self.taken()} if self.unread is not None else {})}


class IdleConnection(asyncio.Protocol):
    """A connection that never proves a pairing and sends nothing."""

    def __init__(self):
        self.transport, self.opened_ns, self.closed_ns = None, None, None

    def connection_made(self, transport):
        self.transport, self.opened_ns = transport, time.monotonic_ns()

    def connection_lost(self, exception):
        self.closed_ns = time.monotonic_ns()


class SlowRequest(IdleConnection):
    """A connection that proves no pairing and sends a request one byte at a time."""

    def connection_made(self, transport):
        super().connection_made(transport)
        self._send(0)

    def _send(self, position):
        if self.closed_ns is None and position < len(SLOW_HEAD):
            self.transport.write(SLOW_HEAD[position:position + 1])
            asyncio.get_running_loop().call_later(SLOW_SECONDS, self._send, position + 1)


class UnreadRequests(IdleConnection):
    """A connection that proves no pairing, sends many requests and reads no answer."""

    def start(self):
        self.transport.pause_reading()
        self.transport.write(UNREAD_REQUEST * UNREAD_REQUESTS)


class HomeDevices:
    """Every connection of one paired home, and the idle ones beside them.

    It takes over from the aiohomekit pairing that set the home up, so it also
    offers that pairing's ``remove_pairing`` and ``shutdown``.
    """

    def __init__(self, pairing_data, watched, device=HomeDevice):
        # One address: racing a second one would open another connection.
        self.pairing_data = {**pairing_data, "AccessoryIPs": [pairing_data["AccessoryIP"]]}
        self.watched, self._device = dict(watched), device
        self.devices, self.idle = {}, []
        self.refused = 0
        self.removed = False

    def device(self, number):
        if number not in self.devices:
            raise DeviceError("The home has no such device")
        return self.devices[number]

    def report(self):
        return {"devices": [device.report() for device in self.devices.values()],
                "idle": {"open": sum(item.closed_ns is None for item in self.idle),
                         "closed": sum(item.closed_ns is not None for item in self.idle),
                         "refused": self.refused}}

    async def _open(self, number):
        device = self._device(number, self.pairing_data)
        try:
            await device.open(self.watched.values())
        except BaseException:
            await device.close()
            raise
        self.devices[number] = device

    async def open(self, count):
        """Add devices one by one up to ``count``; stop when one is not connected."""
        failed = None
        for number in range(len(self.devices) + 1, count + 1):
            try:
                await self._open(number)
            except Exception as error:
                failed = {"number": number, "error_type": type(error).__name__}
            await asyncio.sleep(PAUSE_SECONDS)
            if failed or not all(device.connected for device in self.devices.values()):
                break
        return {**self.report(), "failed": failed}

    async def reopen(self, number, seconds):
        """Let one device leave, then come back; Amity may need a moment to admit it."""
        await self.device(number).close()
        await asyncio.sleep(PAUSE_SECONDS)
        started, attempts = time.monotonic(), 0
        while True:
            attempts += 1
            try:
                await asyncio.wait_for(self._open(number), max(.1, started + seconds - time.monotonic()))
                break
            except Exception as error:
                if time.monotonic() + RETRY_SECONDS >= started + seconds:
                    raise DeviceError("Amity did not let a home device back in") from error
                await asyncio.sleep(RETRY_SECONDS)
        return {**self.report(), "attempts": attempts, "seconds": round(time.monotonic() - started, 3)}

    async def vanish(self, number):
        """One device leaves the network in the middle of an answer, without closing its connection."""
        await self.device(number).vanish()
        await asyncio.sleep(PAUSE_SECONDS)
        return self.report()

    async def open_idle(self, count, slow=False):
        """Open connections that stay idle or send slowly, only to the address a device verified."""
        connection = next(device.connection for device in self.devices.values() if device.connected)
        for _ in range(count):
            try:
                _, idle = await asyncio.wait_for(asyncio.get_running_loop().create_connection(
                    SlowRequest if slow else IdleConnection, connection.connected_host, connection.port), CONNECT_SECONDS)
                self.idle.append(idle)
            except (OSError, asyncio.TimeoutError):
                self.refused += 1
            await asyncio.sleep(PAUSE_SECONDS)
        return self.report()

    async def open_unread(self):
        """Send many requests on one more connection, and leave Amity's answers unread."""
        connection = next(device.connection for device in self.devices.values() if device.connected)
        host, loop = connection.connected_host, asyncio.get_running_loop()
        unread = socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET)
        try:
            unread.setblocking(False)
            # Before connecting, so that Amity is never offered more.
            unread.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, UNREAD_BUFFER)
            await asyncio.wait_for(loop.sock_connect(unread, (host, connection.port)), CONNECT_SECONDS)
            _, item = await loop.create_connection(UnreadRequests, sock=unread)
        except BaseException:
            unread.close()
            raise
        self.idle.append(item)
        item.start()
        await asyncio.sleep(PAUSE_SECONDS)
        return self.report()

    async def read_unread(self, seconds):
        """Read all that Amity sent. Only a connection that Amity closed comes to an end."""
        deadline = time.monotonic() + seconds
        for item in self.idle:
            item.transport.resume_reading()
        while any(item.closed_ns is None for item in self.idle) and time.monotonic() < deadline:
            await asyncio.sleep(.05)
        return self.report()

    async def close_idle(self):
        idle, self.idle = self.idle, []
        for item in idle:
            item.transport.close()
        await asyncio.sleep(PAUSE_SECONDS)
        return self.report()

    async def notified(self, name, value, since_ns, numbers, seconds):
        """Wait until each device's latest change of a characteristic is ``value``."""
        location, deadline = self.watched[name], time.monotonic() + seconds
        while True:
            told = {}
            for number in numbers:
                changes = [change for change in self.device(number).changes
                           if change[0] >= since_ns and change[1] == location]
                told[str(number)] = (round((changes[-1][0] - since_ns) / 1e6, 1)
                                     if changes and changes[-1][2] == value else None)
            if None not in told.values() or time.monotonic() >= deadline:
                return told
            await asyncio.sleep(.05)

    async def remove(self, number, seconds):
        """Remove Amity from the home on one device; Amity must close every connection."""
        await self.device(number).remove_pairing(self.pairing_data["iOSPairingId"])
        self.removed = True
        deadline = time.monotonic() + seconds
        while any(device.connected for device in self.devices.values()) and time.monotonic() < deadline:
            await asyncio.sleep(.05)
        return self.report()

    async def remove_pairing(self, identifier):
        """Remove the test pairing on a fresh connection, whatever a scenario left."""
        if not self.removed:
            await self.shutdown()
            device = self._device(0, self.pairing_data)
            try:
                await device.open(())
                await device.remove_pairing(identifier)
            finally:
                await device.close()
            self.removed = True
        return True

    async def shutdown(self):
        await self.close_idle()
        for device in self.devices.values():
            await device.close()

    async def perform(self, operation, arguments):
        operations = {"home_open": self.open, "home_reopen": self.reopen, "home_vanish": self.vanish,
                      "home_open_idle": self.open_idle, "home_open_unread": self.open_unread,
                      "home_read_unread": self.read_unread, "home_close_idle": self.close_idle,
                      "home_notified": self.notified, "home_remove": self.remove}
        if operation == "home_report":
            return self.report()
        return await operations[operation](**arguments)
