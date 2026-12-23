#!/usr/bin/env python3
"""Check that the page stays usable for recovery when the saved configuration cannot be read."""
import json
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Event, Thread
from playwright.sync_api import expect, sync_playwright
from web_member_update_ui import BUNDLE, IDENTITY, IMAGE, OLD, OLD_IDENTITY, VERSION

ROOT = Path(__file__).resolve().parents[1]
MAIN, MEMBER, BOOT, NEXT_BOOT = (f'{n:032x}' for n in (2, 3, 5, 6))
UNREADABLE = (409, dict(code='configuration_unavailable', error='Amity could not read its saved configuration.'))
READABLE = (200, dict(version=1, activities=[], device_choices=[], expected_config_revision='1', expected_presentation_revision='1'))
fixture = dict(editor=UNREADABLE, boot=BOOT, updated=False, reads=[], posts=[], hold=None)


class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT / 'components/web_admin/assets'), **kwargs)

    def log_message(self, *args):
        pass

    def reply(self, data, status=200):
        data = data if isinstance(data, bytes) else json.dumps(data).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if not self.path.startswith('/api/'):
            return super().do_GET()
        fixture['reads'].append(self.path)
        readable = fixture['editor'][0] == 200
        if self.path == '/api/activity-editor' and fixture['hold']:
            assert fixture['hold'].wait(10), 'The held editor read was not released'
        if self.path == '/api/activity-editor' or (self.path == '/api/activity-editor/status' and not readable):
            return self.reply(fixture['editor'][1], fixture['editor'][0])
        config = dict(version=4, controller_octopus_id=MAIN, components=[], activities=[], octopuses=[dict(octopus_id=MAIN, supported_tentacles=4)])
        updated = fixture['updated']
        values = {'/api/setup': dict(required=False, hostname='amity-main', version=VERSION if updated else OLD, ready=True,
                                     image_elf_sha256=IDENTITY if updated else OLD_IDENTITY, boot_id=fixture['boot'], update_manifest_required=True),
                  '/api/system': dict(octopus_id=MAIN, hostname='amity-main', named_devices=[dict(octopus_id=MAIN, hostname='amity-main'), dict(octopus_id=MEMBER, hostname='amity-bedroom')],
                                      membership=dict(peers=[])),
                  '/api/updates/cohort': dict(phase='distributing', automatic=False, firmware_version=VERSION, image_elf_sha256=IDENTITY, error='', image_bytes=str(len(IMAGE)),
                                              targets=[dict(octopus_id=octopus, phase='uploading', offset='0') for octopus in (MAIN, MEMBER)]),
                  '/api/remotes': dict(ready=True, max_remotes=2, remotes=[]), '/api/matter': dict(fabrics=[]), '/api/homekit': dict(available=False),
                  '/api/logs': b'fixture log\n'}
        if readable:
            values['/api/config'] = config
            values['/api/activity-editor/status'] = dict(version=OLD, hostname='amity-main', ready=True, current_activity=-1, discovering=False,
                                                         discovery_generation=1, expected_config_revision='1', expected_state_revision='1',
                                                         expected_boot_id=BOOT, wifi_connected=False, devices=[], device_choices=[])
        if self.path in values:
            return self.reply(values[self.path])
        return self.reply(dict(code='configuration_unavailable', error='Equipment configuration needs recovery.'), 409)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        if self.path == '/api/login':
            return self.reply(dict(token='recovery-fixture'))
        fixture['posts'].append((self.path, body))
        return self.reply(dict(ok=True))


