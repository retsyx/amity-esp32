"""The playback state that home apps see ends with the activity it belongs to."""

import time

from amity_harness.keys import Key
from amity_harness.matter import MatterAccessory, NOT_PLAYING, PAUSED, PLAYING
from amity_harness.matter_input import _input_slots, _key, _select, _standby
from functional_tests.hdmi_scan import scanned_devices

# A change must reach a home app this fast.
REPORT_SECONDS = 10


def _playback(matter, expected, when):
    """Wait until reading and the subscription agree; return what is wrong, if anything."""
    deadline = time.monotonic() + REPORT_SECONDS
    while True:
        state = matter.read_playback()
        if state == {"read": expected, "reported": expected}:
            return []
        if time.monotonic() >= deadline:
            return [f"{when} the playback state is {state}, expected {expected}"]
        time.sleep(.2)


def test_matter_playback_state():
    """Playing and Paused end when the activity changes and when everything turns off."""
    failures = []
    with scanned_devices(extra_player=True) as (main, tv, avr, player, other):
        with (main.create_activity("Matter first", display=tv, source=player, audio=avr) as first,
              main.create_activity("Matter second", display=tv, source=other, audio=avr) as second,
              MatterAccessory(main) as matter):
            slots = _input_slots(matter, main, (first, second))
            for command, key, state in (("play", Key.PLAY, PLAYING), ("pause", Key.PAUSE, PAUSED)):
                _select(matter, first, slots[first.activity_id])
                _key(matter, main, player, key, lambda: matter.playback(command))
                failures += _playback(matter, state, f"After {command}")
                _select(matter, second, slots[second.activity_id])
                failures += _playback(matter, NOT_PLAYING, f"After {command} and another activity")
                _key(matter, main, other, key, lambda: matter.playback(command))
                failures += _playback(matter, state, f"After {command} in the other activity")
                _standby(matter, main, second.scan)
                failures += _playback(matter, NOT_PLAYING, f"After {command} and turning off")
    if failures:
        raise AssertionError("; ".join(failures))
