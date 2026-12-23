"""A restored backup must bring its activities back, and a reset main must be set up again."""

from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
import sys
import unittest
from unittest.mock import ANY, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness.activity import ActivityConflict
from amity_harness.backup import MainFactoryReset, download_backup, restore_backup
from amity_harness.dut import AmityHTTPError
from amity_harness.enrollment import EnrollmentError
from test_activity import Fixture
from unit_tests.virtual_time import use_virtual_time


class BackupFixture(Fixture):
    """The activity fixture, whose restore also replaces the saved activity list."""

    def __init__(self):
        self.refuse = None
        super().__init__()
        self.rows = []
        self.full["components"] = []
        self.sync_full()
        self.bed._activities = []

    def restore(self, data):
        if self.refuse is not None:
            raise self.refuse
        result = super().restore(data)
        self.rows = [{"activity_id": row["activity_id"], "name": row["label"],
                      **{role: "component:" + row[role] if row[role] else "" for role in ("display", "source", "audio")}}
                     for row in self.full["activities"]]
        for component in self.source.components:
            for record in self.full["components"]:
                if record["label"] == component.name:
                    self.selectors[component.name] = "component:" + record["component_id"]
        return result

    def erase(self):
        """What a factory reset leaves: the same board, nothing saved, a new boot."""
        self.rows, self.full["components"] = [], []
        self.sync_full()
        self.source.system["boot_id"] = "e" * 32


class RestoreTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        self.fixture = BackupFixture()
        self.dut = self.fixture.dut
        self.originals = (self.fixture.activity("First"), self.fixture.activity("Second", audio=None))
        self.backup = download_backup(self.dut)

    def delete(self):
        for original in reversed(self.originals):
            original.close()
        # The fixture keeps component: selectors of pruned equipment; a new
        # scan would list that equipment under its native selector again.
        self.assertEqual(self.fixture.full["components"], [])

    def observations(self, kind):
        return [row for row in getattr(self.fixture.bed, "control_observations", ()) if row["kind"] == kind]

    def test_restored_activities_start_and_clean_up_like_created_ones(self):
        self.delete()
        restored = restore_backup(self.dut, self.backup, *self.originals)
        self.assertEqual([activity.name for activity in restored], ["First", "Second"])
        self.assertEqual(self.fixture.restores[-1]["configuration"], self.backup)
        self.assertEqual(self.observations("restored")[0]["activity_ids"],
                         [activity.activity_id for activity in restored])
        restored[1].start()
        restored[1].assert_active()
        restored[1].standby()
        for activity in reversed(restored):
            self.assertIn(activity.close, self.fixture.callbacks)
            activity.close()
        self.assertEqual((self.fixture.rows, self.fixture.full["components"]), ([], []))

    def test_refusal_fails_with_the_http_status_and_leaves_nothing_to_clean_up(self):
        self.delete()
        self.fixture.refuse = AmityHTTPError(400, "Refused for a reason")
        with self.assertRaisesRegex(AssertionError, "refused the backup.*Refused for a reason"):
            restore_backup(self.dut, self.backup, *self.originals)
        self.assertEqual(self.observations("restore_refused")[0]["http_status"], 400)
        self.assertNotIn("Refused for a reason", str(self.observations("restore_refused")))
        calls = len(self.fixture.calls)
        for callback in self.fixture.callbacks:
            callback()
        self.assertEqual([path for path, data in self.fixture.calls[calls:] if data], [])

    def test_accepted_restore_without_its_activities_fails(self):
        self.delete()
        for damage in (lambda backup: backup["activities"].pop(), lambda backup: backup["activities"].reverse()):
            with self.subTest(damage=damage):
                backup = deepcopy(self.backup)
                damage(backup)
                with self.assertRaisesRegex(AssertionError, "bring back its activity|differs from the backup"):
                    restore_backup(self.dut, backup, *self.originals)
                self.fixture.erase()
                self.fixture.source.system["boot_id"] = self.fixture.source.boot

    def test_restored_equipment_must_match_the_original_selection(self):
        self.delete()
        backup = deepcopy(self.backup)
        backup["activities"][0]["source"] = None
        with self.assertRaisesRegex(AssertionError, "selectors differ"):
            restore_backup(self.dut, backup, *self.originals)

    def test_only_an_empty_main_can_prove_a_restore(self):
        with self.assertRaises(ActivityConflict):
            restore_backup(self.dut, self.backup, *self.originals)
        self.assertEqual(self.fixture.restores, [])
        with self.assertRaises(ValueError):
            restore_backup(self.dut, self.backup)

    def test_empty_download_is_not_a_backup(self):
        self.delete()
        with self.assertRaisesRegex(AssertionError, "no activities"):
            download_backup(self.dut)


class MainFactoryResetTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        self.fixture = BackupFixture()
        self.dut, self.bed = self.fixture.dut, self.fixture.bed
        self.bed.members = self.bed.control_only = ()
        self.commissioner = Mock()
        self.dut._runtime = SimpleNamespace(enrollment_factory=lambda: self.commissioner, enrollment_timeout=240,
                                            timeout=30, cec_timeout=1)
        self.dut.close = Mock()
        self.activity = self.fixture.activity("Erased")
        self.requested = Mock(side_effect=lambda *args, **kwargs: self.fixture.erase())
        self.enrolled = Mock()
        for name, double in (("request_factory_reset", self.requested), ("ensure_enrolled", self.enrolled)):
            patcher = patch("amity_harness.backup." + name, double)
            patcher.start()
            self.addCleanup(patcher.stop)

    def test_reset_sets_the_main_up_once_and_retires_its_activities(self):
        reset = MainFactoryReset(self.dut)
        self.assertIs(reset.reset(), reset)
        self.enrolled.assert_called_once_with(self.dut, self.commissioner, timeout=240, reopen_setup=False)
        calls = len(self.fixture.calls)
        self.activity.close()
        reset.close()
        self.assertEqual(self.fixture.calls[calls:], [])
        self.enrolled.assert_called_once()
        check, = self.bed.control_observations[-1]["checks"]
        self.assertTrue(check["same_board"])
        with self.assertRaises(RuntimeError):
            reset.reset()

    def test_failed_or_interrupted_setup_is_repeated_once_by_cleanup(self):
        for error in (EnrollmentError("no Bluetooth"), KeyboardInterrupt()):
            with self.subTest(error=type(error).__name__):
                self.enrolled.reset_mock()
                self.enrolled.side_effect = [error, None]
                reset = MainFactoryReset(self.dut)
                self.assertIn(reset.close, self.fixture.callbacks)
                with self.assertRaises(type(error)):
                    reset.reset()
                reset.close()
                self.enrolled.assert_called_with(self.dut, self.commissioner, timeout=240, reopen_setup=True)
                reset.close()
                self.assertEqual(self.enrolled.call_count, 2)

    def test_cleanup_reports_a_main_left_without_setup(self):
        self.enrolled.side_effect = EnrollmentError("no Bluetooth")
        reset = MainFactoryReset(self.dut)
        with self.assertRaises(EnrollmentError):
            reset.reset()
        with self.assertRaises(EnrollmentError):
            reset.close()

    def test_refused_reset_keeps_activities_and_starts_no_setup(self):
        self.requested.side_effect = AmityHTTPError(500, "Could not schedule factory reset.")
        reset = MainFactoryReset(self.dut)
        with self.assertRaises(AmityHTTPError):
            reset.reset()
        reset.close()
        self.enrolled.assert_not_called()
        self.assertTrue(self.activity._created)
        self.activity.close()
        self.assertEqual(self.fixture.rows, [])

    def test_a_main_that_kept_its_boot_or_its_activities_was_not_reset(self):
        for effect, message in ((lambda *args, **kwargs: None, "did not restart"),
                                (lambda *args, **kwargs: self.fixture.source.system.update(boot_id="e" * 32),
                                 "kept saved activities")):
            with self.subTest(message=message):
                self.requested.side_effect = effect
                with self.assertRaisesRegex(AssertionError, message):
                    MainFactoryReset(self.dut).reset()

    def test_mains_with_added_devices_and_other_boards_are_refused_before_the_request(self):
        self.bed.members = (object(),)
        with self.assertRaises(ValueError):
            MainFactoryReset(self.dut)
        self.bed.members = ()
        self.fixture.source.system["octopus_id"] = "7" * 32
        with self.assertRaisesRegex(AssertionError, "identity"):
            MainFactoryReset(self.dut).reset()
        self.requested.assert_not_called()


if __name__ == "__main__":
    unittest.main()
