"""One TV and one receiver, each with two Amity adapters on its shared CEC wire."""

from contextlib import contextmanager, nullcontext
from types import SimpleNamespace

from amity_harness import (AvrAttachment, AvrComponent, CecAddress, DUT, PlaybackComponent, PowerState, TestBed,
                           TvComponent)
from amity_harness.shared_wire import PlaybackAttachment, SharedWire, SharedWires, TvAttachment
from amity_harness.theater import OnCommand, TheaterFailure, TheaterWatch

# Once the equipment reaches its expected state, watch every wire this long.
HOLD_SECONDS = 3


@contextmanager
def _theater(*, remote):
    """TV input 1 leads to the receiver, TV input 2 to a console.

    Each path has its own adapter. The receiver's input 1 is a plain player.
    Its input 2 leads through another adapter to a nested player. A projector
    with the TV's own name is alone on a further adapter. One Amity owns all
    four adapters, or a member owns the one between the TV and the receiver.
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
    nested_player = PlaybackComponent(nested.back, "Nested Player", address=CecAddress(4, "1.2.0.0"))
    console = PlaybackComponent(second.back, "Console")
    projector = TvComponent(separate.front, tv.name)
    observed = (tv, tv_input, avr, avr_input, plain, plain_input, nested_player, console, projector)

    members = (member,) if remote else ()
    with TestBed(main, *members, *observed, members=members) as bed:
        if remote:
            # The main's adapters have claimed. A member claims when it joins,
            # so its adapters then find the main's addresses in use.
            wires = SharedWires(bed, SharedWire(second.front, outer.front, [(tv_input, tv)]),
                                SharedWire(nested.front, outer.back, [(avr_input, avr), (plain_input, plain)]))
            wires.reserve()
            main.add_amity(member)
            wires.join()
            # A member's adapters take their HDMI addresses from the equipment
            # they find. The main started without it: scan, then select what
            # was found.
            main.scan_hdmi()
            for connection, address in ((nested, "1.2.0.0"), (second, "2.0.0.0")):
                setting = main.front_physical_address(connection.index, address)
                setting.assert_address(detected=address, selected=address)
        else:
            wires = SharedWires(bed, SharedWire(outer.front, second.front, [(tv, tv_input)]),
                                SharedWire(outer.back, nested.front, [(avr, avr_input), (plain, plain_input)]))
            wires.restart_main(main)
        scan = main.scan_hdmi()
        scan.assert_contains(*observed)
        for component in observed:
            scan.assert_on(component, component.endpoint)
        yield SimpleNamespace(main=main, bed=bed, tv=tv, tv_input=tv_input, avr=avr, avr_input=avr_input,
                              plain=plain, nested_player=nested_player, console=console, projector=projector,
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
