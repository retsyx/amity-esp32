"""How soon Amity answers on a CEC wire after another device's message."""

from statistics import median
import time

from amity_harness import Frame
from amity_harness.pin_observation import PinObservation
from functional_tests.hdmi_scan import scanned_devices

QUESTIONS = 20
START_BIT_MS, BIT_MS = 4.5, 2.4
# From the start of the last bit of another device's message, HDMI-CEC lets a
# new sender start after five bit periods. Only one that sent the last message
# itself waits for seven. The harness samples the wire every 0.1 ms.
NEW_SENDER, SAME_SENDER = 5, 7


def _periods_waited(question, reply):
    """Bit periods from the start of the question's last bit to the reply."""
    last_bit_ms = START_BIT_MS + (10 * len(question.raw) - 1) * BIT_MS
    return ((reply.started_ns - question.started_ns) / 1e6 - last_bit_ms) / BIT_MS


def test_reply_timing():
    """An answer that is ready starts as soon as CEC allows, and never sooner."""
    with scanned_devices() as (dut, tv, _, _):
        amity = dut.last_scan.initiators[tv.gpio]
        question = Frame(tv.address.logical, amity, 0x8f)
        standby = Frame(amity, tv.address.logical, 0x90, bytes([1]))
        with PinObservation(tv, scan=dut.last_scan) as pins:
            # A message is complete once the next one begins, so the last
            # question only closes the answer before it.
            for _ in range(QUESTIONS + 1):
                assert tv.send(question.destination, question.opcode).ok
                time.sleep(0.2)
            waited, after = [], pins.started_ns
            for _ in range(QUESTIONS):
                asked = pins.first_frame(question.raw, after=after)
                answered = pins.first_frame(standby.raw, after=asked.started_ns)
                waited.append(_periods_waited(asked, answered))
                after = answered.started_ns
        measured = ", ".join(f"{periods:.2f}" for periods in sorted(waited))
        assert min(waited) > NEW_SENDER - 0.25, f"Amity answered too soon, in bit periods: {measured}"
        # Amity takes a few milliseconds to prepare an answer, so a few may start later.
        assert median(waited) < (NEW_SENDER + SAME_SENDER) / 2, f"Amity let others go first, in bit periods: {measured}"
