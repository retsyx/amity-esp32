"""Pi-only root helper: the kernel forgets one bonded peer's key until this ends.

A device that imitates a paired remote has the remote's address but not its
key. BlueZ cannot give one adapter's address to another device, so the keyboard
worker imitates its own keyboard: while this helper runs, the controller answers
the peer's request for the key with "key missing". BlueZ keeps the bond, and
the kernel gets the key back when standard input closes, unless the peer has
paired again meanwhile. Keys never leave this process.
"""

import argparse
import ctypes
import json
import os
from pathlib import Path
import re
import select
import signal
import socket
import struct
import sys
import time


KEYS = "/sys/kernel/debug/bluetooth/{}/long_term_keys"
HCI_DEV_NONE, HCI_CHANNEL_CONTROL = 0xFFFF, 3
LOAD_LONG_TERM_KEYS = 0x0013
COMMAND_COMPLETE, COMMAND_STATUS = 0x0001, 0x0002
# The kernel's own key types: legacy keys for either role, and the Secure
# Connections key both roles share. A debug key is never loaded back.
LTK_CENTRAL, LTK_PERIPHERAL, LTK_SECURE = 1, 2, 3
_LINE = re.compile(r"(?P<address>[0-9a-f]{2}(?::[0-9a-f]{2}){5}) \(type (?P<kind>[01])\) (?P<authenticated>[01]) "
                   r"0x(?P<type>[0-9a-f]{2}) (?P<size>\d+) (?P<ediv>[0-9a-f]{4}) (?P<rand>[0-9a-f]{16}) "
                   r"(?P<value>[0-9a-f]{32})", re.I)


def parse_keys(text):
    keys = []
    for line in text.splitlines():
        match = _LINE.fullmatch(line.strip())
        if match is None or int(match["type"], 16) not in (LTK_CENTRAL, LTK_PERIPHERAL, LTK_SECURE):
            raise ValueError("The kernel listed a Bluetooth key this helper cannot restore")
        keys.append(match.groupdict())
    return keys


def load_command(index, keys):
    """The management command that replaces an adapter's long-term keys."""
    params = struct.pack("<H", len(keys))
    for key in keys:
        kind = int(key["type"], 16)
        params += (bytes(reversed(bytes.fromhex(key["address"].replace(":", "")))) + bytes([
                       int(key["kind"]) + 1,  # LE public or random
                       int(key["authenticated"]) + (2 if kind == LTK_SECURE else 0),
                       int(kind == LTK_CENTRAL), int(key["size"])])
                   + struct.pack("<HQ", int(key["ediv"], 16), int(key["rand"], 16)) + bytes.fromhex(key["value"]))
    return struct.pack("<HHH", LOAD_LONG_TERM_KEYS, index, len(params)) + params


class Management:
    """The kernel's Bluetooth management channel, which bluetoothd also uses."""

    def __init__(self):
        self.socket = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI)
        # Before Python 3.14, bind() cannot select an HCI channel.
        address = struct.pack("<HHH", socket.AF_BLUETOOTH, HCI_DEV_NONE, HCI_CHANNEL_CONTROL)
        library = ctypes.CDLL(None, use_errno=True)
        if library.bind(self.socket.fileno(), address, len(address)):
            code = ctypes.get_errno()
            self.socket.close()
            raise OSError(code, os.strerror(code))

    def load(self, index, keys):
        self.socket.send(load_command(index, keys))
        deadline = time.monotonic() + 5
        while select.select([self.socket], [], [], max(0, deadline - time.monotonic()))[0]:
            reply = self.socket.recv(4096)
            if len(reply) < 9:
                continue
            code, adapter, _, command, status = struct.unpack_from("<HHHHB", reply)
            if (code in (COMMAND_COMPLETE, COMMAND_STATUS) and adapter == index
                    and command == LOAD_LONG_TERM_KEYS):
                if status:
                    raise RuntimeError("The kernel refused the Bluetooth keys (status " + str(status) + ")")
                return
        raise TimeoutError("The kernel did not confirm the Bluetooth keys")

    def close(self):
        self.socket.close()


def withhold(index, peer, read, load, wait, emit):
    """Load every key but the peer's, wait, then load the peer's again."""
    keys = parse_keys(read())
    withheld = [key for key in keys if key["address"].upper() == peer.upper()]
    if not withheld:
        raise RuntimeError("The adapter has no key for this peer")
    try:
        load(index, [key for key in keys if key not in withheld])
        emit({"withheld": True})
        wait()
    finally:
        # Another pairing with the peer replaced the withheld key for good.
        current = parse_keys(read())
        replaced = any(key["address"].upper() == peer.upper() for key in current)
        if not replaced:
            load(index, current + withheld)
        emit({"restored": not replaced})


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adapter", required=True, help="BlueZ adapter, for example hci0")
    parser.add_argument("--peer", required=True, help="the bonded peer's address, for example AA:BB:CC:DD:EE:FF")
    args = parser.parse_args(argv)
    adapter = re.fullmatch(r"hci([0-9]+)", args.adapter)
    if adapter is None or re.fullmatch(r"[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}", args.peer) is None:
        parser.error("Choose an hci adapter and a peer address")
    # Only the end of standard input ends this early, so the key always returns.
    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, signal.SIG_IGN)

    def emit(record):
        try:
            print(json.dumps(record, separators=(",", ":")), flush=True)
        except BrokenPipeError:
            pass  # The worker is gone; still give the key back.

    management = Management()
    try:
        withhold(int(adapter[1]), args.peer, Path(KEYS.format(args.adapter)).read_text, management.load,
                 sys.stdin.read, emit)
    finally:
        management.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
