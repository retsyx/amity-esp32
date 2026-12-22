"""Take the main away from its members, and prove they look for it and return.

An added Amity remembers its main's address. When the main no longer answers
there, the member must search for it with multicast DNS: that is how it finds a
main whose router gave it another address. ``MainAbsence`` keeps the main off
the network until the running member does so. It only listens to the LAN.
"""

import json
from pathlib import Path
import queue
import socket
import subprocess
import sys
import threading
import time
from functools import partial
from urllib.parse import urlsplit
from urllib.request import Request

from .dut import AmityHTTPError, _positive_seconds
from .firmware import _READ_ERRORS, _peers, _retryable, saved_configuration
from .http_transport import AddressConnection, HTTPSOpener
from .membership import _identifier
from .trace import event


LAN_HELPER = Path(__file__).resolve().with_name("lan_watch.py")
# A restarted main needs about seven seconds to join Wi-Fi again.
RESTART_SECONDS = 4
# After the main's return, its own mDNS announcements reach the Pi at once.
ANNOUNCE_SECONDS = 15
# A failed scenario waits this long for its member before removing it.
RETURN_SECONDS = 60


class BenchNetworkError(RuntimeError):
    """The bench network could not stage or confirm the change; not an Amity failure."""


def neighbour(address, table="/proc/net/arp"):
    """Return the interface and MAC address through which this Pi reaches a LAN host."""
    for line in Path(table).read_text(encoding="ascii").splitlines()[1:]:
        fields = line.split()
        if len(fields) == 6 and fields[0] == address and int(fields[2], 16) & 2:
            return fields[5], fields[3].upper()
    raise BenchNetworkError("The Pi has no direct network path to the main")


