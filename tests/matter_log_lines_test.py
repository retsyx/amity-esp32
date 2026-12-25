#!/usr/bin/env python3
"""Check that the built firmware leaves the Matter SDK's routine lines out of the log.

Amity keeps 24 KB of log. The SDK's lines about every router advertisement and
every step of a Wi-Fi reconnect filled it within hours or minutes. They must not
be in the image, while the SDK's warnings and errors and Amity's own lines about
the Wi-Fi connection must. Requires a firmware build. An existing sdkconfig keeps
the log level it was made with; remove it to take the one in sdkconfig.defaults.

Usage: matter_log_lines_test.py [firmware image]
"""
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
CHIP = Path(os.environ.get('ESP_MATTER_PATH', Path.home() / '.espressif/v6.1/esp-matter')) / 'connectedhomeip/connectedhomeip/src/platform/ESP32'
SOURCES = ('ConnectivityManagerImpl_WiFi.cpp', 'PlatformManagerImpl.cpp', 'route_hook/ESP32RouteHook.c', 'route_hook/ESP32RouteTable.c')
# Lines of the SDK that report a failure, and Amity's own.
KEPT = ('esp_wifi_connect() failed: ', 'Invalid ND6 option length', 'Cannot allocate route entry',
        'Wi-Fi disconnected: reason=%u RSSI=%d dBm\n', 'Wi-Fi associated: channel=%u\n', 'Administration: https://')


def lines(macros):
    """Return the text, up to its first argument, of every line that the SDK sources log with these macros."""
    source = ''.join((CHIP / name).read_text() for name in SOURCES)
    texts = re.findall(r'\b(?:' + macros + r')\(\s*\w+,\s*"((?:\\.|[^"\\%])*)', source)
    return {text for text in texts if len(text) >= 8}


def logged(text, data):
    """Return whether the image holds a log line's text, which begins a string or follows ESP-IDF's time and tag."""
    return any(start + text.encode() in data for start in (b'\0', b') %s: '))


# In an outage Amity leaves this error of the SDK out of its log by its text.
skipped = '"Failed to get configured network when updating network status'
assert skipped in (CHIP / 'NetworkCommissioningDriver.cpp').read_text(), f'The Matter SDK no longer logs {skipped}"'
image = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'build/amity.bin'
if not image.is_file():
    raise SystemExit(f'{image} is missing; build the firmware first')
data = image.read_bytes()
routine = lines('ChipLogProgress|ChipLogDetail|ESP_LOGI')
for expected in ('Received RIO', 'Next WiFi station reconnect in ', 'WiFi station state change: ', 'Posting ESPSystemEvent: Wifi Event with eventId : '):
    assert expected in routine, f'The Matter SDK no longer logs {expected!r}; review the log level'
found = sorted(text for text in routine if logged(text, data))
assert not found, f'{image} logs {len(found)} routine lines of the Matter SDK: {found}'
missing = [text for text in KEPT if not logged(text, data)]
assert not missing, f'{image} no longer logs {missing}'
print(f'PASS the firmware leaves out {len(routine)} routine lines of the Matter SDK and keeps its errors and the Wi-Fi reasons')
