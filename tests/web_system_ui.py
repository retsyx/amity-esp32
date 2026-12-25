#!/usr/bin/env python3
"""Check the baseline interface and main/added-device management list."""
import argparse
import json
import os
import re
from copy import deepcopy
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Event, Thread
from playwright.sync_api import sync_playwright, expect

ROOT = Path(__file__).resolve().parents[1]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--readiness-only', action='store_true',
                        help='check initial activity readiness and the first Start without later editing cases')
    args = parser.parse_args(argv)
    aid, second, controller, member = (f'{n:032x}' for n in (7, 8, 2, 3))
    def choice(owner, adapter, side, title, location, roles):
        return dict(value=f'{owner}:{adapter}:{side}:{title}', title=title, location=location, roles=roles)
    choices = [choice(controller, 0, 'front', 'Display', 'amity-living-room', ['display', 'audio']),
               choice(controller, 0, 'back', 'Apple TV', 'amity-living-room', ['source']),
               choice(member, 3, 'back', 'Apple TV', 'amity-bedroom · Adapter 4', ['source'])]
    activities = [dict(activity_id=aid, name='Watch TV', display=choices[0]['value'], source=choices[1]['value'], audio=choices[0]['value']),
                  dict(activity_id=second, name='Bedroom source', display=choices[0]['value'], source=choices[2]['value'], audio=choices[0]['value'])]
    editor = dict(version=1, expected_config_revision='1', expected_presentation_revision='1', activities=activities, device_choices=choices)
    status = dict(version='0.1.73', hostname='amity-living-room', front_physical_address='1.0.0.0', hardware='Amity', free_heap=200000,
                  wifi_connected=True, wifi_rssi=-40, wifi_channel=6, ready=True, discovering=False, discovery_generation=1,
                  current_activity=-1, front_address=4, back_address=0, tx_errors=0, rx_dropped=0,
                  expected_state_revision='0', expected_boot_id='a'*32, devices=[], device_choices=choices)
    status['devices'] = [dict(name=c['value'], title=c['title'], location=c['location'], bus='front' if i == 0 else 'back', type=0 if i == 0 else 4, address=0 if i == 0 else 4, physical_address=0 if i == 0 else 4096) for i, c in enumerate(choices)]
    configuration = dict(version=5, consortium_id='c'*32, controller_octopus_id=controller, config_revision='1', presentation_revision='1',
                         octopuses=[dict(octopus_id=member, supported_tentacles=4), dict(octopus_id=controller, supported_tentacles=4)],
                         activities=[], external_slots=[dict(slot=5, activity_id=aid)])
    system = dict(octopus_id=controller, hostname='amity-living-room',
                  named_devices=[dict(octopus_id=controller, hostname='amity-living-room'),
                                 dict(octopus_id=member, hostname='amity-bedroom')],
                  membership=dict(membership_revision='1', peers=[dict(octopus_id=member, hostname='amity-bedroom', enrolled=True, ready=True, boot_id='b'*32)]))
    remote = dict(ready=True, max_remotes=2, scanning=False, pairing=False, too_far=False, connecting=False,
                  last_error=0, link_failed=False, remotes=[], boot_id='b'*32, remote_generation='1')
    fixture = dict(posts=[], operations={}, next_id=100, scans=0, fail_save=False, fail_add=True, ended_sessions=[], unauthorized=[], config=configuration, remove_mode='scheduled', remove_release=False, admission=dict(scan_id=None, phase='idle', error='', candidates=[], candidate_id=None))
    errors, checks = [], []
    initial_status_requested, initial_status_ready = Event(), Event()
    def passed(value):
        checks.append(value)
        print('PASS', value, flush=True)

    def purge_removal(data):
        removed = set(data['affected_activity_ids'])
        fixture['config']['octopuses'] = [owner for owner in fixture['config']['octopuses'] if owner['octopus_id'] != member]
        fixture['config']['activities'] = [activity for activity in fixture['config']['activities'] if activity['activity_id'] not in removed]
        editor['activities'] = [activity for activity in editor['activities'] if activity['activity_id'] not in removed]
        system['membership']['peers'] = []
        system['named_devices'] = [device for device in system['named_devices'] if device['octopus_id'] != member]

    class Handler(SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=str(ROOT/'components/web_admin/assets'), **kwargs)
        def log_message(self, *args):
            pass
        def reply(self, value, code=200):
            data = json.dumps(value).encode()
            self.send_response(code)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        def do_GET(self):
            if self.headers.get('Authorization') in fixture['ended_sessions'] and self.path.startswith('/api/') and self.path != '/api/setup':
                fixture['unauthorized'].append(self.path)
                return self.reply(dict(error='Log in again'), 401)
            if self.path == '/api/activity-editor/status' and not initial_status_ready.is_set():
                initial_status_requested.set()
                if not initial_status_ready.wait(timeout=30):
                    return self.reply(dict(error='Initial status fixture was not released'), 503)
            values = {'/api/setup': dict(required=False), '/api/activity-editor': editor,
                      '/api/activity-editor/status': status, '/api/config': fixture['config'], '/api/system': system,
                      '/api/remotes': remote, '/api/matter': dict(fabrics=[]), '/api/homekit': dict(available=False),
                      '/api/membership/admission': fixture['admission']}
            if self.path in values:
                value = deepcopy(values[self.path])
                if value is not None and self.path == '/api/activity-editor/status':
                    value.update({key: editor[key] for key in ('expected_config_revision', 'expected_presentation_revision')})
                    current = value['current_activity']
                    value['current_activity_id'] = editor['activities'][current]['activity_id'] if current >= 0 else ''
                return self.reply(value)
            if self.path.startswith('/api/operations/'):
                operation = fixture['operations'][self.path.rsplit('/', 1)[-1]]
                operation['polls'] += 1
                if operation['kind'] == 'remove':
                    if fixture['remove_mode'] == 'poll_error':
                        purge_removal(operation['removal'])
                        return self.reply(dict(error='The removal result was lost'), 503)
                    if not fixture['remove_release']:
                        return self.reply(dict(operation_id=operation['id'], stage='admitted'))
                    purge_removal(operation['removal'])
                    return self.reply(dict(operation_id=operation['id'], stage='complete', reset=operation['reset'],
                                           message='Reset was not confirmed. Hold its physical button for at least 10 seconds to factory reset it before adding it again.'))
                if operation['polls'] == 1:
                    return self.reply(dict(operation_id=operation['id'], stage='stopping'))
                if 'activity_id' in operation:
                    status['current_activity'] = next((i for i, a in enumerate(editor['activities']) if a['activity_id'] == operation['activity_id']), -1)
                    status['expected_state_revision'] = str(int(status['expected_state_revision'])+1)
                return self.reply(dict(operation_id=operation['id'], stage='applied' if operation['kind'] == 'config' else 'complete', **({'unresolved':operation['unresolved']} if 'unresolved' in operation else {})))
            return super().do_GET()
        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', '0'))))
            fixture['posts'].append((self.path, deepcopy(body)))
            if self.path == '/api/login':
                return self.reply(dict(token=f'fixture-session-{len(fixture["posts"])}'))
            if self.path == '/api/password':
                return self.reply(dict(ok=True))
            if self.path == '/api/activity-editor':
                assert body['version'] == 1
                assert body['expected_config_revision'] == editor['expected_config_revision']
                assert body['expected_presentation_revision'] == editor['expected_presentation_revision']
                if fixture['fail_save']:
                    return self.reply(dict(error='Activities changed. Reload before saving'), 409)
                for row in body['activities']:
                    for role in ('display', 'source', 'audio'):
                        assert not row[role] or row[role].split(':')[0] in (controller, member), row
                    if 'activity_id' not in row:
                        row['activity_id'] = f'{fixture["next_id"]:032x}'
                        fixture['next_id'] += 1
                editor['activities'] = body['activities']
                editor['expected_config_revision'] = str(int(editor['expected_config_revision'])+1)
                fixture['config']['config_revision'] = editor['expected_config_revision']
                kind = 'config'
            elif self.path == '/api/activity-editor/activity':
                assert 'index' not in body and body['expected_boot_id'] == status['expected_boot_id']
                assert body['expected_state_revision'] == status['expected_state_revision']
                assert body['expected_config_revision'] == editor['expected_config_revision']
                kind = 'activity'
            elif self.path == '/api/activity-editor/discover':
                fixture['scans'] += 1
                status['discovery_generation'] += 1
                return self.reply(dict(stage='complete'))
            elif self.path == '/api/activity-editor/restore':
                assert body['confirm'] is True and body['previous_controller_isolated'] is True
                assert body['expected_boot_id'] == status['expected_boot_id']
                assert body['expected_config_revision'] == editor['expected_config_revision']
                assert body['expected_presentation_revision'] == editor['expected_presentation_revision']
                assert body['configuration']['controller_octopus_id'] == 'f'*32
                kind = 'config'
            elif self.path == '/api/membership/scan':
                assert set(body) - {'previous_octopus_id'} == {'request_id'}
                assert body.get('previous_octopus_id', member) == member
                fixture['admission'].update(scan_id=body['request_id'], phase='found', error='', candidates=[dict(token='nearby-token', label='Amity A1B2')], candidate_id=None)
                return self.reply(dict(operation_id=body['request_id'], stage='complete'))
            elif self.path == '/api/membership/cancel':
                assert set(body) == {'request_id', 'scan_id'} and body['scan_id'] == fixture['admission']['scan_id']
                fixture['admission']['phase'] = 'cancelled'
                return self.reply(dict(operation_id=body['request_id'], stage='complete'))
            elif self.path == '/api/membership/add':
                assert set(body) == {'request_id', 'scan_id', 'candidate_token', 'name'}
                assert body['scan_id'] == fixture['admission']['scan_id'] and body['candidate_token'] == 'nearby-token'
                assert re.fullmatch(r'[a-z0-9](?:[a-z0-9-]{0,30}[a-z0-9])?', body['name'].lower())
                assert body['name'] in ('a', 'n' * 32, 'amity-office')
                if fixture['fail_add']:
                    return self.reply(dict(error='Adding this Amity could not start.'), 409)
                # Adding an Amity saves it in the configuration.
                for revision in ('config_revision', 'presentation_revision'):
                    fixture['config'][revision] = editor['expected_'+revision] = str(int(editor['expected_'+revision])+1)
                kind = 'add'
            elif self.path == '/api/membership/remove':
                assert set(body) == {'request_id', 'octopus_id', 'confirm', 'expected_membership_revision', 'expected_target_boot_id', 'expected_config_revision', 'expected_presentation_revision', 'affected_activity_ids'}
                assert body['octopus_id'] == member and body['confirm'] is True
                assert re.fullmatch('[0-9a-f]{32}', body['request_id'])
                assert body['expected_membership_revision'] == '1'
                assert body['expected_config_revision'] == saved_remove_config['config_revision']
                assert body['expected_presentation_revision'] == saved_remove_config['presentation_revision']
                assert body['affected_activity_ids'] == [row['activity_id'] for row in saved_remove_config['activities'] if row.get('label', '').startswith('Uses ')]
                assert body['expected_target_boot_id'] == (None if fixture['remove_mode'] == 'offline' else 'b'*32)
                if fixture['remove_mode'] in ('stale_revision', 'stale_boot', 'stale_configuration'):
                    return self.reply(dict(error='The Amity changed. Reopen Remove and review its current state.'), 409)
                if fixture['remove_mode'] == 'unsupported':
                    return self.reply(dict(error='Update this Amity before removing it so it can factory reset safely.'), 409)
                if fixture['remove_mode'] == 'post_error':
                    purge_removal(body)
                    return self.reply(dict(error='The removal response was lost'), 503)
                kind = 'remove'
            elif self.path in ('/api/remotes/pair', '/api/remotes/unpair'):
                assert body['expected_boot_id'] == remote['boot_id']
                assert body['expected_remote_generation'] == remote['remote_generation']
                assert re.fullmatch('[0-9a-f]{32}', body['request_id'])
                approval = {'request_id', 'expected_boot_id', 'expected_remote_generation'}
                assert set(body) == (approval if self.path.endswith('/pair') else approval | {'address'})
                remote['remote_generation'] = str(int(remote['remote_generation'])+1)
                remote['remotes'] = [r for r in remote['remotes'] if r['address'] != body.get('address')]
                return self.reply(dict(ok=True))
            else:
                return self.reply(dict(error='Unknown fixture endpoint'), 404)
            request = body['request_id']
            op = dict(id=request, kind=kind, polls=0)
            if kind == 'remove':
                op['reset'] = fixture['remove_mode']
                op['removal'] = deepcopy(body)
            if self.path.endswith('/restore'):
                op['unresolved'] = ['Configuration restored.', 'Re-pair the remote and re-enroll added Amity devices before repairing activities.']
            if kind == 'activity':
                op['activity_id'] = body['activity_id']
            fixture['operations'][request] = op
            return self.reply(dict(operation_id=request, stage='configuring' if kind == 'config' else 'admitted'))

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        with sync_playwright() as playwright:
            browser = playwright.chromium.launch(
                headless=True, executable_path=os.environ.get('PLAYWRIGHT_CHROMIUM_EXECUTABLE_PATH'))
            page = browser.new_page(viewport=dict(width=430, height=900))
            page.on('pageerror', lambda e: errors.append(str(e)))
            page.goto(f'http://127.0.0.1:{server.server_port}/')
            page.locator('#password').fill('fixture')
            page.locator('#password').press('Enter')
            expect(page.locator('#admin')).to_be_visible()
            assert initial_status_requested.wait(timeout=5), 'The UI did not request its initial playback status'
            expect(page.locator('#activityList [data-start]').first).to_be_disabled()
            assert not [p for p, _ in fixture['posts'] if p.endswith('/activity')]
            initial_status_ready.set()
            expect(page.locator('#activityList [data-start]').first).to_be_enabled()
            passed('Start waits for its first playback snapshot and accepts revision zero')
            expect(page.locator('nav button')).to_have_text(['Activities', 'Remotes', 'Matter', 'HomeKit', 'Amity devices', 'Advanced'])
            expect(page.locator('#systemActivities, #equipment, #settings')).to_have_count(0)
            passed('original navigation and activity list plus exactly one added-device tab')
            assert not [p for p, _ in fixture['posts'] if p != '/api/login']
            passed('opening the interface performs no configuration or playback action')
            page.locator('#activityList [data-start]').first.click()
            expect(page.locator('#activityList .active')).to_have_count(1)
            assert [b for p, b in fixture['posts'] if p.endswith('/activity')][-1]['activity_id'] == aid
            assert fixture['operations'][[b for p, b in fixture['posts'] if p.endswith('/activity')][-1]['request_id']]['polls'] >= 2
            passed('Start uses stable identity and waits through stopping before completion')
            if args.readiness_only:
                assert not errors, errors
                passed('no browser script errors')
                browser.close()
                return
            first_activity = page.locator('#activityList article').first
            for action in ('Edit', 'Delete'):
                expect(first_activity.get_by_role('button', name=f'{action} Watch TV', exact=True)).to_be_disabled()
                expect(first_activity.get_by_role('button', name=f'{action} Watch TV', exact=True)).to_have_attribute(
                    'title', 'Stop this activity before editing or deleting it.')
            page.locator('#standby').click()
            expect(page.locator('#activityList .active')).to_have_count(0)
            expect(first_activity.get_by_role('button', name='Edit Watch TV', exact=True)).to_be_enabled()
            assert [b for p, b in fixture['posts'] if p.endswith('/activity')][-1]['activity_id'] is None
            passed('active activity blocks editing and deletion until Standby stops it')
            page.locator('#discover').click()
            expect(page.locator('#deviceList .device')).to_have_count(3)
            expect(page.locator('#deviceList')).to_contain_text('amity-living-room')
            expect(page.locator('#deviceList')).to_contain_text('amity-bedroom · Adapter 4')
            assert sorted(page.locator('#deviceList .device-location').all_text_contents()) == [
                'amity-bedroom · Adapter 4', 'amity-living-room', 'amity-living-room']
            expect(page.locator('#deviceList')).not_to_contain_text('amity-living-room · Adapter')
            assert not re.search(r'HDMI adapter|screen connection|source connection', page.locator('#deviceList').inner_text(), re.I)
            assert not re.search(r'\b(octopus|tentacle|consortium)\b', page.locator('body').inner_text(), re.I)
            page.screenshot(path=str(ROOT/'test-results/controller-locations-ui-0.1.73.png'), full_page=True)
            passed('equipment labels keep owning hostnames and show adapter numbers only for owners with equipment on several adapters')
            page.locator('#activityList article').first.locator('[data-edit]').click()
            labels = page.locator('#activityFields label').all_text_contents()
            assert [x.split('\n')[0] for x in labels] == ['Name', 'Display', 'Source', 'Audio', 'Switch Device', 'Input']
            source = page.locator('#activityFields input').nth(2)
            source.fill('Apple TV · amity-bedroom · Adapter 4')
            page.locator('#activityForm button[type=submit]').click()
            count = len([1 for p, _ in fixture['posts'] if p.endswith('/activity')])
            page.locator('#saveActivities').click()
            expect(page.locator('#saveActivities')).to_be_hidden()
            assert editor['activities'][0]['source'] == choices[2]['value'] and editor['activities'][0]['activity_id'] == aid
            assert len([1 for p, _ in fixture['posts'] if p.endswith('/activity')]) == count
            assert fixture['config']['external_slots'] == [dict(slot=5, activity_id=aid)]
            passed('original editor fields save exact scoped equipment without playing or changing selectors')
            page.locator('#activityList article').first.locator('[data-edit]').click()
            page.locator('#activityFields input').nth(0).fill('Renamed TV')
            page.locator('#editorStart').click()
            expect(page.locator('#editorStart')).to_have_text('Repair')
            page.locator('#cancelActivity').click()
            assert editor['activities'][0]['name'] == 'Renamed TV'
            assert [b for p, b in fixture['posts'] if p.endswith('/activity')][-1]['activity_id'] == aid
            passed('Save and start retains the original control and stable activity identity')
            page.locator('#standby').click()
            expect(page.locator('#activityList .active')).to_have_count(0)
            page.locator('#addActivity').click()
            for index, value in enumerate(['New source', 'Display · amity-living-room', 'Apple TV · amity-bedroom · Adapter 4', 'Display · amity-living-room']):
                page.locator('#activityFields input').nth(index).fill(value)
            page.locator('#activityForm button[type=submit]').click()
            page.locator('#saveActivities').click()
            expect(page.locator('#saveActivities')).to_be_hidden()
            created = editor['activities'][-1]['activity_id']
            page.get_by_role('button', name='Edit New source', exact=True).click()
            page.locator('#activityFields input').nth(0).fill('Renamed new source')
            page.locator('#activityForm button[type=submit]').click()
            page.locator('#saveActivities').click()
            expect(page.locator('#saveActivities')).to_be_hidden()
            assert editor['activities'][-1]['activity_id'] == created
            assert editor['activities'][-1]['name'] == 'Renamed new source'
            passed('new activity identity is hydrated after save and retained by a later edit')
            page.locator('[data-tab=remotes]').click()
            expect(page.locator('#toggleRemote')).to_have_text('Pair remote')
            with page.expect_response(lambda r: r.url.endswith('/api/remotes/pair')):
                page.locator('#toggleRemote').click()
            assert any(p == '/api/remotes/pair' for p, _ in fixture['posts'])
            expect(page.get_by_text('Change screen or owner', exact=True)).to_have_count(0)
            passed('original Remotes tab pairs locally without owner or screen assignment UI')
            entry = dict(connected=True, connecting=False, waiting=False, unpairing=False, battery=80, charging=None,
                         rssi=-61, last_error=0, link_failed=False)
            remote['remotes'] = [dict(entry, address='F0:1D:BC:12:34:56', name='Siri Remote, Gen 3'),
                                 dict(entry, address='D4:8A:FC:9E:21:07', name='Couch Clicker Atomic')]
            page.evaluate('refresh()')
            expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3', 'Couch Clicker Atomic'])
            expect(page.locator('#toggleRemote')).to_be_hidden()
            dialogs = []
            page.once('dialog', lambda dialog: (dialogs.append(dialog.message), dialog.accept()))
            with page.expect_response(lambda r: r.url.endswith('/api/remotes/unpair')):
                page.get_by_role('button', name='Unpair Couch Clicker Atomic', exact=True).click()
            pair = [b for p, b in fixture['posts'] if p.endswith('/remotes/pair')][-1]
            unpair = [b for p, b in fixture['posts'] if p.endswith('/remotes/unpair')][-1]
            assert pair['request_id'] != unpair['request_id'] and unpair['expected_remote_generation'] == '2'
            assert unpair['address'] == 'D4:8A:FC:9E:21:07' and dialogs == ['Unpair Couch Clicker Atomic?'], dialogs
            expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3'])
            expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
            passed('local Pair and Unpair retain the original controls with fresh boot and one-use generation guards')
            page.locator('[data-tab=amityDevices]').click()
            rows = page.locator('#managedAmityList > article')
            expect(rows).to_have_count(2)
            expect(rows.nth(0)).to_contain_text('amity-living-room')
            expect(rows.nth(0).locator('h3')).to_have_text('amity-living-room')
            expect(rows.nth(0).locator('.amity-device-status')).to_have_text('This device')
            expect(rows.nth(1).locator('h3')).to_have_text('amity-bedroom')
            expect(rows.nth(1).locator('.amity-device-status')).to_have_text('Connected')
            for action in ('Remove', 'Replace', 'Update firmware'):
                expect(rows.nth(0).get_by_role('button', name=action)).to_have_count(0)
            expect(rows.nth(1).get_by_role('button', name='Remove amity-bedroom', exact=True)).to_be_visible()
            for width in (320, 430, 1280):
                page.set_viewport_size(dict(width=width, height=1000))
                for index, names in ((0, ('Settings',)), (1, ('Remove', 'Replace', 'Settings'))):
                    row = rows.nth(index)
                    # Read one snapshot of the live card: the normal polling refresh can
                    # replace a card between resolving a handle and measuring it.
                    boxes = page.evaluate('''([index,names])=>{
                        const row=document.querySelectorAll('#managedAmityList > article')[index];
                        const box=r=>({x:r.x,y:r.y,width:r.width,height:r.height}),rect=node=>box(node.getBoundingClientRect());
                        const controls=[...row.querySelectorAll('button')],heading=row.querySelector('h3'),text=document.createRange();
                        text.selectNodeContents(heading);
                        return {heading:rect(heading),line:box(text.getClientRects()[0]),label:rect(row.querySelector('.amity-device-status')),
                            header:rect(row.querySelector('.amity-device-header')),buttons:names.map(name=>rect(controls.find(button=>button.textContent===name)))};
                    }''', [index, list(names)])
                    # `label`, not `status`: the fixture serves the `status` dict above.
                    heading, line, label, buttons, header = (boxes[k] for k in ('heading', 'line', 'label', 'buttons', 'header'))
                    right, left, top = header['x'] + header['width'], min(b['x'] for b in buttons), min(buttons, key=lambda b: b['y'])
                    # The status label sits directly below the name, both left of the actions, and
                    # the name's first line is level with the top button.
                    assert heading['x'] + heading['width'] <= left and label['x'] + label['width'] <= left
                    assert abs(label['x'] - heading['x']) < 1 and 0 <= label['y'] - heading['y'] - heading['height'] < 4
                    assert abs(top['y'] - header['y']) < 1
                    assert abs((line['y'] + line['height']/2) - (top['y'] + top['height']/2)) < 2
                    if width <= 650:
                        # Phones stack the actions at one shared width, Settings on top and Remove at the bottom.
                        assert top is buttons[-1]
                        assert all(abs(b['x'] + b['width'] - right) < 1 and abs(b['width'] - buttons[0]['width']) < 1 for b in buttons)
                        assert all(lower['y'] >= upper['y'] + upper['height'] for lower, upper in zip(buttons, buttons[1:]))
                    else:
                        # Wider screens keep one row ordered Remove, Replace, Settings.
                        assert all(abs(b['y'] - top['y']) < 1 for b in buttons)
                        assert all(a['x'] + a['width'] <= b['x'] for a, b in zip(buttons, buttons[1:]))
                        assert abs(buttons[-1]['x'] + buttons[-1]['width'] - right) < 1
                    assert row.evaluate('(e)=>e.scrollWidth<=e.clientWidth+1')
            page.set_viewport_size(dict(width=430, height=1000))
            passed('device rows show the status under the name; actions sit in one row on desktop and stack at one width on phones with Settings on top (320, 430, 1280 px)')
            expect(page.locator('#managedAmityList')).not_to_contain_text('Controlled by the original Amity')
            expect(page.locator('#managedAmityList')).not_to_contain_text('HDMI adapters')
            expect(page.get_by_text('Manage added devices from this original Amity. They have no separate interface or remote.', exact=True)).to_have_count(0)
            expect(page.get_by_role('button', name='Move coordinator')).to_have_count(0)
            page.screenshot(path=str(ROOT/'test-results/controller-managed-devices-ui-0.1.73.png'), full_page=True)
            expect(page.get_by_role('button', name='Location', exact=True)).to_have_count(0)
            saved_peers = system['membership']['peers']
            saved_names = system['named_devices']
            system['membership']['peers'] = [dict(octopus_id=member, enrolled=True, ready=False)]
            try:
                page.evaluate('amityInterface.refresh()')
                expect(rows.nth(1)).to_contain_text('amity-bedroom')
                expect(rows.nth(1)).to_contain_text('Not responding')
                system['named_devices'] = [n for n in saved_names if n['octopus_id'] != member]
                page.evaluate('amityInterface.refresh()')
                expect(rows.nth(1)).to_contain_text('Name unavailable')
            finally:
                system['membership']['peers'] = saved_peers
                system['named_devices'] = saved_names
                page.evaluate('amityInterface.refresh()')
            passed('management uses canonical live/cached hostnames with this main first and no member controls')
            expect(rows.nth(1).locator('h3')).to_have_text('amity-bedroom')
            named = lambda role, name: page.get_by_role(role, name=name, exact=True)
            for control, title in (('Settings for amity-living-room', None), ('Settings for amity-bedroom', None),
                                   ('Remove amity-bedroom', 'Remove amity-bedroom?'), ('Replace amity-bedroom', 'Add Amity')):
                expect(named('button', control)).to_have_text(control.split()[0])
                if title:
                    named('button', control).click()
                    expect(named('dialog', title)).to_be_visible()
                    named('dialog', title).get_by_role('button', name='Cancel', exact=True).click()
                    expect(page.locator('dialog:visible')).to_have_count(0)
            passed('each device control names its Amity, and each dialog is named by its title')
            saved_boards = fixture['config']['octopuses']
            saved_peers = system['membership']['peers']
            fixture['config']['octopuses'] = [b for b in saved_boards if b['octopus_id'] == controller]
            system['membership']['peers'] = []
            system['named_devices'] = [device for device in saved_names if device['octopus_id'] == controller]
            try:
                page.evaluate('amityInterface.refresh()')
                expect(rows).to_have_count(1)
                expect(rows.first).to_contain_text('amity-living-room')
                expect(rows.first.locator('h3')).to_have_text('amity-living-room')
                for action in ('Remove', 'Replace', 'Update firmware'):
                    expect(rows.first.get_by_role('button', name=action)).to_have_count(0)
                passed('a system with no added devices still lists this main by its actual hostname')
            finally:
                fixture['config']['octopuses'] = saved_boards
                system['membership']['peers'] = saved_peers
                system['named_devices'] = saved_names
                page.evaluate('amityInterface.refresh()')
            expect(rows).to_have_count(2)
            page.locator('#addAmity').click()
            dialog = page.locator('dialog:visible')
            expect(dialog).to_contain_text('Hold the Reset button on the new Amity for 3 seconds.')
            name = dialog.get_by_label('Name', exact=True)
            expect(name).to_have_attribute('required', '')
            expect(name).to_have_attribute('maxlength', '32')
            expect(dialog.get_by_label('Location', exact=True)).to_have_count(0)
            before_add = len([p for p, _ in fixture['posts'] if p == '/api/membership/add'])
            for invalid in ('', 'bad name', '-bad', 'bad-', 'amity.room', 'café'):
                name.fill(invalid)
                dialog.get_by_role('button', name='Add', exact=True).click()
                assert len([p for p, _ in fixture['posts'] if p == '/api/membership/add']) == before_add
                expect(dialog).to_be_visible()
            for entered, canonical in (('a', 'a'), ('n' * 32, 'n' * 32), ('  AMITY-OFFICE  ', 'amity-office')):
                name.fill(entered)
                with page.expect_response(lambda r: r.url.endswith('/api/membership/add')):
                    dialog.get_by_role('button', name='Add', exact=True).click()
                expect(page.locator('#message')).to_have_text('Adding this Amity could not start.')
                assert [body for path, body in fixture['posts'] if path == '/api/membership/add'][-1]['name'] == canonical
                expect(dialog.get_by_role('button', name='Add', exact=True)).to_be_enabled()
            with page.expect_response(lambda r: r.url.endswith('/api/membership/cancel')):
                dialog.get_by_role('button', name='Cancel').click()
            passed('Add scans first, requires a valid hostname, allows a retry after failure and cancels the exact scan')
            # All destructive responses below are synthetic localhost fixture
            # outcomes. No device, pairing, network or reset API is contacted.
            saved_config = deepcopy(fixture['config'])
            saved_editor = deepcopy(editor)
            saved_peers = deepcopy(system['membership']['peers'])
            saved_remove_config = deepcopy(saved_config)
            member_equipment = dict(octopus_id=member, tentacle_id=3, side='back', osd_name='Apple TV')
            saved_remove_config['activities'] = [dict(activity_id=f'{n+40:032x}', label='Uses '+role, **{role: member_equipment})
                                                for n, role in zip(range(31, 35), ('display', 'source', 'audio', 'switch_device'))]
            saved_remove_config['activities'].append(dict(activity_id='f'*32, label='Unrelated local activity'))
            fixture['config'] = deepcopy(saved_remove_config)
            before_remove = len(fixture['posts'])
            before_scans = fixture['scans']
            rows.nth(1).get_by_role('button', name='Remove amity-bedroom', exact=True).click()
            dialog = page.locator('dialog:visible')
            expect(dialog).to_contain_text('Removing this Amity deletes its saved equipment and settings.')
            expect(dialog).to_contain_text('If it responds, it will also factory reset.')
            expect(dialog).to_contain_text('physical button before adding it again')
            expect(dialog).to_contain_text('The following activities will be deleted if you confirm removal:')
            expect(dialog.locator('li')).to_have_text(['Uses display', 'Uses source', 'Uses audio', 'Uses switch_device'])
            expect(dialog).not_to_contain_text('Unrelated local activity')
            dialog.get_by_role('button', name='Cancel', exact=True).click()
            assert len(fixture['posts']) == before_remove and fixture['scans'] == before_scans
            assert system['membership']['peers'] == saved_peers and fixture['config'] == saved_remove_config
            passed('Remove lists every affected role, warns of activity deletion and leaves Cancel inert')
            for mode in ('scheduled', 'offline', 'unconfirmed', 'unsupported', 'post_error', 'poll_error', 'stale_revision', 'stale_boot', 'stale_configuration'):
                fixture['remove_mode'] = mode
                fixture['remove_release'] = False
                fixture['config'] = deepcopy(saved_remove_config)
                editor.clear()
                editor.update(deepcopy(saved_editor))
                system['membership']['peers'] = deepcopy(saved_peers)
                system['membership']['membership_revision'] = '1'
                if mode == 'offline':
                    system['membership']['peers'][0]['ready'] = False
                    system['membership']['peers'][0]['boot_id'] = None
                page.evaluate('amityInterface.refresh()')
                expect(rows).to_have_count(2)
                before = len([p for p, _ in fixture['posts'] if p == '/api/membership/remove'])
                rows.nth(1).get_by_role('button', name='Remove amity-bedroom', exact=True).click()
                dialog = page.locator('dialog:visible')
                expect(dialog.get_by_role('button', name='Remove Amity', exact=True)).to_be_enabled()
                if mode == 'stale_revision':
                    system['membership']['membership_revision'] = '2'
                elif mode == 'stale_boot':
                    system['membership']['peers'][0]['boot_id'] = 'c'*32
                elif mode == 'stale_configuration':
                    fixture['config']['config_revision'] = str(int(saved_remove_config['config_revision'])+1)
                    fixture['config']['activities'].append(dict(activity_id='e'*32, label='New unreviewed activity', source=member_equipment))
                if mode.startswith('stale_'):
                    page.evaluate('amityInterface.refresh()')
                with page.expect_response(lambda r: r.url.endswith('/api/membership/remove')):
                    dialog.get_by_role('button', name='Remove Amity', exact=True).click()
                progress, failure = dialog.locator('p[role=status]'), dialog.locator('#message')
                if mode.startswith('stale_'):
                    expect(failure).to_contain_text('The Amity changed. Reopen Remove')
                    expect(dialog.get_by_role('button', name='Remove Amity', exact=True)).to_be_hidden()
                    assert system['membership']['peers']
                    dialog.get_by_role('button', name='Close', exact=True).click()
                    passed(mode+' retains reviewed confirmation tokens and rejects without drop or replay')
                elif mode == 'unsupported':
                    expect(failure).to_contain_text('Update this Amity before removing it')
                    expect(dialog.get_by_role('button', name='Remove Amity', exact=True)).to_be_hidden()
                    assert system['membership']['peers'] == saved_peers
                    dialog.get_by_role('button', name='Close', exact=True).click()
                    passed('unsupported responding firmware rejects before removal/reset and never retries itself')
                else:
                    if mode not in ('post_error', 'poll_error'):
                        expect(dialog.get_by_role('button', name='Remove Amity', exact=True)).to_be_disabled()
                        expect(progress).to_contain_text('Removing amity-bedroom')
                        assert system['membership']['peers']
                        expect(progress).not_to_contain_text('Factory reset accepted')
                        fixture['remove_release'] = True
                    if mode == 'scheduled':
                        expect(progress).to_contain_text('Factory reset accepted; it will restart and forget its Wi-Fi and settings.')
                        expect(progress).not_to_contain_text('Factory reset completed')
                        passed('responsive removal waits for configuration cleanup and acknowledged reset scheduling')
                    elif mode in ('offline', 'unconfirmed'):
                        expect(progress).to_contain_text('amity-bedroom removed.')
                        expect(progress).to_contain_text('at least 10 seconds')
                        expect(progress).not_to_contain_text('Factory reset accepted')
                        passed(mode+' removes saved data but requires physical reset without a reset-success claim')
                    else:
                        expect(failure).to_contain_text('Removal could not be confirmed')
                        expect(failure).to_contain_text('physical button before adding it again')
                        expect(progress).to_have_text('')
                        passed(mode+' remains unknown without destructive replay')
                    expect(dialog).to_be_visible()
                    expect(dialog.get_by_role('button', name='Remove Amity', exact=True)).to_be_hidden()
                    dialog.get_by_role('button', name='Close', exact=True).click()
                    assert [row['octopus_id'] for row in fixture['config']['octopuses']] == [controller]
                    assert fixture['config']['activities'] == [dict(activity_id='f'*32, label='Unrelated local activity')]
                page.evaluate('amityInterface.refresh()')
                assert len([p for p, _ in fixture['posts'] if p == '/api/membership/remove']) == before + 1
                assert fixture['scans'] == before_scans
            assert all(path == '/api/membership/remove' for path, _ in fixture['posts'][before_remove:])
            # Closing Remove hides only the dialog. Its result belongs on the page.
            closed = browser.new_page(viewport=dict(width=430, height=900))
            try:
                closed.on('pageerror', lambda error: errors.append(str(error)))
                closed.goto(f'http://127.0.0.1:{server.server_port}/')

                def log_in():
                    closed.locator('#password').fill('fixture')
                    closed.locator('#password').press('Enter')
                    expect(closed.locator('#admin')).to_be_visible()

                log_in()
                devices, names = closed.locator('#managedAmityList > article'), closed.locator('#activityList .activity-name')
                removals = lambda: [body for path, body in fixture['posts'] if path == '/api/membership/remove']
                starts = lambda: [body['activity_id'] for path, body in fixture['posts'] if path == '/api/activity-editor/activity']
                notice, unconfirmed = closed.locator('#message'), re.compile('^Removal could not be confirmed.*physical button before adding it again')

                def remove_and_close():
                    """Confirm a removal that deletes the first activity, and close the dialog while Amity works on it."""
                    fixture.update(remove_mode='scheduled', remove_release=False, config=deepcopy(saved_remove_config))
                    editor.clear()
                    editor.update(deepcopy(saved_editor))
                    editor['activities'].insert(0, dict(activity_id=saved_remove_config['activities'][0]['activity_id'], name='Uses display',
                                                        display=choices[0]['value'], source=choices[2]['value'], audio=''))
                    system['membership']['peers'] = deepcopy(saved_peers)
                    system['named_devices'] = deepcopy(saved_names)
                    closed.evaluate('refreshActivityConfiguration()')
                    expect(names).to_have_text(['Uses display', *(row['name'] for row in saved_editor['activities'])])
                    closed.locator('[data-tab=amityDevices]').click()
                    expect(devices).to_have_count(2)
                    devices.nth(1).locator('button', has_text='Remove').click()
                    dialog = closed.locator('dialog.remove-amity')
                    with closed.expect_response(lambda r: r.url.endswith('/api/membership/remove')):
                        dialog.get_by_role('button', name='Remove Amity', exact=True).click()
                    dialog.get_by_role('button', name='Close', exact=True).click()
                    expect(dialog).to_have_count(0)
                    return len(removals())

                def removed(count):
                    expect(devices).to_have_count(1)
                    expect(names).to_have_text([row['name'] for row in saved_editor['activities']])
                    assert len(removals()) == count

                for outcome, text in (('scheduled', 'Factory reset accepted; it will restart'), ('offline', 'It did not respond. Hold its physical button')):
                    count = remove_and_close()
                    fixture['operations'][removals()[-1]['request_id']]['reset'] = outcome
                    fixture['remove_release'] = True
                    expect(notice).to_contain_text('amity-bedroom removed.')
                    expect(notice).to_contain_text(text)
                    expect(notice).not_to_have_class('error')
                    removed(count)
                closed.locator('[data-tab=activities]').click()
                before_start = len(starts())
                closed.locator('#activityList [data-start]').first.click()
                expect(closed.locator('#activityList .active')).to_have_count(1)
                assert starts()[before_start:] == [aid] and not notice.text_content()
                closed.locator('#standby').click()
                expect(closed.locator('#activityList .active')).to_have_count(0)
                passed('a removal reports its result and refreshes both lists after its dialog was closed, and activities start without a reload')

                interrupted = []
                closed.route('**/api/operations/*', lambda route: (interrupted.append(1), route.abort()), times=2)
                count = remove_and_close()
                fixture['remove_release'] = True
                expect(notice).to_contain_text('amity-bedroom removed. Factory reset accepted')
                removed(count)
                assert len(interrupted) == 2
                passed('a removal that was closed reports its result after a short loss of the connection')

                count = remove_and_close()
                fixture['remove_mode'] = 'poll_error'
                expect(notice).to_have_text(unconfirmed)
                expect(notice).to_have_class('error')
                removed(count)
                closed.locator('#dismissMessage').click()
                closed.wait_for_function('() => !polling')
                closed.evaluate('() => refresh()')
                expect(notice).to_have_text('')
                passed('a result that is lost after the dialog was closed is reported once, and both lists show what Amity has')

                # An editor keeps the list it was opened from.
                count = remove_and_close()
                closed.locator('[data-tab=activities]').click()
                closed.locator('#activityList article').nth(1).locator('[data-edit]').click()
                closed.locator('#activityFields input').first.fill('Edited meanwhile')
                fixture['remove_release'] = True
                expect(notice).to_have_text(re.compile('^amity-bedroom removed.*Activities changed. Reload the page before saving your edits.$'))
                closed.locator('#activityForm button[type=submit]').click()
                expect(names.nth(1)).to_have_text('Edited meanwhile')
                closed.locator('#saveActivities').click()
                expect(notice).to_have_text('Activities changed in another session. Reload the page before continuing.')
                expect(names.nth(1)).to_have_text('Edited meanwhile')
                assert len(removals()) == count
                closed.locator('#discardActivities').click()
                passed('an edit that is open when a removal completes is not lost silently')

                # The list can change while Start checks it.
                count = remove_and_close()
                closed.locator('[data-tab=activities]').click()
                held, before_start = [], len(starts())
                closed.route('**/api/activity-editor', lambda route: route.continue_() if held else held.append(route))
                closed.locator('#activityList [data-start]').nth(1).click()
                fixture['remove_release'] = True
                removed(count)
                held[0].continue_()
                expect(closed.locator('#activityList .active .activity-name')).to_have_text(saved_editor['activities'][0]['name'])
                assert starts()[before_start:] == [aid], starts()[before_start:]
                closed.unroute('**/api/activity-editor')
                closed.locator('#standby').click()
                expect(closed.locator('#activityList .active')).to_have_count(0)
                passed('Start plays the activity that was chosen when a removal shortens the list meanwhile')

                count = remove_and_close()
                purge_removal(removals()[-1])
                fixture['ended_sessions'] = ['Bearer ' + closed.evaluate('token'), 'Bearer ']
                expect(closed.locator('#login')).to_be_visible()
                expect(notice).to_have_text(unconfirmed)
                fixture['unauthorized'].clear()
                closed.wait_for_timeout(1000)
                assert not fixture['unauthorized'], fixture['unauthorized']
                log_in()
                expect(notice).to_have_text('')
                closed.locator('[data-tab=amityDevices]').click()
                removed(count)
                passed('a session that ends after Remove was closed says that the result is unknown and stops asking for it')

                count = remove_and_close()
                closed.route('**/api/reboot', lambda route: route.fulfill(json={}))
                closed.locator('[data-tab=advanced]').click()
                closed.once('dialog', lambda question: question.accept())
                closed.locator('#reboot').click()
                expect(closed.locator('#login')).to_be_visible()
                closed.wait_for_timeout(1000)
                expect(notice).to_have_text('Restarting Amity.')
                fixture['remove_release'] = True
                log_in()
                closed.locator('[data-tab=amityDevices]').click()
                closed.wait_for_function('() => !polling')
                passed('a removal that is still going on does not hide the message about a restart')
            finally:
                closed.close()
                system['named_devices'] = saved_names
            fixture['config'] = deepcopy(saved_config)
            editor.clear()
            editor.update(saved_editor)
            system['membership']['peers'] = deepcopy(saved_peers)
            system['membership']['membership_revision'] = '1'
            page.evaluate('amityInterface.refresh()')
            expect(rows.first.locator('h3')).to_have_text('amity-living-room')
            expect(rows.first.get_by_role('button', name='Remove')).to_have_count(0)
            # Successful device changes reload the saved activity projection.
            # A concurrent server deletion cannot silently erase a local draft.
            projection_baseline = deepcopy(editor)
            editor['activities'] = deepcopy(projection_baseline['activities'][:1])
            page.evaluate('refreshActivityConfiguration()')
            page.locator('[data-tab=activities]').click()
            expect(page.locator('#activityList article')).to_have_count(1)
            passed('completed device changes can immediately reload the saved activity projection')
            page.locator('#activityList article').first.locator('[data-edit]').click()
            page.locator('#activityFields input').first.fill('Unrelated unsaved draft')
            page.locator('#activityForm button[type=submit]').click()
            editor['activities'] = []
            page.evaluate('refreshActivityConfiguration()')
            expect(page.locator('#message')).to_have_text('Activities changed. Reload the page before saving your edits.')
            expect(page.locator('#activityList')).to_contain_text('Unrelated unsaved draft')
            before_save = len([path for path, _ in fixture['posts'] if path == '/api/activity-editor'])
            page.locator('#saveActivities').click()
            expect(page.locator('#message')).to_have_text('Activities changed in another session. Reload the page before continuing.')
            assert len([path for path, _ in fixture['posts'] if path == '/api/activity-editor']) == before_save
            passed('device changes preserve unsaved activity drafts and require the existing reload conflict path')
            editor.clear()
            editor.update(projection_baseline)
            page.reload()
            expect(page.locator('#admin')).to_be_visible()
            page.locator('[data-tab=advanced]').click()
            backup = deepcopy(configuration)
            backup['controller_octopus_id'] = 'f'*32
            upload = dict(name='amity-config.json', mimeType='application/json', buffer=json.dumps(backup).encode())
            page.once('dialog', lambda dialog: dialog.dismiss())
            page.locator('#restore').set_input_files(upload)
            expect(page.locator('#restore')).to_have_value('')
            assert not [p for p, _ in fixture['posts'] if p.endswith('/restore')]
            confirmations = []
            def confirm_restore(dialog):
                confirmations.append(dialog.message)
                dialog.accept()
            page.once('dialog', confirm_restore)
            page.locator('#restore').set_input_files(upload)
            expect(page.locator('#message')).to_have_text('Configuration restored. Re-pair the remote and re-enroll added Amity devices before repairing activities.')
            assert 'powered off and disconnected' in confirmations[0]
            restored = [b for p, b in fixture['posts'] if p.endswith('/restore')]
            assert len(restored) == 1 and restored[0]['configuration'] == backup
            assert not [p for p, _ in fixture['posts'] if p in ('/api/restore', '/api/config')]
            passed('existing Advanced restore confirms old-main isolation and submits guarded portable recovery without playback')
            account = browser.new_page(viewport=dict(width=430, height=900))
            try:
                account.on('pageerror', lambda error: errors.append(str(error)))
                account.goto(f'http://127.0.0.1:{server.server_port}/')
                account.locator('#password').fill('fixture')
                account.locator('#password').press('Enter')
                expect(account.locator('#admin')).to_be_visible()
                account.locator('[data-tab=advanced]').click()
                form = account.locator('#changePassword')
                new_password = form.get_by_label('New password', exact=True)
                confirmation = form.get_by_label('Confirm new password', exact=True)
                expect(new_password).to_have_attribute('type', 'password')
                expect(confirmation).to_have_attribute('type', 'password')
                changes = lambda: [b for p, b in fixture['posts'] if p == '/api/password']
                new_password.fill('replacement')
                form.get_by_role('button', name='Change password', exact=True).click()
                assert not changes()
                confirmation.fill('replacemenT')
                form.get_by_role('button', name='Change password', exact=True).click()
                expect(account.locator('#message')).to_have_text('Passwords do not match.')
                expect(account.locator('#admin')).to_be_visible()
                assert not changes()
                confirmation.fill('replacement')
                form.get_by_role('button', name='Change password', exact=True).click()
                expect(account.locator('#login')).to_be_visible()
                expect(account.locator('#message')).to_have_text('Password changed.')
                assert changes() == [dict(password='replacement')]
                expect(new_password).to_have_value('')
                expect(confirmation).to_have_value('')
            finally:
                account.close()
            passed('Advanced password change requires matching entries before submitting')

            # Fresh pages cover a lone main's labels without and with adapters,
            # including initial hydration, scan and editor choices.
            saved_editor, saved_status = deepcopy(editor), deepcopy(status)
            saved_boards = deepcopy(fixture['config']['octopuses'])
            saved_system = deepcopy(system)
            lone = None
            try:
                system['named_devices'] = [dict(octopus_id=controller, hostname='amity-living-room')]
                system['membership']['peers'] = []
                for location in ('', 'Adapter 1'):
                    fixture['config']['octopuses'] = [b for b in saved_boards if b['octopus_id'] == controller]
                    local_choices = [dict(c, location=location) for c in choices[:2]]
                    editor['device_choices'] = local_choices
                    editor['activities'] = [dict(activity_id=aid, name='Watch TV', display=local_choices[0]['value'],
                                                 source=local_choices[1]['value'], audio=local_choices[0]['value'])]
                    status['device_choices'] = local_choices
                    status['devices'] = [dict(device, location=location) for device in saved_status['devices'][:2]]
                    status['current_activity'] = -1
                    lone = browser.new_page(viewport=dict(width=430, height=900))
                    lone.on('pageerror', lambda error: errors.append(str(error)))
                    lone.goto(f'http://127.0.0.1:{server.server_port}/')
                    lone.locator('#password').fill('fixture')
                    lone.locator('#password').press('Enter')
                    expect(lone.locator('#admin')).to_be_visible()
                    lone.locator('#discover').click()
                    expect(lone.locator('#deviceList .device')).to_have_count(2)
                    if not location:
                        expect(lone.locator('#deviceList .device-location')).to_have_count(0)
                        expect(lone.locator('#deviceList')).not_to_contain_text('Adapter')
                        screenshot = 'controller-lone-main-locations-ui-0.1.73.png'
                    else:
                        expect(lone.locator('#deviceList .device-location')).to_have_text(['Adapter 1', 'Adapter 1'])
                        screenshot = 'controller-lone-main-multi-adapter-locations-ui-0.1.73.png'
                    expect(lone.locator('#deviceList')).not_to_contain_text('amity-living-room')
                    assert not re.search(r'HDMI adapter|screen connection|source connection', lone.locator('#deviceList').inner_text(), re.I)
                    lone.screenshot(path=str(ROOT/'test-results'/screenshot), full_page=True)
                    lone.get_by_role('button', name='Edit Watch TV', exact=True).click()
                    suffix = f' · {location}' if location else ''
                    expect(lone.locator('#activityFields input').nth(1)).to_have_value('Display' + suffix)
                    expect(lone.locator('#activityFields input').nth(2)).to_have_value('Apple TV' + suffix)
                    expect(lone.locator('#sourceDeviceNames option')).to_have_attribute('value', 'Apple TV' + suffix)
                    lone.locator('#cancelActivity').click()
                    passed('a lone main with equipment on its first adapter only uses plain equipment names without location labels' if not location
                           else 'a lone main with equipment on several adapters keeps Adapter 1 in equipment rows, editor fields and device choices')
                    lone.get_by_role('button', name='Edit Watch TV', exact=True).click()
                    for index, value in enumerate(['Typed names', 'Display', 'Apple TV']):
                        lone.locator('#activityFields input').nth(index).fill(value)
                    lone.locator('#activityForm button[type=submit]').click()
                    with lone.expect_response(lambda response: response.request.method == 'POST' and response.url.endswith('/api/activity-editor')):
                        lone.locator('#saveActivities').click()
                    assert editor['activities'][0]['name'] == 'Typed names'
                    assert [editor['activities'][0][role] for role in ('display', 'source')] == [c['value'] for c in local_choices]
                    passed('a typed name without its location selects the saved equipment')
                    lone.close()
                    lone = None
            finally:
                if lone is not None:
                    lone.close()
                editor.clear()
                editor.update(saved_editor)
                status.clear()
                status.update(saved_status)
                fixture['config']['octopuses'] = saved_boards
                system.clear()
                system.update(saved_system)
            saved_configuration, saved_management_system = deepcopy(fixture['config']), deepcopy(system)
            try:
                retained, replacement = (f'{n:032x}' for n in (91, 92))
                # Saved names leave their consortium to the configuration; observations name it.
                old_name = dict(octopus_id=retained, tentacle_id=0, side='front', osd_name='Stored TV')
                replacement_name = {'consortium_id': 'c'*32, **old_name, 'octopus_id': replacement}
                fixture['config']['octopuses'] = [dict(octopus_id=controller, supported_tentacles=4),
                                                  dict(octopus_id=retained, supported_tentacles=4),
                                                  dict(octopus_id=replacement, supported_tentacles=4)]
                fixture['config']['activities'] = [dict(activity_id=aid, label='Watch TV', display=old_name)]
                system['named_devices'] = [dict(octopus_id=controller, hostname='amity-living-room'),
                                           dict(octopus_id=retained, hostname='amity-retained'),
                                           dict(octopus_id=replacement, hostname='amity-replacement')]
                system['membership']['peers'] = [dict(octopus_id=replacement, hostname='amity-replacement',
                                                       enrolled=True, ready=True, supported_tentacles=4,
                                                       configured_tentacles_mask=0xf, boot_id='d'*32)]
                system['observations'] = [dict(resolved=True, title='Replacement TV', qualified_name=replacement_name)]
                page.locator('[data-tab=amityDevices]').click()
                page.evaluate('() => window.amityInterface.refresh()')
                retained_row = page.locator('#managedAmityList article').filter(
                    has=page.get_by_role('heading', name='amity-retained', exact=True))
                expect(retained_row).to_have_count(1)
                retained_row.get_by_role('button', name='Replace amity-retained', exact=True).click()
                replacement_dialog = page.locator('dialog:visible')
                expect(replacement_dialog).not_to_contain_text('The remote stays on the original Amity.')
                expect(replacement_dialog.get_by_role('combobox', name='Added Amity', exact=True)).to_have_value(replacement)
                replacement_dialog.get_by_role('button', name='Replace', exact=True).click()
                expect(replacement_dialog).to_contain_text('Replacement: amity-replacement')
                equipment_rows = replacement_dialog.locator('.equipment-row')
                expect(equipment_rows).to_have_count(1)
                for shown in ('Stored TV', 'Adapter 1 · Display', 'Found'):
                    expect(equipment_rows.first).to_contain_text(shown)
                system['observations'] = []
                page.evaluate('() => window.amityInterface.refresh()')
                connection = equipment_rows.first.get_by_role('combobox', name='Stored TV connection', exact=True)
                expect(connection.locator('option')).to_have_text([f'Adapter {n} · {side}' for n in range(1, 5) for side in ('Display', 'Source')])
                expect(connection).to_have_value('0:front')
                connection.select_option('2:front')
                expect(connection).to_have_value('2:front')
                system['membership']['peers'] = []
                page.evaluate('() => window.amityInterface.refresh()')
                expect(replacement_dialog).to_contain_text('amity-replacement is not connected.')
                expect(connection.locator('option')).to_have_count(8)
                expect(connection).to_have_value('2:front')
                replacement_dialog.get_by_role('button', name='Cancel', exact=True).click()
                passed('management loads canonical saved owners and activities while the activity editor keeps its projection, and Replace offers every adapter, also of an Amity it lost')
            finally:
                fixture['config'].clear()
                fixture['config'].update(saved_configuration)
                system.clear()
                system.update(saved_management_system)
            # The page stays open while an Amity is added: every activity
            # control must still work without a reload.
            fixture['fail_add'] = False
            page.locator('#addAmity').click()
            dialog = page.locator('dialog:visible')
            dialog.get_by_label('Name', exact=True).fill('amity-office')
            dialog.get_by_role('button', name='Add', exact=True).click()
            expect(page.locator('#message')).to_have_text('Amity added.')
            requests = lambda: [body for path, body in fixture['posts'] if path == '/api/activity-editor/activity']
            before_add = len(requests())
            page.locator('[data-tab=activities]').click()
            start = page.locator('#activityList [data-start]').first
            expect(start).to_have_text('Start')
            start.click()
            expect(page.locator('#activityList .active')).to_have_count(1)
            expect(start).to_have_text('Repair')
            start.click()
            expect(start).to_be_enabled()
            # Another session's edit cannot keep the equipment on.
            unchanged = deepcopy(editor['activities'])
            editor['activities'][1]['name'] = 'Renamed in another session'
            editor['expected_config_revision'] = str(int(editor['expected_config_revision'])+1)
            page.locator('#standby').click()
            expect(page.locator('#activityList .active')).to_have_count(0)
            editor['activities'] = unchanged
            started = editor['activities'][0]['activity_id']
            assert [body['activity_id'] for body in requests()[before_add:]] == [started, started, None]
            page.locator('[data-tab=advanced]').click()
            page.once('dialog', confirm_restore)
            page.locator('#restore').set_input_files(upload)
            expect(page.locator('#message')).to_contain_text('Configuration restored.')
            passed('Start, Repair, Standby and Restore work after adding an Amity without reloading the page')
            assert not errors, errors
            passed('no browser script errors')
            browser.close()
    finally:
        initial_status_ready.set()
        server.shutdown()
    (ROOT/'test-results/controller-system-ui-0.1.73.json').write_text(json.dumps(dict(checks=checks, script_errors=errors), indent=2)+'\n')


if __name__ == '__main__':
    main()
