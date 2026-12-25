"""Replace an added Amity while preserving its saved activities and equipment."""

from contextlib import ExitStack

from amity_harness import (DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent,
                           Key, PowerState)
from amity_harness.qualified_names import observe_no_control
from amity_harness.recovery import assert_switch_commands
from amity_harness.replacement import ReplacementReview


def _equipment(dut, adapter, name):
    connector = dut.tentacle(adapter)
    tv = TvComponent(connector.front, f"{name} TV")
    avr = AvrComponent(connector.back, f"{name} AVR")
    player = PlaybackComponent(avr, f"{name} Player", port=1)
    return tv, avr, player


def _exercise(main, keyboard, activity, equipment, inactive, *, source=True):
    scan = main.last_scan
    activity.refresh_scan(scan)
    tv, avr, player = equipment
    selected = equipment if source else (tv, avr)
    for component in (*equipment, *inactive):
        component.assert_power(PowerState.STANDBY)

    with observe_no_control(scan, *inactive) as observation:
        started = activity.start()
        for component in selected:
            component.wait_for_power(PowerState.ON, since=started)
        if source:
            avr.wait_for_input(player, since=started)
            if activity.switch_input:
                assert_switch_commands(avr, activity.switch_input, since=started, count=0)
            keyboard.press(Key.RIGHT).assert_received_by(player)
            keyboard.press(Key.SELECT).assert_received_by(player)
        else:
            avr.wait_for_switch_input(activity.switch_input, since=started)
            assert_switch_commands(avr, activity.switch_input, since=started, count=1)
            player.assert_power(PowerState.STANDBY)
        keyboard.press(Key.VOLUME_UP).assert_received_by(avr)
        activity.assert_active()
        for component in inactive:
            component.assert_power(PowerState.STANDBY)
        # Standby must not reach the same-named inactive equipment.
        stopped = activity.standby()
        for component in selected:
            component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
        observation.assert_clear()

    for component in (*equipment, *inactive):
        component.assert_power(PowerState.STANDBY)


def test_amity_replacement():
    main, previous, replacement = DUT("amity-dut"), DUT("amity-dut-4"), DUT("amity-dut-2")
    local = _equipment(main, 0, "Local")
    old = _equipment(previous, 0, "Same")
    new = _equipment(replacement, 1, "Same")
    components = (*local, *old, *new)

    with TestBed(main, previous, replacement, *components, members=(previous, replacement)):
        with ExitStack() as resources:
            for component in new:
                component.power_off()
            keyboard = resources.enter_context(main.pair_ble_keyboard())
            removed = resources.enter_context(main.add_amity(previous))
            removed.assert_connected()
            added = resources.enter_context(main.add_amity(replacement))
            added.assert_connected()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*local, *old)
            for component in (*local, *old):
                scan.assert_on(component, component.endpoint)

            keeper = resources.enter_context(main.create_activity(
                "Replacement local", display=local[0], audio=local[1], source=local[2]))
            playback = resources.enter_context(main.create_activity(
                "Replacement playback", display=old[0], audio=old[1], source=old[2],
                switch_device=old[1], switch_input=4))
            numeric = resources.enter_context(main.create_activity(
                "Replacement numeric input", display=old[0], audio=old[1], source=None,
                switch_device=old[1], switch_input=3))

            _exercise(main, keyboard, keeper, local, old)
            _exercise(main, keyboard, playback, old, local)
            _exercise(main, keyboard, numeric, old, local, source=False)

            # The paired responders represent the equipment moved between the
            # boards. Only its new HDMI connections can answer after this move.
            for component in old:
                component.power_off()
            for component in new:
                component.standby()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*local, *new)
            for component in (*local, *new):
                scan.assert_on(component, component.endpoint)
            review = ReplacementReview(removed, added, (keeper, playback, numeric),
                                       tuple(zip(old, new, strict=True)))
            review.apply()

            _exercise(main, keyboard, keeper, local, new)
            _exercise(main, keyboard, playback, new, local)
            _exercise(main, keyboard, numeric, new, local, source=False)
            review.assert_retained()


