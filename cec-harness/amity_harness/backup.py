"""Back up, factory-reset, set up again and restore the main, as its owner does on the page."""

from copy import deepcopy
import time
from uuid import uuid4

from .activity import Activity, ActivityConflict
from .dut import AmityHTTPError
from .enrollment import MatterEnrollment, ensure_enrolled, request_factory_reset
from .trace import event


def _note(main, kind, **fields):
    bed = main._testbed
    if not hasattr(bed, "control_observations"):
        bed.control_observations = []
    bed.control_observations.append({"kind": kind, "started_monotonic_ns": time.monotonic_ns(), **fields})
    event("backup." + kind, dut=main.name, device_id=main.identity.device_id, **fields)


def download_backup(main):
    """Return the file the page's Download button saves."""
    backup = main.request("/api/config")
    if not isinstance(backup, dict) or not backup.get("activities") or not backup.get("components"):
        raise AssertionError("The downloaded backup has no activities or equipment")
    return backup


class RestoredActivity(Activity):
    """An activity that a restored backup brings back, owned like a created one.

    Its saved equipment must match the original's components, which the current
    scan must have found.
    """

    def __init__(self, original):
        components = original.components
        super().__init__(original.dut, original.name, display=components["display"], source=components["source"],
                         audio=components["audio"], switch_device=components["switch"],
                         switch_input=original.switch_input, timeout=original.timeout)

    def submitted(self, request_id, group):
        self._creation_request_id, self._saved_group = request_id, group
        self._write_attempted = True

    def create(self):
        if not self._write_attempted:
            raise RuntimeError("Restore the backup before looking for its activities")
        if not self._created and not self._recognize(*self._view()):
            raise AssertionError("A restored backup did not bring back its activity")
        return self


def restore_backup(main, backup, *originals):
    """Upload ``backup`` as the page does and return its activities.

    The main must have no saved activities or equipment, so that everything it
    lists afterwards came from the backup. A refusal is a failed assertion.
    """
    restored = tuple(RestoredActivity(original) for original in originals)
    if not restored:
        raise ValueError("Name the activities the backup must bring back")
    first = restored[0]
    document, state = first._view()
    first._require_standby(state)
    saved = first._full_configuration(document)
    if document["activities"] or saved["components"]:
        raise ActivityConflict("Restore onto a main without saved activities or equipment")
    payload = {"request_id": uuid4().hex,
               "expected_config_revision": document["expected_config_revision"],
               "expected_presentation_revision": document["expected_presentation_revision"],
               "expected_boot_id": state["expected_boot_id"], "confirm": True,
               "previous_controller_isolated": True, "configuration": deepcopy(backup)}
    for activity in restored:
        activity.submitted(payload["request_id"], saved["consortium_id"])
    evidence = {"request_id": payload["request_id"], "main_boot": state["expected_boot_id"]}
    try:
        result = first._write("/api/activity-editor/restore", payload, time.monotonic() + first.timeout,
                              first._record("restore_backup", request_id=payload["request_id"]), stage="applied")
    except AmityHTTPError as error:
        for activity in restored:
            activity._creation_rejected = True
        _note(main, "restore_refused", http_status=error.status, **evidence)
        raise AssertionError(f"The main refused the backup: {error}") from error
    for activity in restored:
        activity._creation_operation = deepcopy(result)
        activity.create()
    names = [row["name"] for row in main.get_configuration()["activities"]]
    if names != [original.name for original in originals]:
        raise AssertionError("The restored activity list differs from the backup")
    _note(main, "restored", activity_ids=[activity.activity_id for activity in restored], **evidence)
    return restored


class MainFactoryReset:
    """Factory-reset the main through the page, then set it up again over Matter.

    The bed's CEC responders keep running. The reset erases everything the main
    saved, so the bed's activities on it need no more cleanup. If setup fails or
    is interrupted, cleanup tries it once more; a main left without setup stops
    the run like any other failed cleanup.
    """

    def __init__(self, main):
        bed = main._testbed
        if bed is None or not bed._entered or bed._closed:
            raise RuntimeError("Reset the main inside an active TestBed")
        if bed.members or bed.control_only:
            raise ValueError("A main with added Amity devices cannot be reset and set up alone")
        self.main, self.bed = main, bed
        self.timeout = main._runtime.enrollment_timeout
        self._pending = self._used = False
        bed.add_cleanup(self.close)

    def _set_up(self, *, reopen_setup):
        commissioner = (self.main._runtime.enrollment_factory or MatterEnrollment)()
        ensure_enrolled(self.main, commissioner, timeout=self.timeout, reopen_setup=reopen_setup)
        self._pending = False

    def reset(self):
        """Return once the page works again on a main with nothing saved."""
        if self._used:
            raise RuntimeError("Use one factory reset per helper")
        self._used = True
        main = self.main
        before = main.get_system()
        if before.get("octopus_id") != main.identity.device_id:
            raise AssertionError(f"DUT HTTP identity does not match {main.name} in TEST-HARNESS.md")
        self._pending = True  # A lost reply does not prove that the reset was refused.
        try:
            request_factory_reset(main, deadline=time.monotonic() + self.timeout)
        except AmityHTTPError:
            self._pending = False
            raise
        for activity in self.bed._activities:
            if activity.dut is main:
                activity.erased()
        self._set_up(reopen_setup=False)
        after, saved = main.get_system(), main.request("/api/config")
        if after.get("boot_id") == before.get("boot_id"):
            raise AssertionError("The factory reset did not restart the main")
        if saved.get("activities") != [] or saved.get("components") != []:
            raise AssertionError("The factory reset kept saved activities or equipment")
        _note(main, "factory_reset", main_boot=after.get("boot_id"),
              checks=[{"same_board": after.get("octopus_id") == before.get("octopus_id"),
                       "same_group": after.get("consortium_id") == before.get("consortium_id")}])
        return self

    def close(self):
        if self._pending:
            self.main._token = None
            self.main.close()
            self._set_up(reopen_setup=True)
