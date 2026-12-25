"""Keyboards that describe their keys in an unusual order, or have a pointer beside them."""

from contextlib import contextmanager

from amity_harness import CecAddress, DUT, TestBed, AvrComponent, PlaybackComponent, PowerState, Key
from amity_harness.ble_input import BLEInputEvidence


@contextmanager
def _paired(layout):
    """A keyboard of this layout on a playing activity; yields the main, the keyboard and a check of its keys."""
    main = DUT("amity-dut")
    avr = AvrComponent(main.tentacle(0).back, "Layout AVR", address=CecAddress(5, 0x1000))
    player = PlaybackComponent(avr, "Layout Player", port=1)
    components = (avr, player)
    with TestBed(main, *components), main.pair_ble_keyboard(layout=layout) as keyboard:
        scan = main.scan_hdmi()
        scan.assert_contains_only(*components)
        for component in components:
            scan.assert_on(component, component.endpoint)
        with main.create_activity("Functional keyboard", display=None, source=player, audio=avr) as activity:
            started = activity.start()
            for component in components:
                component.wait_for_power(PowerState.ON, since=started)
            avr.wait_for_input(player, since=started)
            activity.assert_active()

            def assert_keys_work():
                with BLEInputEvidence(main, scan, *components) as evidence:
                    evidence.assert_tap(keyboard, player)
                    evidence.assert_key(keyboard, player, key=Key.RIGHT, keyboard_usage=0x4F, duration_ms=600)
                    evidence.assert_key(keyboard, avr, key=Key.VOLUME_UP, consumer_usage=0xE9)

            yield main, keyboard, assert_keys_work
            activity.assert_active()
            stopped = activity.standby()
            for component in components:
                component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def test_keyboard_page_last():
    """The keys of a keyboard whose report map gives usages before their page work."""
    with _paired("page_last") as (_, _, assert_keys_work):
        assert_keys_work()


def test_keyboard_pointer():
    """Moving a keyboard's pointer pushes nothing out of the log that a user can download."""
    with _paired("pointer") as (main, keyboard, assert_keys_work):
        assert_keys_work()
        before = main.capture_logs().assert_same_boot()
        pressed = [line for line in before.text.splitlines() if "Atomic: Select pressed" in line]
        if not pressed:
            raise AssertionError("The log does not show the button that the main just received")
        # Eight seconds of movement. As key presses it would fill the log more than twice.
        keyboard.move_pointer(200)
        after = main.capture_logs(expected_boot=before.boot_after).assert_same_boot()
        if pressed[-1] not in after.text.splitlines():
            raise AssertionError("Moving the pointer pushed an earlier button press out of the log")
        assert_keys_work()
