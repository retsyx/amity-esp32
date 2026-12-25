"""Volume steps from home apps, counted as presses at the receiver."""

from contextlib import contextmanager
import time

from amity_harness.keys import Key
from amity_harness.components import PowerState
from amity_harness.matter import MatterAccessory
from amity_harness.volume_watch import VolumeWatch
from functional_tests.hdmi_scan import scanned_devices

# A Matter step is in units of the published level, 0-254 for a volume of
# 0-100, and one press is one unit of volume. The smallest step is one press.
MATTER_STEPS = ((1, 1), (25, 10), (-127, 50))


@contextmanager
def _receiver_playing(name):
    with scanned_devices() as (main, tv, avr, player):
        with main.create_activity(name, display=tv, source=player, audio=avr) as activity:
            started = activity.start()
            for component in (tv, avr, player):
                component.wait_for_power(PowerState.ON, since=started)
            avr.wait_for_input(player, since=started)
            activity.assert_active()
            with VolumeWatch(avr, tv, player) as watch:
                yield main, watch
            activity.assert_active()
            activity.standby()


def _matter_steps(matter, watch):
    for size, expected in MATTER_STEPS:
        started = time.monotonic_ns()
        status = matter.step_volume(size)
        if status != 0:
            raise AssertionError(f"Matter refused a volume step of {size} with status {status}")
        keys = [key for key, _ in watch.settled(since=started)]
        if keys != [Key.VOLUME_UP if size > 0 else Key.VOLUME_DOWN] * expected:
            raise AssertionError(f"A Matter volume step of {size} caused {len(keys)} presses, expected {expected}: "
                                 + " ".join(sorted({key.name for key in keys})))


def test_matter_volume_step_size():
    """A Matter step changes the volume by its share of the range; every size is accepted."""
    with _receiver_playing("Matter volume") as (main, watch), MatterAccessory(main) as matter:
        _matter_steps(matter, watch)
