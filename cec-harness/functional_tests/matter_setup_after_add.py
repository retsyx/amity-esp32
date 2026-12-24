"""Matter setup can be opened again after a search for a new Amity took its place."""

import time

from amity_harness import DUT, TestBed
from amity_harness.matter_advertisements import MatterAdvertisements
from amity_harness.matter_pairing import MatterPairing
from amity_harness.membership import searching_for_amity


def _start_pairing(pairing, radio):
    """Press Start pairing; the main must be on the air."""
    pressed = time.monotonic_ns()
    pairing.open()
    radio.assert_heard(since=pressed)


def test_matter_setup_after_add():
    """A cancelled Add leaves Matter setup closed, and Start pairing opens it again."""
    main = DUT("amity-dut")
    with TestBed(main), MatterPairing(main) as pairing, MatterAdvertisements(main) as radio:
        radio.assert_silent()
        _start_pairing(pairing, radio)
        with searching_for_amity(main):
            # The search needs Bluetooth for itself.
            radio.assert_silent(after_stop=True)
        reported_open = pairing.reported_open()
        _start_pairing(pairing, radio)
        if reported_open:
            raise AssertionError("After the cancelled Add, the main reported Matter setup as open while it was not")
        pairing.stop()
        radio.assert_silent(after_stop=True)
