"""What the admin page tells its user about each paired remote, read in a real browser."""

import re
import shutil
import ssl
import time

from .trace import event


# The page polls the main every few seconds.
PAGE_SECONDS = 20
PAIRING_LOST = re.compile(r"\bpairing\b[^.]*\blost\b|\blost\b[^.]*\bpairing\b", re.I)


class RemotesPage:
    """The admin page's Remotes tab and the remotes' connection state in its Diagnostics."""

    def __init__(self, main, *, playwright=None):
        self.main, self._start = main, playwright
        self._playwright = self._browser = self.page = None
        self._record = {"kind": "remotes_page", "device_id": main.identity.device_id, "checks": []}
        bed = main._testbed
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(self._record)

    def __enter__(self):
        start = self._start
        if start is None:
            from playwright.sync_api import sync_playwright as start
        milliseconds = self.main._runtime.timeout * 1000
        password = self.main._read_password(self.main._runtime.credentials_for(self.main.name))
        try:
            self._playwright = start().start()
            executable = shutil.which("chromium") or shutil.which("chromium-browser")
            self._browser = self._playwright.chromium.launch(
                headless=True, **({"executable_path": executable} if executable else {}))
            context = self._browser.new_context(
                ignore_https_errors=self.main._ssl_context.verify_mode == ssl.CERT_NONE)
            self.page = context.new_page()
            self.page.set_default_timeout(milliseconds)
            self.page.goto(self.main.url, wait_until="domcontentloaded")
            self.page.get_by_label("Password", exact=True).fill(password)
            self.page.locator("#loginForm").get_by_role("button", name="Log in", exact=True).click()
            self.page.locator("#admin").wait_for(state="visible")
        except BaseException:
            self._close()
            raise
        finally:
            password = None
        return self

    def _close(self):
        browser, self._browser = self._browser, None
        playwright, self._playwright = self._playwright, None
        self.page = None
        try:
            if browser is not None:
                browser.close()
        finally:
            if playwright is not None:
                playwright.stop()

    def __exit__(self, exc_type, exc, traceback):
        self._close()
        return False

    def _tab(self, name, content):
        self.page.get_by_role("button", name=name, exact=True).click()
        self.page.locator(content).wait_for(state="visible")

    def statements(self):
        """Each listed remote's visible text, by address: its row and its Diagnostics entry."""
        self._tab("Remotes", "#remotes")
        rows = self.page.locator("#remoteList > li").evaluate_all(
            "rows => rows.map(row => [row.dataset.address, row.innerText])")
        self._tab("Advanced", "#diagnostics")
        entries = self.page.locator("#diagnostics").evaluate(
            "list => [...list.querySelectorAll('dt')].filter(term => term.innerText.trim() === 'Remote')"
            ".map(term => term.nextElementSibling.innerText)")
        if len(rows) != len(entries):
            return {}  # The two were read around a change; read them again.
        return {address.upper(): " ".join((row + " " + entry).split())
                for (address, row), entry in zip(rows, entries)}

    def _await(self, phase, reached, message):
        deadline = time.monotonic() + PAGE_SECONDS
        while True:
            statements = self.statements()
            if reached(statements):
                self._record["checks"].append({"phase": phase, "statements": statements})
                event("remotes_page." + phase, dut=self.main.name, statements=statements)
                return self
            if time.monotonic() >= deadline:
                self._record["checks"].append({"phase": phase, "missing": True, "statements": statements})
                raise AssertionError(message + ": " + repr(sorted(statements.values())))
            self.page.wait_for_timeout(500)

    def assert_pairing_lost(self, *lost, paired=()):
        """Require the page to say that exactly these remotes, not the ``paired`` ones, lost their pairing."""
        expected = {remote.identity["address"].upper(): remote in lost for remote in (*lost, *paired)}
        return self._await(
            "pairing_lost" if lost else "paired",
            lambda statements: {address: bool(PAIRING_LOST.search(text))
                                for address, text in statements.items()} == expected,
            "The page does not say which remote lost its pairing" if lost
            else "The page says that a working remote lost its pairing")

    def assert_paired(self, *remotes):
        """Require the page to list exactly these remotes, none with a lost pairing."""
        return self.assert_pairing_lost(paired=remotes)
