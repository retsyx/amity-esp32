"""One TV and one receiver, each with two Amity adapters on its shared CEC wire."""

from contextlib import contextmanager, nullcontext
from types import SimpleNamespace

from amity_harness import (AvrAttachment, AvrComponent, CecAddress, DUT, Key, PlaybackComponent, PowerState,
                           SwitchComponent, TestBed, TvComponent)
from amity_harness.shared_wire import PlaybackAttachment, SharedWire, SharedWires, SwitchAttachment, TvAttachment
from amity_harness.theater import OnCommand, TheaterFailure, TheaterWatch, views

# Once the equipment reaches its expected state, watch every wire this long.
HOLD_SECONDS = 3
# After that, a finished repair sends nothing more for this long.
QUIET_SECONDS = 5
KEY_HOLD_MS = 600
# Seconds between two quick choices. 0 is as soon as the web page allows, about
# 200 ms on the bench.
QUICK_CHOICES = (0, 0.3, 0.6)


def _forget_addresses(main, *players):
    """Leave no found address to select when the adapter defaults are restored."""
    for player in players:
        player.power_off()
    main.scan_hdmi()


@contextmanager
def _theater(*, remote, behind_switch=False):
    """TV input 1 leads to the receiver, TV input 2 to a console.

    Each path has its own adapter. The receiver's input 1 is a plain player.
    Its input 2 leads through another adapter to a nested player. A projector
    with the TV's own name is alone on a further adapter. One Amity owns all
    four adapters, or a member owns the one between the TV and the receiver.
    With ``behind_switch``, a CEC switch is on the receiver's input 2 and the
    nested player's adapter on the switch's input 1.
    """
    main = DUT("amity-dut")
    member = DUT("amity-dut-2") if remote else None
    outer = (member or main).tentacle(0)
    first = 0 if remote else 1
    nested, second, separate = main.tentacle(first), main.tentacle(first + 1, tv_input=2), main.tentacle(first + 2)

    tv = TvComponent(outer.front, "Theater TV")
    tv_input = TvAttachment(tv, second.front)
    avr = AvrComponent(outer.back, "Theater AVR")
    avr_input = AvrAttachment(avr, nested.front)
    plain = PlaybackComponent(avr, "Plain Player", port=1, address_type="tuner")
    plain_input = PlaybackAttachment(plain, nested.front, address=CecAddress(3, "1.1.0.0"))
    nested_address = "1.2.1.0" if behind_switch else "1.2.0.0"
    nested_player = PlaybackComponent(nested.back, "Nested Player", address=CecAddress(4, nested_address))
    console = PlaybackComponent(second.back, "Console")
    projector = TvComponent(separate.front, tv.name)
    observed = (tv, tv_input, avr, avr_input, plain, plain_input, nested_player, console, projector)
    receiver_wire = [(avr, avr_input), (plain, plain_input)]
    switch = None
    if behind_switch:
        switch = SwitchComponent(avr, "HDMI Switch", port=2)
        receiver_wire.append((switch, SwitchAttachment(switch, nested.front, address=CecAddress(14, "1.2.0.0"))))
        observed += receiver_wire[-1]

    members = (member,) if remote else ()
    with TestBed(main, *members, *observed, members=members) as bed:
        if remote:
            # The main's adapters have claimed. A member claims when it joins,
            # so its adapters then find the main's addresses in use.
            wires = SharedWires(bed, SharedWire(second.front, outer.front, [(tv_input, tv)]),
                                SharedWire(nested.front, outer.back, [(there, here) for here, there in receiver_wire]))
            wires.reserve()
            main.add_amity(member)
            wires.join()
            # A member's adapters take their HDMI addresses from the equipment
            # they find. The main started without it: scan, then select what
            # was found.
            main.scan_hdmi()
            for connection, address in ((nested, nested_address), (second, "2.0.0.0")):
                setting = main.front_physical_address(connection.index, address)
                setting.assert_address(detected=address, selected=address)
            bed.add_cleanup(lambda: _forget_addresses(main, nested_player, console))
        else:
            wires = SharedWires(bed, SharedWire(outer.front, second.front, [(tv, tv_input)]),
                                SharedWire(outer.back, nested.front, receiver_wire))
            wires.restart_main(main)
        scan = main.scan_hdmi()
        scan.assert_contains(*observed)
        for component in observed:
            scan.assert_on(component, component.endpoint)
        yield SimpleNamespace(main=main, bed=bed, tv=tv, tv_input=tv_input, avr=avr, avr_input=avr_input,
                              plain=plain, nested_player=nested_player, console=console, projector=projector, switch=switch,
                              equipment=(tv, avr, plain, nested_player, console, projector))


