"""A search for a remote that its user stopped does not start later, when the main has time for it."""

from contextlib import contextmanager
import time

from amity_harness import CecAddress, DUT, TestBed, PlaybackComponent, PowerState
from amity_harness.ble_input import BLEInputEvidence

# After Stop, the main takes about 0.2 s to give its radio back to its remotes.
# Only then could it start a search again.
RADIO_RETURNED_SECONDS = 1


@contextmanager
def _playing(main, player):
    """A source-only activity; yields a check that a remote's Select reaches the source."""
    scan = main.scan_hdmi()
    scan.assert_contains_only(player)
    scan.assert_on(player, player.endpoint)
    with main.create_activity("Functional stopped search", display=None, source=player) as activity:
        started = activity.start()
        player.wait_for_power(PowerState.ON, since=started)
        activity.assert_active()

        def assert_controls(remote):
            with BLEInputEvidence(main, scan, player) as evidence:
                evidence.assert_tap(remote, player)

        yield assert_controls
        activity.assert_active()
        stopped = activity.standby()
        player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def test_stopped_search():
    """Pair and Stop, pressed while a waking remote keeps the main busy, start no search; another remote then pairs."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Stopped Search", address=CecAddress(4, 0x1000))
    with (TestBed(main, player), main.pair_ble_keyboard(battery_level=70) as remote,
          _playing(main, player) as assert_controls):
        assert_controls(remote)
        remote.sleep()
        with remote.wake_slowly():
            remote.start_and_stop_search()
            time.sleep(RADIO_RETURNED_SECONDS)
        remote.assert_no_search()
        assert_controls(remote)
        with main.pair_ble_keyboard() as second:
            assert_controls(second)
            assert_controls(remote)
