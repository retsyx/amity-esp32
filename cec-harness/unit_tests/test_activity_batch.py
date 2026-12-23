"""One save adds or deletes a whole batch and touches no other activity."""

from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness.activity import ActivityConflict
from amity_harness.activity_batch import ActivityBatch
from amity_harness.dut import AmityHTTPError
from test_activity import Fixture
from unit_tests.virtual_time import use_virtual_time

NAMES = ("Batch one", "Batch two", "Batch three")


class ActivityBatchTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        self.fixture = Fixture()
        self.like = self.fixture.activity("Copied")

    def saves(self):
        return [data["activities"] for path, data in self.fixture.calls if path == "/api/activity-editor" and data]

    def names(self):
        return [row["name"] for row in self.fixture.rows]

    def test_whole_batch_is_added_and_deleted_by_one_save_each(self):
        before = len(self.saves())
        batch = ActivityBatch(self.like, NAMES).create()
        self.assertEqual(self.names(), ["Existing activity", "Copied", *NAMES])
        copied = self.fixture.rows[1]
        for row in self.fixture.rows[2:]:
            self.assertEqual({key: row[key] for key in ("display", "source", "audio")},
                             {key: copied[key] for key in ("display", "source", "audio")})
        self.assertEqual(batch.activity_ids, tuple(row["activity_id"] for row in self.fixture.rows[2:]))
        batch.remove()
        self.assertEqual(self.names(), ["Existing activity", "Copied"])
        self.assertEqual(len(self.saves()) - before, 2)
        batch.close()
        self.assertEqual(len(self.saves()) - before, 2)

    def test_bed_cleanup_deletes_only_the_batch(self):
        batch = ActivityBatch(self.like, NAMES).create()
        self.assertIn(batch.close, self.fixture.callbacks)
        batch.close()
        self.assertEqual(self.names(), ["Existing activity", "Copied"])

    def test_lost_reply_still_deletes_a_saved_batch(self):
        batch = ActivityBatch(self.like, NAMES)
        self.fixture.lose_create_reply = True
        with self.assertRaises(OSError):
            batch.create()
        self.assertEqual(len(self.names()), 5)
        batch.close()
        self.assertEqual(self.names(), ["Existing activity", "Copied"])

    def test_rejected_batch_never_adopts_a_foreign_row(self):
        batch = ActivityBatch(self.like, NAMES)
        self.fixture.reject_create = True
        with self.assertRaises(AmityHTTPError):
            batch.create()
        rows = list(self.fixture.rows)
        batch.close()
        self.assertEqual(self.fixture.rows, rows)

    def test_a_saved_list_that_differs_from_the_batch_fails(self):
        batch, request = ActivityBatch(self.like, NAMES), self.fixture.request

        def drop_last(path, data=None, **options):
            response = request(path, data, **options)
            if path == "/api/activity-editor":
                self.fixture.rows.pop()
            return response

        self.fixture.dut.request = drop_last
        with self.assertRaisesRegex(AssertionError, "differs from the submitted batch"):
            batch.create()

    def test_invalid_names_full_lists_and_unsaved_models_are_refused_without_a_save(self):
        for names in ((), ("Same", "Same"), ("",)):
            with self.subTest(names=names), self.assertRaises(ValueError):
                ActivityBatch(self.like, names)
        before = len(self.saves())
        for names in ((*NAMES, "Existing activity"), [f"Many {number}" for number in range(15)]):
            with self.subTest(names=names), self.assertRaises(ValueError):
                ActivityBatch(self.like, names).create()
        self.assertEqual(len(self.saves()), before)
        self.like.close()
        with self.assertRaises(ActivityConflict):
            ActivityBatch(self.like, NAMES)


if __name__ == "__main__":
    unittest.main()
