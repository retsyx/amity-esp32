"""Real BLE HID input routes overlapping buttons locally and to a member."""

from contextlib import ExitStack, nullcontext

from amity_harness import DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent, PowerState, CecAddress
from amity_harness.ble_input import BLEInputEvidence
from amity_harness.ble_fifo import BLEFIFOEvidence
from amity_harness.ble_activity_input import BLEActivityEvidence
from amity_harness.ble_keyboard import PairedKeyboard
from amity_harness.homekit import HomeKitAccessory
from amity_harness.matter import MatterAccessory
from amity_harness.remote_battery import RemoteBattery


def test_ble_keyboard_lifecycle():
    """One advertisement pairs twice through the UI's untargeted Pair remote."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "BLE Lifecycle", power=PowerState.OFF,
                               address=CecAddress(4, 0x1000))
    with TestBed(main, player) as bed:
        system = main.get_system()
        boot, group = system["boot_id"], system["consortium_id"]
        flags = ("ready", "bonded", "connected", "connecting", "pairing", "unpairing", "scanning")
        observation = {"kind": "ble_keyboard_lifecycle", "device_id": main.identity.device_id,
                       "main_boot": boot, "checks": []}
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append(observation)

        def snapshot():
            current = main.get_system()
            if (current.get("octopus_id") != main.identity.device_id or current.get("boot_id") != boot
                    or current.get("consortium_id") != group):
                raise AssertionError("BLE pairing lifecycle changed the main boot or consortium")
            state = main.request("/api/remotes")
            generation = state.get("remote_generation") if isinstance(state, dict) else None
            remotes = state.get("remotes") if isinstance(state, dict) else None
            if (not isinstance(state, dict) or state.get("boot_id") != boot
                    or any(type(state.get(flag)) is not bool for flag in ("ready", "connecting", "pairing", "scanning"))
                    or not isinstance(remotes, list) or any(not isinstance(remote, dict) for remote in remotes)
                    or any(type(remote.get(flag)) is not bool for remote in remotes
                           for flag in ("connected", "connecting", "unpairing"))
                    or not isinstance(generation, str) or not generation.isascii() or not generation.isdecimal()):
                raise AssertionError("The remote UI has no valid pairing lifecycle state")
            # The UI lists each paired remote; these flags summarize the list.
            state = dict(state, bonded=bool(remotes), connected=any(remote["connected"] for remote in remotes),
                         connecting=state["connecting"] or any(remote["connecting"] for remote in remotes),
                         unpairing=any(remote["unpairing"] for remote in remotes))
            return {key: state[key] for key in (*flags, "boot_id", "remote_generation")}

        def unpaired(state):
            if not state["ready"] or any(state[flag] for flag in flags if flag != "ready"):
                raise AssertionError("Remote pairing must finish idle and unbonded before the next cycle")

        before = snapshot()
        unpaired(before)
        with PairedKeyboard(main) as keyboard, ExitStack() as activities:
            keyboard.open()
            activity = scan = None
            for number in (1, 2):
                generation = int(before["remote_generation"])
                check = {"pairing": number, "before": before, "passed": False}
                observation["checks"].append(check)
                keyboard.pair().assert_paired()
                paired = snapshot()
                check["paired"] = paired
                if (paired["remote_generation"] != str(generation + 1)
                        or not paired["ready"] or not paired["bonded"] or not paired["connected"]):
                    raise AssertionError("Pair did not establish the reviewed next remote generation")
                if activity is None:
                    # Preserve the fresh commissioning/remote path before
                    # claiming CEC addresses or changing activity settings.
                    player.standby()
                    scan = main.scan_hdmi()
                    scan.assert_contains_only(player)
                    scan.assert_on(player, player.endpoint)
                    activity = activities.enter_context(main.create_activity(
                        "Functional BLE lifecycle", display=None, source=player))
                rows = main.get_configuration()["activities"]
                slots = [index for index, row in enumerate(rows)
                         if row.get("activity_id") == activity.activity_id]
                if len(slots) != 1 or not 0 <= slots[0] <= 3:
                    raise AssertionError("The lifecycle activity needs a saved F1-F4 shortcut")
                target = slots[0]
                with keyboard.reports() as reports:
                    reports.report(keyboard=(0x3A + target,))
                    # The selector release admits setup and leaves all keys
                    # up, so this own selection cannot rearm the input gate.
                    activity._needs_standby = True
                    activity._last_start_terminal = False
                    started = reports.all_up()
                player.wait_for_power(PowerState.ON, since=started)

                def selected(state):
                    if any(state.get(field) != started.state.get(field) for field in
                           ("expected_boot_id", "expected_config_revision", "expected_presentation_revision")):
                        raise AssertionError("The lifecycle activity changed while BLE setup completed")
                    return state.get("current_activity") == target and state.get("activity_settling") is False

                main.wait_for(selected, timeout=main._runtime.timeout)
                activity._last_start_terminal = True
                activity.assert_active()
                with BLEInputEvidence(main, scan, player) as evidence:
                    evidence.assert_tap(keyboard, player)
                stopped = activity.standby()
                player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
                keyboard.unpair()
                after = snapshot()
                check["after"] = after
                unpaired(after)
                if after["remote_generation"] != str(generation + 2):
                    raise AssertionError("Unpair did not finish the reviewed next remote generation")
                before = after
                check["passed"] = True


def _ble_keyboard(*, remote):
    main = DUT("amity-dut")
    target = DUT("amity-dut-2") if remote else main
    connection = target.tentacle(0)
    tv = TvComponent(connection.front, "BLE TV")
    avr = AvrComponent(connection.back, "BLE AVR")
    player = PlaybackComponent(avr, "BLE Player", port=1)
    next_player = PlaybackComponent(avr, "BLE Next", port=2, address_type="tuner")
    components = (tv, avr, player, next_player)
    duts = (main, target) if remote else (main,)
    with TestBed(*duts, *components, members=(target,) if remote else ()):
        # Pair before creating any other resources. An existing remote bond
        # belongs to the user and is a failed precondition, never fixture cleanup.
        with main.pair_ble_keyboard(keyboard_slots=6 if remote else 10) as keyboard:
            with (main.add_amity(target) if remote else nullcontext(main)) as owner:
                if remote:
                    owner.assert_connected()
                scan = main.scan_hdmi()
                scan.assert_contains_only(*components)
                for component in components:
                    scan.assert_on(component, component.endpoint)
                with main.create_activity("Functional BLE keyboard", display=tv, source=player, audio=avr) as activity:
                    with main.create_activity("Functional BLE next", display=None, source=next_player, audio=None) as next_activity:
                        started = activity.start()
                        for component in (tv, avr, player):
                            component.wait_for_power(PowerState.ON, since=started)
                        next_player.assert_power(PowerState.STANDBY)
                        avr.wait_for_input(player, since=started)
                        activity.assert_active()
                        if not remote:
                            with BLEFIFOEvidence(main, scan, *components) as evidence:
                                evidence.assert_ten_key_admission(keyboard, source=player, volume=avr)
                        with BLEInputEvidence(main, scan, *components) as evidence:
                            evidence.assert_tap(keyboard, player)
                            evidence.assert_overlapping_buttons(keyboard, volume=avr, navigation=player)
                            evidence.assert_shared_recipient(keyboard, player)
                            evidence.assert_failed_press(keyboard, player)
                            evidence.assert_failed_press(keyboard, player, after_repetition=True)
                        with BLEActivityEvidence(main, scan, *components) as evidence:
                            evidence.assert_transition(keyboard, old_source=player, source=next_player,
                                                       display=None, old_display=tv, routing=avr, volume=avr,
                                                       activity=next_activity, all_up=False)
                            for component in (tv, avr, player):
                                component.assert_power(PowerState.STANDBY)
                            evidence.assert_transition(keyboard, old_source=next_player, source=next_player,
                                                       display=None, old_display=None, routing=avr, volume=None,
                                                       activity=next_activity, all_up=True)
                        next_activity.assert_active()
                        stopped = next_activity.standby()
                        next_player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
                        tv.assert_power(PowerState.STANDBY)
                        avr.assert_power(PowerState.STANDBY)
                        player.assert_power(PowerState.STANDBY)
                        restarted = activity.start()
                        for component in (tv, avr, player):
                            component.wait_for_power(PowerState.ON, since=restarted)
                        next_player.assert_power(PowerState.STANDBY)
                        avr.wait_for_input(player, since=restarted)
                        activity.assert_active()
                        with BLEInputEvidence(main, scan, *components) as evidence:
                            evidence.assert_disconnect_cleanup(keyboard, avr)
                        activity.assert_active()
                        stopped = activity.standby()
                        for component in (tv, avr, player):
                            component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
                        next_player.assert_power(PowerState.STANDBY)
                if remote:
                    owner.assert_connected()


def test_ble_keyboard_early_link_loss():
    """Links dropped before the main reports them must not stop it reconnecting."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "BLE Early Loss", power=PowerState.OFF,
                               address=CecAddress(4, 0x1000))
    with TestBed(main, player):
        with main.pair_ble_keyboard() as keyboard:
            player.standby()
            scan = main.scan_hdmi()
            scan.assert_contains_only(player)
            scan.assert_on(player, player.endpoint)
            with main.create_activity("Functional BLE early loss", display=None, source=player) as activity:
                started = activity.start()
                player.wait_for_power(PowerState.ON, since=started)
                activity.assert_active()
                keyboard.drop_unreported_links(3)
                keyboard.assert_paired()
                with BLEInputEvidence(main, scan, player) as evidence:
                    evidence.assert_tap(keyboard, player)
                stopped = activity.standby()
                player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def test_ble_keyboard_two_remotes():
    """Two paired remotes each control the main and share its key and gate state."""
    main = DUT("amity-dut")
    connection = main.tentacle(0)
    tv = TvComponent(connection.front, "BLE2 TV")
    avr = AvrComponent(connection.back, "BLE2 AVR")
    player = PlaybackComponent(avr, "BLE2 Player", port=1)
    next_player = PlaybackComponent(avr, "BLE2 Next", port=2, address_type="tuner")
    components = (tv, avr, player, next_player)
    with TestBed(main, *components):
        # Each keyboard has its own Pi adapter. The second pairs while the
        # first stays paired; a third Pair is refused with both slots taken.
        with main.pair_ble_keyboard() as first, main.pair_ble_keyboard() as second:
            first.assert_paired()
            second.assert_remotes_full()
            scan = main.scan_hdmi()
            scan.assert_contains_only(*components)
            for component in components:
                scan.assert_on(component, component.endpoint)
            with main.create_activity("Functional BLE two remotes", display=tv, source=player, audio=avr) as activity:
                with main.create_activity("Functional BLE two next", display=None, source=next_player,
                                          audio=None) as next_activity:
                    started = activity.start()
                    for component in (tv, avr, player):
                        component.wait_for_power(PowerState.ON, since=started)
                    next_player.assert_power(PowerState.STANDBY)
                    avr.wait_for_input(player, since=started)
                    activity.assert_active()
                    with BLEInputEvidence(main, scan, *components) as evidence:
                        evidence.assert_tap(first, player)
                        evidence.assert_tap(second, player)
                        evidence.assert_overlapping_buttons(first, volume=avr, navigation=player,
                                                            navigation_keyboard=second)
                        evidence.assert_overlapping_buttons(second, volume=avr, navigation=player,
                                                            navigation_keyboard=first)
                        evidence.assert_shared_key(first, second, player)
                    # Unpair removes only the chosen remote. It then pairs
                    # again while the other stays connected and working.
                    first.unpair()
                    with BLEInputEvidence(main, scan, *components) as evidence:
                        evidence.assert_tap(second, player)
                    first.pair()
                    second.assert_paired()
                    with BLEInputEvidence(main, scan, *components) as evidence:
                        evidence.assert_tap(first, player)
                        evidence.assert_tap(second, player)
                    with BLEActivityEvidence(main, scan, *components) as evidence:
                        evidence.assert_transition(second, old_source=player, source=next_player,
                                                   display=None, old_display=tv, routing=avr, volume=avr,
                                                   activity=next_activity, all_up=False)
                        for component in (tv, avr, player):
                            component.assert_power(PowerState.STANDBY)
                        evidence.assert_gate_waits_for_every_remote(first, second, source=next_player,
                                                                    routing=avr, activity=next_activity)
                    next_activity.assert_active()
                    restarted = activity.start()
                    for component in (tv, avr, player):
                        component.wait_for_power(PowerState.ON, since=restarted)
                    next_player.wait_for_power(PowerState.STANDBY, since=restarted, command="standby")
                    avr.wait_for_input(player, since=restarted)
                    activity.assert_active()
                    # Losing one remote's link ends only that remote's hold.
                    with BLEInputEvidence(main, scan, *components) as evidence:
                        evidence.assert_disconnect_isolation(first, second, volume=avr, navigation=player)
                        evidence.assert_tap(second, player)
                    activity.assert_active()
                    stopped = activity.standby()
                    for component in (tv, avr, player):
                        component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
                    next_player.assert_power(PowerState.STANDBY)


