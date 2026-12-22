"""An added Amity searches the network for a main that no longer answers."""

from amity_harness import AvrComponent, DUT, PlaybackComponent, PowerState, TestBed, TvComponent
from amity_harness.main_absence import MainAbsence

# A running member notices its silent main after 19 s of TCP keepalive. It may
# then finish an attempt at the saved address (5 s) and a retry pause (up to
# 10 s) before it searches: about 35 s. A search lost on Wi-Fi is repeated
# after at most one more search (2 s), attempt and pause.
SEARCH_SECONDS = 60
# From the main's readiness: the same attempt and pause, and synchronization.
RETURN_SECONDS = 60


def exercise(activity, tv, avr, player):
    for component in (tv, avr, player):
        component.assert_power(PowerState.STANDBY)
    started = activity.start()
    for component in (tv, avr, player):
        component.wait_for_power(PowerState.ON, since=started)
    avr.wait_for_input(player, since=started)
    tv.wait_for_amity_input(since=started)
    activity.assert_active()
    stopped = activity.standby()
    for component in (tv, avr, player):
        component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def test_main_absence():
    main, secondary = DUT("amity-dut"), DUT("amity-dut-2")
    tentacle = secondary.tentacle(0)
    tv = TvComponent(tentacle.front, "Absence TV")
    avr = AvrComponent(tentacle.back, "Absence AVR")
    player = PlaybackComponent(avr, "Absence Player", port=1)
    equipment = (tv, avr, player)

    with TestBed(main, secondary, *equipment, members=(secondary,)):
        member = main.add_amity(secondary)
        member.assert_connected()
        scan = main.scan_hdmi()
        scan.assert_contains(*equipment)
        scan.assert_contains_only(*equipment)
        for component in equipment:
            scan.assert_on(component, component.endpoint)
        activity = main.create_activity("Main went away", display=tv, audio=avr, source=player)

        with MainAbsence(member, activity) as absence:
            # The member restarts once, as after a power cut, so nothing from
            # before it was added still runs. Its equipment then responds.
            absence.reboot_member(within=RETURN_SECONDS)
            exercise(activity, *equipment)

            # The main stops answering at the address the member saved. The
            # running member must search for it, as it must after the main's
            # router gives it another address.
            absence.require_search(within=SEARCH_SECONDS)
            absence.assert_member_returned(within=RETURN_SECONDS)
            exercise(activity, *equipment)
