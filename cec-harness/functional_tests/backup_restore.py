"""A main accepts its own backup again after it is factory-reset."""

from amity_harness import AvrComponent, DUT, PlaybackComponent, PowerState, TestBed, TvComponent
from amity_harness.backup import MainFactoryReset, download_backup, restore_backup


def _scan(main, equipment):
    scan = main.scan_hdmi()
    scan.assert_contains_only(*equipment)
    for component in equipment:
        scan.assert_on(component, component.endpoint)


def _exercise(movie, game, tv, avr, disc, console):
    """Each activity commands its own player; the shared TV and AVR stay on between them."""
    for component in (tv, avr, disc, console):
        component.assert_power(PowerState.STANDBY)
    started = movie.start()
    for component in (tv, avr, disc):
        component.wait_for_power(PowerState.ON, since=started)
    tv.wait_for_amity_input(since=started)
    avr.wait_for_input(disc, since=started)
    console.assert_power(PowerState.STANDBY)
    changed = game.start()
    disc.wait_for_power(PowerState.STANDBY, since=changed, command="standby", directed=True)
    console.wait_for_power(PowerState.ON, since=changed)
    avr.wait_for_input(console, since=changed)
    for component in (tv, avr):
        component.assert_power(PowerState.ON)
    stopped = game.standby()
    for component in (tv, avr, console):
        component.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")
    disc.assert_power(PowerState.STANDBY)


def test_backup_restore_after_factory_reset():
    main = DUT("amity-dut")
    tentacle = main.tentacle(0)
    tv = TvComponent(tentacle.front, "Backup TV")
    avr = AvrComponent(tentacle.back, "Backup AVR")
    disc = PlaybackComponent(avr, "Backup Disc", port=1)
    console = PlaybackComponent(avr, "Backup Console", port=2, address_type="tuner")
    equipment = (tv, avr, disc, console)

    with TestBed(main, *equipment):
        _scan(main, equipment)
        with main.create_activity("Backup movie", display=tv, audio=avr, source=disc) as movie:
            with main.create_activity("Backup game", display=tv, audio=avr, source=console) as game:
                backup = download_backup(main)

        # Both activities are now deleted. The same file brings them back while
        # the board has not been reset.
        restored = restore_backup(main, backup, movie, game)
        _exercise(*restored, *equipment)

        # The same board, reset and set up again, must accept it as well.
        MainFactoryReset(main).reset()
        _scan(main, equipment)
        restored = restore_backup(main, backup, movie, game)
        _exercise(*restored, *equipment)
