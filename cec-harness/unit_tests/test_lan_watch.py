"""The LAN helper reports named boards only, and never sends."""

from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import lan_watch
from amity_harness.lan_watch import mac_bytes, watch

MAIN, MEMBER = mac_bytes("68:EE:8F:50:2B:44"), mac_bytes("44:B1:76:AE:C5:E0")
OTHER, PI = mac_bytes("02:00:00:00:00:09"), mac_bytes("88:A2:9E:00:00:01")
OLD, NEW, NONE = bytes((192, 168, 7, 20)), bytes((192, 168, 7, 31)), bytes(4)


def request(source=MAIN, sender=NONE, target=OLD, *, claimed=None, operation=1, destination=b"\xff" * 6):
    return (destination + source + b"\x08\x06" + bytes.fromhex("000108000604") + struct.pack("!H", operation)
            + (source if claimed is None else claimed) + sender + bytes(6) + target)


SEARCH = b"\x0c_amity-group\x04_tcp\x05local\x00\x00\x0c\x00\x01"


def multicast(source=MEMBER, question=SEARCH, *, flags=0, questions=1, port=5353, group=(224, 0, 0, 251), protocol=17,
              options=b""):
    """One Ethernet/IPv4/UDP frame with a DNS message, as a board sends it."""
    message = struct.pack("!6H", 0, flags, questions, 0, 0, 0) + question
    udp = struct.pack("!4H", 5353, port, 8 + len(message), 0) + message
    header = bytes((0x40 | 5 + len(options) // 4, 0)) + struct.pack("!3HBBH", 20 + len(options) + len(udp), 0, 0, 1,
                                                                  protocol, 0) + NEW + bytes(group) + options
    return b"\x01\x00\x5e\x00\x00\xfb" + source + b"\x08\x00" + header + udp


class Link:
    def __init__(self, packets):
        self.packets, self.sent = list(packets), []

    def recv(self, size):
        return self.packets.pop(0)

    def send(self, frame):
        self.sent.append(frame)


class Clock:
    def __init__(self):
        self.now = 1_000

    def __call__(self):
        return self.now


class LanWatchTests(unittest.TestCase):
    def run_watch(self, packets, *, multicasts=(), seconds=1):
        link, ip, records, clock = Link(packets), Link(multicasts), [], Clock()

        def ready(sources, *rest):
            if not link.packets and not ip.packets:
                clock.now += seconds * 1_000_000_000  # The limit passes once every packet has been read.
            return [source for source in (link, ip) if source.packets], [], []

        with patch.object(lan_watch.select, "select", side_effect=ready):
            watch(link, ip, {"main": MAIN, "member": MEMBER}, clock.now + seconds * 1_000_000_000, lambda record: records.append(json.loads(json.dumps(record))),
                  clock=clock)
        self.assertEqual(ip.sent, [])
        return link.sent, records

    def test_reports_arp_requests_of_named_boards_only(self):
        sent, records = self.run_watch([request(), request(OTHER), request(MEMBER, NEW, OLD)])
        self.assertEqual(sent, [])
        self.assertEqual([(row["board"], row["sender"], row["target"]) for row in records],
                         [("main", "0.0.0.0", "192.168.7.20"),
                          ("member", "192.168.7.31", "192.168.7.20")])

    def test_mdns_frames_are_reported_for_named_boards_and_searches_are_told_apart(self):
        other = b"\x06_https\x04_tcp\x05local\x00\x00\x0c\x00\x01"
        for name, packet, searches in (
                ("a search", multicast(), True), ("a search with IP options", multicast(options=b"\x94\x04\0\0"), True),
                ("a search in capitals", multicast(question=SEARCH.upper()), True),
                ("an answer", multicast(flags=0x8400), False), ("another service", multicast(question=other), False),
                ("another record type", multicast(question=SEARCH[:-3] + b"\x01\x00\x01"), False),
                ("no question", multicast(questions=0), False)):
            with self.subTest(name):
                sent, records = self.run_watch([], multicasts=[packet])
                self.assertEqual(sent, [])
                self.assertEqual([(row["kind"], row["board"], row["searches"]) for row in records],
                                 [("mdns", "member", searches)])
        broadcast = {"port": 67, "group": (255,) * 4}
        self.assertEqual([(row["kind"], row["board"]) for row in self.run_watch([], multicasts=[
            multicast(**broadcast), multicast(OTHER, **broadcast), multicast(port=67)])[1]], [("dhcp", "member")])
        for name, packet in (("another device", multicast(OTHER)), ("another port", multicast(port=1900)),
                             ("another group", multicast(group=(239, 255, 255, 250))),
                             ("TCP", multicast(protocol=6)), ("a truncated frame", multicast()[:50])):
            with self.subTest(name):
                self.assertEqual(self.run_watch([], multicasts=[packet]), ([], []))

    def test_it_exits_when_the_harness_closes_its_input(self):
        link, stdin, clock = Link([request()]), object(), Clock()
        with patch.object(lan_watch.select, "select", return_value=([stdin, link], [], [])):
            watch(link, Link([]), {"main": MAIN}, clock.now + 10 ** 12, self.fail, stdin=stdin,
                  clock=clock)
        self.assertEqual(link.sent, [])

    def test_command_line_refuses_unbounded_or_unnamed_use(self):
        base = ["--interface", "wlan0", "--seconds", "60", "--board", "main=68:EE:8F:50:2B:44"]
        for extra in (["--board", "main=44:B1:76:AE:C5:E0"], ["--board", "other=68:EE:8F:50:2B:44"],
                      ["--board", "all=FF:FF:FF:FF:FF:FF"], ["--seconds", "901"]):
            with self.subTest(extra=extra), patch.object(lan_watch.socket, "socket") as opened, \
                    redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                lan_watch.main([*base, *extra])
            opened.assert_not_called()

    def test_command_line_binds_the_interface_and_reports_before_watching(self):
        class Socket(Link):
            def __init__(self, family, kind, protocol):
                super().__init__([])
                self.protocol, self.bound, self.closed = protocol, None, None
                links.append(self)

            def bind(self, address):
                self.bound = address

            def close(self):
                self.closed = True

        links, output = [], io.StringIO()
        with patch.object(lan_watch.socket, "socket", Socket), \
                patch.object(lan_watch.socket, "AF_PACKET", 17, create=True), \
                patch.object(lan_watch, "watch") as watching, redirect_stdout(output):
            self.assertEqual(lan_watch.main(["--interface", "wlan0", "--seconds", "60", "--board",
                                             "main=68:EE:8F:50:2B:44"]), 0)
        # An unbound packet socket with a protocol would hear every interface.
        self.assertEqual([(link.protocol, link.bound, link.closed) for link in links],
                         [(0, ("wlan0", 0x0806), True), (0, ("wlan0", 0x0800), True)])
        self.assertEqual(json.loads(output.getvalue()), {"listening": True})
        self.assertEqual(watching.call_args.args[2], {"main": MAIN})


if __name__ == "__main__":
    unittest.main()
