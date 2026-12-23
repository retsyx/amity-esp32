"""Home app inputs after sixteen activities have been created on one main."""

from amity_harness import AvrComponent, DUT, PlaybackComponent, PowerState, TestBed, TvComponent
from amity_harness.activity_batch import ActivityBatch
from amity_harness.home_inputs import HomeInputs
from amity_harness.homekit import HomeKitAccessory
from amity_harness.matter import MatterAccessory
from amity_harness.transitions import observe_no_wake

# The home apps have sixteen inputs, one per activity the main can hold.
INPUTS = 16
# After the last expected command, the wires must stay unchanged this long.
HOLD_SECONDS = 3


def _started(action, tv, avr, player, unused):
    for component in (tv, avr, player):
        component.wait_for_power(PowerState.ON, since=action)
    tv.wait_for_amity_input(since=action)
    avr.wait_for_input(player, since=action)
    unused.assert_power(PowerState.STANDBY)


def _stopped(action, *components):
    for component in components:
        component.wait_for_power(PowerState.STANDBY, since=action, command="standby")


def _changed(action, previous, avr, player):
    previous.wait_for_power(PowerState.STANDBY, since=action, command="standby", directed=True)
    player.wait_for_power(PowerState.ON, since=action)
    avr.wait_for_input(player, since=action)


def test_home_inputs_after_sixteen_activities():
    main = DUT("amity-dut")
    tentacle = main.tentacle(0)
    tv = TvComponent(tentacle.front, "Inputs TV")
    avr = AvrComponent(tentacle.back, "Inputs AVR")
    old_player = PlaybackComponent(avr, "Old Player", port=1)
    new_player = PlaybackComponent(avr, "New Player", port=2, address_type="tuner")
    equipment = (tv, avr, old_player, new_player)

    with TestBed(main, *equipment):
        scan = main.scan_hdmi()
        scan.assert_contains_only(*equipment)
        for component in equipment:
            scan.assert_on(component, component.endpoint)
        kept = main.create_activity("Inputs kept", display=tv, audio=avr, source=old_player)
        old = main.create_activity("Inputs deleted", display=tv, audio=avr, source=old_player)
        filler = ActivityBatch(old, [f"Inputs filler {number}" for number in range(1, INPUTS - 1)]).create()

        with MatterAccessory(main) as matter, HomeKitAccessory(main) as homekit:
            home = HomeInputs(main, matter, homekit)
            # Sixteen activities at once each have their input, and it starts them.
            full = home.assert_listed(kept.name, old.name, *filler.names)
            for interface in ("matter", "homekit"):
                _started(home.select(interface, old, full[old.name]), tv, avr, old_player, new_player)
                _stopped(home.standby(interface, scan), tv, avr, old_player)

            # All but one are deleted. That one keeps its input; no app can
            # select the others.
            filler.remove()
            old.close()
            number = full[kept.name]
            assert home.assert_listed(kept.name) == {kept.name: number}
            home.assert_refused(sorted(set(full.values()) - {number}), scan, *equipment, hold=HOLD_SECONDS)

            # The seventeenth activity created on this main is as usable in
            # both apps as the first. It alone uses the new player, so a start
            # of a deleted activity would wake the old one.
            new = main.create_activity("Inputs new", display=tv, audio=avr, source=new_player)
            inputs = home.assert_listed(kept.name, new.name)
            assert inputs[kept.name] == number
            for interface in ("homekit", "matter"):
                with observe_no_wake(old_player) as unused:
                    action = home.select(interface, new, inputs[new.name])
                    _started(action, tv, avr, new_player, old_player)
                    unused.assert_never_woken(since=action, hold=HOLD_SECONDS)
                _changed(home.select(interface, kept, number), new_player, avr, old_player)
                _stopped(home.standby(interface, scan), tv, avr, old_player)
            home.assert_refused(sorted(set(full.values()) - set(inputs.values())), scan, *equipment,
                                hold=HOLD_SECONDS)
