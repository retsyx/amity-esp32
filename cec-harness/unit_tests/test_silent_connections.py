"""The scenario of silent connections against simulated mains."""

import io
import json
import socket
import time
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from functional_tests import silent_connections as scenario
from virtual_time import use_virtual_time

DEVICE = "0123456789ab"
REQUEST_SECONDS, SETUP_SECONDS = .1, .6
READY = json.dumps({"device_id": DEVICE}).encode()


class Main:
    """Answers one request at a time, after any silent connection it waits for."""

    def __init__(self, *, waits_for_silent=0, closes_silent_after=None):
        self.waits, self.closes_after = waits_for_silent, closes_silent_after
        self.busy_until = 0
        self.connections = []

    def dial(self, address, timeout):
        assert address == ("192.168.7.31", 443) and timeout == 15
        connection = SilentSocket(self)
        self.connections.append(connection)
        self.busy_until = max(time.monotonic(), self.busy_until) + self.waits
        return connection

    def serve(self, seconds):
        time.sleep(max(0, self.busy_until - time.monotonic()) + seconds)


class SilentSocket:
    def __init__(self, main):
        self.main, self.opened, self.closed = main, time.monotonic(), False

    def close(self):
        self.closed = True

    def sendall(self, data):
        assert data.startswith(b"GET /api/ready HTTP/1.1\r\nHost: amity.local\r\n")

    def makefile(self, mode, *_):
        return io.BytesIO(b"HTTP/1.1 200 OK\r\nContent-Length: " + str(len(READY)).encode() + b"\r\n\r\n" + READY)


class Context:
    def __init__(self, main):
        self.main, self.names = main, []

    def wrap_socket(self, connection, server_hostname):
        self.names.append(server_hostname)
        if self.main.closes_after is not None and time.monotonic() - connection.opened > self.main.closes_after:
            raise ConnectionResetError("closed")
        return connection


class SilentConnectionsTest(unittest.TestCase):
    def setUp(self):
        use_virtual_time(self)

    def run_with(self, main):
        openers = []

        class Opener:
            def __init__(self, url, context, *, dut, connection_factory):
                assert (url, dut) == ("https://amity.local", "amity-dut")
                assert connection_factory.keywords == {"address": "192.168.7.31"}
                self.connected = self.closed = False
                openers.append(self)

            def open(self, request, timeout):
                assert request.full_url == "https://amity.local/api/ready"
                main.serve(REQUEST_SECONDS + (0 if self.connected else SETUP_SECONDS))
                self.connected = True
                return io.BytesIO(READY)

            def close(self):
                self.closed = True

        context = Context(main)
        dut = SimpleNamespace(name="amity-dut", url="https://amity.local", _ssl_context=context,
                              identity=SimpleNamespace(device_id=DEVICE))
        found = [(socket.AF_INET, socket.SOCK_STREAM, 6, "", ("192.168.7.31", 443))]
        try:
            with patch.object(scenario, "DUT", return_value=dut), patch.object(scenario, "HTTPSOpener", Opener), \
                    patch.object(scenario.socket, "getaddrinfo", return_value=found), \
                    patch.object(scenario.socket, "create_connection", main.dial):
                scenario.test_silent_connections()
        finally:
            self.assertTrue(all(opener.closed for opener in openers))
            self.assertTrue(all(connection.closed for connection in main.connections))
        return context

    def test_passes_when_silent_connections_cost_nothing(self):
        main = Main()
        context = self.run_with(main)
        self.assertEqual(len(main.connections), scenario.SILENT_CONNECTIONS)
        self.assertEqual(context.names, ["amity.local"])

    def test_fails_when_the_main_waits_for_a_silent_connection(self):
        main = Main(waits_for_silent=5)
        with self.assertRaisesRegex(AssertionError, r"After silent connection 1, a request on the open page took "
                                                    r"4\.8 seconds instead of 0\.1"):
            self.run_with(main)
        self.assertEqual(len(main.connections), 1)

    def test_fails_when_the_spare_connection_is_not_kept(self):
        with self.assertRaisesRegex(AssertionError, "did not serve a connection that was silent"):
            self.run_with(Main(closes_silent_after=5))


if __name__ == "__main__":
    unittest.main()
