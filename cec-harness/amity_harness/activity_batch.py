"""Add and delete several fixture activities with single saves of the activity editor."""

from copy import deepcopy
import time

from .activity import ActivityConflict
from .dut import AmityHTTPError


class ActivityBatch:
    """Activities one save adds and another deletes, as the page saves its whole list.

    Each copies the equipment of ``like``, a saved activity of the same bed, so
    the batch allocates no equipment. Its activities are saved, never started.
    """

    _cleanup_priority = 0
    _cleanup_retryable = True

    def __init__(self, like, names):
        self.names = tuple(names)
        if (not self.names or len(set(self.names)) != len(self.names)
                or any(not isinstance(name, str) or not name for name in self.names)):
            raise ValueError("A batch needs distinct activity names")
        if not like._created or like._closed or like not in like._testbed._activities:
            raise ActivityConflict("A batch copies a saved activity of the active TestBed")
        self.like, self.dut = like, like.dut
        self.activity_ids = ()
        self._before = frozenset()
        self._attempted = self._closed = False
        like._testbed.add_cleanup(self.close)

    def _save(self, phase, document, rows):
        payload = self.like._editor_payload(document, rows)
        trace = self.like._record(phase, request_id=payload["request_id"])
        self.like._write("/api/activity-editor", payload, time.monotonic() + self.like.timeout,
                         trace, stage="applied")
        return self.like._view(check_health=False)[0]["activities"]

    def _owned(self, rows):
        return [row for row in rows if row["activity_id"] not in self._before and row["name"] in self.names]

    def create(self):
        if self._attempted or self._closed:
            raise RuntimeError("An activity batch cannot be repeated")
        document, state = self.like._view()
        self.like._require_standby(state)
        rows = document["activities"]
        if len(rows) + len(self.names) > 16 or {row["name"] for row in rows} & set(self.names):
            raise ValueError("The activity list has no room for this batch")
        if not self.like._saved_selections_match(document):
            raise ActivityConflict("The copied activity changed before the batch was added")
        selections = {key: value for key, value in self.like._created_row.items() if key not in ("activity_id", "name")}
        self._before = frozenset(row["activity_id"] for row in rows)
        self._attempted = True
        try:
            saved = self._save("create_batch", document,
                               [*rows, *({"name": name, **deepcopy(selections)} for name in self.names)])
        except AmityHTTPError:
            self._closed = True  # An explicit rejection saved nothing.
            raise
        added = self._owned(saved)
        if (saved[:len(rows)] != rows or saved[len(rows):] != added
                or [row["name"] for row in added] != list(self.names)
                or any({key: value for key, value in row.items() if key not in ("activity_id", "name")} != selections
                       for row in added)):
            raise AssertionError("The saved activity list differs from the submitted batch")
        self.activity_ids = tuple(row["activity_id"] for row in added)
        return self

    def remove(self):
        """Delete the whole batch in one save, leaving every other row alone."""
        if not self._attempted or self._closed:
            raise RuntimeError("The activity batch is not saved")
        document, _ = self.like._view(check_health=False)
        owned = self._owned(document["activities"])
        if owned:
            kept = [row for row in document["activities"] if row not in owned]
            if self._save("remove_batch", document, kept) != kept:
                raise AssertionError("Deleting the batch did not leave exactly the other activities")
        self._closed = True

    def close(self):
        if self._attempted and not self._closed:
            self.remove()
