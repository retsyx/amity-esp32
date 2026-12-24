"""Matter pairing beside Bluetooth remotes: it opens while they sleep, not by itself at boot, and lets them back in."""

from contextlib import contextmanager
import time

from amity_harness import CecAddress, DUT, TestBed, PlaybackComponent, PowerState
from amity_harness.ble_input import BLEInputEvidence
from amity_harness.matter_advertisements import MatterAdvertisements
from amity_harness.matter_pairing import MatterPairing
from amity_harness.silent_device import SilentMatterDevice

# From the restarted main's first ready answer: how long its Matter setup may
# take to open by itself, and so how long it must stay closed beside a remote.
BOOT_SETUP_SECONDS = 30
# A phone may take its time before it sends the setup code. This is longer than
# the ten seconds that a board waiting to be added gives a silent device.
SLOW_PHONE_SECONDS = 12


@contextmanager
def _playing(main, player):
    """A source-only activity; yields a check that a remote's Select reaches the source."""
    scan = main.scan_hdmi()
    scan.assert_contains_only(player)
    scan.assert_on(player, player.endpoint)
    with main.create_activity("Functional Matter pairing", display=None, source=player) as activity:
        started = activity.start()
        player.wait_for_power(PowerState.ON, since=started)
        activity.assert_active()

        def assert_controls(remote):
            with BLEInputEvidence(main, scan, player) as evidence:
                evidence.assert_tap(remote, player)

        yield assert_controls
        activity.assert_active()
        stopped = activity.standby()
        player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def _assert_opens(pairing, radio):
    """Press Start pairing once; the main must be on the air whatever its answer says."""
    started = time.monotonic_ns()
    try:
        pairing.open()
    finally:
        radio.assert_heard(since=started)


def _assert_boots_closed(pairing, radio, player, remote, reconnect):
    """Restart; the remote works again by itself, and Matter setup never opens."""
    pressed = time.monotonic_ns()
    ready = pairing.restart(remotes=(remote,))
    try:
        reconnect()
        with _playing(pairing.main, player) as assert_controls:
            assert_controls(remote)
    except Exception:
        # Open setup also keeps a remote from reconnecting; name that cause.
        radio.assert_not_heard(since=pressed)
        raise
    radio.assert_not_heard(since=pressed, until=ready + BOOT_SETUP_SECONDS * 1_000_000_000)


def test_matter_pairing_remote_asleep():
    """Start pairing works while the only remote sleeps, and a second controller joins."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Matter Sleeper", address=CecAddress(4, 0x1000))
    with TestBed(main, player), MatterPairing(main) as pairing, pairing.paired_keyboard() as remote:
        with _playing(main, player) as assert_controls:
            assert_controls(remote)
            with MatterAdvertisements(main) as radio:
                # Control: with the remote awake and connected, pairing opens,
                # the remote keeps working, and pairing closes.
                radio.assert_silent()
                _assert_opens(pairing, radio)
                assert_controls(remote)
                pairing.stop()
                radio.assert_silent(after_stop=True)

                remote.sleep()
                _assert_opens(pairing, radio)
                pairing.stop()
                radio.assert_silent(after_stop=True)
            remote.wake()
            assert_controls(remote)

            # Pairing also ends by itself once a second controller has joined.
            remote.sleep()
            pairing.open()
            added = pairing.add_controller()
            pairing.remove(added)
            remote.wake()
            assert_controls(remote)


def test_matter_pairing_one_remote_asleep():
    """One sleeping remote must not block pairing while another remote is in use."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Matter Remotes", address=CecAddress(4, 0x1000))
    with (TestBed(main, player), MatterPairing(main) as pairing,
          pairing.paired_keyboard() as awake, pairing.paired_keyboard() as asleep):
        with _playing(main, player) as assert_controls:
            for remote in (awake, asleep):
                assert_controls(remote)
            asleep.sleep()
            with MatterAdvertisements(main, keyboard=asleep) as radio:
                radio.assert_silent()
                _assert_opens(pairing, radio)
                assert_controls(awake)
                pairing.stop()
                radio.assert_silent(after_stop=True)
            asleep.wake()
            for remote in (asleep, awake):
                assert_controls(remote)


def test_matter_pairing_unpair_remote():
    """A remote unpaired while pairing is open is gone at once, also after a restart, and can be paired again."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Matter Unpair", address=CecAddress(4, 0x1000))
    with TestBed(main, player), MatterPairing(main) as pairing:
        with pairing.paired_keyboard() as remote, MatterAdvertisements(main) as radio:
            with _playing(main, player) as assert_controls:
                assert_controls(remote)
                radio.assert_silent()
                _assert_opens(pairing, radio)
                remote.unpair()
                # Unpairing did not close the setup that it had to wait for.
                radio.assert_heard(since=time.monotonic_ns())
                pairing.stop()
                radio.assert_silent(after_stop=True)
                remote.pair()
                assert_controls(remote)
            _assert_opens(pairing, radio)
            remote.unpair()
        # Setup is still open when the main restarts. The remote must not come back.
        pairing.restart()
        with pairing.paired_keyboard() as remote, _playing(main, player) as assert_controls:
            assert_controls(remote)


def test_matter_pairing_silent_device():
    """A device that connects during pairing and stays silent does not keep a remote from reconnecting after it."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Matter Silent", address=CecAddress(4, 0x1000))
    with TestBed(main, player), MatterPairing(main) as pairing, pairing.paired_keyboard() as remote:
        with _playing(main, player) as assert_controls:
            assert_controls(remote)
            remote.sleep()
            with SilentMatterDevice(main) as silent:
                pairing.open()
                silent.connect()
                silent.assert_kept(SLOW_PHONE_SECONDS)
                pairing.stop()
                try:
                    remote.wake()
                except Exception:
                    # A device that is still connected is the cause; name it.
                    silent.assert_dropped(within=silent.seconds())
                    raise
                assert_controls(remote)


def test_matter_setup_at_boot_paired_remote():
    """Without a Matter pairing, a main opens setup at boot only if no remote is paired."""
    main = DUT("amity-dut")
    player = PlaybackComponent(main.tentacle(0).back, "Matter Boot", address=CecAddress(4, 0x1000))
    with TestBed(main, player), MatterPairing(main) as pairing:
        # Control: without a paired remote, the restarted main opens setup.
        with MatterAdvertisements(main) as radio:
            radio.assert_silent()
            pairing.remove_last()
            radio.assert_heard(since=pairing.restart(), timeout=BOOT_SETUP_SECONDS)
            pairing.stop()
            radio.assert_silent(after_stop=True)
        with pairing.paired_keyboard() as remote:
            remote.sleep()
            with MatterAdvertisements(main) as radio:
                radio.assert_silent()
                # The remote sleeps through one restart and is awake during the next.
                _assert_boots_closed(pairing, radio, player, remote, remote.wake)
                _assert_boots_closed(pairing, radio, player, remote, remote.assert_reconnected)
                remote.sleep()
                _assert_opens(pairing, radio)
            # The bench's controller joins through that window.
            pairing.restore()
            remote.wake()
            with _playing(main, player) as assert_controls:
                assert_controls(remote)
