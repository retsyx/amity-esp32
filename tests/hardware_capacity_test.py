#!/usr/bin/env python3
"""Keep board menus and release tooling within shared limits."""
from pathlib import Path
import re
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]


def capacity(header):
    values = re.findall(r'^#define\s+AMITY_MAX_TENTACLES\s+([1-9][0-9]*)\s*$', header, re.M)
    assert len(values) == 1, 'Missing or ambiguous canonical hardware capacity'
    return int(values[0])


def check_kconfig(maximum, source):
    assert not re.search(r'^\s*(choice|if)\b', source, re.M), 'Every board runs the same build'
    menus = [(int(label), int(slot)) for label, slot in re.findall(
        r'^menu "HDMI adapter ([0-9]+) \(stable connector ([0-9]+)\)"$', source, re.M)]
    assert menus == [(slot + 1, slot) for slot in range(maximum)], 'Connector menus differ'
    expected = {f'AMITY_TENTACLE{slot}_{side}_GPIO' for slot in range(maximum) for side in ('FRONT', 'BACK')}
    fields = re.findall(r'^config (AMITY_TENTACLE[0-9]+_[A-Z_]+)$', source, re.M)
    assert len(fields) == len(expected) and set(fields) == expected, 'Connector GPIO fields differ'
    assert all(int(slot) < maximum for slot in re.findall(r'AMITY_TENTACLE([0-9]+)_', source)), 'Out-of-range connector reference'


def check_tooling(maximum, tooling):
    assert tooling['MAX_TENTACLES'] == maximum and tooling['MAX_CEC_PORTS'] == 2 * maximum, 'Release tooling capacity differs'
    assert tooling['PROFILE'] == f'esp32s3-development-{maximum}t-v1', 'Profile identity differs'


class HardwareCapacityTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = (ROOT / 'components/amity_system/include/amity/hardware_limits.hpp').read_text()
        cls.maximum = capacity(cls.header)
        cls.kconfig = (ROOT / 'main/Kconfig.projbuild').read_text()
        cls.tooling = runpy.run_path(str(ROOT / 'tools/hardware_profile.py'))

    def test_production_sources_agree(self):
        check_kconfig(self.maximum, self.kconfig)
        check_tooling(self.maximum, self.tooling)

    def test_ordinary_build_keeps_the_identity_of_installed_boards(self):
        # An installed board refuses an update whose identity differs from its
        # own, so a changed default pin or name leaves it needing a USB install.
        pins = dict(re.findall(r'^config (AMITY_\w+_GPIO)\n(?:    .*\n)*?    default (\S+)$', self.kconfig, re.M))
        self.assertEqual(len(pins), 2 * self.maximum + 1)
        self.assertEqual(self.tooling['default_config'](), pins)
        self.assertEqual(self.tooling['identity'](self.tooling['descriptor'](pins)),
                         ('esp32s3-development-4t-v1', '88f260b0368b703f60c87d93289f8f193a6b0e8c100b2ac4378bc6ecfdcda9a0'))
        defaults = (ROOT / 'sdkconfig.defaults').read_text()
        self.assertNotRegex(defaults, r'CONFIG_AMITY_(BOARD|TENTACLE)', 'main/Kconfig.projbuild holds the board pins')


if __name__ == '__main__':
    unittest.main()