def test_amity_replacement_same_equipment():
    """Equipment saved on both Amities, and twice on the old one, meets at one connection."""
    main, previous, replacement = DUT("amity-dut"), DUT("amity-dut-2"), DUT("amity-dut-4")
    local = _equipment(main, 0, "Local")
    first, second = (_equipment(previous, adapter, "Same") for adapter in (0, 1))
    new = _equipment(replacement, 0, "Same")
    components = (*local, *first, *second, *new)

    with TestBed(main, previous, replacement, *components, members=(previous, replacement)):
        with ExitStack() as resources:
            keyboard = resources.enter_context(main.pair_ble_keyboard())
            removed = resources.enter_context(main.add_amity(previous))
            removed.assert_connected()
            added = resources.enter_context(main.add_amity(replacement))
            added.assert_connected()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*components)
            for component in components:
                scan.assert_on(component, component.endpoint)

            # The TV and the AVR are saved at all three connections, the player
            # only at the two of the old Amity.
            own = resources.enter_context(main.create_activity(
                "Replacement own", display=new[0], audio=new[1], source=None,
                switch_device=new[1], switch_input=3))
            playback, other = (resources.enter_context(main.create_activity(
                name, display=equipment[0], audio=equipment[1], source=equipment[2]))
                for name, equipment in (("Replacement playback", first), ("Replacement second", second)))
            numeric = resources.enter_context(main.create_activity(
                "Replacement numeric input", display=second[0], audio=second[1], source=None,
                switch_device=second[1], switch_input=4))

            for activity, equipment in ((own, new), (playback, first), (other, second)):
                inactive = tuple(component for component in components if component not in equipment)
                _exercise(main, keyboard, activity, equipment, inactive, source=activity is not own)

            for component in (*first, *second):
                component.power_off()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*local, *new)
            for component in (*local, *new):
                scan.assert_on(component, component.endpoint)
            review = ReplacementReview(removed, added, (own, playback, other, numeric),
                                       (*zip(first, new, strict=True), *zip(second, new, strict=True)))
            review.apply()

            for activity in (own, playback, other, numeric):
                _exercise(main, keyboard, activity, new, local, source=activity in (playback, other))
            review.assert_retained()


def test_amity_replacement_same_amity():
    """A factory reset Amity takes its own place again and keeps its name, equipment and activities."""
    main, member = DUT("amity-dut"), DUT("amity-dut-2")
    local = _equipment(main, 0, "Local")
    remote = _equipment(member, 1, "Same")
    components = (*local, *remote)

    with TestBed(main, member, *components, members=(member,)):
        with ExitStack() as resources:
            keyboard = resources.enter_context(main.pair_ble_keyboard())
            added = resources.enter_context(main.add_amity(member, name="amity-listed"))
            added.assert_connected()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*components)
            for component in components:
                scan.assert_on(component, component.endpoint)
            keeper = resources.enter_context(main.create_activity(
                "Replacement local", display=local[0], audio=local[1], source=local[2]))
            playback = resources.enter_context(main.create_activity(
                "Replacement playback", display=remote[0], audio=remote[1], source=remote[2],
                switch_device=remote[1], switch_input=4))
            _exercise(main, keyboard, playback, remote, local)

            added.factory_reset()
            # The main works on alone with its own equipment.
            started = keeper.start()
            for component in local:
                component.wait_for_power(PowerState.ON, since=started)
            local[1].wait_for_input(local[2], since=started)
            keeper.assert_active()
            stopped = keeper.standby()
            for component in local:
                component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
            added.replace_with_itself()

            scan = main.scan_hdmi()
            scan.assert_contains_only(*components)
            # The member has restarted, and its equipment was found again.
            playback.scan = scan
            _exercise(main, keyboard, keeper, local, remote)
            _exercise(main, keyboard, playback, remote, local)
