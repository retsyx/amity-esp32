"""The Pi's Bluetooth adapters in a stable order.

Kernel hci numbers follow probe order, so a USB adapter can take hci0 from the
built-in controller, or lose it on another boot. Order adapters by hardware
instead: the built-in controller first, then USB adapters by port.
"""

from pathlib import Path
import re


SYSFS = Path("/sys/class/bluetooth")


def bluetooth_adapters(root=SYSFS):
    """BlueZ adapter names such as ``hci1``: built-in first, then USB by port."""
    adapters = []
    for entry in Path(root).glob("hci*"):
        # Connections also appear here, as hciN:handle.
        if re.fullmatch(r"hci[0-9]+", entry.name) is None:
            continue
        try:
            device = str((entry / "device").resolve(strict=True))
        except OSError:
            continue
        adapters.append((re.search(r"/usb[0-9]+/", device) is not None, device, entry.name))
    return [name for _, _, name in sorted(adapters)]
