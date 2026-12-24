"""An HDMI scan while the equipment is busy with other devices."""

from contextlib import contextmanager
from contextvars import copy_context
import threading

from functional_tests.hdmi_scan import scanned_devices

# What Amity asks every device that a scan finds.
IDENTITY_QUESTIONS = (0x46, 0x83, 0x8c)
# Nothing in this scenario has this logical address.
ABSENT_DEVICE = 9
POLL_SECONDS = 0.5
# The scan ends a side after 1.1 s without anything for Amity. Polls share the
# wire with the scan, so they may still slow it down a little.
EXTRA_SECONDS = 2


@contextmanager
def _looking_for_a_device(component):
    """The component keeps polling for a device that is not there."""
    stop, errors = threading.Event(), []

    def poll():
        try:
            while not stop.wait(POLL_SECONDS):
                component.send(ABSENT_DEVICE)
        except BaseException as error:
            errors.append(error)

    thread = threading.Thread(target=copy_context().run, args=(poll,), daemon=True, name="cec-poll")
    thread.start()
    try:
        yield
    finally:
        stop.set()
        thread.join(5)
    if errors:
        raise errors[0]


def _seconds_between_sides(scan, avr, tv):
    """From Amity's last question on the Source side to its first on the Display side."""
    def asked(component):
        return [row["wire_timestamp_ns"] for row in scan.records
                if row["direction"] == "rx" and row["transport"] == "wire" and row["component"] == component.name
                and row["source"] == scan.initiators[component.gpio]
                and row["destination"] == component.address.logical and row["opcode"] in IDENTITY_QUESTIONS
                and row["wire_timestamp_ns"] >= scan.started]

    first = min(asked(tv))
    return (first - max(at for at in asked(avr) if at < first)) / 1e9


def test_hdmi_scan_traffic():
    """What the AVR asks others does not hold up a scan of its own wire."""
    with scanned_devices() as (dut, tv, avr, player):
        quiet = _seconds_between_sides(dut.scan_hdmi().assert_contains(tv, avr, player), avr, tv)
        with _looking_for_a_device(avr):
            scan = dut.scan_hdmi()
        busy = _seconds_between_sides(scan.assert_contains(tv, avr, player), avr, tv)
        polls = [row for row in scan.records if row["direction"] == "tx" and row["component"] == avr.name
                 and row["destination"] == ABSENT_DEVICE and row["wire_timestamp_ns"] >= scan.started]
        assert len(polls) >= busy / (2 * POLL_SECONDS), "The AVR did not poll throughout the scan"
        assert busy <= quiet + EXTRA_SECONDS, \
            f"Amity turned to the TV {busy:.1f} s after its last question to the AVR, and {quiet:.1f} s on a quiet wire"
