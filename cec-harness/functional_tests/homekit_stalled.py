"""A HomeKit home keeps its control of Amity while another connection stalls."""

from contextlib import contextmanager
import time

from amity_harness import DUT, Key, PlaybackComponent, PowerState, TestBed, TvComponent
from amity_harness.homekit_home import HomeKitHome
from amity_harness.homekit_input import _input_slots, _key, _select, _standby

# HomeKit's Right Arrow.
RIGHT = 7
# An ordinary answer takes a fraction of a second; the radio can delay it.
ANSWER_SECONDS = 2
# Amity gives a request's head five seconds to arrive.
SLOW_REQUEST_SECONDS = 5 + ANSWER_SECONDS
# Amity waits ten seconds for a device to take a part of an answer, and ten more
# when the device took some of that part.
VANISHED_SECONDS = 20 + ANSWER_SECONDS
# Amity waits five seconds for a connection to take a part of an answer, and five
# more when it took some of that part. It sends the answers before that one first.
UNREAD_SECONDS = 10 + 2 * ANSWER_SECONDS
# Longer than a request's head may take, without any request.
QUIET_SECONDS = 6


@contextmanager
def _home(devices):
    """A home whose devices are connected while its one activity is current.

    Yields the home and a function that presses Right on device 1, which Amity
    must answer in time and pass on to the player.
    """
    main = DUT("amity-dut")
    connection = main.tentacle(0)
    tv = TvComponent(connection.front, "Stall TV")
    player = PlaybackComponent(connection.back, "Stall Player")
    with TestBed(main, tv, player):
        scan = main.scan_hdmi()
        scan.assert_contains_only(tv, player)
        for component in (tv, player):
            scan.assert_on(component, component.endpoint)
        with main.create_activity("Stalled home", display=tv, source=player) as activity, HomeKitHome(main) as home:
            started = _select(home, activity, _input_slots(home, main, (activity,))[activity.activity_id])
            for component in (tv, player):
                component.wait_for_power(PowerState.ON, since=started)
            home.open_devices(devices)

            def press(seconds, when):
                _key(home, main, player, Key.RIGHT, lambda: home.send_key_in_time(1, RIGHT, seconds, when))

            press(ANSWER_SECONDS, "before a connection stalled")
            yield home, press
            home.assert_connected("while another connection stalled")
            _standby(home.device(1), main, scan)


def test_homekit_slow_request():
    with _home(1) as (home, press):
        home.open_slow_request()
        press(SLOW_REQUEST_SECONDS, "beside a request that arrives slowly")
        time.sleep(QUIET_SECONDS)
        home.assert_slow_request_closed()
        press(ANSWER_SECONDS, "after a quiet period")


def test_homekit_vanished_device():
    with _home(2) as (home, press):
        home.vanish(2)
        press(VANISHED_SECONDS, "after another device vanished")
        home.assert_answer_unsent(2)
        press(ANSWER_SECONDS, "once Amity had given up the vanished device")
        home.reopen(2)


def test_homekit_unread_answers():
    with _home(1) as (home, press):
        home.open_unread_requests()
        press(UNREAD_SECONDS, "beside a connection that reads no answers")
        time.sleep(UNREAD_SECONDS)
        home.assert_unread_requests_closed()
        press(ANSWER_SECONDS, "after a connection that read no answers")
