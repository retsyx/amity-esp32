"""Pi-only helper that reports what bench boards send to the whole LAN.

It reports the named boards' ARP requests, DHCP broadcasts and multicast DNS
frames, and marks a frame that searches for an Amity system's main. Other
devices' frames are dropped unread.

It only listens. It exits when its standard input closes, so it cannot outlive
the harness. The harness runs it with the CAP_NET_RAW interpreter that setup
installs. It uses only the standard library so it can run isolated (python -I).
"""

import argparse
import json
import re
import select
import socket
import struct
import sys
import time


ETH_P_IP, ETH_P_ARP = 0x0800, 0x0806
ARP_ETHERNET_IPV4 = struct.pack("!HHBB", 1, 0x0800, 6, 4)
ARP_REQUEST = 1
DHCP_PORT = 67
MDNS_ADDRESS, MDNS_PORT = bytes((224, 0, 0, 251)), 5353
GROUP_SERVICE = b"\x0c_amity-group\x04_tcp\x05local\x00"
MAX_SECONDS = 900


def mac_bytes(value):
    if re.fullmatch(r"[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}", value) is None:
        raise ValueError("Use a board's documented MAC address")
    raw = bytes.fromhex(value.replace(":", ""))
    if raw[0] & 1 or not any(raw):
        raise ValueError("A board has a unicast MAC address")
    return raw


def parse_request(packet):
    """Decode one Ethernet/IPv4 ARP request; ignore every other packet."""
    if (len(packet) < 42 or packet[12:14] != struct.pack("!H", ETH_P_ARP) or packet[14:20] != ARP_ETHERNET_IPV4
            or packet[20:22] != struct.pack("!H", ARP_REQUEST) or packet[6:12] != packet[22:28]):
        return None
    return {"mac": packet[6:12], "sender": packet[28:32], "target": packet[38:42]}


def parse_multicast(packet):
    """Decode a DHCP client's broadcast or a multicast DNS frame over IPv4."""
    if (len(packet) < 42 or packet[12:14] != struct.pack("!H", ETH_P_IP) or packet[14] >> 4 != 4
            or packet[23] != socket.IPPROTO_UDP):
        return None
    udp = 14 + (packet[14] & 15) * 4
    destination, port, message = packet[30:34], packet[udp + 2:udp + 4], packet[udp + 8:]
    if (destination, port) == (b"\xff" * 4, struct.pack("!H", DHCP_PORT)):
        return {"mac": packet[6:12], "kind": "dhcp"}
    if (destination, port) != (MDNS_ADDRESS, struct.pack("!H", MDNS_PORT)) or len(message) < 12:
        return None
    flags, questions = struct.unpack("!2H", message[2:6])
    # A search asks one question; its name comes first and is never compressed.
    searches = (not flags & 0x8000 and questions > 0 and message[12:].lower().startswith(GROUP_SERVICE)
                and message[12 + len(GROUP_SERVICE):][:2] == b"\x00\x0c")
    return {"mac": packet[6:12], "kind": "mdns", "searches": searches}


def watch(arp, ip, boards, deadline_ns, emit, *, stdin=None, clock=time.monotonic_ns):
    """Report the named boards' frames until the limit or the harness's exit."""
    names = {mac: name for name, mac in boards.items()}
    sources = [arp, ip] if stdin is None else [arp, ip, stdin]
    while (remaining := deadline_ns - clock()) > 0:
        ready, _, _ = select.select(sources, [], [], remaining / 1e9)
        if stdin is not None and stdin in ready:
            return
        if arp in ready:
            request = parse_request(arp.recv(2048))
            if request is not None and request["mac"] in names:
                emit({"kind": "arp", "board": names[request["mac"]], "sender": socket.inet_ntoa(request["sender"]),
                      "target": socket.inet_ntoa(request["target"]), "monotonic_ns": clock()})
        if ip in ready:
            message = parse_multicast(ip.recv(9100))
            board = None if message is None else names.get(message.pop("mac"))
            if board is not None:
                emit({**message, "board": board, "monotonic_ns": clock()})


def main(argv=None):
    parser = argparse.ArgumentParser(description="Report bench boards' ARP, DHCP and mDNS frames")
    parser.add_argument("--interface", required=True, help="the Pi's bench LAN interface, for example wlan0")
    parser.add_argument("--board", action="append", required=True, metavar="NAME=MAC",
                        help="a documented bench board to report; repeat for more")
    parser.add_argument("--seconds", type=float, required=True, help="exit after this long (at most 900)")
    args = parser.parse_args(argv)
    try:
        boards = {}
        for value in args.board:
            name, separator, mac = value.partition("=")
            if not separator or not name or name in boards or mac_bytes(mac) in boards.values():
                raise ValueError("Name each bench board once")
            boards[name] = mac_bytes(mac)
        if not 0 < args.seconds <= MAX_SECONDS:
            raise ValueError("Watch for a bounded time")
    except ValueError as error:
        parser.error(str(error))
    links = []
    try:
        for protocol in (ETH_P_ARP, ETH_P_IP):
            links.append(socket.socket(socket.AF_PACKET, socket.SOCK_RAW, 0))  # Hears nothing until bound.
            links[-1].bind((args.interface, protocol))
        emit = lambda record: print(json.dumps(record, separators=(",", ":")), flush=True)
        emit({"listening": True})
        watch(*links, boards, time.monotonic_ns() + int(args.seconds * 1_000_000_000), emit, stdin=sys.stdin)
        return 0
    except (OSError, ValueError) as error:
        print("LAN watch: " + str(error), file=sys.stderr)
        return 1
    finally:
        for link in links:
            link.close()


if __name__ == "__main__":
    raise SystemExit(main())