def _woken_equipment_report(room, *, remote):
    """Ordinary traffic that makes up for the relay's one frame time.

    The adapter in front of the receiver hears the nested adapter's Active
    Source a frame late. Hold up the last step it waits for: on one Amity the
    nested adapter's next frame to its own player, otherwise the front
    adapter's own frame to the TV.
    """
    device = room.tv if remote else room.nested_player
    address = device.address.physical.to_bytes(2, "big") + bytes([device.device_type])
    listener, opcode = (room.avr, 0x44) if remote else (room.tv, 0x82)
    return OnCommand(listener, opcode, lambda: device.send(15, 0x84, address))


def _shared_wire(*, remote):
    failures = []
    with _theater(remote=remote) as room:
        tv, avr, plain, nested, console, projector = room.equipment

        def act(step, action, *, on, inputs=None, hold=HOLD_SECONDS):
            """Take one user action and judge every command that followed it."""
            nested_starts = action == nested_activity.start
            with (TheaterWatch(room.bed.session, room.equipment, hold=hold) as watch,
                  _woken_equipment_report(room, remote=remote) if nested_starts else nullcontext()):
                action()
                failures.extend(watch.violations(step, on=on, inputs=inputs))

        def intrude():
            """The plain player announces itself although it is not selected."""
            announcement = plain.activate()
            assert announcement.ok
            plain.wait_for_standby_after(announcement, within=0.250)

        def still_on():
            return tuple(component for component in room.equipment if component.power == PowerState.ON)

        create = room.main.create_activity
        plain_activity = create("Plain player", display=tv, audio=avr, source=plain)
        nested_activity = create("Nested player", display=tv, audio=avr, source=nested)
        # The same TV and the same receiver, selected through their other adapter.
        console_activity = create("Console", display=room.tv_input, audio=avr, source=console)
        nested_sound = create("Nested player and sound", display=tv, audio=room.avr_input, source=nested)
        projector_activity = create("Projector", display=projector, audio=avr, source=plain)

        # In standby, a player that announces itself is sent back to Standby.
        announcement = plain.activate()
        assert announcement.ok
        plain.wait_for_power(PowerState.STANDBY, since=announcement.timestamp_ns, command="standby",
                             broadcast=True, after=announcement, within=0.250)

        # The nested adapter's own Active Source is not a source theft.
        act("Start the nested player from standby", nested_activity.start,
            on=(tv, avr, nested), inputs={tv: 1, avr: 2})
        act("The plain player intrudes on the nested player", intrude, on=still_on())
        act("Turn the nested player off", nested_activity.standby, on=(), hold=0)
        act("Start the plain player", plain_activity.start, on=(tv, avr, plain), inputs={tv: 1, avr: 1}, hold=0)
        act("Switch from the plain to the nested player", nested_activity.start,
            on=(tv, avr, nested), inputs={tv: 1, avr: 2})
        act("Turn the nested player off again", nested_activity.standby, on=(), hold=0)

        # One TV behind two adapters stays on, whichever adapter serves it.
        act("Start the plain player again", plain_activity.start,
            on=(tv, avr, plain), inputs={tv: 1, avr: 1}, hold=0)
        act("Switch from the plain player to the console", console_activity.start,
            on=(tv, avr, console), inputs={tv: 2})
        act("The plain player intrudes on the console", intrude, on=still_on())
        act("Switch from the console to the plain player", plain_activity.start,
            on=(tv, avr, plain), inputs={tv: 1, avr: 1})
        act("Turn the TV and receiver off", plain_activity.standby, on=())

        # The same for one receiver behind two adapters.
        act("Start the plain player with sound", plain_activity.start,
            on=(tv, avr, plain), inputs={tv: 1, avr: 1}, hold=0)
        act("Switch to the receiver's other adapter", nested_sound.start,
            on=(tv, avr, nested), inputs={tv: 1, avr: 2})
        act("Switch back to the receiver's first adapter", plain_activity.start,
            on=(tv, avr, plain), inputs={tv: 1, avr: 1})

        # A different display with the TV's name is a second device.
        act("Switch from the TV to the projector", projector_activity.start,
            on=(projector, avr, plain), inputs={avr: 1})
        act("Switch from the projector to the TV", plain_activity.start,
            on=(tv, avr, plain), inputs={tv: 1, avr: 1})
        act("Turn everything off", plain_activity.standby, on=())

    if failures:
        raise TheaterFailure("; ".join(failures))


