"""A Play or Pause that the player never received is sent again by the next press."""

import time

from amity_harness import Key, PowerState
from amity_harness.homekit import HomeKitAccessory
from amity_harness.nack import MissingCECRecipient, nack_attempts
from amity_harness.recovery import wire_commands
from functional_tests.hdmi_scan import scanned_devices

PLAY_PAUSE_REMOTE_KEY = 11


def _lose_press(homekit, player, scan):
    """Press the button while the player acknowledges nothing."""
    settle_ns = int(scan.dut._runtime.cec_timeout * 1e9)
    with MissingCECRecipient(player, scan=scan) as missing:
        homekit.send_key(PLAY_PAUSE_REMOTE_KEY)
        missing.drain(time.monotonic_ns() + settle_ns)
        header = scan.initiators[player.gpio] << 4 | player.address.logical
        assert nack_attempts(missing.frames, header), "The press for the absent player never reached the wire"
        # The returning player announces itself, and Amity selects its input again.
        missing.restore()
        missing.drain(time.monotonic_ns() + settle_ns)


def _press(homekit, player, scan):
    """Press the button once and return the name of each key that the player received."""
    pressed = player.checkpoint()
    assert homekit.send_key(PLAY_PAUSE_REMOTE_KEY) == 0
    deadline = time.monotonic() + scan.dut._runtime.cec_timeout
    while not wire_commands(player, 0x45, since=pressed) and time.monotonic() < deadline:
        time.sleep(.02)
    return [Key(key).name for key, in wire_commands(player, 0x44, since=pressed)]


def test_lost_playback_press():
    with scanned_devices() as (main, tv, avr, player):
        with (main.create_activity("Lost playback press", display=tv, source=player, audio=avr) as activity,
              HomeKitAccessory(main) as homekit):
            started = activity.start()
            for component in (tv, avr, player):
                component.wait_for_power(PowerState.ON, since=started)
            avr.wait_for_input(player, since=started)
            activity.assert_active()
            for lost in (Key.PLAY, Key.PAUSE):
                _lose_press(homekit, player, main.last_scan)
                received = _press(homekit, player, main.last_scan)
                assert received == [lost.name], f"After a lost {lost.name} the next press sent {received}"
            # Presses that arrive alternate as before.
            received = [_press(homekit, player, main.last_scan) for _ in range(2)]
            assert received == [["PLAY"], ["PAUSE"]], f"Received presses did not alternate: {received}"
            activity.assert_active()
            stopped = activity.standby()
            for component in (tv, avr, player):
                component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
