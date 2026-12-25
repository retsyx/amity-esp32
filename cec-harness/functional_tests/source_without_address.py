"""A source that tells its name but not its HDMI address is reached through the configured switch input."""

from amity_harness import Hooks, PowerState
from amity_harness.recovery import assert_switch_commands, wire_commands
from functional_tests.hdmi_scan import scanned_devices

SWITCH_INPUT = 4


def _hide_address(component, frame):
    """Lose Active Source and Report Physical Address, which carry the address."""
    return None if frame.opcode in (0x82, 0x84) else frame


def _assert_switched(avr, player, *, since):
    avr.wait_for_switch_input(SWITCH_INPUT, since=since)
    assert_switch_commands(avr, SWITCH_INPUT, since=since, count=1)
    assert b"\xff\xff" not in wire_commands(avr, 0x86, since=since), "Amity requested the input of an unknown address"
    assert wire_commands(player, 0x83, since=since), "Amity did not ask the source for its address"


def test_source_without_address():
    with scanned_devices(extra_player=True) as (dut, tv, avr, player, other):
        with dut.create_activity("Source without address", display=tv, source=player, audio=avr,
                                 switch_device=avr, switch_input=SWITCH_INPUT) as activity:
            player.hooks = Hooks(before_tx=_hide_address)
            dut.scan_hdmi().assert_contains(tv, avr, other)
            dut.wait_for(lambda state: [row["physical_address"] for row in state["devices"]
                                        if row["title"] == player.name] == [0xffff])

            # The second start finds the devices on already.
            for _ in range(2):
                started = activity.start()
                for component in (tv, avr, player):
                    component.wait_for_power(PowerState.ON, since=started)
                _assert_switched(avr, player, since=started)
                activity.assert_active()

            stolen = other.checkpoint()
            announcement = other.activate()
            assert announcement.ok
            other.wait_for_standby_after(announcement, within=0.250)
            _assert_switched(avr, player, since=stolen)
            activity.assert_active()

            # Once the source tells its address, Amity selects its input itself.
            player.hooks = Hooks()
            answered = player.checkpoint()
            player.announce()
            avr.wait_for_input(player, since=answered)
            restarted = activity.start()
            avr.wait_for_input(player, since=restarted)
            activity.assert_active()
            assert_switch_commands(avr, SWITCH_INPUT, since=answered, count=0)

            stopped = activity.standby()
            for component in (tv, avr, player):
                component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