def test_shared_wire():
    _shared_wire(remote=False)


def test_shared_wire_consortium():
    _shared_wire(remote=True)


def _shared_wire_theft(*, remote):
    """Another player takes over a receiver whose wire has two adapters.

    Amity turns that player off and sets up the current source again, also when
    the source is reached through the receiver's other adapter. The current
    source's own announcement, which both adapters hear, is not a theft.
    """
    failures = []
    with _theater(remote=remote) as room, room.main.pair_ble_keyboard() as keyboard:
        tv, avr, plain, nested, console, _ = room.equipment
        # The plain player as the nested player's adapter hears it.
        _, plain_input = views(plain)

        def act(step, action, *, on, inputs=None, hold=HOLD_SECONDS, quiet=False):
            """Take one action and judge every command that followed it."""
            with TheaterWatch(room.bed.session, room.equipment, hold=hold) as watch:
                action()
                failures.extend(watch.violations(step, on=on, inputs=inputs, quiet=quiet))

        def settled(step, **expected):
            act(f"{step}: nothing follows", lambda: None, hold=QUIET_SECONDS, quiet=True, **expected)

        def announce(component):
            announcement = component.activate()
            assert announcement.ok

        def take_over():
            """The plain player starts by itself and the receiver follows it."""
            seen = len(avr.routing_events)
            announce(plain)
            assert any(routing["physical_address"] == plain.address.physical and routing["transport"] == "virtual"
                       and routing["applied"] for routing in avr.routing_events[seen:]), \
                "The receiver did not follow the player that took over"

        def hold_select(step, source):
            try:
                keyboard.press(Key.SELECT, duration_ms=KEY_HOLD_MS).assert_received_by(source)
            except (AssertionError, TimeoutError) as error:
                failures.append(f"{step}: Select did not reach {source.name}: {error}")

        create = room.main.create_activity
        nested_activity = create("Nested player", display=tv, audio=avr, source=nested)
        console_activity = create("Console", display=room.tv_input, audio=avr, source=console)
        # The plain player, selected through the receiver's other adapter.
        other_adapter = create("Plain player, other adapter", display=tv, audio=avr, source=plain_input)

        watching = {"on": (tv, avr, nested), "inputs": {tv: 1, avr: 2}}
        act("Start the nested player", nested_activity.start, **watching)
        for attempt in ("first", "second"):
            step = f"The plain player takes over from the nested player, {attempt} time"
            act(step, take_over, **watching)
            settled(step, **watching)
            hold_select(step, nested)
        # The TV's own menu or tuner is the user's choice.
        act("The TV shows its own menu", lambda: announce(tv), hold=QUIET_SECONDS, quiet=True, on=watching["on"])
        # A receiver may announce its own address. The activity goes through it.
        act("The receiver announces itself", lambda: announce(avr), hold=QUIET_SECONDS, quiet=True, **watching)
        act("Turn the nested player off", nested_activity.standby, on=(), hold=0)

        # The receiver is not on the way to this source, so only the TV's
        # input counts.
        watching = {"on": (tv, avr, console), "inputs": {tv: 2}}
        act("Start the console", console_activity.start, **watching)
        step = "The plain player takes over from the console"
        act(step, take_over, **watching)
        settled(step, **watching)
        hold_select(step, console)
        act("Turn the console off", console_activity.standby, on=(), hold=0)

        watching = {"on": (tv, avr, plain), "inputs": {tv: 1, avr: 1}}
        act("Start the plain player through the other adapter", other_adapter.start, **watching)
        step = "The current player announces itself"
        act(step, lambda: announce(plain), **watching)
        settled(step, **watching)
        hold_select(step, plain_input)
        act("Turn the plain player off", other_adapter.standby, on=())

    if failures:
        raise TheaterFailure("; ".join(failures))


def test_shared_wire_theft():
    _shared_wire_theft(remote=False)


