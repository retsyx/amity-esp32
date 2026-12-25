"""A search for a new Amity whose page is gone does not keep remotes or the next search waiting."""

from contextlib import contextmanager
import time

from amity_harness import CecAddress, DUT, TestBed, PlaybackComponent, PowerState
from amity_harness.ble_input import BLEInputEvidence
from amity_harness.membership import abandoned_search, searching_for_amity

# The main ends a search that no page has asked about for ten seconds. Its setup
# window, and so a search that a page follows, lasts three minutes.
NOTICED_SECONDS = 20
# A browser lets a page in the background ask only about once a second.
BACKGROUND_SECONDS = 20


@contextmanager
def _playing(main, player):
    """A source-only activity; yields a check that a remote's Select reaches the source."""
    scan = main.scan_hdmi()
    scan.assert_contains_only(player)
    scan.assert_on(player, player.endpoint)
    with main.create_activity("Functional lost search", display=None, source=player) as activity:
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


def test_abandoned_search():
    """Soon after a search lost its page, a sleeping remote comes back, another is paired and a new search starts."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Lost Search", address=CecAddress(4, 0x1000))
    with (TestBed(main, player), main.pair_ble_keyboard() as remote,
          _playing(main, player) as assert_controls):
        assert_controls(remote)
        remote.sleep()
        with abandoned_search(main):
            time.sleep(NOTICED_SECONDS)
            remote.wake()
            assert_controls(remote)
            with main.pair_ble_keyboard() as second:
                assert_controls(second)
            # A page in the background still follows its search.
            with searching_for_amity(main) as assert_searching:
                for _ in range(BACKGROUND_SECONDS):
                    time.sleep(1)
                    assert_searching()
