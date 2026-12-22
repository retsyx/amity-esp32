"""Eight devices of one HomeKit home use Amity at the same time."""

from amity_harness import DUT, TestBed, TvComponent, AvrComponent, PlaybackComponent, PowerState, Key
from amity_harness.homekit_home import HomeKitHome, switch_activity
from amity_harness.homekit_input import _input_slots, _key, _standby

# Devices of the home, then connections that never prove a pairing. The small
# home checks the same steps with four connections in all; HomeKit requires
# an accessory to serve at least eight devices.
HOMES = ((2, 2), (8, 20))
# HomeKit's Right Arrow.
RIGHT = 7
# A complete activity change, well beyond its usual one or two seconds.
CHANGE_SECONDS = 10


class Theater:
    """The equipment, its two activities and the one that is current."""

    def __init__(self, main, tv, avr, players):
        self.main, self.tv, self.avr, self.players = main, tv, avr, players
        self.scan = self.activities = self.slots = None
        self.current = None

    def switch(self, home, number):
        """Change the activity on one device: its CEC commands, then every device's notice."""
        previous, self.current = self.current, 0 if self.current is None else 1 - self.current
        player = self.players[self.current]

        def expect(action):
            if previous is None:
                for component in (self.tv, self.avr):
                    component.wait_for_power(PowerState.ON, since=action, timeout=CHANGE_SECONDS)
            else:
                self.players[previous].wait_for_power(PowerState.STANDBY, since=action, timeout=CHANGE_SECONDS,
                                                      command="standby", directed=True)
            player.wait_for_power(PowerState.ON, since=action, timeout=CHANGE_SECONDS)
            self.avr.wait_for_input(player, since=action, timeout=CHANGE_SECONDS)
            self.tv.wait_for_amity_input(since=action, timeout=CHANGE_SECONDS)

        activity = self.activities[self.current]
        switch_activity(home, number, self.scan, activity, self.slots[activity.activity_id], expect)

    def press(self, home, number):
        device = home.device(number)
        _key(home, self.main, self.players[self.current], Key.RIGHT, lambda: device.send_key(RIGHT))

    def standby(self, home, number):
        stopped = _standby(home.device(number), self.main, self.scan)
        for component in (self.tv, self.avr, self.players[self.current]):
            component.wait_for_power(PowerState.STANDBY, since=stopped, timeout=CHANGE_SECONDS, command="standby")
        self.current = None
        home.assert_notified("active", 0, since=stopped, sender=number)


def _use(theater, devices, idle):
    with HomeKitHome(theater.main) as home:
        theater.slots = _input_slots(home, theater.main, theater.activities)
        home.open_devices(devices)
        for number in range(1, devices + 1):
            theater.switch(home, number)
            theater.press(home, number)
        home.assert_connected("while the home used it")

        home.open_idle(idle)
        for number in range(1, devices + 1):
            theater.press(home, number)
        home.reopen(devices)
        # Two senders, so that each device hears of another's change.
        for number in (1, devices):
            theater.switch(home, number)
        home.close_idle()

        theater.standby(home, 1)
        home.assert_connected("while the home used it")
        home.remove()


def test_homekit_devices():
    main = DUT("amity-dut")
    connection = main.tentacle(0)
    tv = TvComponent(connection.front, "Home TV")
    avr = AvrComponent(connection.back, "Home AVR")
    first = PlaybackComponent(avr, "Home First", port=1)
    second = PlaybackComponent(avr, "Home Second", port=2, address_type="tuner")
    components = (tv, avr, first, second)
    theater = Theater(main, tv, avr, (first, second))
    with TestBed(main, *components):
        theater.scan = main.scan_hdmi()
        theater.scan.assert_contains_only(*components)
        for component in components:
            theater.scan.assert_on(component, component.endpoint)
        with main.create_activity("Home first", display=tv, source=first, audio=avr) as one:
            with main.create_activity("Home second", display=tv, source=second, audio=avr) as two:
                theater.activities = (one, two)
                for devices, idle in HOMES:
                    _use(theater, devices, idle)
                # Amity can join a home again after eight devices left it.
                with HomeKitHome(main) as home:
                    home.open_devices(1)
                    theater.switch(home, 1)
                    theater.press(home, 1)
                    theater.standby(home, 1)
                    home.remove()
