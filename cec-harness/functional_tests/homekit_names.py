"""Names that a HomeKit app gives to inputs and to the TV."""

from amity_harness import DUT, PlaybackComponent, TestBed, TvComponent
from amity_harness.home_inputs import HomeInputs
from amity_harness.homekit import HomeKitAccessory
from amity_harness.matter import MatterAccessory

# A request spells the quotes and backslashes of these names with escapes. A
# name can have 63 bytes; the longest one here takes twice as many to send.
INPUT_NAMES = ('Kid "A" \\ Café', '"' * 63)
TV_NAME = 'Den "big" \\ TV'


def _accepted(*statuses):
    if any(status != 0 for status in statuses):
        raise AssertionError(f"HomeKit refused a valid name: {statuses}")


def _saved_name(main, activity):
    """The input's name in the main's saved configuration, which its backup has too."""
    name, = [slot["alias"] for slot in main.request("/api/config")["external_slots"]
             if slot["activity_id"] == activity.activity_id and not slot["tombstone"]]
    return name


def test_homekit_names():
    """An input and the TV get exactly the names that were typed in the app."""
    main = DUT("amity-dut")
    tentacle = main.tentacle(0)
    tv = TvComponent(tentacle.front, "Names TV")
    player = PlaybackComponent(tentacle.back, "Names Player")
    with TestBed(main, tv, player):
        scan = main.scan_hdmi()
        scan.assert_contains_only(tv, player)
        for component in (tv, player):
            scan.assert_on(component, component.endpoint)
        with (main.create_activity("Names renamed", display=tv, source=player) as renamed,
              main.create_activity("Names kept", display=tv, source=player) as kept,
              MatterAccessory(main) as matter, HomeKitAccessory(main) as homekit):
            home = HomeInputs(main, matter, homekit)
            number = home.assert_listed(renamed.name, kept.name)[renamed.name]
            for name in INPUT_NAMES:
                _accepted(*homekit.edit_inputs([(number + 1, "name", name)]))
                if home.assert_listed(name, kept.name)[name] != number:
                    raise AssertionError("Another input got the new name")
                saved = _saved_name(main, renamed)
                if saved != name:
                    raise AssertionError(f"The main saved the input name {name!r} as {saved!r}")
            before = homekit.read_name()
            try:
                _accepted(homekit.set_name(TV_NAME))
                reported = homekit.read_name()
            finally:
                _accepted(homekit.set_name(before))
            if reported != TV_NAME:
                raise AssertionError(f"HomeKit reports the TV name {TV_NAME!r} as {reported!r}")