# Each round: the first and second remotes' levels, then the levels each
# changes to while both are paired (None keeps it). A first remote without a
# level serves no Battery Service, so the main publishes it as full.
BATTERY_ROUNDS = ((80, 30, 20, 55), (None, 15, None, 10), (11, 100, 21, 0))


def _battery_round(main, scan, player, battery, first_level, second_level, first_change, second_change):
    def tap(keyboard):
        with BLEInputEvidence(main, scan, player) as evidence:
            evidence.assert_tap(keyboard, player)

    with PairedKeyboard(main, battery_level=first_level) as first:
        first.open()
        first.pair()
        tap(first)
        battery.expect(first)
        with PairedKeyboard(main, battery_level=second_level) as second:
            second.open()
            second.pair()
            tap(second)
            first.assert_paired()
            # The later remote's battery is never published.
            battery.expect(first)
            second.set_battery(second_change)
            battery.received(second)
            battery.holds(first)
            if first_change is not None:
                first.set_battery(first_change)
                battery.expect(first)
            # Removing the earliest remote publishes the other's battery; the
            # first, added again, follows it.
            first.unpair()
            battery.expect(second)
            first.pair()
            tap(first)
            battery.expect(second)
            second.unpair()
            battery.expect(first)
            tap(first)
        # Asleep, disconnected but paired, the remote keeps its last level.
        first.disconnect()
        first.assert_disconnected()
        battery.expect(first, connected=False)
        battery.holds(first)
    battery.expect(None)


def test_ble_keyboard_battery_cycles():
    """Remotes added, removed and asleep; HomeKit and Matter publish only the earliest's last battery level."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "BLE Battery", power=PowerState.OFF,
                               address=CecAddress(4, 0x1000))
    with TestBed(main, player):
        with MatterAccessory(main) as matter, HomeKitAccessory(main) as homekit:
            battery = RemoteBattery(main, homekit, matter)
            battery.expect(None)
            player.standby()
            scan = main.scan_hdmi()
            scan.assert_contains_only(player)
            scan.assert_on(player, player.endpoint)
            with main.create_activity("Functional BLE battery", display=None, source=player) as activity:
                started = activity.start()
                player.wait_for_power(PowerState.ON, since=started)
                activity.assert_active()
                for levels in BATTERY_ROUNDS:
                    _battery_round(main, scan, player, battery, *levels)
                activity.assert_active()
                stopped = activity.standby()
                player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def test_ble_keyboard_local():
    _ble_keyboard(remote=False)


def test_ble_keyboard_remote():
    _ble_keyboard(remote=True)
