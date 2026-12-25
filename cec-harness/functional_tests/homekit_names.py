"""Names and visibility that a HomeKit app gives to inputs, and the TV's name."""

from amity_harness import DUT, PlaybackComponent, TestBed, TvComponent
from amity_harness.home_inputs import HomeInputs
from amity_harness.homekit import HomeKitAccessory
from amity_harness.homekit_input import INVALID_VALUE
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


def _presentation_revision(main):
    """Goes up by one with every save that changes a name or what home apps show."""
    return int(main.request("/api/config")["presentation_revision"])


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


def test_homekit_edits_in_one_request():
    """Several input edits of one request are one save, and each gets its own result."""
    main = DUT("amity-dut")
    tentacle = main.tentacle(0)
    tv = TvComponent(tentacle.front, "Edits TV")
    player = PlaybackComponent(tentacle.back, "Edits Player")
    with TestBed(main, tv, player):
        scan = main.scan_hdmi()
        scan.assert_contains_only(tv, player)
        for component in (tv, player):
            scan.assert_on(component, component.endpoint)
        with (main.create_activity("Edits first", display=tv, source=player) as first,
              main.create_activity("Edits second", display=tv, source=player) as second,
              main.create_activity("Edits third", display=tv, source=player) as third,
              MatterAccessory(main) as matter, HomeKitAccessory(main) as homekit):
            home = HomeInputs(main, matter, homekit)
            numbers = home.assert_listed(first.name, second.name, third.name)
            before = _presentation_revision(main)
            # An empty name is not valid. The edits before and after it are.
            statuses = homekit.edit_inputs([(numbers[first.name] + 1, "name", "Edits renamed"),
                                            (numbers[second.name] + 1, "name", ""),
                                            (numbers[third.name] + 1, "hidden", True)])
            if statuses != [0, INVALID_VALUE, 0]:
                raise AssertionError(f"HomeKit gave the edits of one request the results {statuses}")
            listed = home.assert_listed("Edits renamed", second.name)
            if listed != {"Edits renamed": numbers[first.name], second.name: numbers[second.name]}:
                raise AssertionError("Another input got the edits")
            saves = _presentation_revision(main) - before
            if saves != 1:
                raise AssertionError(f"The main saved the edits of one HomeKit request {saves} times")
            _accepted(*homekit.edit_inputs([(numbers[third.name] + 1, "hidden", False)]))
            home.assert_listed("Edits renamed", second.name, third.name)
