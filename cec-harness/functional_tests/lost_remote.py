"""A paired remote that comes back without its key controls nothing until its user pairs it again."""

from contextlib import contextmanager

from amity_harness import CecAddress, DUT, TestBed, PlaybackComponent, PowerState
from amity_harness.ble_input import BLEInputEvidence
from amity_harness.lost_remote import RemoteWithoutKey
from amity_harness.remotes_page import RemotesPage


@contextmanager
def _playing(main, player):
    """A source-only activity; yields its scan and a check that a remote's Select reaches the source."""
    scan = main.scan_hdmi()
    scan.assert_contains_only(player)
    scan.assert_on(player, player.endpoint)
    with main.create_activity("Functional lost remote", display=None, source=player) as activity:
        started = activity.start()
        player.wait_for_power(PowerState.ON, since=started)
        activity.assert_active()

        def assert_controls(*remotes):
            with BLEInputEvidence(main, scan, player) as evidence:
                for remote in remotes:
                    evidence.assert_tap(remote, player)

        yield scan, assert_controls
        activity.assert_active()
        stopped = activity.standby()
        player.wait_for_power(PowerState.STANDBY, since=stopped, command="standby")


def _player(main):
    return PlaybackComponent(main.tentacle(0).back, "Lost Remote", address=CecAddress(4, 0x1000))


def test_remote_forgot_pairing():
    """A remote that forgot its pairing is refused until Unpair and Pair, then works as before."""
    main = DUT("amity-dut")
    player = _player(main)
    with (TestBed(main, player), main.pair_ble_keyboard() as remote,
          _playing(main, player) as (scan, assert_controls), RemotesPage(main) as page):
        # Control: a remote that keeps its key reconnects and works after every sleep.
        assert_controls(remote)
        remote.sleep()
        page.assert_paired(remote)
        remote.wake()
        assert_controls(remote)

        remote.sleep()
        with RemoteWithoutKey(remote, scan) as returned:
            returned.assert_refused()
            page.assert_pairing_lost(remote)
        remote.unpair()
        remote.pair()
        assert_controls(remote)
        page.assert_paired(remote)
        remote.sleep()
        remote.wake()
        assert_controls(remote)


def test_remote_imitated():
    """A device that imitates a sleeping remote is refused, and the remote itself still works afterwards."""
    main = DUT("amity-dut")
    player = _player(main)
    with (TestBed(main, player), main.pair_ble_keyboard() as remote,
          _playing(main, player) as (scan, assert_controls), RemotesPage(main) as page):
        assert_controls(remote)
        remote.sleep()
        with RemoteWithoutKey(remote, scan, imitated=True) as imitation:
            # BlueZ still has the bond, so it asks for security as soon as the
            # main connects; the remote that forgot its pairing never does.
            imitation.assert_refused().assert_security_first()
        # The remote kept its key and needs no new pairing.
        remote.wake()
        assert_controls(remote)
        page.assert_paired(remote)


def test_two_remotes_one_forgot_pairing():
    """While either of two remotes is refused, the other keeps working and reconnecting."""
    main = DUT("amity-dut")
    player = _player(main)
    with (TestBed(main, player), main.pair_ble_keyboard() as first, main.pair_ble_keyboard() as second,
          _playing(main, player) as (scan, assert_controls), RemotesPage(main) as page):
        assert_controls(first, second)
        # Paired again, the later remote is still the later one, so the next
        # round loses the earlier one.
        for lost, kept in ((second, first), (first, second)):
            lost.sleep()
            with RemoteWithoutKey(lost, scan) as returned:
                returned.assert_key_requested()
                assert_controls(kept)
                kept.sleep()
                kept.wake()
                assert_controls(kept)
                returned.assert_refused(alone=False)
                page.assert_pairing_lost(lost, paired=(kept,))
            lost.unpair()
            lost.pair()
            assert_controls(lost, kept)
            page.assert_paired(first, second)
