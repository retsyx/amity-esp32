"""Add the second Amity to the original main, then remove/reset it on exit."""

from amity_harness import DUT, TestBed
from amity_harness.silent_device import SilentBluetoothDevice

HOLD_SECONDS = 3.5
# A device that connects to a waiting Amity has about ten seconds to say something.
SILENT_SECONDS = (8, 15)
# From the end of another button hold until the old window's connection is gone.
RESTART_SECONDS = 2


def test_add_amity():
    main = DUT("amity-dut")
    candidate = DUT("amity-dut-2")
    with TestBed(main, candidate, control_only=(candidate,)):
        with main.add_amity(candidate) as member:
            member.assert_connected()


def test_add_amity_beside_silent_device():
    """A Bluetooth device that connects to a waiting Amity and stays silent does not keep it from being added."""
    main = DUT("amity-dut")
    candidate = DUT("amity-dut-2")
    with TestBed(main, candidate, control_only=(candidate,)):
        with SilentBluetoothDevice(candidate) as silent:
            candidate.press_fw_reset(HOLD_SECONDS)
            silent.connect()
            earliest, latest = SILENT_SECONDS
            silent.assert_dropped(after=earliest, within=latest)
            # The same window waits again, until another hold replaces it at once.
            silent.connect()
            candidate.press_fw_reset(HOLD_SECONDS)
            silent.assert_dropped(after=HOLD_SECONDS, within=min(silent.seconds() + RESTART_SECONDS, earliest))
            # The new window waits too. Leaving the context ends this connection.
            silent.connect()
        with main.add_amity(candidate) as member:
            member.assert_connected()
