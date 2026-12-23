"""Compare the inputs both home apps offer, using their real controllers."""

import time

from .components import PowerState
from . import homekit_input, matter_input
from .qualified_names import observe_no_control


# An applied save republishes the inputs from the main's own task.
PUBLISH_SECONDS = 5


class HomeInputs:
    """One Matter and one HomeKit controller of the same main.

    An activity has one input number, its Matter index. HomeKit identifiers
    cannot be zero and are that number plus one.
    """

    def __init__(self, main, matter, homekit):
        if matter.dut is not main or homekit.dut is not main:
            raise ValueError("Both home controllers must belong to the same main")
        self.main, self.matter, self.homekit = main, matter, homekit

    def _note(self, checks):
        bed = self.main._testbed
        if not hasattr(bed, "control_observations"):
            bed.control_observations = []
        bed.control_observations.append({"kind": "home_inputs", "checks": checks})

    def assert_listed(self, *names, timeout=PUBLISH_SECONDS):
        """Require both apps to list exactly these activities, each by its own name.

        Returns each activity's input number.
        """
        expected = sorted(names)
        deadline = time.monotonic() + timeout
        while True:
            listed = {"matter": [(row["index"], row["name"]) for row in self.matter.read_inputs()["inputs"]],
                      "homekit": [(row["index"] - 1, row["name"]) for row in self.homekit.read_inputs()["inputs"]]}
            checks = []
            for interface, rows in listed.items():
                found = [name for _, name in rows]
                checks.append({"interface": interface,
                               "inputs": [{"index": index, "name": name} for index, name in sorted(rows)],
                               "missing": [name for name in expected if name not in found],
                               "unexpected": sorted(name for name in found if name not in expected),
                               "passed": sorted(found) == expected and len({index for index, _ in rows}) == len(rows)})
            complete = all(check["passed"] for check in checks)
            if complete and sorted(listed["matter"]) == sorted(listed["homekit"]):
                self._note(checks)
                return {name: index for index, name in listed["matter"]}
            if time.monotonic() >= deadline:
                self._note(checks)
                if complete:
                    raise AssertionError("Matter and HomeKit give the same activities different inputs")
                raise AssertionError("; ".join(
                    f"{check['interface']} lacks inputs for {check['missing']} and offers {check['unexpected']}"
                    for check in checks if not check["passed"]) + " after the activities were saved")
            time.sleep(min(.25, max(0, deadline - time.monotonic())))

    def select(self, interface, activity, number):
        """Select an input in one app; both must then report it as the running one."""
        if interface == "matter":
            action = matter_input._select(self.matter, activity, number)
        elif interface == "homekit":
            action = homekit_input._select(self.homekit, activity, number + 1)
        else:
            raise ValueError("Select an input with matter or homekit")
        current = self.matter.read_inputs()["current_input"]
        state = self.homekit.read_state()
        if current != number or state != {"active": True, "current_input": number + 1, "speaker_active": True}:
            raise AssertionError("The home apps disagree on the running activity's input")
        return action

    def standby(self, interface, scan):
        module, accessory = {"matter": (matter_input, self.matter),
                             "homekit": (homekit_input, self.homekit)}[interface]
        return module._standby(accessory, self.main, scan)

    def assert_refused(self, numbers, scan, *components, hold):
        """Neither app may select these inputs; Amity must send nothing for ``hold`` seconds."""
        numbers = tuple(numbers)
        if not numbers:
            raise ValueError("Name the inputs that must be refused")
        checks = []
        with observe_no_control(scan, *components, duration=hold) as quiet:
            for number in numbers:
                statuses = {"matter": self.matter.select_input(number),
                            "homekit": self.homekit.select_input(number + 1)}
                checks.append({"kind": "unused_input", "index": number, **statuses,
                               "passed": all(status != 0 for status in statuses.values())})
            self._note(checks)
            if not all(check["passed"] for check in checks):
                raise AssertionError("A home app accepted an input that no activity uses")
            quiet.assert_clear()
        for component in components:
            component.assert_power(PowerState.STANDBY)
