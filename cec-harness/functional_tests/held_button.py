"""A button stays held while a home app presses the same key once."""

from contextlib import nullcontext

from amity_harness import DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent, PowerState, Key
from amity_harness.ble_input import BLEInputEvidence
from amity_harness.homekit import HomeKitAccessory
from amity_harness.homekit_input import _key as homekit_key
from amity_harness.matter import MatterAccessory
from amity_harness.matter_input import _key as matter_key


def _held_button(*, remote):
    main = DUT("amity-dut")
    target = DUT("amity-dut-2") if remote else main
    connection = target.tentacle(0)
    tv = TvComponent(connection.front, "Held TV")
    avr = AvrComponent(connection.back, "Held AVR")
    player = PlaybackComponent(avr, "Held Player", port=1)
    components = (tv, avr, player)
    duts = (main, target) if remote else (main,)
    with TestBed(*duts, *components, members=(target,) if remote else ()):
        with (main.add_amity(target) if remote else nullcontext(main)) as owner:
            if remote:
                owner.assert_connected()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*components)
            for component in components:
                scan.assert_on(component, component.endpoint)
            with main.create_activity("Functional held button", display=tv, source=player, audio=avr) as activity, \
                    main.pair_ble_keyboard() as keyboard, \
                    MatterAccessory(main) as matter, HomeKitAccessory(main) as homekit:
                started = activity.start()
                for component in components:
                    component.wait_for_power(PowerState.ON, since=started)
                avr.wait_for_input(player, since=started)
                activity.assert_active()
                for key, component, usage, presses in (
                        (Key.VOLUME_UP, avr, {"consumer_usage": 0xE9},
                         {"HomeKit": lambda: homekit.step_volume(1), "Matter": lambda: matter.step_volume(1)}),
                        (Key.RIGHT, player, {"keyboard_usage": 0x4F},
                         {"HomeKit": lambda: homekit.send_key(7), "Matter": lambda: matter.send_key(Key.RIGHT)})):
                    with BLEInputEvidence(main, scan, *components) as evidence:
                        evidence.assert_hold_outlasts_presses(keyboard, component, key=key, presses=presses, **usage)
                    # With no button held, each is a press of its own.
                    homekit_key(homekit, main, component, key, presses["HomeKit"])
                    matter_key(matter, main, component, key, presses["Matter"])
                activity.assert_active()
                stopped = activity.standby()
                for component in components:
                    component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
            if remote:
                owner.assert_connected()


def test_held_button_local():
    _held_button(remote=False)


def test_held_button_remote():
    _held_button(remote=True)
