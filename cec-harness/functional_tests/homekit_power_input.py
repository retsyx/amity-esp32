"""A home app turns the TV on and selects an input in one request."""

from amity_harness import DUT, AvrComponent, PlaybackComponent, TestBed, TvComponent
from amity_harness.homekit import HomeKitAccessory
from amity_harness.homekit_input import _boundary, _input_slots, _settled, _standby
from amity_harness.theater import TheaterFailure, TheaterWatch

# Once the equipment reaches its expected state, watch every wire this long.
HOLD_SECONDS = 3


def _turn_on_with_input(homekit, activity, slot, *, input_first):
    action = _boundary(activity.dut, activity.scan, "homekit_power_and_input")
    # The request may have reached the accessory even if its response is lost.
    activity._needs_standby = True
    activity._last_start_terminal = False
    statuses = homekit.power_on_with_input(slot, input_first=input_first)
    if statuses != {"active": 0, "current_input": 0}:
        raise AssertionError(f"HomeKit rejected power with a published input: {statuses}")
    _settled(action, activity)
    if homekit.read_state() != {"active": True, "current_input": slot, "speaker_active": True}:
        raise AssertionError("HomeKit does not report the selected input")


def test_homekit_power_and_input():
    """Only the selected input's activity starts, whichever value comes first.

    Turning on alone starts the first saved activity. That one has a TV of its
    own, as in another room, which must stay off.
    """
    failures = []
    main = DUT("amity-dut")
    here, there = main.tentacle(0), main.tentacle(1)
    tv = TvComponent(here.front, "Second TV")
    avr = AvrComponent(here.back, "Second AVR")
    player = PlaybackComponent(avr, "Second Player", port=1)
    other_tv = TvComponent(there.front, "First TV")
    other_player = PlaybackComponent(there.back, "First Player")
    equipment = (tv, avr, player, other_tv, other_player)
    with TestBed(main, *equipment):
        scan = main.scan_hdmi()
        scan.assert_contains_only(*equipment)
        for component in equipment:
            scan.assert_on(component, component.endpoint)
        with (main.create_activity("First room", display=other_tv, source=other_player) as first,
              main.create_activity("Second room", display=tv, source=player, audio=avr) as selected,
              HomeKitAccessory(main) as homekit):
            slot = _input_slots(homekit, main, (first, selected))[selected.activity_id]
            for input_first, order in ((False, "power, then input"), (True, "input, then power")):
                with TheaterWatch(main._testbed.session, equipment, hold=HOLD_SECONDS) as watch:
                    _turn_on_with_input(homekit, selected, slot, input_first=input_first)
                    failures.extend(watch.violations(f"One request with {order}", on=(tv, avr, player),
                                                     inputs={tv: 1, avr: 1}))
                with TheaterWatch(main._testbed.session, equipment, hold=0) as watch:
                    _standby(homekit, main, selected.scan)
                    failures.extend(watch.violations("Turn off", on=()))
    if failures:
        raise TheaterFailure("; ".join(failures))
