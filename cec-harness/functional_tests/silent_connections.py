"""The main's pages keep answering while connections that send nothing are open."""

from contextlib import closing
from functools import partial
import http.client
import json
import socket
import statistics
import time
from urllib.parse import urlsplit
from urllib.request import Request

from amity_harness import DUT
from amity_harness.http_transport import AddressConnection, HTTPSOpener
from amity_harness.trace import event

READY = "/api/ready"
# Ordinary requests of each kind, measured before the first silent connection.
NORMAL_REQUESTS = 5
# More than the main has places for connections.
SILENT_CONNECTIONS = 12
# Enough for the main to accept a connection that is already established.
ACCEPT_SECONDS = .3
# A main that waited for a silent connection would do so for five seconds. The
# radio alone can delay a request by less than this.
EXTRA_SECONDS = 2
# A browser's spare connection may stay unused for longer than those five seconds.
SPARE_SECONDS = 6


def _check(dut, ready):
    if ready.get("device_id") != dut.identity.device_id:
        raise AssertionError("The HTTPS response is not from this DUT's administration UI")


class _Pages:
    """Time one request on the page's own connection, or on a new one as another browser would send."""

    def __init__(self, dut, address):
        self.dut = dut
        self._opener = partial(HTTPSOpener, dut.url, dut._ssl_context, dut=dut.name,
                               connection_factory=partial(AddressConnection, address=address))
        self._page = self._opener()

    def _seconds(self, opener):
        started = time.monotonic()
        with opener.open(Request(self.dut.url + READY, headers={"Accept": "application/json"}), timeout=15) as response:
            _check(self.dut, json.load(response))
        return time.monotonic() - started

    def open_page(self):
        return self._seconds(self._page)

    def new_connection(self):
        with closing(self._opener()) as opener:
            return self._seconds(opener)

    def close(self):
        self._page.close()


def _use_spare(dut, spare, host, port):
    """Send the first request on a connection that has been silent so far."""
    connection = http.client.HTTPSConnection(host, port, timeout=15, context=dut._ssl_context)
    try:
        connection.sock = dut._ssl_context.wrap_socket(spare, server_hostname=host)
        connection.request("GET", READY, headers={"Accept": "application/json"})
        _check(dut, json.load(connection.getresponse()))
    except (OSError, http.client.HTTPException) as error:
        raise AssertionError("The main did not serve a connection that was silent for more than "
                             + str(SPARE_SECONDS) + " seconds before its first request") from error
    finally:
        connection.close()


def test_silent_connections():
    dut = DUT("amity-dut")
    origin = urlsplit(dut.url)
    host, port = origin.hostname, origin.port or 443
    # Looking up the name each time would be part of what is measured.
    address = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
    silent = []
    with closing(_Pages(dut, address)) as pages:
        requests = {"open page": pages.open_page, "new connection": pages.new_connection}
        pages.open_page()  # Its connection is set up once, before the measurements.
        normal = {kind: statistics.median(request() for _ in range(NORMAL_REQUESTS))
                  for kind, request in requests.items()}
        event("silent_connections.normal", dut=dut.name,
              **{kind.replace(" ", "_") + "_s": round(seconds, 3) for kind, seconds in normal.items()})
        slowest = dict.fromkeys(requests, 0)
        try:
            for count in range(1, SILENT_CONNECTIONS + 1):
                silent.append(socket.create_connection((address, port), timeout=15))
                time.sleep(ACCEPT_SECONDS)
                for kind, request in requests.items():
                    seconds = request()
                    event("silent_connections.request", dut=dut.name, silent=count, kind=kind, seconds=round(seconds, 3))
                    slowest[kind] = max(slowest[kind], seconds)
                    if seconds > normal[kind] + EXTRA_SECONDS:
                        raise AssertionError(f"After silent connection {count}, a request on the {kind} took "
                                             f"{seconds:.1f} seconds instead of {normal[kind]:.1f}")
            time.sleep(SPARE_SECONDS)
            _use_spare(dut, silent[-1], host, port)
        finally:
            for connection in silent:
                connection.close()
    event("silent_connections.verified", dut=dut.name, silent=len(silent),
          **{kind.replace(" ", "_") + "_slowest_s": round(seconds, 3) for kind, seconds in slowest.items()})
