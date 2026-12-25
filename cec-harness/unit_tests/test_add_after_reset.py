"""Adding a factory reset Amity that the main still lists: scenario order and checks without a bench."""

from contextlib import contextmanager
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness.membership import MembershipConflict
from functional_tests import add_amity as scenarios
from unit_tests.test_membership import Fixture
from unit_tests.virtual_time import use_virtual_time

GENERIC = "Adding this Amity was interrupted. Check its setup window, firmware and connection, then try again."
EXPLAINED = ("This Amity is already added as amity-listed. "
             "To connect it again, choose Replace for amity-listed in the Amity devices list.")


class Board(Fixture):
    """A board that loses its settings but not its identity when its button is held for ten seconds."""

    def __init__(self, clock, *, reason=EXPLAINED, lost_after=19, boot_seconds=5, found=True):
        super().__init__()
        self.clock, self.reason, self.lost_after, self.boot_seconds = clock, reason, lost_after, boot_seconds
        self.found, self.names, self.refusals, self.ready_at = found, [], 0, 0
        self.replacing, self.refuse_itself, self.lose_equipment = None, False, False
        self.reset_mode = "offline"
        press = self.candidate.press_fw_reset

        def hold(seconds):
            before = dict(self.admission)
            started = self.clock.monotonic()
            press(seconds)
            if seconds >= 10:
                self.admission.update(before)
                self.ready_at = self.clock.monotonic() + self.boot_seconds
                self.clock.Thread(target=self.lose, daemon=True).start()
            elif started < self.ready_at or not self.found:
                # A board that is still starting does not see the button.
                self.admission.update(before)

        self.candidate.press_fw_reset = hold

    def member(self):
        return next((peer for peer in self.system["membership"]["peers"]
                     if peer["octopus_id"] == self.candidate.identity.device_id), None)

    def lose(self):
        self.clock.sleep(self.lost_after)
        if peer := self.member():
            peer.update(boot_id=None, ready=False, management_ready=False)

    def request(self, path, data=None, **kwargs):
        if path == "/api/membership/scan":
            self.replacing = data.get("previous_octopus_id")
            for candidate in self.candidates:
                candidate["previous"] = self.replacing == self.candidate.identity.device_id
        if path == "/api/membership/add" and self.replacing and not self.refuse_itself:
            self.calls.append((path, dict(data)))
            self.names.append(data["name"])
            self.member().update(boot_id="8" * 32, hostname=data["name"], ready=True, management_ready=True)
            self.member_boot = self.settings_boot = "8" * 32
            self.reset_mode = "scheduled"
            if self.lose_equipment:
                self.config["octopuses"].pop()
            self.bump()
            self.admission.update(phase="complete", candidate_id=self.candidate.identity.device_id)
            return self.operation(data["request_id"], "admitted")
        if path == "/api/membership/add":
            self.names.append(data["name"])
            if self.member() is not None:
                self.calls.append((path, dict(data)))
                self.refusals += 1
                self.admission.update(phase="failed", error=self.reason, candidate_id=self.candidate.identity.device_id)
                return self.operation(data["request_id"], "admitted")
            self.reset_mode = "offline" if len(self.names) == 1 else "scheduled"
        return super().request(path, data, **kwargs)

    @contextmanager
    def testbed(self, *duts, **options):
        self.bed._initial_membership_counts = {id(self.main): len(self.main.membership_operations)}
        self.bed._member_proofs = {}
        yield self.bed


class AddAfterResetTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)

    def run_scenario(self, board):
        duts = {"amity-dut": board.main, "amity-dut-2": board.candidate}
        with patch.multiple(scenarios, DUT=duts.__getitem__, TestBed=board.testbed):
            scenarios.test_add_amity_after_factory_reset()

    def test_scenario_follows_the_reason_and_adds_the_board_again(self):
        board = Board(self.clock)
        self.run_scenario(board)
        self.assertEqual(board.names, ["amity-listed", "amity-again", "amity-dut-2"])
        # Add, factory reset, refused Add, the reset that Remove asks for, Add.
        self.assertEqual(board.presses, [3.5, 10.5, 3.5, 10.5, 3.5])
        self.assertEqual([data["expected_target_boot_id"] for data in board.posts("remove")], [None, board.member_boot])
        self.assertEqual((board.refusals, len(board.posts("scan")), board.posts("cancel")), (1, 3, []))
        self.assertIsNone(board.member())

    def test_scenario_fails_on_a_reason_that_does_not_lead_to_the_old_entry(self):
        board = Board(self.clock, reason=GENERIC)
        with self.assertRaisesRegex(AssertionError, "Replace connects amity-listed again: 'Adding this Amity was interrupted"):
            self.run_scenario(board)
        # Cleanup still removed the entry and reset the board.
        self.assertIsNone(board.member())
        self.assertEqual(board.presses, [3.5, 10.5, 3.5, 10.5])

    def test_a_board_that_is_not_found_ends_the_search(self):
        board = Board(self.clock)
        member = board.added(name="amity-listed").create()
        member.factory_reset()
        board.found = False
        with self.assertRaises(TimeoutError):
            member.add_again("amity-again")
        self.assertEqual((board.refusals, len(board.posts("cancel")), board.admission["phase"]), (0, 1, "cancelled"))

    def test_an_accepted_or_foreign_search_is_not_a_refusal(self):
        board = Board(self.clock)
        member = board.added(name="amity-listed").create()
        member.factory_reset()
        board.clock.sleep(10)
        with patch.object(Board, "member", lambda self: None), self.assertRaisesRegex(AssertionError, "did not refuse"):
            member.add_again("amity-again")
        board = Board(self.clock)
        member = board.added(name="amity-listed").create()
        member.factory_reset()
        board.clock.sleep(10)
        board.foreign_scan = True
        with self.assertRaisesRegex(MembershipConflict, "search changed"):
            member.add_again("amity-again")

    def test_a_reset_member_takes_its_own_place_again(self):
        def reset(**changes):
            board = Board(self.clock)
            vars(board).update(changes)
            member = board.added(name="amity-listed").create()
            member.factory_reset()
            board.clock.sleep(10)
            return board, member

        board, member = reset()
        member.replace_with_itself()
        self.assertEqual(board.posts("scan")[-1]["previous_octopus_id"], board.candidate.identity.device_id)
        self.assertEqual((board.names, board.refusals, board.posts("remove")), (["amity-listed"] * 2, 0, []))
        member.assert_connected()
        member.close()
        # It is connected, so removing it resets the board without another hold.
        self.assertEqual(([data["expected_target_boot_id"] for data in board.posts("remove")], board.presses),
                         (["8" * 32], [3.5, 10.5, 3.5]))
        board, member = reset(refuse_itself=True)
        with self.assertRaisesRegex(AssertionError, "did not accept its own Amity again: 'This Amity is already added"):
            member.replace_with_itself()
        board, member = reset(lose_equipment=True)
        with self.assertRaisesRegex(AssertionError, "changed \\['octopuses'\\]"):
            member.replace_with_itself()

    def test_factory_reset_waits_until_the_main_has_lost_the_member(self):
        board = Board(self.clock, lost_after=19)
        member = board.added(name="amity-listed").create()
        started = self.clock.monotonic()
        member.factory_reset()
        self.assertAlmostEqual(self.clock.monotonic() - started, 10.5 + 19, delta=1)
        self.assertIsNone(board.member()["boot_id"])
        board = Board(self.clock, lost_after=500)
        member = board.added(name="amity-listed").create()
        with self.assertRaises(TimeoutError):
            member.factory_reset()


if __name__ == "__main__":
    unittest.main()
