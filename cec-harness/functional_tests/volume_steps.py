"""Volume steps from home apps, counted as presses at the receiver."""

from contextlib import contextmanager
import time

from amity_harness.keys import Key
from amity_harness.components import PowerState
from amity_harness.homekit import HomeKitAccessory
from amity_harness.matter import MatterAccessory
from amity_harness.volume_watch import VolumeWatch
from functional_tests.hdmi_scan import scanned_devices

# A Matter step is in units of the published level, 0-254 for a volume of
# 0-100, and one press is one unit of volume. The smallest step is one press.
MATTER_STEPS = ((1, 1), (25, 10), (-127, 50))
# Matter's status for a command that is not valid, such as a step of size 0.
MATTER_INVALID_COMMAND = 0x85

# A user who presses a home app's volume button quickly, ten times a second.
# Presses go to the receiver at four a second.
PRESS_INTERVAL = .1
# From the answer to the last press of a burst to the last one on the wire: two
# still wait, at most 250 ms apart, and each takes up to 200 ms to pass.
BURST_TAIL_SECONDS = 1
# A press that was already on its way ends on the wire within this time.
SENT_SECONDS = .4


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


def _empty_matter_step(matter, watch):
    started = time.monotonic_ns()
    status = matter.step_volume(0)
    keys = [key.name for key, _ in watch.settled(since=started)]
    if keys:
        raise AssertionError(f"A Matter volume step of size 0 caused {keys}")
    if status != MATTER_INVALID_COMMAND:
        raise AssertionError(f"Amity answered a Matter volume step of size 0 with status {status}, "
                             f"expected {MATTER_INVALID_COMMAND}")


def test_matter_volume_step_zero():
    """A Matter step of size 0 is refused and presses nothing; the next step works."""
    with _receiver_playing("Matter empty step") as (main, watch), MatterAccessory(main) as matter:
        _empty_matter_step(matter, watch)
        _matter_steps(matter, watch)


def _press_quickly(homekit, direction, count):
    """Press a HomeKit volume button ``count`` times; return when the last was answered."""
    started = time.monotonic()
    for number in range(count):
        time.sleep(max(0, started + number * PRESS_INTERVAL - time.monotonic()))
        status = homekit.step_volume(direction)
        if status != 0:
            raise AssertionError(f"HomeKit refused quick volume press {number + 1} of {count} with status {status}")
    took = time.monotonic() - started
    if took > 1.5 * count * PRESS_INTERVAL:
        raise AssertionError(f"{count} HomeKit presses took {took:.1f} s, too slow to test quick presses")
    return time.monotonic_ns()


def _burst(homekit, watch):
    started = time.monotonic_ns()
    stopped = _press_quickly(homekit, 1, 20)
    presses = watch.settled(since=started)
    # Two seconds at four presses a second.
    if len(presses) < 6 or any(key != Key.VOLUME_UP for key, _ in presses):
        raise AssertionError(f"Quick Volume Up caused {[key.name for key, _ in presses]}")
    tail = (presses[-1][1] - stopped) / 1e9
    if tail > BURST_TAIL_SECONDS:
        raise AssertionError(f"The volume still rose {tail:.1f} s after the last HomeKit press")


def _reversal(homekit, watch):
    started = time.monotonic_ns()
    _press_quickly(homekit, 1, 8)
    if (status := homekit.step_volume(-1)) != 0:
        raise AssertionError(f"HomeKit refused Volume Down with status {status}")
    answered = time.monotonic_ns()
    presses = watch.settled(since=started)
    late = [stamp for key, stamp in presses if key == Key.VOLUME_UP and stamp > answered + SENT_SECONDS * 1e9]
    if late:
        raise AssertionError(f"Volume Up went on for {(late[-1] - answered) / 1e9:.1f} s after Volume Down in HomeKit")
    keys = [key for key, _ in presses]
    if not keys or keys != [Key.VOLUME_UP] * (len(keys) - 1) + [Key.VOLUME_DOWN]:
        raise AssertionError(f"Volume Up and then Down in HomeKit caused {[key.name for key in keys]}")


def test_homekit_volume_burst():
    """Quick presses are all accepted, and the volume stops soon after the last one."""
    with _receiver_playing("HomeKit volume burst") as (main, watch), HomeKitAccessory(main) as homekit:
        _burst(homekit, watch)


def test_homekit_volume_reversal():
    """Volume Down acts at once instead of waiting behind quick Volume Up presses."""
    with _receiver_playing("HomeKit volume reversal") as (main, watch), HomeKitAccessory(main) as homekit:
        _reversal(homekit, watch)