class LanWatch:
    """Run the LAN helper while in scope and keep the boards' frames."""

    def __init__(self, interface, boards, *, seconds=600, python=None, popen=subprocess.Popen):
        python = Path(sys.executable).with_name("python-hci") if python is None else python
        self._command = [str(python), "-I", str(LAN_HELPER), "--interface", interface, "--seconds", str(seconds)]
        for name, mac in boards.items():
            self._command += ["--board", f"{name}={mac}"]
        self._popen, self._process, self._reader = popen, None, None
        self._lines = queue.Queue()
        self._frames = []

    def __enter__(self):
        # The helper exits with its input: a killed harness cannot leave it running.
        self._process = self._popen(self._command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        try:
            self._reader = threading.Thread(target=self._read, name="lan-watch", daemon=True)
            self._reader.start()
            try:
                started = self._lines.get(timeout=5)
            except queue.Empty:
                started = None
            if not isinstance(started, dict) or started.get("listening") is not True:
                raise BenchNetworkError("The LAN helper did not start; rerun harness setup")
        except BaseException:
            self.close()
            raise
        return self

    def _read(self):
        for line in self._process.stdout:
            try:
                self._lines.put(json.loads(line))
            except ValueError:
                self._lines.put(None)
        self._lines.put(None)

    def frames(self):
        """Return every frame reported so far, oldest first."""
        while True:
            try:
                record = self._lines.get_nowait()
            except queue.Empty:
                return tuple(self._frames)
            if record is None:
                if self._process is not None:
                    raise BenchNetworkError("The LAN helper stopped during the test")
            else:
                self._frames.append(record)

    def close(self):
        process, self._process = self._process, None
        if process is None:
            return
        try:
            process.stdin.close()
            process.wait(timeout=3)
        except (OSError, subprocess.TimeoutExpired):
            process.kill()
            process.wait(timeout=3)
        finally:
            self._reader.join(3)
            process.stdout.close()

    def __exit__(self, *args):
        self.close()
        return False


class MainAbsence:
    """Own one member's reboots and its main's absence from the network.

    Each requested reboot moves only this fixture's boot proofs, after the
    main's UI reports the saved configuration unchanged and a fresh scan finds
    the equipment. Commands on the member's wires stay the scenario's evidence:
    the UI only tells when to ask for them.
    """

    _kind = "main_absence"
    _cleanup_priority = -1
    _cleanup_retryable = True

    def __init__(self, member, activity, *, timeout=None):
        self.member, self.activity, self.main = member, activity, member.main
        self.bed, self.session = self.main._testbed, member.session
        bed = self.bed
        if (bed is None or not bed._entered or bed._closed or activity.dut is not self.main
                or activity.session is not self.session or not activity._created or activity._closed
                or not member._created or member._closed
                or bed._member_proofs.get(member.device_id) is not member or set(bed._member_proofs) != {member.device_id}
                or any(component.dut is not member.candidate for component in bed.components)):
            raise ValueError("A main's absence needs one verified member that owns all of this TestBed's equipment")
        self.timeout = self.main._runtime.timeout if timeout is None else timeout
        _positive_seconds(self.timeout, "Main absence timeout")
        self.ready_ns = self._watch = None
        self._pending, self._away, self._closed = set(), False, False
        self.report = {"kind": self._kind, "owner_ids": [self.main.identity.device_id, member.device_id],
                       "activity_ids": [activity.activity_id], "started_monotonic_ns": time.monotonic_ns(),
                       "wires": sorted({component.gpio for component in bed.components}), "checks": []}
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self.report)
        member.reset_if_offline()
        bed.add_cleanup(self.close)
        deadline = time.monotonic() + self.timeout
        self.configuration = saved_configuration(self._get("/api/config", deadline))

    def _note(self, kind, **fields):
        self.report["checks"].append({"kind": kind, "monotonic_ns": time.monotonic_ns(), **fields})
        event(self._kind + "." + kind, dut=self.main.name, member=self.member.candidate.name, **fields)

    def _fail(self, error, reason, message, **fields):
        self._note("failed", reason=reason, message=message, **fields)
        raise error(message)

    @staticmethod
    def _remaining(deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("Main absence deadline expired")
        return remaining

    def _get(self, path, deadline):
        """Read the main's UI, reauthenticating across its restart."""
        while True:
            try:
                self.main.authenticate()
                return self.main.request(path, timeout=min(15, self._remaining(deadline)))
            except _READ_ERRORS as error:
                if isinstance(error, AmityHTTPError) and error.status == 401:
                    self.main._token = None
                elif not _retryable(error):
                    raise
            time.sleep(min(.25, self._remaining(deadline)))

    def _system(self, deadline):
        """Read the main's identity and roster; None until its new boot is ready."""
        self.session.assert_healthy()
        system = self._get("/api/system", deadline)
        membership = system.get("membership", {})
        if (system.get("ready") is not True or system.get("configuration_pending") is not False
                or membership.get("authority_ready") is not True or system.get("mode") != "coordinator"):
            return None
        if (system.get("octopus_id") != self.main.identity.device_id or system.get("consortium_id") != self.member.group
                or set(_peers(system)) != {self.member.device_id}):
            raise AssertionError("A reboot changed the main's identity or its added Amity devices")
        return system

    def _peer(self, system):
        return _peers(system)[self.member.device_id]

    def _adopt_main(self, system):
        boot = system["boot_id"]
        self.member.boot = self.activity.boot = boot
        self.member._initial_system["boot_id"] = boot
        self._pending.discard(self.main)

    def _adopt_member(self, peer):
        self.member.member_boot = peer["boot_id"]
        self._pending.discard(self.member.candidate)

    def _refresh(self, deadline):
        """Rediscover the equipment physically, on the present owner boots."""
        if saved_configuration(self._get("/api/config", deadline)) != self.configuration:
            raise AssertionError("A reboot changed the saved equipment or activities")
        scan = self.main.scan_hdmi(timeout=self._remaining(deadline))
        scan.assert_contains(*self.bed.components)
        scan.assert_contains_only(*self.bed.components)
        # The activity compares each new scan with its own owner boot proof.
        self.activity.scan = scan
        self.activity.refresh_scan(scan)

    def _answering_address(self):
        """Return where the main's present boot answers, by this Pi's own name lookup."""
        address = next((address for address in self._named_addresses()
                        if (self._ready_at(address) or {}).get("boot_id") == self.member.boot), None)
        if address is None:
            self._fail(BenchNetworkError, "main_name", "The main does not answer at the address its name gives this Pi")
        interface, mac = neighbour(address)
        if mac != self.main.identity.mac.upper():
            self._fail(BenchNetworkError, "main_mac", "The main's Wi-Fi address is not its MAC in TEST-HARNESS.md")
        return address, interface

    def _listen(self, interface):
        """Hear both boards from now on."""
        boards = {dut.name: dut.identity.mac for dut in (self.main, self.member.candidate)}
        self._watch = LanWatch(interface, boards)
        self._watch.__enter__()

    def _heard(self, dut, since, **fields):
        """Return one board's frames since a time, matching the given fields."""
        return [frame for frame in self._watch.frames()
                if frame["board"] == dut.name and frame["monotonic_ns"] >= since
                and all(frame.get(name) == value for name, value in fields.items())]

    def reboot_member(self, *, within):
        """USB-reboot the member; require its fresh boot back within a bound."""
        deadline = time.monotonic() + self.timeout
        candidate, old_boot = self.member.candidate, self.member.member_boot
        if self._watch is None:
            self._listen(self._answering_address()[1])
        started = time.monotonic_ns()
        self._pending.add(candidate)
        self._note("member_reboot", member_boot=old_boot)
        candidate.usb_reboot()
        limit = time.monotonic() + within
        while True:
            system = self._system(deadline)
            peer = {} if system is None else self._peer(system)
            if _identifier(peer.get("boot_id")) and peer["boot_id"] != old_boot and peer.get("ready") is True:
                break
            if time.monotonic() >= limit:
                self._fail(AssertionError, "member_reboot", "The rebooted member did not reconnect to its main")
            time.sleep(.25)
        self._adopt_member(peer)
        self._note("member_rebooted", member_boot=peer["boot_id"],
                   elapsed_ms=(time.monotonic_ns() - started) // 1_000_000)
        self._refresh(deadline)
        return started

    def _ready_at(self, address):
        """Return this exact board's readiness at one address, else None."""
        opener = HTTPSOpener(self.main.url, self.main._ssl_context, dut=self.main.name,
                             connection_factory=partial(AddressConnection, address=address))
        try:
            with opener.open(Request(self.main.url + "/api/ready", headers={"Accept": "application/json"}),
                             timeout=2) as response:
                ready = json.load(response)
        except (*_READ_ERRORS, ValueError):
            return None
        finally:
            opener.close()
        return ready if isinstance(ready, dict) and ready.get("device_id") == self.main.identity.device_id else None

    def _rebooted_at(self, address, old_boot):
        boot = (self._ready_at(address) or {}).get("boot_id")
        return _identifier(boot) and boot != old_boot

    def _named_addresses(self):
        """Return the main's IPv4 addresses as this Pi's own name service has them."""
        parsed = urlsplit(self.main.url)
        try:
            return sorted({row[4][0] for row in socket.getaddrinfo(parsed.hostname, parsed.port or 443,
                                                                   socket.AF_INET, socket.SOCK_STREAM)})
        except socket.gaierror:
            return []

    def require_search(self, *, within):
        """Restart the main until its running member searches the LAN for it.

        The main never gets as far as joining Wi-Fi. On return it is ready
        again, at an address the member may still have saved.
        """
        deadline = time.monotonic() + self.timeout
        candidate, old_boot = self.member.candidate, self.member.boot
        # Its boot's DHCP broadcasts prove that this Pi hears the member. Some
        # access points filter its ARP announcements.
        audible = bool(self._heard(candidate, 0))
        started, restarts, searches = time.monotonic_ns(), 0, []
        limit = time.monotonic() + within
        self._pending.add(self.main)
        self._away = True
        self._note("main_absent", main_boot=old_boot)
        while not searches and time.monotonic() < limit:
            self.main.usb_reboot()
            restarts += 1
            again = min(limit, time.monotonic() + RESTART_SECONDS)
            while not searches and time.monotonic() < again:
                time.sleep(.1)
                searches = self._heard(candidate, started, kind="mdns", searches=True)
        released = time.monotonic_ns()
        fields = {"within_seconds": within, "main_restarts": restarts}
        while (system := self._system(deadline)) is None or system["boot_id"] == old_boot:
            time.sleep(.25)
        self._adopt_main(system)
        self.ready_ns = time.monotonic_ns()
        self._note("main_returned", main_boot=system["boot_id"], elapsed_ms=(self.ready_ns - released) // 1_000_000)
        if searches:
            self._note("member_searched", elapsed_ms=(searches[0]["monotonic_ns"] - started) // 1_000_000, **fields)
            return self
        # Silence counts only if this Pi hears that member, and hears multicast
        # DNS across the same Wi-Fi network.
        limit = time.monotonic() + ANNOUNCE_SECONDS
        while not (announced := bool(self._heard(self.main, released, kind="mdns"))) and time.monotonic() < limit:
            time.sleep(.1)
        fields.update(member_audible=audible, main_announced=announced)
        if not audible or not announced:
            self._fail(BenchNetworkError, "lan_not_heard",
                       "This Pi does not hear the boards' broadcasts, so this run cannot judge the member: check "
                       "which Wi-Fi access point it uses", **fields)
        self._fail(AssertionError, "member_never_searched",
                   "The member lost its main and never searched the network for it, so it cannot find a main "
                   "whose address has changed", **fields)

    def assert_member_returned(self, *, within):
        """Require the running member to serve the returned main within a bound."""
        deadline = time.monotonic() + self.timeout
        limit = self.ready_ns / 1e9 + within
        while True:
            self._watch_return()
            system = self._system(deadline)
            peer = {} if system is None else self._peer(system)
            boot = peer.get("boot_id")
            if _identifier(boot) and boot != self.member.member_boot:
                raise AssertionError("The member restarted while only the main rebooted")
            if peer.get("ready") is True and _identifier(boot):
                break
            if time.monotonic() >= limit:
                self._lost(within)
            time.sleep(.25)
        self._away = False
        self._note("member_returned", elapsed_ms=(time.monotonic_ns() - self.ready_ns) // 1_000_000,
                   **self._return_fields())
        self._refresh(deadline)
        return self

    def _watch_return(self):
        """Gather other evidence while the member is awaited."""

    def _return_fields(self):
        return {}

    def _lost(self, within):
        self._fail(AssertionError, "member_not_back", "The member did not reconnect to its returned main",
                   within_seconds=within)

    def _find_main(self, deadline):
        """Before cleanup, reach a main whose requested restart was interrupted."""

    def _settle(self):
        """After a failed or interrupted step, wait for both boards and adopt their boots."""
        deadline = time.monotonic() + self.timeout
        self._find_main(deadline)
        main_pending = self.main in self._pending
        while (system := self._system(deadline)) is None or main_pending and system["boot_id"] == self.member.boot:
            time.sleep(min(.25, self._remaining(deadline)))
        if main_pending:
            self._adopt_main(system)
        # A member that never returns has no boot; its removal resets it.
        limit = min(deadline, time.monotonic() + RETURN_SECONDS)
        rebooted = self.member.candidate in self._pending
        while True:
            peer = self._peer(system)
            boot = peer.get("boot_id")
            if _identifier(boot) and (not rebooted or boot != self.member.member_boot):
                if rebooted:
                    self._adopt_member(peer)
                return
            if time.monotonic() >= limit:
                return
            time.sleep(.25)
            system = self._system(deadline) or system

    def _leave(self):
        """Check what later scenarios rely on, once the boards are back."""

    def close(self):
        """Stop the helper first, then leave the fixtures ready for cleanup."""
        if self._closed:
            return
        try:
            if self._watch is not None:
                self._watch.close()
        finally:
            if self._pending or self._away:
                self._settle()
        self._leave()
        self._closed = True

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, traceback):
        if self._watch is not None:
            self._watch.close()
        if exc_type is None:
            self.close()
        return False
