"""An abandoned firmware upload must be proved stored, ended and without effect."""

from contextlib import contextmanager
from pathlib import Path
import socket
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from amity_harness import PowerState
from amity_harness import firmware
from amity_harness.firmware import abandoned_upload
from functional_tests import firmware_upgrade
from unit_tests.virtual_time import use_virtual_time


IMAGE = 'b2' * 32
OWNER = 'a' * 12


class _Connection:
    def __init__(self, host, port, *, timeout, context):
        self.origin, self.context = (host, port), context
        self.calls, self.options, self.sent = [], [], b''
        self.sock = SimpleNamespace(setsockopt=lambda *option: self.options.append(option))

    def connect(self):
        self.calls.append('connect')

    def putrequest(self, *request):
        self.calls.append(request)

    def putheader(self, *header):
        self.calls.append(header)

    def endheaders(self):
        self.calls.append('endheaders')

    def send(self, data):
        self.sent += data

    def close(self):
        self.calls.append('close')


class AbandonedUploadTests(unittest.TestCase):
    def setUp(self):
        self.clock = use_virtual_time(self)
        self.bundle = SimpleNamespace(data=bytes(1024 * 1024), version='0.1.133', image_bytes=1000000,
                                      image_elf_sha256=IMAGE)
        self.health = [dict(boot_id='1' * 32, image_elf_sha256='a1' * 32, version='0.1.134')] * 2
        self.uploading = self.job('uploading')
        self.jobs = [self.uploading, self.job('failed')]
        self.connections = []
        self.main = SimpleNamespace(name='amity-dut', url='https://amity.local', _token='token', _ssl_context=object(),
                                    identity=SimpleNamespace(device_id=OWNER), authenticate=lambda: None,
                                    request=self.request)
        patcher = patch.object(firmware.http.client, 'HTTPSConnection', self.connection)
        patcher.start()
        self.addCleanup(patcher.stop)

    @staticmethod
    def job(phase, *, offset=200000, image=IMAGE):
        return dict(phase=phase, image_elf_sha256=image, targets=[dict(octopus_id=OWNER, offset=str(offset))])

    def connection(self, *arguments, **options):
        self.connections.append(_Connection(*arguments, **options))
        return self.connections[-1]

    def request(self, path):
        if path == '/api/setup':
            return self.health.pop(0)
        self.assertEqual(path, '/api/updates/cohort')
        self.assertIn('close', self.connections[0].calls)
        return self.jobs.pop(0) if len(self.jobs) > 1 else self.jobs[0]

    def upload(self):
        with abandoned_upload(self.main, self.bundle):
            self.assertNotIn('close', self.connections[0].calls)

    def test_a_part_of_the_file_is_sent_and_the_connection_closed_after_the_body(self):
        self.upload()
        sent, = self.connections
        self.assertEqual(sent.origin, ('amity.local', 443))
        self.assertIs(sent.context, self.main._ssl_context)
        self.assertEqual(sent.options, [(socket.SOL_SOCKET, socket.SO_SNDBUF, 16 * 1024)])
        self.assertEqual(sent.calls[:2], ['connect', ('POST', '/api/firmware')])
        self.assertEqual(dict(sent.calls[2:-2]), {
            'Accept': 'application/json', 'Content-Type': 'application/octet-stream', 'Authorization': 'Bearer token',
            'X-Amity-Confirm-Version': '0.1.134', 'Content-Length': str(len(self.bundle.data))})
        self.assertEqual(sent.calls[-2:], ['endheaders', 'close'])
        self.assertEqual(len(sent.sent), 256 * 1024)

    def test_a_failed_body_still_closes_the_connection(self):
        with self.assertRaisesRegex(RuntimeError, 'body'):
            with abandoned_upload(self.main, self.bundle):
                raise RuntimeError('body')
        self.assertEqual(self.connections[0].calls[-1], 'close')

    def test_missing_evidence_fails(self):
        for jobs, health, message in (
                ([self.uploading], None, 'still waits'),
                ([dict(phase='idle', targets=[])], None, 'did not store'),
                ([self.job('failed', offset=0)], None, 'did not store'),
                ([self.job('failed', image='c3' * 32)], None, 'did not store'),
                ([self.job('distributing')], None, 'did not store'),
                ([self.job('failed')], dict(boot_id='2' * 32, image_elf_sha256='a1' * 32), 'restarted')):
            with self.subTest(jobs=jobs, health=health):
                self.setUp()
                self.jobs = jobs
                if health is not None:
                    self.health = [self.health[0], health]
                with self.assertRaisesRegex(AssertionError, message):
                    self.upload()

    def test_a_short_file_is_refused_before_anything_is_sent(self):
        self.bundle.data = bytes(256 * 1024)
        with self.assertRaises(ValueError):
            self.upload()
        self.assertEqual(self.connections, [])


class _Player:
    def __init__(self, *, late=False, deaf=False):
        self.power, self.late, self.deaf = PowerState.STANDBY, late, deaf
        self.updating = False
        self.announced = []

    def assert_power(self, power):
        assert self.power == power

    def checkpoint(self):
        return len(self.announced)

    def activate(self):
        self.power = PowerState.ON
        self.announced.append(self.updating)
        if not self.updating and not self.deaf:
            self.power = PowerState.STANDBY
        return SimpleNamespace(ok=True)

    def wait_for_power(self, power, *, since, command, broadcast):
        assert (since, command, broadcast) == (1, 'standby', True)
        if self.power != power:
            raise AssertionError('no fresh Standby')


class AbandonedUpdateScenarioTests(unittest.TestCase):
    def run_scenario(self, player):
        dut, bundle = object(), object()

        @contextmanager
        def devices():
            yield dut, _Player(), _Player(), player

        @contextmanager
        def upload(main, update):
            self.assertEqual((main, update), (dut, bundle))
            player.updating = True
            yield
            player.updating = False
            if player.late:
                player.power = PowerState.STANDBY

        with (patch.object(firmware_upgrade, 'scanned_devices', devices),
              patch.object(firmware_upgrade, 'abandoned_upload', upload),
              patch.object(firmware_upgrade, 'current_config', lambda: SimpleNamespace(firmware='update')),
              patch.object(firmware_upgrade.FirmwareBundle, 'load', lambda path: bundle),
              patch.object(firmware_upgrade.time, 'sleep', lambda seconds: None)):
            firmware_upgrade.test_firmware_abandoned()

    def test_player_stays_on_and_a_new_announcement_counts(self):
        player = _Player()
        self.run_scenario(player)
        self.assertEqual(player.announced, [True, False])

    def test_late_standby_fails(self):
        with self.assertRaisesRegex(AssertionError, 'announced during the update'):
            self.run_scenario(_Player(late=True))

    def test_a_main_that_no_longer_listens_fails(self):
        with self.assertRaisesRegex(AssertionError, 'no fresh Standby'):
            self.run_scenario(_Player(deaf=True))


if __name__ == '__main__':
    unittest.main()