def main():
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    Thread(target=server.serve_forever, daemon=True).start()

    try:
        with sync_playwright() as p:
            browser = p.chromium.launch(headless=True)
            page = browser.new_page(viewport=dict(width=320, height=800))
            page.set_default_timeout(10000)
            errors, dialogs = [], []
            page.on('pageerror', lambda error: errors.append(str(error)))
            page.on('dialog', lambda dialog: (dialogs.append(dialog.message), dialog.accept()))

            def log_in():
                page.locator('#password').fill('fixture')
                page.locator('#password').press('Enter')

            def taken():
                posts, fixture['posts'] = fixture['posts'], []
                return posts

            def recovery_page():
                expect(page.locator('#configurationError')).to_be_visible()
                expect(page.locator('#configurationError')).to_contain_text('can’t read its saved configuration')
                expect(page.locator('#login')).to_be_hidden()
                assert page.locator('#admin h3:visible').all_text_contents() == ['Diagnostics', 'Update Firmware', 'Password', 'Factory Reset']
                # Nothing that needs the configuration is offered.
                expect(page.locator('nav, #backup, #restore, #saveActivities, #addActivity, #discover').locator('visible=true')).to_have_count(0)
                expect(page.locator('#notice')).not_to_have_class('popup')
                expect(page.locator('#diagnostics')).to_have_text(f'Firmware {OLD}Remote Not paired')

            def whole_page():
                expect(page.locator('#addActivity')).to_be_visible()
                expect(page.locator('#configurationError')).to_be_hidden()
                page.locator('[data-tab=advanced]').click()
                expect(page.locator('#backup')).to_be_visible()
                page.locator('[data-tab=activities]').click()

            page.goto(f'http://127.0.0.1:{server.server_port}/')
            log_in()
            recovery_page()
            page.reload()
            recovery_page()
            for width in (320, 430, 1280):
                page.set_viewport_size(dict(width=width, height=800))
                assert page.evaluate('document.documentElement.scrollWidth <= innerWidth'), width
            fixture['reads'].clear()
            for _ in range(3):
                page.evaluate('poll()')
                page.wait_for_function('() => !polling')
            assert set(fixture['reads']) == {'/api/remotes'}, fixture['reads']
            recovery_page()
            assert taken() == []
            # A poll while the page is still opening adds no second message.
            fixture.update(hold=Event(), reads=[])
            page.reload(wait_until='commit')
            page.wait_for_function('() => typeof poll === "function" && token')
            page.evaluate('poll()')
            assert '/api/activity-editor/status' in fixture['reads']
            fixture['hold'].set()
            recovery_page()
            fixture['hold'] = None
            print('PASS an unreadable configuration opens only the recovery controls, after login and on reload')

            with page.expect_download() as download:
                page.locator('#logs').click()
            assert download.value.suggested_filename == 'amity.log'
            page.locator('#reboot').click()
            expect(page.locator('#message')).to_have_text('Restarting Amity.')
            assert taken() == [('/api/reboot', b'{}')]
            # The page stays open over restarts that make the configuration
            # readable and unreadable again.
            fixture['editor'] = READABLE
            log_in()
            whole_page()
            fixture['reads'].clear()
            page.evaluate('poll()')
            page.wait_for_function('() => !polling')
            assert '/api/activity-editor/status' in fixture['reads'], fixture['reads']
            page.locator('[data-tab=advanced]').click()
            page.locator('#reboot').click()
            expect(page.locator('#message')).to_have_text('Restarting Amity.')
            assert taken() == [('/api/reboot', b'{}')]
            fixture['editor'] = UNREADABLE
            log_in()
            recovery_page()
            page.locator('#newPassword').fill('replacement')
            page.locator('#confirmNewPassword').fill('replacement')
            page.get_by_role('button', name='Change password', exact=True).click()
            expect(page.locator('#message')).to_have_text('Password changed.')
            assert [path for path, _ in taken()] == ['/api/password']
            log_in()
            recovery_page()
            page.locator('#factoryReset').click()
            expect(page.locator('#message')).to_contain_text('Factory reset started.')
            assert [(path, json.loads(body)) for path, body in taken()] == [('/api/factory-reset', dict(confirm=True))]
            print('PASS logs, restart, password and factory reset work without a configuration')

            page.reload()
            log_in()
            recovery_page()
            dialogs.clear()
            page.locator('#firmware').set_input_files(dict(name='amity-update.bin', mimeType='application/octet-stream', buffer=BUNDLE))
            expect(page.locator('#firmwareUpdateTargets strong')).to_have_text(['amity-main', 'amity-bedroom'])
            fixture.update(boot=NEXT_BOOT, updated=True)
            expect(page.locator('#message')).to_contain_text(f'Firmware update complete. Amity is running version {VERSION}.', timeout=30000)
            assert dialogs == [f'Current version is {OLD}.\nInstall firmware {VERSION}?'], dialogs
            assert taken() == [('/api/firmware', BUNDLE)]
            print('PASS firmware can be updated without a configuration')

            fixture.update(editor=READABLE, updated=False)
            page.reload()
            log_in()
            whole_page()
            print('PASS a readable configuration opens the whole page')

            # Only an unreadable configuration is treated as one.
            for status in (409, 503):
                fixture['editor'] = (status, dict(error=f'Amity is busy ({status}).'))
                page.reload()
                expect(page.locator('#message')).to_have_text(f'Amity is busy ({status}).')
                expect(page.locator('#admin')).to_be_hidden()
            print('PASS other failures keep their own message')
            assert not errors, errors
            browser.close()
    finally:
        server.shutdown()


if __name__ == '__main__':
    main()
