"""The Pi's Bluetooth adapters keep a stable order whatever their hci numbers."""

import asyncio
import fcntl
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness.bluetooth import bluetooth_adapters
from amity_harness.ble_keyboard_worker import BlueZKeyboard


class BluetoothAdapterTests(unittest.TestCase):
    def sysfs(self, root, adapters):
        devices, classes = root / "devices", root / "class"
        classes.mkdir(parents=True)
        for name, device in adapters.items():
            entry = classes / name
            entry.mkdir()
            if device is not None:
                (devices / device).mkdir(parents=True)
                (entry / "device").symlink_to(devices / device)
        return classes

    def test_built_in_controller_precedes_usb_adapters_whatever_its_number(self):
        with tempfile.TemporaryDirectory() as directory:
            classes = self.sysfs(Path(directory), {
                "hci0": "platform/axi/xhci-hcd.1/usb3/3-1/3-1:1.0",
                "hci1": "platform/soc/107d50c000.serial/serial0/serial0-0",
                "hci2": "platform/axi/xhci-hcd.0/usb1/1-2/1-2:1.0",
                "hci0:64": "connection",
                "hci3": None,
            })
            self.assertEqual(bluetooth_adapters(classes), ["hci1", "hci2", "hci0"])
            self.assertEqual(bluetooth_adapters(Path(directory) / "missing"), [])

    def test_keyboard_worker_takes_the_first_adapter_no_other_keyboard_holds(self):
        with tempfile.TemporaryDirectory() as directory, \
                patch("amity_harness.ble_keyboard_worker.tempfile.gettempdir", return_value=directory), \
                patch("amity_harness.ble_keyboard_worker.bluetooth_adapters", return_value=["hci1", "hci0"]):
            held = os.open(Path(directory) / "amity-ble-hci1.lock", os.O_CREAT | os.O_RDWR, 0o600)
            fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
            try:
                keyboard = BlueZKeyboard(None)
                self.assertIsNone(keyboard.adapter)
                keyboard._claim_adapter()
                self.assertEqual(keyboard.adapter, "/org/bluez/hci0")
                with self.assertRaisesRegex(RuntimeError, "Every Bluetooth adapter"):
                    BlueZKeyboard(None)._claim_adapter()
                with self.assertRaises(BlockingIOError):
                    BlueZKeyboard("hci1")._claim_adapter()
                os.close(keyboard._lock)
                explicit = BlueZKeyboard("hci0")
                explicit._claim_adapter()
                self.assertEqual(explicit.adapter, "/org/bluez/hci0")
                os.close(explicit._lock)
            finally:
                os.close(held)
        with patch("amity_harness.ble_keyboard_worker.bluetooth_adapters", return_value=[]):
            with self.assertRaisesRegex(RuntimeError, "no Bluetooth adapter"):
                BlueZKeyboard(None)._claim_adapter()
        with self.assertRaises(ValueError):
            BlueZKeyboard("usb0")

    def test_agent_approves_only_a_new_peer_on_another_held_keyboard_adapter(self):
        # BlueZ sends every pairing confirmation to its newest default agent.
        peer = "/org/bluez/hci1/dev_24_0A_C4_12_34_56"
        device = {"Adapter": "/org/bluez/hci1", "Connected": True, "Paired": False, "Bonded": False}
        keyboard = BlueZKeyboard("hci0")

        async def objects():
            return {peer: {"org.bluez.Device1": dict(device)}}

        keyboard._objects = objects
        with tempfile.TemporaryDirectory() as directory, \
                patch("amity_harness.ble_keyboard_worker.tempfile.gettempdir", return_value=directory):
            with self.assertRaisesRegex(RuntimeError, "No test keyboard"):
                asyncio.run(keyboard.authorize_other_keyboard(peer))
            held = os.open(Path(directory) / "amity-ble-hci1.lock", os.O_CREAT | os.O_RDWR, 0o600)
            try:
                with self.assertRaisesRegex(RuntimeError, "No test keyboard"):
                    asyncio.run(keyboard.authorize_other_keyboard(peer))
                fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
                asyncio.run(keyboard.authorize_other_keyboard(peer))
                for change in ({"Bonded": True}, {"Paired": True}, {"Connected": False},
                               {"Adapter": "/org/bluez/hci2"}):
                    with self.subTest(change=change):
                        device.update(change)
                        with self.assertRaisesRegex(RuntimeError, "not a new connection"):
                            asyncio.run(keyboard.authorize_other_keyboard(peer))
                        device.update({"Adapter": "/org/bluez/hci1", "Connected": True,
                                       "Paired": False, "Bonded": False})
                with self.assertRaisesRegex(RuntimeError, "No test keyboard"):
                    asyncio.run(keyboard.authorize_other_keyboard("/org/bluez/hci1/dev_bad"))
            finally:
                os.close(held)
            # The probe never keeps a lock it acquires.
            probe = os.open(Path(directory) / "amity-ble-hci1.lock", os.O_RDWR)
            fcntl.flock(probe, fcntl.LOCK_EX | fcntl.LOCK_NB)
            os.close(probe)


if __name__ == "__main__":
    unittest.main()
