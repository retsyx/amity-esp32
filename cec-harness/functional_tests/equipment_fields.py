"""Equipment added by hand from one activity field can be used in another too."""

from amity_harness import DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent, PowerState


def _start(activity, *components):
    """Every component must receive its own fresh power-on command."""
    for component in components:
        component.assert_power(PowerState.STANDBY)
    started = activity.start()
    for component in components:
        component.wait_for_power(PowerState.ON, since=started)
    activity.assert_active()
    return started


def _stop(activity, *components):
    stopped = activity.standby()
    for component in components:
        component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def test_equipment_display_after_audio():
    """A TV first added from Audio is then added from Display and turned on."""
    dut = DUT("amity-dut")
    tentacle = dut.tentacle(0)
    tv = TvComponent(tentacle.front, "Sound TV")
    player = PlaybackComponent(tentacle.back, "Sound Player")

    with TestBed(dut, tv, player):
        scan = dut.scan_hdmi()
        scan.assert_contains_only(tv, player)
        scan.assert_on(tv, tentacle.front)
        scan.assert_on(player, tentacle.back)
        with dut.create_activity("Functional TV as audio", display=None, source=player, audio=tv,
                                 add_components=(tv,)):
            with dut.create_activity("Functional TV as display", display=tv, source=player,
                                     add_components=(tv,)) as activity:
                started = _start(activity, tv, player)
                tv.wait_for_amity_input(since=started)
                _stop(activity, tv, player)


def test_equipment_audio_after_switch():
    """A receiver first added from Switch Device is then added from Audio and turned on."""
    dut = DUT("amity-dut")
    tentacle = dut.tentacle(0)
    tv = TvComponent(tentacle.front, "Switching TV")
    avr = AvrComponent(tentacle.back, "Switching AVR")
    player = PlaybackComponent(avr, "Switch Player", port=1)

    with TestBed(dut, tv, avr, player):
        scan = dut.scan_hdmi()
        scan.assert_contains_only(tv, avr, player)
        scan.assert_on(tv, tentacle.front)
        scan.assert_on(avr, tentacle.back)
        scan.assert_on(player, tentacle.back)
        with dut.create_activity("Functional AVR as switch", display=tv, source=player,
                                 switch_device=avr, switch_input=1, add_components=(avr,)):
            with dut.create_activity("Functional AVR as audio", display=tv, source=player, audio=avr,
                                     add_components=(avr,)) as activity:
                started = _start(activity, tv, avr, player)
                avr.wait_for_input(player, since=started)
                _stop(activity, tv, avr, player)
