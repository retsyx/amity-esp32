"""Pi-only helper that records what the main does on each BLE link to a test keyboard.

The keyboard worker runs this with the CAP_NET_RAW interpreter that harness
setup installs. It only listens to a raw HCI socket, which shows whether the
main asked for the keyboard's saved key, started another pairing or encrypted
the link. Links can end within milliseconds, too soon for BlueZ's D-Bus state.
"""

import argparse
import json
from pathlib import Path
import re
import select
import sys
import time

if __package__:
    from .ble_link_drop import (EVENT_DISCONNECTION_COMPLETE, EVENT_LE_META, HCI_EVENT, ROLE_PERIPHERAL,
                                HciSocket, hci_filter, parse_event)
else:
    # Run isolated (python -I), so this directory is not on the module path.
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from ble_link_drop import (EVENT_DISCONNECTION_COMPLETE, EVENT_LE_META, HCI_EVENT, ROLE_PERIPHERAL,
                               HciSocket, hci_filter, parse_event)


HCI_ACL_DATA = 0x02
EVENT_ENCRYPTION_CHANGE = 0x08
EVENT_ENCRYPTION_KEY_REFRESH = 0x30
ATT_CHANNEL, SMP_CHANNEL = 0x0004, 0x0006
ATT_NOTIFICATION = 0x1B
SMP_PAIRING_REQUEST, SMP_SECURITY_REQUEST = 0x01, 0x0B
PACKETS = (HCI_EVENT, HCI_ACL_DATA)
EVENTS = (EVENT_DISCONNECTION_COMPLETE, EVENT_ENCRYPTION_CHANGE, EVENT_ENCRYPTION_KEY_REFRESH, EVENT_LE_META)
# When each of these first happened on a link, in monotonic ns.
TIMES = ("connected_ns", "security_requested_ns", "key_requested_ns", "pairing_requested_ns",
         "encrypted_ns", "disconnected_ns")


def _encrypted(packet):
    """The handle of a link that is now encrypted, else None."""
    if len(packet) < 3 or packet[0] != HCI_EVENT or len(packet) != 3 + packet[2]:
        return None
    code, params = packet[1], packet[3:]
    changed = code == EVENT_ENCRYPTION_CHANGE and len(params) == 4 and params[3] != 0
    refreshed = code == EVENT_ENCRYPTION_KEY_REFRESH and len(params) == 3
    if (changed or refreshed) and params[0] == 0:
        return int.from_bytes(params[1:3], "little") & 0x0FFF
    return None


def _channel(packet):
    """(handle, channel, code) of the start of one L2CAP packet, else None."""
    if len(packet) < 10 or packet[0] != HCI_ACL_DATA:
        return None
    handle = int.from_bytes(packet[1:3], "little")
    if handle >> 12 & 0x3 == 0x1:  # A continuation has no L2CAP header.
        return None
    return handle & 0x0FFF, int.from_bytes(packet[7:9], "little"), packet[9]


class LinkWatch:
    """One peer's links to this adapter, in order."""

    def __init__(self, peer, clock=time.monotonic_ns):
        self.peer, self.clock = peer.upper(), clock
        self.links, self._open = [], {}

    def packet(self, packet):
        """Apply one HCI packet; return the link it changed, else None."""
        data = _channel(packet)
        if data is not None:
            link = self._open.get(data[0])
            if link is None:
                return None
            if data[1:] == (ATT_CHANNEL, ATT_NOTIFICATION):
                link["notifications"] += 1
                return None  # Reported with the link's next change.
            name = {(SMP_CHANNEL, SMP_PAIRING_REQUEST): "pairing_requested_ns",
                    (SMP_CHANNEL, SMP_SECURITY_REQUEST): "security_requested_ns"}.get(data[1:])
            return self._mark(link, name)
        encrypted = _encrypted(packet)
        if encrypted is not None:
            return self._mark(self._open.get(encrypted), "encrypted_ns")
        event = parse_event(packet)
        if event is None:
            return None
        if event[0] == "connected":
            if event[2] != 0 or event[3] != ROLE_PERIPHERAL or event[4] != self.peer:
                return None
            link = {"number": len(self.links) + 1, **dict.fromkeys(TIMES), "notifications": 0, "reason": None}
            self.links.append(link)
            self._open[event[1]] = link
            return self._mark(link, "connected_ns")
        if event[0] == "ltk_request":
            return self._mark(self._open.get(event[1]), "key_requested_ns")
        if event[0] == "disconnected" and event[2] == 0:
            link = self._open.pop(event[1], None)
            if link is not None:
                link["reason"] = event[3]
            return self._mark(link, "disconnected_ns")
        return None

    def _mark(self, link, name):
        if link is None or name is None or link[name] is not None:
            return None
        link[name] = self.clock()
        return link


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adapter", required=True, help="BlueZ adapter, for example hci0")
    parser.add_argument("--peer", required=True, help="the peer's address, for example AA:BB:CC:DD:EE:FF")
    args = parser.parse_args(argv)
    adapter = re.fullmatch(r"hci([0-9]+)", args.adapter)
    if adapter is None or re.fullmatch(r"[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}", args.peer) is None:
        parser.error("Choose an hci adapter and a peer address")

    def emit(record):
        print(json.dumps(record, separators=(",", ":")), flush=True)

    try:
        source = HciSocket(int(adapter[1]), hci_filter(PACKETS, EVENTS))
    except OSError as error:
        print("BLE link watch: " + str(error), file=sys.stderr)
        return 1
    try:
        emit({"watching": True})
        watch = LinkWatch(args.peer)
        # The worker ends the watch by closing its end of standard input.
        while not select.select([sys.stdin], [], [], 0)[0]:
            received = source.receive(.2)
            link = watch.packet(received[0]) if received is not None else None
            if link is not None:
                emit({"link": link})
        for link in watch.links:
            emit({"link": link})
        return 0
    finally:
        source.close()


if __name__ == "__main__":
    raise SystemExit(main())
