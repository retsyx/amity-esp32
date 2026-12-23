"""Both home apps must agree on every activity's input, and refuse unused ones silently."""

from contextlib import nullcontext
from pathlib import Path
from types import SimpleNamespace
import sys
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import PowerState
from amity_harness import home_inputs
from amity_harness.home_inputs import HomeInputs
from amity_harness.homekit_input import INVALID_VALUE
from unit_tests.virtual_time import use_virtual_time


def rows(offset=0, **inputs):
    return {"inputs": [{"index": number + offset, "name": name} for name, number in inputs.items()],
            "current_input": 0}


class HomeInputsTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        self.main = SimpleNamespace(_testbed=SimpleNamespace())
        self.matter, self.homekit = Mock(dut=self.main), Mock(dut=self.main)
        self.home = HomeInputs(self.main, self.matter, self.homekit)

    def lists(self, matter, homekit):
        self.matter.read_inputs.side_effect = lambda: matter if isinstance(matter, dict) else matter.pop(0)
        self.homekit.read_inputs.side_effect = lambda: homekit if isinstance(homekit, dict) else homekit.pop(0)

    def test_exact_lists_give_each_activity_its_number(self):
        self.lists(rows(Movie=3, Game=0), rows(1, Movie=3, Game=0))
        self.assertEqual(self.home.assert_listed("Movie", "Game"), {"Movie": 3, "Game": 0})
        self.assertTrue(all(check["passed"] for check in self.main._testbed.control_observations[0]["checks"]))

    def test_an_input_that_arrives_after_the_save_is_awaited(self):
        self.lists([rows(Movie=0), rows(Movie=0, New=1)], [rows(1, Movie=0), rows(1, Movie=0, New=1)])
        self.assertEqual(self.home.assert_listed("Movie", "New"), {"Movie": 0, "New": 1})

    def test_missing_stale_renamed_and_duplicated_inputs_fail(self):
        good = rows(1, Movie=0, New=1)
        cases = {"missing": rows(Movie=0), "stale": rows(Movie=0, New=1, Deleted=2), "renamed": rows(Movie=0, Deleted=1),
                 "same number": rows(Movie=1, New=1)}
        for case, matter in cases.items():
            with self.subTest(case=case):
                self.lists(matter, good)
                with self.assertRaisesRegex(AssertionError, "^matter lacks") as raised:
                    self.home.assert_listed("Movie", "New")
                self.assertNotIn("homekit", str(raised.exception))
        self.lists(rows(Movie=0), rows(1, Movie=0))
        with self.assertRaisesRegex(AssertionError, "matter lacks inputs for .'New'.*homekit lacks inputs for .'New'"):
            self.home.assert_listed("Movie", "New")
        self.assertEqual([check["missing"] for check in self.main._testbed.control_observations[-1]["checks"]],
                         [["New"], ["New"]])

    def test_apps_must_number_an_activity_alike(self):
        self.lists(rows(Movie=0, New=1), rows(1, Movie=1, New=0))
        with self.assertRaisesRegex(AssertionError, "different inputs"):
            self.home.assert_listed("Movie", "New")

    def test_selection_uses_each_apps_numbering_and_needs_both_to_report_it(self):
        activity = object()
        self.homekit.read_state.return_value = {"active": True, "current_input": 5, "speaker_active": True}
        self.lists({"inputs": [], "current_input": 4}, {})
        with patch.object(home_inputs.matter_input, "_select") as matter, \
                patch.object(home_inputs.homekit_input, "_select") as homekit:
            self.assertIs(self.home.select("matter", activity, 4), matter.return_value)
            self.assertIs(self.home.select("homekit", activity, 4), homekit.return_value)
            matter.assert_called_once_with(self.matter, activity, 4)
            homekit.assert_called_once_with(self.homekit, activity, 5)
            with self.assertRaisesRegex(AssertionError, "disagree"):
                self.home.select("matter", activity, 3)
            with self.assertRaises(ValueError):
                self.home.select("siri", activity, 4)

    def refused(self, matter, homekit, clear=None):
        self.matter.select_input.side_effect = lambda number: matter
        self.homekit.select_input.side_effect = lambda number: homekit
        component = SimpleNamespace(assert_power=Mock())
        with patch.object(home_inputs, "observe_no_control") as observe:
            quiet = SimpleNamespace(assert_clear=Mock(side_effect=clear))
            observe.return_value = nullcontext(quiet)
            self.home.assert_refused((2, 9), "scan", component, hold=3)
        observe.assert_called_once_with("scan", component, duration=3)
        quiet.assert_clear.assert_called_once_with()
        component.assert_power.assert_called_once_with(PowerState.STANDBY)

    def test_unused_inputs_are_refused_by_both_apps_and_send_nothing(self):
        self.refused(1, INVALID_VALUE)
        self.assertEqual([call.args for call in self.homekit.select_input.call_args_list], [(3,), (10,)])
        for matter, homekit in ((0, INVALID_VALUE), (1, 0)):
            with self.subTest(matter=matter, homekit=homekit), self.assertRaisesRegex(AssertionError, "no activity uses"):
                self.refused(matter, homekit)
        with self.assertRaisesRegex(AssertionError, "sent power"):
            self.refused(1, INVALID_VALUE, clear=AssertionError("The DUT sent power"))
        with self.assertRaises(ValueError):
            self.home.assert_refused((), "scan", Mock(), hold=3)

    def test_controllers_of_another_main_are_refused(self):
        with self.assertRaises(ValueError):
            HomeInputs(self.main, self.matter, Mock(dut=object()))


if __name__ == "__main__":
    unittest.main()