def test_shared_wire_theft_consortium():
    _shared_wire_theft(remote=True)


def test_shared_wire_theft_behind_switch():
    """A player takes over a receiver whose current source is behind a CEC switch.

    The member hears the theft and has no part in the way to the source. The
    main's adapter has the source, but the switch hides from it what the
    receiver shows. Only repairing the activity on both brings the source back.
    """
    failures = []
    with _theater(remote=True, behind_switch=True) as room:
        tv, avr, plain, nested, *_ = room.equipment
        activity = room.main.create_activity("Nested player", display=tv, audio=avr, source=nested)

        def act(step, action, *, on, inputs=None, hold=HOLD_SECONDS, quiet=False):
            """Take one action and judge every command that followed it."""
            with TheaterWatch(room.bed.session, (*room.equipment, room.switch), hold=hold) as watch:
                action()
                failures.extend(watch.violations(step, on=(*on, room.switch), inputs=inputs, quiet=quiet))

        def take_over():
            """The plain player starts by itself and the receiver follows it."""
            seen = len(avr.routing_events)
            assert plain.activate().ok
            assert any(routing["physical_address"] == plain.address.physical and routing["applied"]
                       for routing in avr.routing_events[seen:]), "The receiver did not follow the player that took over"

        watching = {"on": (tv, avr, nested), "inputs": {tv: 1, avr: 2, room.switch: 1}}
        act("Start the nested player", activity.start, **watching)
        for attempt in ("first", "second"):
            step = f"The plain player takes over, {attempt} time"
            act(step, take_over, **watching)
            act(f"{step}: nothing follows", lambda: None, hold=QUIET_SECONDS, quiet=True, **watching)
        act("Turn the nested player off", activity.standby, on=())

    if failures:
        raise TheaterFailure("; ".join(failures))


def test_shared_wire_quick_choice():
    """A second choice replaces an activity that is still starting.

    The sources belong to different Amities, and both reach the TV and the
    receiver. Whatever the first choice still sends, the TV and the receiver
    end on the second one's inputs and only its equipment stays on. From Off,
    the players do not announce themselves when their input is requested. An
    announcement is one more chance to notice a late request.
    """
    failures = []
    with _theater(remote=True) as room:
        tv, avr, plain, nested, console, _ = room.equipment
        create = room.main.create_activity
        # The member serves the plain player, the main the other two.
        activities = {plain: create("Plain player", display=tv, audio=avr, source=plain),
                      nested: create("Nested player", display=tv, audio=avr, source=nested),
                      console: create("Console", display=room.tv_input, audio=avr, source=console)}
        inputs = {plain: {tv: 1, avr: 1}, nested: {tv: 1, avr: 2}, console: {tv: 2}, None: {}}

        def act(step, action, source, *, hold=2, **judgement):
            """Take one action and judge every command until the end of the hold."""
            on = () if source is None else (tv, avr, source)
            with TheaterWatch(room.bed.session, room.equipment, hold=hold) as watch:
                action()
                failures.extend(watch.violations(step, on=on, inputs=inputs[source], **judgement))

        def choose(first, second, after):
            pending = activities[first].start_pending()
            if second is None:
                activities[first].standby_instead(pending, after=after)
            else:
                activities[second].start_instead(pending, after=after)

        def quick(first, second, after, *, running="Off"):
            step = (f"From {running}: {first.name}, then {'Off' if second is None else second.name} "
                    f"{f'{after * 1000:.0f} ms later' if after else 'at once'}")
            act(step, lambda: choose(first, second, after), second, replaced=(tv, avr, first))
            act(f"{step}: nothing follows", lambda: None, second, hold=3, quiet=True)

        plain.answers_requests = nested.answers_requests = False
        for after in QUICK_CHOICES:
            for first, second in ((plain, nested), (nested, plain)):
                quick(first, second, after)
                act("Turn everything off", activities[second].standby, None, hold=0)
        plain.answers_requests = nested.answers_requests = True

        act("Start the console", activities[console].start, console, hold=0)
        running = console
        for first, second, after in ((plain, nested, 0), (plain, console, 0.3), (nested, plain, 0.3), (nested, None, 0)):
            quick(first, second, after, running=running.name)
            running = second
        quick(plain, None, 0.3)

    if failures:
        raise TheaterFailure("; ".join(failures))
