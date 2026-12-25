"""Add the second Amity to the original main, then remove/reset it on exit."""

import time

from amity_harness import DUT, TestBed
from amity_harness.silent_device import SilentBluetoothDevice

HOLD_SECONDS = 3.5
# A device that connects to a waiting Amity has about ten seconds to say something.
SILENT_SECONDS = (8, 15)
# From the end of another button hold until the old window's connection is gone.
RESTART_SECONDS = 2
# A board that was factory reset has started again and watches its button.
BOOT_SECONDS = 10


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


def test_add_amity_after_factory_reset():
    """Add refuses a factory reset Amity that the main still lists, and says how to keep or clear its entry."""
    listed = "amity-listed"
    main, candidate = DUT("amity-dut"), DUT("amity-dut-2")
    with TestBed(main, candidate, control_only=(candidate,)):
        with main.add_amity(candidate, name=listed) as member:
            member.factory_reset()
            time.sleep(BOOT_SECONDS)
            reason = member.add_again("amity-again")
            if listed not in reason or "replace" not in reason.lower():
                raise AssertionError(f"The main did not say that Replace connects {listed} again: {reason!r}")
        # The entry is removed, and the board was reset again as Remove asks for.
        time.sleep(BOOT_SECONDS)
    main, candidate = DUT("amity-dut"), DUT("amity-dut-2")
    with TestBed(main, candidate, control_only=(candidate,)):
        with main.add_amity(candidate) as member:
            member.assert_connected()
