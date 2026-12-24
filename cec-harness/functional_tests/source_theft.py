"""Suppress source theft on a shared AVR wire and an isolated source wire."""

from contextlib import nullcontext

from amity_harness import (
    DUT, TestBed, TvComponent, AvrComponent, AvrAttachment, PlaybackComponent,
    CecAddress, PowerState,
)
from functional_tests.hdmi_scan import scanned_devices


def test_source_theft():
    with scanned_devices(extra_player=True) as (dut, tv, avr, player, other):
        # Create both while idle; close the running activity first on failure.
        with dut.create_activity("Other player", display=tv, source=other, audio=avr):
            with dut.create_activity("Selected player", display=tv, source=player, audio=avr) as activity:
                for component in (tv, avr, player, other):
                    component.assert_power(PowerState.STANDBY)

                started = activity.start()
                for component in (tv, avr, player):
                    component.wait_for_power(PowerState.ON, since=started)
                other.assert_power(PowerState.STANDBY)
                avr.wait_for_input(player, since=started)
                activity.assert_active()

                stolen = other.checkpoint()
                announcement = other.activate()
                assert announcement.ok
                other.wait_for_standby_after(announcement, within=0.250)
                avr.wait_for_input(player, since=stolen, after=announcement, within=1)
                for component in (tv, avr, player):
                    component.assert_power(PowerState.ON)
                assert player.active and not other.active
                activity.assert_active(within=1)


def _source_theft_isolated(*, remote):
    main = DUT("amity-dut")
    owner = DUT("amity-dut-2") if remote else main
    # The main-owned case uses the main's tentacles 2 and 3.
    first = 1 if remote else 2
    output, source_connection = owner.tentacle(first), owner.tentacle(first + 1)
    tv = TvComponent(output.front, "Isolated TV")
    avr = AvrComponent(output.back, "Isolated AVR")
    player = PlaybackComponent(avr, "Media Player", port=1)
    # The AVR's input 2 attaches to the second tentacle's front. This is the
    # same AVR on a second wire, with shared state and separate wire evidence.
    avr_input = AvrAttachment(avr, source_connection.front)
    thief = PlaybackComponent(source_connection.back, "Source Thief",
                              address=CecAddress(4, "1.2.0.0"))
    observations = (tv, avr, player, avr_input, thief)
    equipment = (tv, avr, player, thief)

    duts = (main, owner) if remote else (main,)
    with TestBed(*duts, *observations, members=(owner,) if remote else ()):
        with (main.add_amity(owner) if remote else nullcontext(main)) as adapter_owner:
            if remote:
                adapter_owner.assert_connected()
            # No EDID fixture: use the ordinary UI setting for AVR input 2.
            # Restore it after activities close and before removing any member.
            with adapter_owner.front_physical_address(source_connection.index, "1.2.0.0"):
                scan = main.scan_hdmi()
                scan.assert_contains(*observations)
                scan.assert_contains_only(*observations)
                scan.assert_on(tv, output.front)
                scan.assert_on(avr, output.back)
                scan.assert_on(player, output.back)
                scan.assert_on(avr_input, source_connection.front)
                scan.assert_on(thief, source_connection.back)

                with main.create_activity("Isolated thief", display=tv, audio=avr, source=thief) as thief_activity:
                    with main.create_activity("Protected player", display=tv, audio=avr, source=player) as activity:
                        for component in equipment:
                            component.assert_power(PowerState.STANDBY)
                        started = activity.start()
                        for component in (tv, avr, player):
                            component.wait_for_power(PowerState.ON, since=started)
                        thief.assert_power(PowerState.STANDBY)
                        avr.wait_for_input(player, since=started)
                        activity.assert_active()

                        # Observe the upstream AVR input as well as its output:
                        # a leaked announcement fails even if the route recovers.
                        for _ in range(3):
                            with avr.observe_source_isolation(thief, upstream=avr_input, since=started) as watch:
                                announcement = thief.activate()
                                assert announcement.ok
                                thief.wait_for_standby_after(announcement, within=0.250)
                                watch.assert_suppressed(announcement)
                            assert avr.active_input == player.address.physical
                            assert player.active and not thief.active
                            for component in (tv, avr, player):
                                component.assert_power(PowerState.ON)
                            activity.assert_active()

                        stopped = activity.standby()
                        for component in (tv, avr, player):
                            component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
                        for component in equipment:
                            component.assert_power(PowerState.STANDBY)

                        selected = thief_activity.start()
                        for component in (tv, avr, thief):
                            component.wait_for_power(PowerState.ON, since=selected)
                        player.assert_power(PowerState.STANDBY)
                        # Positive control: legitimate use of this source must
                        # select the AVR input through the second front wire.
                        avr_input.wait_for_active_source(thief, since=selected)
                        assert avr.active_input == thief.address.physical
                        for component in (tv, avr, thief):
                            component.assert_power(PowerState.ON)
                        player.assert_power(PowerState.STANDBY)
                        assert thief.active
                        thief_activity.assert_active()
                        stopped = thief_activity.standby()
                        for component in (tv, avr, thief):
                            component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
                        for component in equipment:
                            component.assert_power(PowerState.STANDBY)
            if remote:
                adapter_owner.assert_connected()


def test_source_theft_isolated():
    _source_theft_isolated(remote=True)


def test_source_theft_isolated_local():
    _source_theft_isolated(remote=False)
