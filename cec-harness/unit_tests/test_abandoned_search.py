"""A search for a new Amity that lost its page: scenario order and checks without a bench."""

from contextlib import contextmanager, nullcontext
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import assign_addresses
from amity_harness.dut import AmityHTTPError
from functional_tests import abandoned_search as scenarios
from unit_tests import test_matter_pairing
from unit_tests.test_ble_keyboard import SlotWorker
from unit_tests.virtual_time import use_virtual_time


class SearchingWorker(test_matter_pairing.WakingWorker):
    """The main reconnects a woken keyboard, except while it searches for a new Amity."""

    def status(self):
        return SlotWorker.status(self) if self.fixture.searching() else super().status()


class Board(test_matter_pairing.Board):
    """A main whose search keeps the radio until it is cancelled or ends by itself.

    ``unwatched`` is how many seconds after the page's last question that is, and
    ``longest`` how long any search lasts.
    """

    def __init__(self, clock, *, unwatched=10, longest=180):
        super().__init__(clock)
        self.unwatched, self.longest = unwatched, longest
        self.search = {"scan_id": None, "phase": "idle"}
        self.started = self.asked = 0

    def factory(self):
        worker = SearchingWorker(self, self.ADDRESSES[len(self.workers)], "hci" + str(len(self.workers)))
        self.workers.append(worker)
        return worker

    def searching(self):
        now = self.clock.monotonic()
        if self.search["phase"] == "scanning" and (now - self.asked >= self.unwatched
                                                   or now - self.started >= self.longest):
            self.search["phase"] = "cancelled"
        return self.search["phase"] == "scanning"

    def view(self):
        view = super().view()
        for remote in view["remotes"]:
            remote["waiting"] = remote["waiting"] and not self.searching()
        return view

    def request(self, path, data=None, **kwargs):
        if path == "/api/membership/scan":
            if self.searching():
                raise AmityHTTPError(409, "The search could not start. Close this window and try again.")
            self.started = self.asked = self.clock.monotonic()
            self.search = {"scan_id": data["request_id"], "phase": "scanning"}
            return {"operation_id": data["request_id"], "stage": "complete"}
        if path == "/api/membership/admission":
            self.searching()
            self.asked = self.clock.monotonic()
            return dict(self.search)
        if path == "/api/membership/cancel":
            if data["scan_id"] != self.search["scan_id"]:
                raise AmityHTTPError(409, "This search is no longer active.")
            self.search["phase"] = "cancelled"
            return {"operation_id": data["request_id"], "stage": "complete"}
        if path == "/api/remotes/pair" and self.searching():
            raise AmityHTTPError(409, "The remote could not be changed. Try again.")
        return super().request(path, data, **kwargs)


class AbandonedSearchTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def run_scenario(self, **options):
        self.board = board = Board(self.clock, **options)

        @contextmanager
        def playing(main, player):
            yield lambda remote: (remote.assert_paired(), board.taps.append(remote.identity["adapter"]))

        def bed(main, player):
            assign_addresses([player])
            return nullcontext(board.bed)

        try:
            with patch.multiple(scenarios, DUT=lambda name: board.main, _playing=playing, TestBed=bed):
                scenarios.test_abandoned_search()
        finally:
            # Nothing is left behind for the next test.
            self.assertFalse(board.searching())
            self.assertEqual(board.remotes, [])

    def test_a_main_that_ends_an_unwatched_search_passes(self):
        self.run_scenario()
        self.assertEqual(self.board.taps, ["hci0", "hci0", "hci1"])

    def test_a_main_that_searches_on_without_a_page_fails(self):
        with self.assertRaisesRegex(Exception, "did not reconnect to its awake paired remote"):
            self.run_scenario(unwatched=180)
        self.assertEqual(self.board.taps, ["hci0"])
        self.assertLess(self.clock.monotonic() - self.board.started, 60)

    def test_a_main_that_also_ends_a_followed_search_fails(self):
        with self.assertRaisesRegex(AssertionError, "did not keep searching"):
            self.run_scenario(longest=10)
        self.assertEqual(self.board.taps, ["hci0", "hci0", "hci1"])


if __name__ == "__main__":
    unittest.main()
