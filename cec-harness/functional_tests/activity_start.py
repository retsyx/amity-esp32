"""Equipment that asks, answers and announces itself while an activity starts."""

from contextlib import nullcontext
from functools import partial

from amity_harness import PowerState
from amity_harness.theater import OnCommand, TheaterFailure, TheaterWatch
from functional_tests.hdmi_scan import scanned_devices

# Once the equipment reaches its expected state, watch every wire this long.
HOLD_SECONDS = 3


def test_activity_start_traffic():
    """The activity a user starts is current at once.

    Its own source may announce itself at any point of the start. Another
    player that does so is sent to Standby alone.
    """
    failures = []
    with scanned_devices(extra_player=True) as (dut, tv, avr, player, other):
        equipment = (tv, avr, player, other)
        amity = dut.last_scan.initiators[tv.gpio]

        def act(step, action, *, on, inputs=None, during=None, hold=0):
            with TheaterWatch(dut._testbed.session, equipment, hold=hold) as watch, during or nullcontext():
                action()
                failures.extend(watch.violations(step, on=on, inputs=inputs))

        def ask():
            """A TV asks for name, power status and vendor when Amity shows up."""
            for opcode in (0x46, 0x8f, 0x8c):
                assert tv.send(amity, opcode).ok

        def announce(component):
            assert component.activate().ok

        with (dut.create_activity("Other player", display=tv, source=other, audio=avr) as other_activity,
              dut.create_activity("Started player", display=tv, source=player, audio=avr) as activity):
            for component in equipment:
                component.assert_power(PowerState.STANDBY)
            playing = {"on": (tv, avr, player), "inputs": {tv: 1, avr: 1}, "hold": HOLD_SECONDS}
            # The player always answers Set Stream Path with its own Active
            # Source. Amity is then still sending its name, its longest reply.
            questions = partial(OnCommand, tv, 0x82, ask, delay=0.02)
            # The power-on key is the first command a new source receives.
            woken = partial(OnCommand, player, 0x44, delay=0.1)

            for state in ("standby", "another player"):
                for label, during in (("the TV asks questions", questions),
                                      ("the player announces itself early", partial(woken, partial(announce, player)))):
                    if state != "standby":
                        act("Start the other player", other_activity.start, on=(tv, avr, other), inputs={tv: 1, avr: 2})
                    act(f"Start from {state} while {label}", activity.start, during=during(), **playing)
                    act("Turn off", activity.standby, on=())

            act("Start from standby while the other player announces itself", activity.start,
                during=woken(partial(announce, other)), **playing)
            act("Turn off", activity.standby, on=())

    if failures:
        raise TheaterFailure("; ".join(failures))
