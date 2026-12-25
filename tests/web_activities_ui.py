#!/usr/bin/env python3
# Copyright 2026.
# This file is part of Amity-esp32.
# Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
# GNU General Public License as published by the Free Software Foundation, either version 3 of the
# License, or (at your option) any later version.

"""Exercise activity editing races and discovery visibility with a local API fixture."""
import json
import re
from copy import deepcopy
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Event, Thread
from playwright.sync_api import sync_playwright, expect

ROOT = Path(__file__).resolve().parents[1]
SIRI, ATOMIC = ('F0:1D:BC:12:34:56', 'Siri Remote, Gen 3'), ('D4:8A:FC:9E:21:07', 'Couch Clicker Atomic')


def remote_state(*remotes, **setup):
    """/api/remotes: the search for another remote, then the paired remotes, earliest first."""
    return {'ready': True, 'max_remotes': 2, 'scanning': False, 'pairing': False, 'too_far': False,
            'connecting': False, 'last_error': 0, 'link_failed': False, 'remotes': list(remotes), **setup}


def paired_remote(address, name, **fields):
    return {'address': address, 'name': name, 'connected': False, 'connecting': False, 'waiting': False,
            'unpairing': False, 'battery': -1, 'charging': None, 'rssi': None, 'last_error': 0,
            'link_failed': False, **fields}


def main():
    fixture = {
        'remote_unpair_gate': None, 'remote_unpair_async': False,
        'config': {'activities': [{'name': 'TV', 'display': 'TV', 'source': 'Player'},
                                               {'name': 'Music', 'display': '', 'source': 'Player', 'audio': 'Receiver'}]},
        'config_calls': 0, 'remotes': remote_state(), 'unpair_bodies': [], 'matter_remove_calls': [], 'fail_matter_remove': False, 'activity_calls': [], 'remote_calls': [], 'remote_pair_gate': None, 'fail_unpair': False, 'setup_error': False, 'matter': {'fabrics': [], 'commissioning': False}, 'discover_gate': None, 'fail_discover': False, 'fail_save': False, 'save_gate': None, 'defer_standby': False, 'fail_standby': False, 'fail_start': False, 'expired': False, 'logins': 0,
        'status': {'version': 'test', 'hardware': 'Amity Board / Fin', 'free_heap': 200000,
                   'wifi_connected': True, 'wifi_ssid': 'Home', 'wifi_rssi': -45, 'wifi_channel': 6,
                   'ready': True, 'discovering': False, 'discovery_generation': 1,
                   'current_activity': -1, 'front_address': 4, 'back_address': 0,
                   'tx_errors': 10, 'rx_dropped': 5, 'devices': [
                       {'name': 'TV', 'bus': 'front', 'type': 0, 'address': 0, 'physical_address': 0},
                       {'name': 'Receiver', 'bus': 'back', 'type': 5, 'address': 5, 'physical_address': 4096},
                       {'name': 'Player', 'bus': 'back', 'type': 4, 'address': 4, 'physical_address': 8192}]}}

    # Human-facing fixture state is projected through the same current editor
    # DTO as shipping Amity; the backup endpoint serves only current saved data.
    group, controller, boot = (f'{value:032x}' for value in (1, 2, 4))
    fixture.update(config_revision=1, presentation_revision=1, state_revision=1, next_activity_id=100)
    type_roles = {0: ['display', 'audio'], 1: ['source'], 3: ['source'], 4: ['source'], 5: ['audio', 'switch'], 6: ['switch'], 7: ['switch']}
    likely_roles = {'display': ['display', 'audio'], 'source': ['source'], 'audio': ['audio', 'switch'], 'switch': ['switch']}

    def component(name):
        return f'{controller}:0:back:{name}' if name else ''

    def normalize_rows():
        for row in fixture['config']['activities']:
            if 'activity_id' not in row:
                row['activity_id'] = f'{fixture["next_activity_id"]:032x}'
                fixture['next_activity_id'] += 1
            for role in ('display', 'source', 'audio'):
                row.setdefault(role, '')

    def choices():
        """What the activities use and what a scan found."""
        normalize_rows()
        used = {}
        for row in fixture['config']['activities']:
            for role in ('display', 'source', 'audio', 'switch'):
                name = (row.get('switch') or {}).get('device') if role == 'switch' else row[role]
                if name:
                    used.setdefault(name, []).append(role)
        found = {device['name']: type_roles.get(device.get('type'), []) for device in fixture['status']['devices']}
        result = []
        for name in dict.fromkeys([*used, *found]):
            roles = found.get(name) or [likely for role in used.get(name, []) for likely in likely_roles[role]]
            roles = list(dict.fromkeys([*roles, *used.get(name, [])]))
            if roles:
                result.append(dict(value=component(name), title=name, location='', roles=roles))
        return result

    def editor():
        available = choices()
        rows = deepcopy(fixture['config']['activities'])
        for row in rows:
            for role in ('display', 'source', 'audio'):
                row[role] = component(row[role])
            if row.get('switch'):
                row['switch']['device'] = component(row['switch']['device'])
        return dict(version=1, expected_config_revision=str(fixture['config_revision']),
                    expected_presentation_revision=str(fixture['presentation_revision']),
                    activities=rows, device_choices=available)

    def editor_status():
        result = deepcopy(fixture['status'])
        result.update(expected_config_revision=str(fixture['config_revision']),
                      expected_presentation_revision=str(fixture['presentation_revision']),
                      expected_state_revision=str(fixture['state_revision']), expected_boot_id=boot,
                      device_choices=choices(), activity_settling=False)
        rows, current = fixture['config']['activities'], result['current_activity']
        result['current_activity_id'] = rows[current]['activity_id'] if 0 <= current < len(rows) else ''
        for device in result['devices']:
            device.update(title=device['name'], location='', name=component(device['name']))
        return result

    def configuration():
        dto = editor()
        rows = []
        def saved(value):
            return dict(octopus_id=controller, tentacle_id=0, side='back', osd_name=visible_name(value)) if value else None
        for row in dto['activities']:
            value = dict(activity_id=row['activity_id'], label=row['name'],
                         **{role: saved(row[role]) for role in ('display', 'source', 'audio')},
                         switch_device=saved(row.get('switch', {}).get('device', '')),
                         switch_input=row.get('switch', {}).get('input', 0))
            rows.append(value)
        order = [row['activity_id'] for row in rows]
        return dict(version=5, consortium_id=group, controller_octopus_id=controller,
                    config_revision=str(fixture['config_revision']), presentation_revision=str(fixture['presentation_revision']),
                    octopuses=[dict(octopus_id=controller, supported_tentacles=4)],
                    activities=rows, activity_order=order,
                    external_slots=[dict(slot=index, activity_id=value, tombstone=False, hidden=False, alias='') for index, value in enumerate(order)])

    def visible_name(value):
        if not value:
            return ''
        assert value.startswith(component(' ')[:-1]), 'Editor saves must retain exact current equipment selectors'
        return value.split(':', 3)[3]

    class Handler(SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=str(ROOT / 'components/web_admin/assets'), **kwargs)

        def log_message(self, *args):
            pass

        def end_headers(self):
            self.send_header('Content-Security-Policy', "default-src 'self'; script-src 'self'; style-src 'self'")
            super().end_headers()

        def reply(self, body, status=200):
            data = json.dumps(body).encode()
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            if self.path == '/api/setup':
                if fixture['setup_error']:
                    return self.reply({'error': 'Fixture startup failed'}, 500)
                return self.reply({'required': False})
            if self.path.startswith('/api/') and fixture['expired']:
                return self.reply({'error': 'Login required'}, 401)
            endpoints = {'/api/config': configuration(), '/api/activity-editor': editor(), '/api/activity-editor/status': editor_status(),
                         '/api/system': dict(mode='coordinator', octopus_id=controller, consortium_id=group, boot_id=boot,
                                             hostname='amity-test', named_devices=[dict(octopus_id=controller, hostname='amity-test')],
                                             membership=dict(coordinator=True, authority_ready=True, member=False, membership_revision='1', peers=[])),
                         '/api/homekit': dict(available=False, paired=False),
                         '/api/remotes': fixture['remotes'],
                         '/api/matter': fixture['matter']}
            if self.path in endpoints:
                return self.reply(deepcopy(endpoints[self.path]))
            super().do_GET()

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', '0'))))
            if self.path == '/api/login':
                fixture['logins'] += 1
                fixture['expired'] = False
                return self.reply({'token': 'fixture-session'})
            if self.path == '/api/activity-editor/activity':
                assert body['expected_config_revision'] == str(fixture['config_revision'])
                assert body['expected_state_revision'] == str(fixture['state_revision']) and body['expected_boot_id'] == boot
                assert 'index' not in body
                index = next((i for i, row in enumerate(fixture['config']['activities']) if row['activity_id'] == body['activity_id']), -1)
                assert body['activity_id'] is None or index >= 0
                if index < 0 and fixture['fail_standby']:
                    return self.reply({'error': 'Could not stop the activity'}, 500)
                if index >= 0 and fixture['fail_start']:
                    return self.reply({'error': 'Could not start the activity'}, 500)
                fixture['activity_calls'].append(index)
                if index >= 0 or not fixture['defer_standby']:
                    fixture['status']['current_activity'] = index
                fixture['state_revision'] += 1
                return self.reply(dict(operation_id=body['request_id'], stage='complete'))
            if self.path == '/api/activity-editor':
                assert body['version'] == 1
                assert body['expected_config_revision'] == str(fixture['config_revision'])
                assert body['expected_presentation_revision'] == str(fixture['presentation_revision'])
                fixture['config_calls'] += 1
                if fixture['fail_save']:
                    return self.reply({'error': 'Could not save configuration'}, 500)
                rows = deepcopy(body['activities'])
                for row in rows:
                    for role in ('display', 'source', 'audio'):
                        row[role] = visible_name(row[role])
                    if row.get('switch'):
                        row['switch']['device'] = visible_name(row['switch']['device'])
                active_index = fixture['status']['current_activity']
                active = fixture['config']['activities'][active_index] if active_index >= 0 else None
                if active and next((row for row in rows if row.get('activity_id') == active['activity_id']), None) != active:
                    return self.reply({'error': 'Stop this activity before editing or deleting it.'}, 409)
                fixture['config'] = dict(activities=rows)
                normalize_rows()
                fixture['config_revision'] += 1
                fixture['status']['current_activity'] = next((index for index, row in enumerate(rows)
                    if active and row['activity_id'] == active['activity_id']), -1)
                fixture['state_revision'] += 1
                if fixture['save_gate']:
                    assert fixture['save_gate'].wait(20)
                return self.reply(dict(operation_id=body['request_id'], stage='applied', saved=True))
            if self.path.startswith('/api/remotes/'):
                fixture['remote_calls'].append(self.path)
            if self.path == '/api/remotes/pair':
                assert body == {}, 'UI must request automatic pairing without selecting an address'
                if fixture['remote_pair_gate']:
                    assert fixture['remote_pair_gate'].wait(20)
                fixture['remotes'].update(pairing=True, scanning=True, last_error=0, link_failed=False)
            if self.path == '/api/remotes/stop':
                assert body == {}
                fixture['remotes'].update(pairing=False, scanning=False, connecting=False, too_far=False)
            if self.path == '/api/remotes/unpair':
                fixture['unpair_bodies'].append(body)
                assert set(body) == {'address'}, 'UI must name exactly the remote to unpair'
                if fixture['remote_unpair_gate']:
                    assert fixture['remote_unpair_gate'].wait(20)
                if fixture['fail_unpair']:
                    return self.reply({'error': 'Could not unpair'}, 500)
                remotes = fixture['remotes']['remotes']
                assert any(remote['address'] == body['address'] for remote in remotes)
                if fixture['remote_unpair_async']:
                    next(remote for remote in remotes if remote['address'] == body['address'])['unpairing'] = True
                else:
                    remotes[:] = [remote for remote in remotes if remote['address'] != body['address']]
            if self.path == '/api/matter/remove':
                if fixture['fail_matter_remove']:
                    return self.reply({'error': 'Could not remove connection'}, 500)
                fixture['matter_remove_calls'].append(body['index'])
                removed_home = any(f['index'] == body['index'] and f['vendor'] == 0x1349
                                   for f in fixture['matter']['fabrics'])
                fixture['matter']['fabrics'] = [f for f in fixture['matter']['fabrics'] if f['index'] != body['index']]
                if removed_home and not any(f['vendor'] == 0x1349 for f in fixture['matter']['fabrics']):
                    fixture['matter']['fabrics'] = [f for f in fixture['matter']['fabrics'] if f['vendor'] != 0x1384]
            if self.path == '/api/matter/open':
                fixture['matter'] = {'fabrics': [], 'commissioning': True, 'manual_code': '12345678901', 'qr_modules': ['1' * 21] * 21}
            if self.path == '/api/matter/close':
                fixture['matter'] = {'fabrics': [], 'commissioning': False}
            if self.path == '/api/activity-editor/discover':
                if fixture['fail_discover']:
                    return self.reply({'error': 'Could not scan HDMI'}, 500)
                if fixture['discover_gate']:
                    assert fixture['discover_gate'].wait(20)
                fixture['status']['discovering'] = True
                return self.reply(dict(operation_id=body['request_id'], stage='complete'))
            self.reply({'ok': True})

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    Thread(target=server.serve_forever, daemon=True).start()
    checks = []

    def passed(name):
        checks.append(name)
        print('PASS', name, flush=True)

    try:
        with sync_playwright() as p:
            browser = p.chromium.launch(headless=True)
            try:
                page = browser.new_page()
                page.set_default_timeout(10000)
                errors = []
                page.on('pageerror', lambda error: errors.append(str(error)))
                page.goto(f'http://127.0.0.1:{server.server_port}/')
                expect(page.locator('#login')).to_be_visible()
                page.locator('#password').fill('fixture-password')
                page.locator('#password').press('Enter')
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling && !activityActionPending')
                assert fixture['logins'] == 1
                passed('Enter submits login once')
                fixture['status']['activity_error'] = 'Some equipment is not responding. Scan HDMI and try again.'
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(page.locator('#message')).to_have_text(fixture['status']['activity_error'])
                passed('asynchronous activity failure is visible after admission')
                fixture['status']['activity_error'] = ''
                page.evaluate("() => message('')")
                hardware = page.locator('#hardwareError')
                expect(hardware).to_be_hidden()
                fixture['status']['hardware_error'] = 'HDMI control could not start. Check the device wiring or install firmware intended for this hardware. Administration remains available.'
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(hardware).to_be_visible();expect(hardware).to_have_text(fixture['status']['hardware_error'])
                expect(page.locator('#message')).to_have_text('')
                page.locator('[data-tab=matter]').click();expect(hardware).to_be_hidden()
                page.locator('[data-tab=activities]').click();expect(hardware).to_be_visible()
                fixture['status']['hardware_error'] = ''
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(hardware).to_be_hidden()
                passed('an HDMI startup failure stays visible on the Activities tab without a popup')
                save = page.locator('#saveActivities')
                discard = page.locator('#discardActivities');expect(discard).to_be_hidden()
                expect(save).to_be_hidden()
                expect(page.locator('[data-tab=devices]')).to_have_count(0)
                expect(page.locator('#devices')).to_be_hidden()
                passed('saved activities and cached devices need no extra controls')
                starts = page.locator('[data-start]')
                expect(page.locator('#standby')).to_be_hidden()
                expect(starts.first).to_have_text('Start')
                starts.first.click()
                expect(starts.first).to_have_text('Repair')
                expect(starts.nth(1)).to_have_text('Start')
                expect(page.locator('#standby')).to_be_visible()
                starts.first.click()
                page.wait_for_function('() => !polling && !activityActionPending')
                page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'] == [0, 0]
                passed('active activity offers Repair and resubmits the same activity')
                fixture['status']['current_activity'] = 1
                page.evaluate('() => refresh()')
                expect(starts.first).to_have_text('Start')
                expect(starts.nth(1)).to_have_text('Repair')
                page.locator('#standby').click()
                expect(page.locator('#standby')).to_be_hidden()
                expect(starts.nth(1)).to_have_text('Start')
                page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'] == [0, 0, -1]
                passed('external activity changes update Repair and Standby returns to inactive controls')
                standby_button=page.locator('#standby')
                starts.first.click();page.wait_for_function('() => !activityActionPending');expect(standby_button).to_be_enabled()
                fixture['defer_standby']=True;standby_button.click();expect(standby_button).to_be_disabled()
                page.wait_for_function('() => !polling');page.evaluate('() => refresh()');page.wait_for_function('() => !polling')
                expect(standby_button).to_be_visible();expect(standby_button).to_be_disabled()
                fixture['status']['current_activity']=-1;page.evaluate('() => refresh()');expect(standby_button).to_be_hidden()
                starts.first.click();page.wait_for_function('() => !activityActionPending');expect(standby_button).to_be_enabled()
                passed('Standby stays disabled from its press until it disappears')
                standby_button.click();expect(standby_button).to_be_disabled()
                fixture['status']['current_activity']=1;page.evaluate('() => refresh()');expect(standby_button).to_be_enabled()
                standby_button.click();expect(standby_button).to_be_disabled()
                starts.nth(1).click();page.wait_for_function('() => !activityActionPending');expect(starts.nth(1)).to_have_text('Repair');expect(standby_button).to_be_enabled()
                fixture['defer_standby']=False;fixture['fail_standby']=True;standby_button.click()
                expect(page.locator('#message')).to_have_text('Could not stop the activity');expect(standby_button).to_be_enabled()
                fixture['fail_standby']=False;page.locator('#dismissMessage').click();standby_button.click();expect(standby_button).to_be_hidden()
                page.wait_for_function('() => !polling && !activityActionPending')
                passed('another current activity, a later start or a failed request re-enables Standby')
                def edit(index=0):
                    page.locator('#activityList article').nth(index).locator('[data-edit]').click()
                    expect(page.locator('#activityEditor')).to_be_visible()
                    expect(page.locator('#activityForm button[type=submit]')).to_have_text('OK')
                def rename(value,index=0):
                    edit(index);page.locator('#activityFields input').first.fill(value)
                    page.locator('#activityForm').get_by_role('button',name='OK',exact=True).click()
                    expect(page.locator('#activityEditor')).to_be_hidden()
                def drag(source,target):
                    page.locator('#activityList').scroll_into_view_if_needed()
                    expected=page.locator('#activityList .activity-name').all_text_contents()
                    expected.insert(target,expected.pop(source))
                    handle=page.locator('[data-drag]').nth(source).bounding_box()
                    row=page.locator('#activityList article').nth(target).bounding_box()
                    page.mouse.move(handle['x']+handle['width']/2,handle['y']+handle['height']/2)
                    page.mouse.down();page.mouse.move(handle['x']+handle['width']/2,row['y']+row['height']/2,steps=10);page.mouse.up()
                    expect(page.locator('#activityList .activity-name')).to_have_text(expected)
                def standby():
                    page.locator('#standby').click()
                    expect(page.locator('#standby')).to_be_hidden()
                    page.wait_for_function('() => !polling && !activityActionPending')

                starts.first.click();page.wait_for_function('() => !activityActionPending')
                current_id=fixture['config']['activities'][0]['activity_id']
                current_row=deepcopy(fixture['config']['activities'][0])
                active_row=page.locator('#activityList article').first
                for control in ('Edit','Delete'):
                    expect(active_row.get_by_role('button',name=f'{control} TV',exact=True)).to_be_disabled()
                    expect(active_row.get_by_role('button',name=f'{control} TV',exact=True)).to_have_attribute('title','Stop this activity before editing or deleting it.')
                expect(page.locator('#activityList article').nth(1).locator('[data-edit]')).to_be_enabled()
                page.evaluate('() => openActivityEditor(config.activities[0])')
                expect(page.locator('#activityEditor')).to_be_hidden()
                expect(page.locator('#message')).to_have_text('Stop this activity before editing or deleting it.')
                before_calls=len(fixture['activity_calls'])
                rename('Music during playback',1);save.click();expect(save).to_be_hidden()
                assert fixture['status']['current_activity']==0 and fixture['config']['activities'][0]==current_row
                assert len(fixture['activity_calls'])==before_calls
                rename('Music',1);save.click();expect(save).to_be_hidden()
                drag(0,1);save.click();expect(save).to_be_hidden()
                assert fixture['status']['current_activity']==1 and fixture['config']['activities'][1]['activity_id']==current_id
                expect(starts.nth(1)).to_have_text('Repair')
                expect(page.locator('#activityList article').nth(1).locator('[data-delete]')).to_be_disabled()
                drag(1,0);save.click();expect(save).to_be_hidden();standby()
                passed('current activity cannot be edited or deleted; editing another activity and reordering preserve its identity and playback')

                edit(1);page.locator('#activityFields input').first.fill('Pending Music edit')
                page.evaluate('''() => {
                    window.savedAddComponent=window.amityInterface.addComponent;
                    window.amityInterface.addComponent=async (role,name,selected)=>{window.pendingEquipmentChoice=selected;};
                }''')
                page.locator('#activityFields input[data-device-role=source]').click()
                page.locator('#activityFields .device-options:not([hidden])').get_by_role('option',name='Add component…',exact=True).click()
                page.evaluate('() => { window.amityInterface.addComponent=window.savedAddComponent; }')
                page.locator('#activityFields input[data-device-role=source]').click()
                expect(page.locator('#activityFields .device-options:not([hidden])')).to_be_visible()
                fixture['status']['current_activity']=1;page.evaluate('() => refresh()')
                expect(page.locator('#activityFields input').first).to_be_disabled()
                expect(page.locator('#activityFields .device-options:not([hidden])')).to_have_count(0)
                assert page.locator('#activityFields button:enabled').count()==0
                expect(page.locator('#activityForm button[type=submit]')).to_be_disabled()
                expect(page.locator('#editorStart')).to_be_disabled()
                expect(page.locator('#activityEditor #message')).to_have_text('Stop this activity before editing or deleting it.')
                page.evaluate("() => window.pendingEquipmentChoice('Changed source')")
                expect(page.locator('#activityFields input[data-device-role=source]')).to_have_value('Player')
                assert page.evaluate('() => editingActivity.activity.source')=='Player'
                page.locator('#cancelActivity').click();expect(save).to_be_hidden();standby()
                rename('Staged TV edit');fixture['status']['current_activity']=0;page.evaluate('() => refresh()')
                expect(save).to_be_disabled();writes_before=fixture['config_calls']
                page.evaluate('() => persistActivities().catch(reportError)')
                expect(page.locator('#message')).to_have_text('Stop this activity before editing or deleting it.')
                assert fixture['config_calls']==writes_before
                discard.click();standby()
                page.locator('#activityList article').nth(1).locator('[data-delete]').click()
                fixture['status']['current_activity']=1;page.evaluate('() => refresh()');expect(save).to_be_disabled()
                discard.click();standby()
                passed('activity changes arriving during an open dialog or after staged edits or deletion block saving the now current activity')
                expect(page.locator('#activityList input')).to_have_count(0)
                expect(page.locator('#activityList article').first.locator('button')).to_have_text(['Edit','Delete','Start'])
                passed('main list contains only names, reorder handles, and Edit/Delete/Start controls')
                saved_before=deepcopy(fixture['config']);writes_before=fixture['config_calls'];activity_before=fixture['status']['current_activity']
                rename('Unwanted edit');page.locator('#activityList article').nth(1).locator('[data-delete]').click()
                page.locator('#addActivity').click();page.locator('#activityForm').get_by_role('button',name='Add',exact=True).click();drag(0,1)
                expect(discard).to_be_visible();discard.click()
                expect(page.locator('#activityList .activity-name')).to_have_text(['TV','Music']);expect(save).to_be_hidden();expect(discard).to_be_hidden()
                assert fixture['config']==saved_before and fixture['config_calls']==writes_before and fixture['status']['current_activity']==activity_before
                assert page.evaluate('() => config.activities')==saved_before['activities']
                expect(starts.first).to_be_enabled();edit();expect(page.locator('#activityFields input').first).to_have_value('TV');page.locator('#cancelActivity').click()
                rename('Unwanted again');discard.click();expect(page.locator('#activityList .activity-name')).to_have_text(['TV','Music'])
                passed('Discard restores edits, deletions, additions and order without writing or changing the active activity')
                # Keyboard and screen reader users keep their place, and every control names its activity.
                named=lambda name: page.get_by_role('button',name=name,exact=True)
                for control in ('Reorder','Edit','Delete','Start'):
                    for activity in ('TV','Music'):expect(named(f'{control} {activity}')).to_have_count(1)
                named('Edit Music').press('Enter');expect(page.locator('#activityFields input').first).to_be_focused()
                page.locator('#activityFields input').first.fill('Radio');page.keyboard.press('Enter');expect(page.locator('#activityEditor')).to_be_hidden()
                expect(named('Edit Radio')).to_be_focused();expect(named('Edit Music')).to_have_count(0)
                named('Delete TV').press('Enter');expect(named('Reorder Radio')).to_be_focused()
                named('Delete Radio').press('Enter');expect(page.locator('#addActivity')).to_be_focused()
                discard.click();named('Delete Music').press('Enter');expect(named('Reorder TV')).to_be_focused();discard.click()
                named('Edit TV').press('Enter');page.locator('#activityFields input').first.fill('Cinema');page.locator('#editorStart').press('Enter')
                expect(page.locator('#editorStart')).to_have_text('Repair');page.wait_for_function('() => !polling && !activityActionPending')
                page.locator('#cancelActivity').press('Enter');expect(named('Repair Cinema')).to_be_focused();expect(named('Repair Cinema')).to_have_text('Repair')
                standby();rename('TV');save.click();expect(save).to_be_hidden();expect(named('Start TV')).to_have_text('Start');saved_before=deepcopy(fixture['config'])
                passed('activity controls name their activity, and focus stays there after OK, after Delete and after starting from the editor')
                rename('Failed staged save');fixture['fail_save']=True;save.click();expect(page.locator('#message')).to_have_text('Could not save configuration')
                expect(save).to_have_text('Save activities');expect(save).to_be_enabled()
                expect(discard).to_be_enabled();discard.click();expect(save).to_be_hidden();expect(discard).to_be_hidden();expect(page.locator('#message')).to_have_text('')
                assert fixture['config']==saved_before;fixture['fail_save']=False
                passed('Discard remains available after a failed save and clears its stale error')
                edit();page.locator('#editorStart').click();expect(page.locator('#editorStart')).to_have_text('Repair')
                page.locator('#editorStart').click();expect(page.locator('#editorStart')).to_be_enabled()
                page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'][-2:]==[0,0]
                expect(page.locator('#activityFields input').first).to_be_disabled()
                expect(page.locator('#activityForm button[type=submit]')).to_be_disabled()
                expect(page.locator('#activityList .activity-name').first).to_have_text('TV')
                page.locator('#cancelActivity').click();expect(save).to_be_hidden();standby()
                passed('modal starts and repairs saved activity; its fields become read only until standby')
                # The editor's own start is no news to report; one from elsewhere is.
                warning='Stop this activity before editing or deleting it.';notice=page.locator('#message')
                page.evaluate('''() => {
                    window.shownWarnings=0;
                    new MutationObserver(()=>{if(noticeText.textContent===activeActivityMessage)++window.shownWarnings;})
                        .observe(noticeText,{childList:true,characterData:true,subtree:true});
                }''')
                def poll():
                    page.wait_for_function('() => !polling && !activityActionPending')
                    page.evaluate('() => refresh()')
                def started_quietly():
                    expect(page.locator('#editorStart')).to_have_text('Repair');poll()
                    expect(page.locator('#activityFields input').first).to_be_disabled()
                    expect(notice).to_have_text('');assert page.evaluate('() => window.shownWarnings')==0
                def started_elsewhere(index):
                    fixture['status']['current_activity']=-1;poll();expect(page.locator('#editorStart')).to_have_text('Start')
                    expect(notice).to_have_text('')
                    fixture['status']['current_activity']=index;poll()
                    expect(page.locator('#activityEditor #message')).to_have_text(warning)
                    expect(notice).to_have_class('error');page.evaluate('() => { window.shownWarnings=0; }')
                edit();page.locator('#editorStart').click();started_quietly();started_elsewhere(0)
                page.locator('#editorStart').click();started_quietly();started_elsewhere(0)
                page.locator('#cancelActivity').click();standby()
                # A status read before the start can still arrive after it.
                edit();page.wait_for_function('() => !polling');page.evaluate('() => { polling=true;window.shownWarnings=0; }')
                page.locator('#editorStart').click();page.wait_for_function('() => !activityActionPending')
                page.evaluate('() => { polling=false; }');started_quietly()
                page.locator('#cancelActivity').click();standby()
                passed('Start in the editor shows no error, also when an older status arrives late; a later start from elsewhere is reported')
                edit();page.locator('#activityFields input').first.fill('TV started');page.locator('#editorStart').click();started_quietly();started_elsewhere(0)
                assert fixture['config']['activities'][0]['name']=='TV started'
                page.locator('#cancelActivity').click();standby();rename('TV');save.click();expect(save).to_be_hidden()
                page.locator('#addActivity').click();page.locator('#activityFields input').first.fill('Added and started')
                page.evaluate('() => { window.shownWarnings=0; }');page.locator('#editorStart').click();started_quietly()
                assert fixture['config']['activities'][2]['name']=='Added and started' and fixture['status']['current_activity']==2
                started_elsewhere(2);page.locator('#cancelActivity').click();standby()
                page.locator('#activityList article').last.locator('[data-delete]').click();save.click();expect(save).to_be_hidden()
                expect(page.locator('#activityList .activity-name')).to_have_text(['TV','Music'])
                passed('Save and start shows no error for an edited or added activity')
                edit();fixture['fail_start']=True;page.locator('#editorStart').click()
                expect(page.locator('#activityEditor #message')).to_have_text('Could not start the activity')
                expect(page.locator('#editorStart')).to_have_text('Start');expect(page.locator('#activityFields input').first).to_be_enabled()
                poll();expect(notice).to_have_text('Could not start the activity')
                fixture['status']['current_activity']=0;poll();expect(page.locator('#activityEditor #message')).to_have_text(warning)
                fixture['fail_start']=False;page.locator('#cancelActivity').click();standby()
                passed('a failed start stays reported, and so does a start from elsewhere after it')
                edit();page.locator('#activityFields input').first.fill('Escape edit');page.keyboard.press('Escape')
                expect(page.locator('#activityEditor')).to_be_hidden();expect(save).to_be_hidden()
                passed('Escape dismisses modal without applying edits')
                edit();page.locator('#activityFields input').first.fill('Backdrop edit')
                dialog=page.locator('#activityEditor');box=dialog.bounding_box();writes_before=fixture['config_calls']
                page.mouse.click(box['x']+5,box['y']+5);expect(dialog).to_be_visible()
                page.mouse.move(box['x']+5,box['y']+5);page.mouse.down();page.mouse.move(5,5,steps=5);page.mouse.up();expect(dialog).to_be_visible()
                page.mouse.click(5,5);expect(dialog).to_be_hidden();expect(save).to_be_hidden()
                assert fixture['config_calls']==writes_before and fixture['config']['activities'][0]['name']=='TV'
                expect(page.locator('#activityList .activity-name').first).to_have_text('TV')
                passed('activity backdrop discards edits without saving; inside padding and a press dragged outside do not cancel')
                rename('Changed');expect(save).to_be_visible();expect(starts.first).to_be_disabled();expect(starts.nth(1)).to_be_enabled()
                edit();page.locator('#activityFields input').first.fill('TV');before_calls=len(fixture['activity_calls'])
                expect(page.locator('#editorStart')).to_have_text('Start');page.locator('#editorStart').click();page.wait_for_function('() => !activityActionPending')
                assert len(fixture['activity_calls'])==before_calls+1 and fixture['activity_calls'][-1]==0
                assert fixture['config']['activities'][0]['name']=='TV'
                page.locator('#cancelActivity').click();expect(page.locator('#activityList .activity-name').first).to_have_text('Changed');standby()
                passed('modal draft reverted to saved settings can start without persisting other staged edits')
                rename('TV');expect(save).to_be_hidden();expect(starts.first).to_be_enabled()
                passed('reverting staged edits restores saved baseline; unaffected saved activity stays runnable')
                edit();page.locator('#activityFields input').nth(3).fill('Receiver');page.locator('#activityForm').get_by_role('button',name='OK',exact=True).click();expect(save).to_be_visible()
                edit();page.locator('#activityFields input').nth(3).fill('');page.locator('#activityForm').get_by_role('button',name='OK',exact=True).click();expect(save).to_be_hidden()
                passed('missing and empty optional fields compare equally')
                page.locator('#addActivity').click();expect(page.locator('#activityEditorTitle')).to_have_text('Add activity');expect(page.locator('#activityList article')).to_have_count(2)
                expect(page.locator('#activityForm button[type=submit]')).to_have_text('Add')
                page.locator('#activityFields input').first.fill('Discarded new activity');page.mouse.click(5,5)
                expect(page.locator('#activityEditor')).to_be_hidden();expect(page.locator('#activityList article')).to_have_count(2);expect(save).to_be_hidden()
                assert fixture['config_calls']==writes_before
                page.locator('#addActivity').click();page.locator('#activityForm').get_by_role('button',name='Add',exact=True).click();expect(save).to_be_visible()
                page.locator('#activityList article').last.locator('[data-delete]').click();expect(save).to_be_hidden()
                passed('Add opens draft modal; cancel adds nothing; adding then deleting restores baseline')
                drag(0,1);expect(save).to_be_visible();expect(page.locator('#activityList .activity-name')).to_have_text(['Music','TV'])
                starts.first.click();expect(starts.first).to_have_text('Repair');page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'][-1]==1
                edit(1);page.locator('#editorStart').click();expect(page.locator('#editorStart')).to_have_text('Repair');page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'][-1]==0;page.locator('#cancelActivity').click()
                passed('dragged list and modal Start target saved indices, not unsaved positions')
                page.locator('[data-drag]').nth(1).press('ArrowUp');expect(save).to_be_hidden()
                expect(page.locator('#activityList .activity-name')).to_have_text(['TV','Music'])
                passed('keyboard reorder and reversing a drag restore the persisted order')
                standby();page.locator('#activityList article').first.locator('[data-delete]').click();starts.first.click();expect(starts.first).to_have_text('Repair');page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'][-1]==1
                page.reload();expect(page.locator('#admin')).to_be_visible();page.wait_for_function('() => !polling && !activityActionPending')
                passed('deleting an earlier draft row never shifts the index sent to the device')
                fixture['fail_save']=True;edit();page.locator('#activityFields input').first.fill('Changed');before_calls=len(fixture['activity_calls']);page.locator('#editorStart').click()
                expect(page.locator('#activityEditor #message')).to_have_text('Could not save configuration');expect(page.locator('#editorStart')).to_be_enabled()
                assert len(fixture['activity_calls'])==before_calls and fixture['config']['activities'][0]['name']=='TV'
                expect(page.locator('#activityList .activity-name').first).to_have_text('TV')
                passed('failed Save and start retains modal draft without changing the list or starting stale settings')
                fixture['fail_save']=False;page.locator('#editorStart').click();expect(page.locator('#editorStart')).to_have_text('Repair');expect(page.locator('#editorStart')).to_be_enabled()
                assert fixture['config']['activities'][0]['name']=='Changed' and fixture['activity_calls'][-1]==0
                page.locator('#cancelActivity').click();expect(save).to_be_hidden();standby()
                rename('TV');expect(save).to_be_visible();rename('Changed');expect(save).to_be_hidden()
                passed('Save and start persists first; successful save becomes comparison baseline')
                rename('Unwanted after save');discard.click();expect(page.locator('#activityList .activity-name')).to_have_text(['Changed','Music'])
                expect(starts.first).to_have_text('Start');expect(starts.first).to_be_enabled();expect(save).to_be_hidden();expect(discard).to_be_hidden()
                assert page.evaluate('() => config.activities')==fixture['config']['activities']
                passed('Discard uses the latest successful save and restores correct Repair mapping')
                rename('Submitted');gate=Event();fixture['save_gate']=gate;save.click();expect(save).to_be_disabled();expect(save).to_have_text('Saving...')
                assert page.locator('#activities button:enabled').count()==0
                expect(page.locator('[data-drag]').first).to_have_attribute('aria-disabled','true')
                page.locator('[data-drag]').first.press('ArrowDown');expect(page.locator('#activityList .activity-name').first).to_have_text('Submitted')
                gate.set();page.wait_for_function('() => !saving');expect(save).to_be_hidden();fixture['save_gate']=None
                expect(save).to_have_text('Save activities')
                passed('saving shows Saving... and locks editing, starting and drag order until persisted indices are known')
                edit();page.locator('#activityFields input').first.fill('Music');page.locator('#activityForm').get_by_role('button',name='OK',exact=True).click()
                expect(page.locator('#activityEditor #message')).to_have_text('Activity names must be unique.');page.locator('#cancelActivity').click();expect(save).to_be_hidden()
                passed('duplicate activity names stay in the modal for correction')
                calls_before,writes_before=len(fixture['activity_calls']),fixture['config_calls']
                for role in ('display','source','audio','switch'):
                    field=page.locator(f'#activityFields [data-device-role={role}]');page.evaluate("() => message('')");edit()
                    for press in (page.locator('#activityForm').get_by_role('button',name='OK',exact=True),page.locator('#editorStart')):
                        field.fill('Mystery box');expect(notice).to_have_text('');press.click()
                        expect(page.locator('#activityEditor #message')).to_have_text(f'Choose {role} from the device list, including its location.')
                        expect(field).to_be_focused();expect(field).to_have_value('Mystery box')
                        expect(page.locator('.device-options:visible').get_by_role('option',name='Add component…',exact=True)).to_be_visible()
                    page.locator('#cancelActivity').click();expect(save).to_be_hidden()
                assert len(fixture['activity_calls'])==calls_before and fixture['config_calls']==writes_before
                passed('equipment that is not in the list is refused in the modal, with its field ready for another choice')
                baseline=deepcopy(fixture['config']);before_calls=len(fixture['activity_calls'])
                fixture['config']['activities'].reverse();starts.first.click()
                expect(page.locator('#message')).to_contain_text('Activities changed in another session')
                assert len(fixture['activity_calls'])==before_calls
                rename('Unsaved local');save.click();expect(page.locator('#message')).to_contain_text('Activities changed in another session')
                assert fixture['config']['activities'][0]['name']=='Music'
                fixture['config']=baseline;page.reload();expect(page.locator('#admin')).to_be_visible();page.wait_for_function('() => !polling && !activityActionPending')
                passed('changes saved by another session block stale starts and overwrites')
                starts.first.click();expect(starts.first).to_have_text('Repair');page.wait_for_function('() => !activityActionPending')
                rows,badges=page.locator('#activityList article'),page.locator('.activity-badge')
                def saved_elsewhere(activities,current):
                    fixture['config']={'activities':activities};fixture['config_revision']+=1;fixture['status']['current_activity']=current;poll()
                def running(index):
                    page.wait_for_function('() => !polling');expect(page.locator('#standby')).to_be_visible()
                    for n in range(2):
                        mine=n==index;edit_button=rows.nth(n).locator('[data-edit]')
                        expect(starts.nth(n)).to_have_text('Repair' if mine else 'Start')
                        expect(badges.nth(n)).to_be_visible(visible=mine);expect(edit_button).to_be_enabled(enabled=not mine)
                running(0)
                started,other=deepcopy(fixture['config']['activities'])
                saved_elsewhere([other,started],1);running(0)
                rename('Unsaved local',1);poll();running(0);discard.click();running(0)
                added={**deepcopy(other),'activity_id':'f'*32,'name':'Added elsewhere'}
                saved_elsewhere([added,other,started],2);running(0)
                fixture['status']['current_activity']=0;poll();running(None)
                standby();fixture['config']=baseline;page.reload();expect(rows).to_have_count(2);page.wait_for_function('() => !polling && !activityActionPending')
                passed('activities reordered or added in another session keep Active and its locks on the running activity')
                names,login=page.locator('#activityList .activity-name'),page.locator('#login')
                def session_ends():
                    page.wait_for_function('() => !polling');fixture['expired']=True;page.evaluate('() => refresh().catch(reportError)')
                    expect(login).to_be_visible();expect(page.locator('#admin')).to_be_hidden();expect(notice).to_have_text('')
                def log_in():
                    page.locator('#password').fill('fixture-password');page.locator('#password').press('Enter')
                    expect(page.locator('#admin')).to_be_visible();page.wait_for_function('() => !polling && !activityActionPending')
                rename('Kept edit');drag(0,1);page.locator('#addActivity').click();page.locator('#activityFields input').first.fill('Kept addition')
                page.locator('#activityForm button[type=submit]').click();expect(names).to_have_text(['Music','Kept edit','Kept addition'])
                session_ends();log_in()
                expect(names).to_have_text(['Music','Kept edit','Kept addition']);expect(notice).to_have_text('');expect(discard).to_be_visible()
                expect(starts.first).to_be_enabled();expect(starts.nth(1)).to_be_disabled()
                identities=[row['activity_id'] for row in fixture['config']['activities']]
                save.click();expect(save).to_be_hidden()
                assert [row['name'] for row in fixture['config']['activities']]==['Music','Kept edit','Kept addition']
                assert [row['activity_id'] for row in fixture['config']['activities']][:2]==identities[::-1]
                rename('Kept again');session_ends();log_in();discard.click();expect(names).to_have_text(['Music','Kept edit','Kept addition']);expect(save).to_be_hidden()
                passed('unsaved activities outlive a session that ends by itself, and can still be saved or discarded')
                rename('Dropped edit');session_ends();fixture['config']=deepcopy(baseline);log_in()
                expect(notice).to_have_text('The saved activities changed, so your unsaved changes were dropped.')
                expect(names).to_have_text(['Submitted','Music']);expect(save).to_be_hidden()
                page.locator('#dismissMessage').click()
                session_ends();fixture['config']['activities'].reverse();log_in();expect(names).to_have_text(['Music','Submitted']);expect(notice).to_have_text('')
                fixture['config']=baseline;page.reload();expect(names).to_have_text(['Submitted','Music']);page.wait_for_function('() => !polling && !activityActionPending')
                rename('Stored edit');page.locator('#addActivity').click();page.locator('#activityFields input').first.fill('Stored addition')
                page.locator('#activityForm button[type=submit]').click();session_ends()
                fixture['config']=deepcopy(baseline);fixture['config']['activities'][0]['name']='Stored edit'
                fixture['config']['activities'].append({**deepcopy(other),'activity_id':'e'*32,**dict.fromkeys(('display','source','audio'),''),'name':'Stored addition'})
                log_in();expect(names).to_have_text(['Stored edit','Music','Stored addition']);expect(save).to_be_hidden();expect(notice).to_have_text('')
                fixture['config']=baseline;page.reload();expect(names).to_have_text(['Submitted','Music']);page.wait_for_function('() => !polling && !activityActionPending')
                passed('unsaved activities are dropped with a message when the saved ones changed while logged out, unless they are what was saved')
                questions,sent=[],[]
                page.on('request',lambda request:sent.append(request.url.split('/api/')[-1]) if request.method=='POST' and '/api/' in request.url else None)
                def upload(control,name,contents):
                    page.locator(control).set_input_files({'name':name,'mimeType':'application/octet-stream','buffer':contents})
                def change_password():
                    for control in ('#newPassword','#confirmNewPassword'):page.locator(control).fill('new-password')
                    page.locator('#changePassword button').click()
                firmware=bytearray(300);firmware[0]=0xe9;firmware[32:36]=(0xabcd5432).to_bytes(4,'little');firmware[48:53]=b'0.2.0'
                endings={'Log out?':page.locator('#logout').click,'Restart Amity?':page.locator('#reboot').click,'Change password?':change_password,
                         'Replace saved configuration with this backup?':lambda:upload('#restore','backup.json',b'{"activities":[]}'),
                         'The selected firmware version (0.2.0)':lambda:upload('#firmware','amity.bin',bytes(firmware))}
                def ask(action,accept):
                    questions.clear();sent.clear()
                    page.once('dialog',lambda dialog:(questions.append(dialog.message),dialog.accept() if accept else dialog.dismiss()))
                    page.locator('[data-tab=advanced]').click()
                    with page.expect_event('dialog'):action()
                    page.wait_for_function('() => !polling')
                rename('Unsaved edit')
                for question,action in endings.items():
                    ask(action,False);expect(page.locator('#firmware')).to_be_enabled()
                    assert len(questions)==1 and questions[0].startswith('Activity changes that you have not saved will be lost.\n'+question),questions
                    expect(page.locator('#admin')).to_be_visible();assert not sent,sent
                page.locator('[data-tab=activities]').click();expect(names).to_have_text(['Unsaved edit','Music']);expect(save).to_be_visible()
                passed('logging out, restarting, changing the password, restoring and updating ask before unsaved activities are lost')
                for question in ('Log out?','Restart Amity?','Change password?'):
                    ask(endings[question],True);expect(login).to_be_visible();log_in()
                    expect(names).to_have_text(['Submitted','Music']);expect(save).to_be_hidden();expect(notice).to_have_text('')
                    rename('Unsaved edit')
                ask(endings['Replace saved configuration with this backup?'],True);expect(notice).to_have_text('Configuration restored.')
                expect(names).to_have_text(['Submitted','Music']);expect(save).to_be_hidden()
                def unexpected(dialog):
                    questions.append(dialog.message);dialog.dismiss()
                questions.clear();page.on('dialog',unexpected);page.locator('#logout').click();expect(login).to_be_visible();log_in()
                page.remove_listener('dialog',unexpected);assert not questions,questions
                passed('unsaved activities do not return after the user agreed to lose them, and logging out without any asks nothing')
                edit();page.locator('#activityFields input').first.fill('Draft survives polling')
                fixture['status']['discovering']=True;page.evaluate('() => refresh()')
                assert page.locator('#activityEditor button:enabled').count()==0
                page.keyboard.press('Escape');expect(page.locator('#activityEditor')).to_be_visible()
                fixture['status']['discovering']=False;page.wait_for_function('() => !polling && !activityActionPending');page.evaluate('() => refresh()')
                expect(page.locator('#activityFields input').first).to_have_value('Draft survives polling')
                page.locator('#cancelActivity').click();expect(save).to_be_hidden()
                passed('external scans lock the open dialog and polling preserves its draft')
                drag(0,1);page.locator('#addActivity').click();page.locator('#activityFields input').first.fill('New from dialog');page.locator('#editorStart').click()
                expect(page.locator('#editorStart')).to_have_text('Repair');expect(page.locator('#editorStart')).to_be_enabled()
                page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'][-1]==2
                assert [a['name'] for a in fixture['config']['activities']]==['Music','Submitted','New from dialog']
                page.locator('#cancelActivity').click();expect(save).to_be_hidden();starts.nth(1).click();expect(starts.nth(1)).to_have_text('Repair');page.wait_for_function('() => !activityActionPending');assert fixture['activity_calls'][-1]==1
                passed('new modal activity saves pending reorder before starting its actual persisted index')
                fixture['config']=baseline;fixture['status']['current_activity']=-1;page.reload();expect(page.locator('#admin')).to_be_visible();page.wait_for_function('() => !polling && !activityActionPending')
                mobile=browser.new_context(viewport={'width':390,'height':844},is_mobile=True,has_touch=True)
                mobile.add_init_script("sessionStorage.setItem('amityToken','fixture-session')")
                touch=mobile.new_page();touch.goto(f'http://127.0.0.1:{server.server_port}/');expect(touch.locator('#admin')).to_be_visible()
                client=mobile.new_cdp_session(touch);handle=touch.locator('[data-drag]').first.bounding_box();target=touch.locator('#activityList article').nth(1).bounding_box()
                x=handle['x']+handle['width']/2;y=handle['y']+handle['height']/2;end=target['y']+target['height']/2
                client.send('Input.dispatchTouchEvent',{'type':'touchStart','touchPoints':[{'x':x,'y':y}]})
                for step in range(1,11):client.send('Input.dispatchTouchEvent',{'type':'touchMove','touchPoints':[{'x':x,'y':y+(end-y)*step/10}]})
                client.send('Input.dispatchTouchEvent',{'type':'touchEnd','touchPoints':[]})
                expect(touch.locator('#activityList .activity-name')).to_have_text(['Music','Submitted'])
                touch.locator('#activityList article').first.locator('[data-edit]').click();expect(touch.locator('#activityEditor')).to_be_visible()
                assert touch.evaluate('document.documentElement.scrollWidth<=innerWidth')
                touch.screenshot(path=str(ROOT/'test-results/activity-modal-mobile.png'))
                touch.locator('#cancelActivity').click();mobile.close()
                edit();page.screenshot(path=str(ROOT/'test-results/activity-modal-desktop.png'));page.locator('#cancelActivity').click()
                passed('touch dragging and modal layout work on a narrow mobile viewport')
                fixture['status']['discovering'] = True
                page.evaluate('() => refresh()')
                assert page.locator('#activities button:enabled').count() == 0
                fixture['status']['discovering'] = False
                page.evaluate('() => refresh()')
                expect(page.locator('#addActivity')).to_be_enabled()
                passed('a scan started elsewhere disables all activity buttons')
                fixture['fail_discover'] = True
                page.locator('#discover').click()
                expect(page.locator('#message')).to_have_text('Could not scan HDMI')
                expect(page.locator('#discover')).to_be_enabled()
                expect(page.locator('#addActivity')).to_be_enabled()
                fixture['fail_discover'] = False
                passed('failed scan request restores activity buttons')
                scan_gate = Event()
                fixture['discover_gate'] = scan_gate
                page.locator('#discover').click()
                expect(page.locator('#addActivity')).to_be_disabled()
                assert page.locator('#activities button:enabled').count() == 0
                page.locator('[data-drag]').first.press('ArrowDown')
                expect(page.locator('#activityList .activity-name').first).to_have_text('Submitted')
                assert page.locator('#activities button:enabled').count() == 0
                scan_gate.set()
                fixture['discover_gate'] = None
                passed('all activity buttons stay disabled during scan submission and form edits')
                expect(page.locator('#devices')).to_be_visible()
                expect(page.locator('#deviceList .device')).to_have_count(0)
                expect(page.locator('#recommendations')).to_be_hidden()
                expect(page.locator('#discoveryStatus')).to_have_text('Scanning HDMI…')
                assert page.locator('#activities button:enabled').count() == 0
                passed('manual scan reveals progress with every activity button disabled')
                fixture['status']['discovering'] = False
                fixture['status']['discovery_generation'] += 1
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('#deviceList .device')).to_have_count(3)
                expect(page.locator('#discoveryStatus')).to_have_text('')
                assert page.locator('#deviceList .device').all_text_contents() == ['Player', 'Receiver', 'TV']
                assert page.locator('#deviceList svg').evaluate_all('(icons) => icons.map(icon => icon.getAttribute("aria-label"))') == ['Source', 'Audio', 'TV']
                passed('device rows show only sorted OSD names with role icons')
                expect(page.locator('#addActivity')).to_be_enabled()
                expect(save).to_be_hidden()
                assert all(b.is_enabled() for b in page.locator('[data-start]').all())
                passed('scan completion restores buttons while preserving unsaved-edit restrictions')
                fixture['status']['devices'].extend([
                    {'name': 'HDMI Switch', 'bus': 'back', 'type': 6, 'address': 14, 'physical_address': 8192},
                    {'name': 'Unknown device', 'bus': 'back', 'type': 255, 'address': 12, 'physical_address': 12288}])
                fixture['status']['discovery_generation'] += 1
                page.evaluate('() => refresh()')
                expect(page.locator('#deviceList svg[aria-label="HDMI switch"]')).to_have_count(1)
                expect(page.locator('#deviceList svg[aria-label="Device"]')).to_have_count(1)
                passed('switch and unknown devices have distinct fallback icons')
                fixture['status']['devices'] = fixture['status']['devices'][:3]
                fixture['status']['discovery_generation'] += 1
                page.evaluate('() => refresh()')
                expect(page.locator('#recommendations')).to_be_visible()
                expect(page.locator('#standby')).to_be_hidden()
                assert page.locator('#discover').bounding_box()['y'] < page.locator('#activityList').bounding_box()['y']
                passed('Scan HDMI is at the top and Standby is hidden while inactive')
                before = page.locator('#activityList article').count()
                page.locator('[data-recommendation]:visible').first.get_by_role('button', name=re.compile('^Edit ')).click()
                expect(page.locator('#activityEditor')).to_be_visible()
                expect(page.locator('#activityEditorTitle')).to_have_text('Edit activity')
                expect(page.locator('#editorStart')).to_have_text('Save and start')
                assert page.locator('#activityFields input[data-device-list]').evaluate_all('(inputs) => inputs.map(input => input.getAttribute("data-device-list"))') == ['displayDeviceNames', 'sourceDeviceNames', 'audioDeviceNames', 'switchDeviceNames']
                passed('recommendations open in the activity editor with the same category-specific device lists')
                name_field, submit = page.locator('#activityFields input').first, page.locator('#activityForm button[type=submit]')
                source_field = page.locator('#activityFields [data-device-role=source]')
                recommended_name, letter = name_field.input_value(), '\u05d0'
                for field, value, error in ((name_field, letter * 50, 'Activity fields must be at most 63 bytes and contain no control characters.'),
                                            (source_field, 'Mystery box', 'Choose source from the device list, including its location.')):
                    before_value = field.input_value();field.fill(value);submit.click()
                    expect(page.locator('#activityEditor #message')).to_have_text(error)
                    field.fill(before_value);expect(notice).to_have_text('')
                expect(page.locator('[data-recommendation] .recommendation-name').first).to_have_text(recommended_name)
                passed('an edited recommendation is checked like an activity when OK is pressed')
                name_field.fill(letter * 31);submit.click();expect(page.locator('#activityEditor')).to_be_hidden()
                rename(letter * 31)
                page.locator('[data-recommendation]:visible').first.locator('[data-add-recommendation]').click()
                expect(page.locator('#activityList .activity-name').last).to_have_text(letter * 29 + ' (2)')
                save.click();expect(save).to_be_hidden()
                assert fixture['config']['activities'][-1]['name'] == letter * 29 + ' (2)'
                page.locator('#activityList article').last.locator('[data-delete]').click()
                rename('Submitted');save.click();expect(save).to_be_hidden();expect(page.locator('#activityList article')).to_have_count(before)
                passed('a recommendation added under a name in use stays within the longest name that can be saved')
                page.locator('[data-recommendation]:visible').first.get_by_role('button', name='Edit').click()
                name_field.fill('My player')
                page.locator('#activityForm').get_by_role('button', name='OK', exact=True).click()
                expect(page.locator('[data-recommendation]:visible').first).to_contain_text('My player')
                expect(page.get_by_role('button', name='Edit My player', exact=True)).to_be_focused()
                expect(page.get_by_role('button', name='Add My player', exact=True)).to_have_text('Add')
                expect(save).to_be_hidden()
                page.get_by_role('button', name='Add My player', exact=True).click()
                expect(save).to_be_visible()
                expect(page.locator('#activityList article')).to_have_count(before + 1)
                expect(page.locator('#recommendations')).to_be_hidden()
                passed('recommendations are editable and added individually without replacing activities')
                added = page.locator('#activityList article').last
                edit(before);page.locator('#activityFields input').first.fill('Renamed activity')
                page.locator('#activityFields input').nth(4).fill('Receiver')
                page.locator('#activityForm').get_by_role('button',name='OK',exact=True).click()
                expect(page.locator('#recommendations')).to_be_hidden()
                passed('recommendation equivalence ignores name and manual switch settings')
                added.get_by_role('button', name='Delete Renamed activity', exact=True).click()
                expect(page.locator('#recommendations')).to_be_visible()
                expect(save).to_be_hidden()
                passed('removing an activity restores its recommendation')
                fixture['status']['devices'].append({'name': 'Nintendo Switch', 'bus': 'back', 'type': 4, 'address': 8, 'physical_address': 12288})
                page.locator('#discover').click()
                expect(page.locator('#discoveryStatus')).to_have_text('Scanning HDMI…')
                fixture['status']['discovering'] = False
                fixture['status']['discovery_generation'] += 1
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('#recommendationList')).to_contain_text('Play Nintendo Switch')
                passed('console recommendations use Play like hdmi_tool.py')
                nintendo = fixture['status']['devices'].pop();poll()
                page.locator('[data-recommendation]').filter(has_text='Nintendo').locator('[data-add-recommendation]').click()
                expect(page.locator('#message')).to_have_text('Choose source from the device list, including its location.')
                expect(save).to_be_hidden();expect(page.locator('#activityList')).not_to_contain_text('Nintendo')
                fixture['status']['devices'].append(nintendo);poll();page.evaluate("() => message('')")
                passed('a recommendation whose equipment is gone is refused when Add is pressed')
                page.evaluate('() => { dirty=false; }')
                fixture['config']['activities'].append({'name': 'Custom saved activity', 'display': 'TV', 'source': 'Player', 'audio': 'Receiver', 'switch': {'device': 'Manual switch', 'input': 7}})
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.locator('#discover').click()
                expect(page.locator('#discoveryStatus')).to_have_text('Scanning HDMI…')
                fixture['status']['discovering'] = False
                fixture['status']['discovery_generation'] += 1
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('[data-recommendation]')).to_have_count(1)
                expect(page.locator('#recommendationList')).to_contain_text('Play Nintendo Switch')
                assert 'Watch Player' not in page.locator('#recommendationList').text_content()
                passed('fresh scan excludes equivalent persisted activities despite different names and switches')
                fixture['status']['devices'] = [d for d in fixture['status']['devices'] if d['name'] != 'Nintendo Switch']
                fixture['status']['discovery_generation'] += 1
                page.evaluate('() => refresh()')
                expect(page.locator('[data-recommendation]')).to_have_count(0)
                expect(page.locator('#recommendations')).to_be_hidden()
                passed('no suggestions are rendered when all scanned activities are already configured')
                # Regression: TV audio must not produce a duplicate with an empty audio role.
                saved_config = deepcopy(fixture['config'])
                saved_devices = deepcopy(fixture['status']['devices'])
                fixture['config']['activities'] = [{'name': 'My TV player', 'display': 'TV', 'source': 'Player',
                                                    'audio': 'TV', 'switch': {'device': 'Manual switch', 'input': 2}}]
                fixture['status']['devices'] = [d for d in saved_devices if d['address'] != 5]
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.locator('#discover').click()
                expect(page.locator('#discoveryStatus')).to_have_text('Scanning HDMI…')
                fixture['status']['discovering'] = False
                fixture['status']['discovery_generation'] += 1
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('[data-recommendation]')).to_have_count(0)
                expect(page.locator('#recommendations')).to_be_hidden()
                passed('TV audio fallback excludes an equivalent saved activity without a receiver')
                # A different audio route is still a different activity under is_equivalent().
                fixture['status']['devices'] = saved_devices
                fixture['status']['discovery_generation'] += 1
                page.evaluate('() => refresh()')
                expect(page.locator('[data-recommendation]')).to_have_count(1)
                assert page.locator('.recommendation-name').evaluate('(el) => getComputedStyle(el).fontWeight') == '400'
                passed('different audio remains recommended and recommendation names are not bold')
                previous_activity, calls = fixture['status']['current_activity'], len(fixture['activity_calls'])
                page.locator('[data-recommendation]:visible').first.get_by_role('button', name=re.compile('^Edit ')).click()
                page.locator('#activityFields input').first.fill('Suggested player')
                page.locator('#editorStart').click()
                expect(page.locator('#activityList article')).to_have_count(2)
                expect(page.locator('#activityList article').last.locator('.activity-badge')).to_be_visible()
                expect(page.locator('#editorStart')).to_have_text('Repair')
                expect(page.locator('#recommendations')).to_be_hidden()
                assert fixture['activity_calls'][calls:] == [1] and fixture['config']['activities'][1]['name'] == 'Suggested player'
                page.locator('#cancelActivity').click()
                fixture['status']['current_activity'] = previous_activity
                passed('Save and start on an edited recommendation adds, saves and starts it')
                fixture['config'] = saved_config
                fixture['status']['devices'].append({'name': 'Nintendo Switch', 'bus': 'back', 'type': 4, 'address': 8, 'physical_address': 12288})
                page.evaluate('() => { dirty=false; }')
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                expect(page.locator('#devices')).to_be_hidden()
                expect(save).to_be_hidden()
                passed('reload hides scan results and reloads saved activity baseline')
                page.locator('[data-tab=advanced]').click()
                expect(page.locator('#diagnostics')).to_contain_text('Firmware')
                diagnostics = page.locator('#diagnostics').text_content()
                assert not any(text in diagnostics for text in ['Amity Board', 'CEC front', 'Transmit failures', 'dropped frames', 'Free memory'])
                passed('settings omit hardcoded hardware and CEC counters')
                expect(page.locator('#advanced')).to_contain_text('Update Firmware')
                expect(page.locator('#advanced')).to_contain_text('Download Amity configuration for backup.')
                expect(page.locator('#backup')).to_have_text('Download')
                expect(page.locator('#advanced')).to_contain_text('Upload, and restore a previous configuration.')
                assert 'Upload an Amity firmware binary' not in page.locator('#advanced').text_content()
                for paired, diagnostic in (((), 'Remote Not paired'),
                                           ((paired_remote(*ATOMIC, waiting=True),), 'Remote Couch Clicker Atomic · Waiting for remote')):
                    for extra, expected_remote_status in [
                            ({}, '' if paired else 'Not paired'),
                            ({'pairing': True, 'scanning': True}, 'Looking for a nearby remote… Bring it close and put it in pairing mode.'),
                            ({'pairing': True, 'connecting': True}, 'Pairing with remote…'),
                            ({'last_error': 8}, 'Pairing failed. Reset the remote’s pairing and try again.'),
                            ({'last_error': 574, 'link_failed': True}, 'Couldn’t connect to the remote. Try again.')]:
                        fixture['remotes'] = remote_state(*deepcopy(paired), **extra)
                        page.evaluate('() => refresh()')
                        expect(page.locator('#remoteStatus')).to_have_text(expected_remote_status)
                        expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                        expect(page.locator('#diagnostics')).to_contain_text(diagnostic)
                        for setup in ('Scanning', 'Connecting', 'error 8', 'error 574'):
                            expect(page.locator('#diagnostics')).not_to_contain_text(setup)
                passed('the search for another remote shows its progress and failures with or without a paired remote, without progress')
                passed('Diagnostics lists only paired remotes, not the search for another')
                for fields, connection in [({}, 'Disconnected'), ({'waiting': True}, 'Waiting for remote'),
                                           ({'connecting': True, 'waiting': True}, 'Connecting'),
                                           ({'last_error': 8, 'waiting': True}, 'Connection failed (error 8)'),
                                           ({'last_error': 574, 'link_failed': True}, 'Connection failed (error 574)'),
                                           ({'last_error': 518, 'waiting': True}, 'Pairing lost. Unpair it, then pair it again'),
                                           ({'unpairing': True, 'connected': True, 'rssi': -58, 'battery': 85}, 'Unpairing')]:
                    fixture['remotes'] = remote_state(paired_remote(*ATOMIC, **fields))
                    page.evaluate('() => refresh()')
                    expect(page.locator('#diagnostics')).to_contain_text('Remote Couch Clicker Atomic · ' + connection)
                    expect(page.locator('#diagnostics')).not_to_contain_text('RSSI -58')
                    expect(page.locator('#diagnostics')).not_to_contain_text('% battery')
                passed("Diagnostics follows a remote that is not connected by its name and connection state")
                for fields, connection in [({'waiting': True, 'battery': 40}, 'Waiting for remote · 40% battery'),
                                           ({'battery': 0}, 'Disconnected · 0% battery'),
                                           ({'last_error': 8, 'waiting': True, 'battery': 40},
                                            'Connection failed (error 8) · 40% battery')]:
                    fixture['remotes'] = remote_state(paired_remote(*ATOMIC, **fields))
                    page.evaluate('() => refresh()')
                    expect(page.locator('#diagnostics')).to_contain_text('Remote Couch Clicker Atomic · ' + connection)
                passed("Diagnostics adds a sleeping remote's last reported battery after its connection state")
                fixture['remotes'] = remote_state(paired_remote(ATOMIC[0], 'Atomic', connected=True, rssi=-58, battery=85))
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('')
                expect(page.locator('#diagnostics')).to_contain_text('Wi-Fi Home · RSSI -45 dBm · channel 6')
                expect(page.locator('#diagnostics')).to_contain_text('Remote Atomic · RSSI -58 dBm · 85% battery')
                passed('Diagnostics shows live remote name, signal and battery')
                column_edges = '''() => [...document.querySelectorAll('#diagnostics .diagnostic-fields')].map(row =>
                    [...row.children].map(cell => cell.textContent.trim() ? cell.getBoundingClientRect().left : null))'''
                edges = page.evaluate(column_edges)
                assert len(edges) == 2 and all(len({round(edge, 1) for edge in column if edge is not None}) == 1 for column in zip(*edges)), edges
                passed('Diagnostics aligns names, separators and RSSI in columns')
                for charging in (True, False, None):
                    fixture['remotes']['remotes'][0]['charging'] = charging
                    page.wait_for_function('() => !polling && !activityActionPending');page.evaluate('() => refresh()')
                    if charging is True:expect(page.locator('#diagnostics')).to_contain_text(' · Charging')
                    else:expect(page.locator('#diagnostics')).not_to_contain_text('Charging')
                    expect(page.locator('#diagnostics')).not_to_contain_text('Not charging')
                    expect(page.locator('#remoteStatus')).to_have_text('')
                fixture['remotes']['remotes'][0].update(connected=False,battery=-1,charging=None)
                page.wait_for_function('() => !polling && !activityActionPending');page.evaluate('() => refresh()')
                expect(page.locator('#diagnostics')).not_to_contain_text('% battery')
                expect(page.locator('#diagnostics')).not_to_contain_text('Charging')
                passed('Diagnostics adds Charging only for an explicitly charging connected remote')
                fixture['remotes'] = remote_state(paired_remote(*SIRI, connected=True, rssi=-61, battery=80, charging=True),
                                                  paired_remote(*ATOMIC, connected=True, rssi=-70, battery=5))
                page.evaluate('() => refresh()')
                expect(page.locator('#diagnostics dt')).to_have_text(['Firmware', 'Wi-Fi', 'Remote', 'Remote'])
                expect(page.locator('#diagnostics dd').nth(2)).to_have_text('Siri Remote, Gen 3 · RSSI -61 dBm · 80% battery · Charging')
                expect(page.locator('#diagnostics dd').nth(3)).to_have_text('Couch Clicker Atomic · RSSI -70 dBm · 5% battery')
                edges = page.evaluate(column_edges)
                assert len(edges) == 3 and all(len({round(edge, 1) for edge in column if edge is not None}) == 1 for column in zip(*edges)), edges
                fixture['remotes']['remotes'][1].update(connected=False, waiting=True)
                page.evaluate('() => refresh()')
                expect(page.locator('#diagnostics dd').nth(3)).to_have_text('Couch Clicker Atomic · Waiting for remote · 5% battery')
                expect(page.locator('#diagnostics dd').nth(2)).to_have_text('Siri Remote, Gen 3 · RSSI -61 dBm · 80% battery · Charging')
                passed('Diagnostics lists each paired remote in pairing order with its own details')
                fixture['remotes'] = remote_state(paired_remote(*SIRI), paired_remote('C8:69:CD:40:AB:12', ' Siri Remote, Gen 3 '))
                page.evaluate('() => refresh()')
                expect(page.locator('#diagnostics dd').nth(2)).to_have_text('Siri Remote, Gen 3 (1) · Disconnected')
                expect(page.locator('#diagnostics dd').nth(3)).to_have_text('Siri Remote, Gen 3 (2) · Disconnected')
                fixture['remotes'] = remote_state()
                page.evaluate('() => refresh()')
                expect(page.locator('#diagnostics dt')).to_have_text(['Firmware', 'Wi-Fi', 'Remote'])
                expect(page.locator('#diagnostics dd').nth(2)).to_have_text('Not paired')
                passed('Diagnostics numbers identical remote names and shows Not paired without remotes')
                page.locator('[data-tab=remotes]').click()
                expect(page.locator('#remoteStatus')).to_have_text('Not paired')
                expect(page.locator('#toggleRemote')).to_have_text('Pair remote')
                expect(page.locator('#remoteList li')).to_have_count(0)
                expect(page.locator('#remoteList')).to_be_hidden()
                expect(page.locator('#remotes .actions button')).to_have_count(1)
                assert not page.locator('#toggleRemote').get_attribute('class')
                pair_gate = Event()
                fixture['remote_pair_gate'] = pair_gate
                page.locator('#toggleRemote').click()
                expect(page.locator('#remoteStatus')).to_contain_text('Looking for a nearby remote')
                expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                expect(page.locator('#toggleRemote')).to_have_text('Pair remote')
                expect(page.locator('#toggleRemote')).to_be_disabled()
                pair_gate.set()
                page.wait_for_function('() => !remotePending')
                assert fixture['remote_calls'] == ['/api/remotes/pair']
                expect(page.locator('#toggleRemote')).to_have_text('Stop pairing')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                passed('automatic pairing shows text feedback while the start request is pending, then offers Stop pairing, without progress')
                page.evaluate('() => refresh()')
                expect(page.locator('#remotes button')).to_have_count(1)
                expect(page.locator('#remoteStatus')).to_contain_text('Looking for a nearby remote')
                expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                expect(page.locator('#toggleRemote')).to_have_text('Stop pairing')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                passed('the search offers Stop pairing instead of another pair request')
                fixture['remotes']['too_far'] = True
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Remote detected. Bring it closer to Amity.')
                expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                expect(page.locator('#toggleRemote')).to_have_text('Stop pairing')
                assert page.locator('#remotes').get_attribute('aria-busy') is None
                passed('weak remote displays a bring-closer prompt while search continues, without progress')
                fixture['remotes']['too_far'] = False
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_contain_text('Looking for a nearby remote')
                passed('stronger signal clears the proximity prompt')
                fixture['remotes'].update(scanning=False, connecting=True)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Pairing with remote…')
                expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                passed('bonding displays a clear pairing message without progress')
                fixture['remotes'].update(pairing=False, connecting=False, last_error=13)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('No nearby remote found. Bring it closer and try again.')
                expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                expect(page.locator('#toggleRemote')).to_be_enabled()
                passed('search timeout provides a retry instruction without progress')
                fixture['remotes'].update(last_error=574, link_failed=True)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Couldn’t connect to the remote. Try again.')
                fixture['remotes'].update(last_error=1285, link_failed=False)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Pairing failed. Reset the remote’s pairing and try again.')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                passed('a search ended by a failed link asks to try again, and a refusal to reset the remote')
                fixture['remotes'] = remote_state(pairing=True, last_error=574, link_failed=True)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Looking for a nearby remote… Bring it close and put it in pairing mode.')
                expect(page.locator('#toggleRemote')).to_have_text('Stop pairing')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                passed('a search still retrying a failed link keeps looking and offers Stop pairing')
                # A remote whose key is gone asks for Unpair, over the result of a search that could not find it.
                lost = 'Couch Clicker Atomic has lost its pairing with Amity. If it no longer works, unpair it, then pair it again.'
                for setup in ({}, {'last_error': 13}):
                    fixture['remotes'] = remote_state(paired_remote(*SIRI, connected=True, rssi=-61),
                                                      paired_remote(*ATOMIC, last_error=518, waiting=True), **setup)
                    page.evaluate('() => refresh()')
                    expect(page.locator('#remoteStatus')).to_have_text(lost)
                    expect(page.get_by_role('button', name='Unpair Couch Clicker Atomic')).to_be_enabled()
                fixture['remotes'].update(pairing=True, scanning=True)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_contain_text('Looking for a nearby remote')
                fixture['remotes'] = remote_state(paired_remote(*ATOMIC, connected=True, rssi=-61))
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('')
                passed('a remote that lost its pairing asks to be unpaired and paired again until it connects')
                for searching in ({'scanning': True}, {'connecting': True}):
                    fixture['remotes'] = remote_state(pairing=True, **searching)
                    page.evaluate('() => refresh()')
                    expect(page.locator('#toggleRemote')).to_have_text('Stop pairing')
                    expect(page.locator('#toggleRemote')).to_be_enabled()
                    stops = fixture['remote_calls'].count('/api/remotes/stop')
                    page.locator('#toggleRemote').click()
                    expect(page.locator('#remoteStatus')).to_have_text('Not paired')
                    expect(page.locator('#toggleRemote')).to_have_text('Pair remote')
                    expect(page.locator('#toggleRemote')).to_be_enabled()
                    assert fixture['remote_calls'].count('/api/remotes/stop') == stops + 1 and fixture['remote_calls'][-1] == '/api/remotes/stop'
                passed('Stop pairing ends a search or a pending connection and returns to Pair remote')
                fixture['remotes'] = remote_state(paired_remote(*SIRI, connected=True))
                page.evaluate('() => refresh()')
                siri = page.get_by_role('button', name='Unpair Siri Remote, Gen 3', exact=True)
                expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3'])
                expect(siri).to_have_text('Unpair')
                expect(siri).to_be_enabled()
                expect(siri).to_have_class('danger')
                expect(page.locator('#remoteStatus')).to_have_text('')
                expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                expect(page.locator('#toggleRemote')).to_have_attribute('aria-busy', 'false')
                expect(page.locator('#remotes progress, #remoteProgress')).to_have_count(0)
                passed('a paired remote is listed by name with its own Unpair, and Pair offers another remote, without progress')
                fixture['remotes']['remotes'][0]['connected'] = False
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('#diagnostics')).to_contain_text('Remote Siri Remote, Gen 3 · Disconnected')
                expect(siri).to_be_enabled()
                expect(page.locator('#remoteStatus')).to_have_text('')
                expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
                passed('a paired but disconnected remote is still listed with Unpair')
                pair_gate = Event()
                fixture['remote_pair_gate'] = pair_gate
                calls = len(fixture['remote_calls'])
                page.locator('#toggleRemote').click()
                expect(page.locator('#remoteStatus')).to_contain_text('Looking for a nearby remote')
                expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
                expect(page.locator('#toggleRemote')).to_be_disabled()
                expect(siri).to_be_disabled()
                pair_gate.set()
                page.wait_for_function('() => !remotePending')
                assert fixture['remote_calls'][calls:] == ['/api/remotes/pair']
                expect(page.locator('#toggleRemote')).to_have_text('Stop pairing')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                expect(page.locator('#toggleRemote')).to_have_attribute('aria-busy', 'true')
                expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3'])
                expect(siri).to_have_text('Unpair')
                expect(siri).to_be_disabled()
                fixture['remotes']['too_far'] = True
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Remote detected. Bring it closer to Amity.')
                expect(siri).to_be_disabled()
                passed('pairing another remote keeps the paired one listed, disables its Unpair and shows the search')
                page.locator('#toggleRemote').click()
                expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                expect(siri).to_be_enabled()
                expect(page.locator('#remoteStatus')).to_have_text('')
                assert fixture['remote_calls'][-1] == '/api/remotes/stop'
                passed('Stop pairing returns to Pair another remote and re-enables Unpair')
                fixture['remotes'].update(last_error=13)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('No nearby remote found. Bring it closer and try again.')
                fixture['remotes'].update(last_error=1285)
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Pairing failed. Reset the remote’s pairing and try again.')
                expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                expect(siri).to_be_enabled()
                passed('a failed search for another remote is reported below the paired remote, which stays usable')
                fixture['remotes'] = remote_state(paired_remote(*SIRI, connected=True), paired_remote(*ATOMIC, connected=True))
                page.evaluate('() => refresh()')
                atomic = page.get_by_role('button', name='Unpair Couch Clicker Atomic', exact=True)
                expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3', 'Couch Clicker Atomic'])
                expect(page.locator('#remoteList button')).to_have_text(['Unpair', 'Unpair'])
                expect(page.locator('#remoteList button')).to_have_class(['danger', 'danger'])
                expect(page.locator('#remotes .actions')).to_be_hidden()
                expect(page.locator('#remoteStatus')).to_have_text('Amity can pair up to two remotes. Unpair one to pair another.')
                passed('two paired remotes are listed by name in pairing order and Pair is hidden at the maximum')
                before = len(fixture['remote_calls'])
                dialogs = []
                page.once('dialog', lambda dialog: (dialogs.append(dialog.message), dialog.dismiss()))
                atomic.click()
                page.wait_for_function('() => !remotePending')
                expect(atomic).to_be_enabled()
                expect(page.locator('#remoteList li')).to_have_count(2)
                assert len(fixture['remote_calls']) == before and dialogs == ['Unpair Couch Clicker Atomic?'], dialogs
                passed('cancelled unpair names the remote and preserves pairing')
                fixture['fail_unpair'] = True
                page.once('dialog', lambda dialog: dialog.accept())
                atomic.click()
                expect(page.locator('#message')).to_have_text('Could not unpair')
                page.wait_for_function('() => !remotePending')
                expect(atomic).to_have_text('Unpair')
                expect(atomic).to_be_enabled()
                expect(siri).to_be_enabled()
                assert fixture['unpair_bodies'][-1] == {'address': ATOMIC[0]}
                page.locator('#dismissMessage').click()
                passed('failed unpair restores the row and allows retry')
                fixture['fail_unpair'] = False
                fixture['remote_unpair_async'] = True
                unpair_gate = Event()
                fixture['remote_unpair_gate'] = unpair_gate
                page.once('dialog', lambda dialog: dialog.accept())
                atomic.click()

                def expect_unpairing():
                    expect(atomic).to_have_text('Unpairing...')
                    expect(atomic).to_be_disabled()
                    expect(atomic).to_have_attribute('aria-busy', 'true')
                    expect(siri).to_have_text('Unpair')
                    expect(siri).to_be_disabled()
                    assert siri.get_attribute('aria-busy') is None
                    expect(page.locator('#remoteStatus')).to_have_text('')
                    expect(page.locator('#remotes .actions')).to_be_hidden()

                expect_unpairing()
                page.evaluate('''() => {
                    window.unpairSnapshots = [];
                    window.unpairObserver = new MutationObserver(() => {
                        unpairSnapshots.push({buttons: [...document.querySelectorAll('#remoteList button')].map(button => [button.textContent, button.disabled]),
                            status: document.querySelector('#remoteStatus').textContent,
                            pair: document.querySelector('#remotes .actions').hidden});
                    });
                    unpairObserver.observe(document.querySelector('#remotes'), {
                        subtree: true, childList: true, characterData: true, attributes: true,
                        attributeFilter: ['disabled', 'aria-busy', 'hidden']
                    });
                }''')
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect_unpairing()
                passed('pending unpair request keeps its row at Unpairing and every button disabled through polling')
                unpair_gate.set()
                page.wait_for_function('() => !remotePending')
                assert fixture['unpair_bodies'][-1] == {'address': ATOMIC[0]}
                expect_unpairing()
                passed('per-remote Unpair names its remote, and an accepted asynchronous unpair stays busy while its bond remains')
                before = len(fixture['remote_calls'])
                page.evaluate('() => document.querySelectorAll("#remoteList button").forEach(button => button.click())')
                assert len(fixture['remote_calls']) == before
                passed('unpairing blocks duplicate remote operations')
                for connected in (True, False):
                    fixture['remotes'] = remote_state(paired_remote(*SIRI, connected=True),
                                                      paired_remote(*ATOMIC, connected=connected, unpairing=True), last_error=13)
                    page.wait_for_function('() => !polling')
                    page.evaluate('() => refresh()')
                    expect_unpairing()
                passed('bond removal and disconnect cannot replace Unpairing with pairing, idle or error status')
                snapshots = page.evaluate('''() => {
                    unpairObserver.disconnect();
                    return unpairSnapshots;
                }''')
                assert snapshots and all(snapshot == {'buttons': [['Unpair', True], ['Unpairing...', True]], 'status': '', 'pair': True}
                                         for snapshot in snapshots), snapshots
                passed('DOM changes never flash an enabled button or incorrect label/status during unpairing')
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.locator('[data-tab=remotes]').click()
                expect_unpairing()
                passed('reloading during unpair restores its busy state from the device')
                fixture['remotes'] = remote_state(paired_remote(*SIRI, connected=True))
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3'])
                expect(siri).to_be_enabled()
                expect(page.locator('#toggleRemote')).to_have_text('Pair another remote')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                expect(page.locator('#toggleRemote')).to_have_attribute('aria-busy', 'false')
                expect(page.locator('#remoteStatus')).to_have_text('')
                passed('a finished unpair removes only its remote and offers Pair another remote again')
                fixture['remote_unpair_async'] = False
                fixture['remote_unpair_gate'] = None
                page.once('dialog', lambda dialog: dialog.accept())
                siri.click()
                page.wait_for_function('() => !remotePending')
                assert fixture['unpair_bodies'][-1] == {'address': SIRI[0]}
                expect(page.locator('#remoteList li')).to_have_count(0)
                expect(page.locator('#toggleRemote')).to_have_text('Pair remote')
                expect(page.locator('#toggleRemote')).to_be_enabled()
                expect(page.locator('#toggleRemote')).to_have_attribute('aria-busy', 'false')
                expect(page.locator('#remoteStatus')).to_have_text('Not paired')
                assert fixture['remotes']['remotes'] == []
                passed('successful unpair of the last remote returns to Not paired and Pair remote')
                fixture['remotes'] = remote_state(paired_remote(*SIRI), paired_remote('C8:69:CD:40:AB:12', 'Siri Remote, Gen 3'))
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteList .remote-name')).to_have_text(['Siri Remote, Gen 3 (1)', 'Siri Remote, Gen 3 (2)'])
                dialogs = []
                page.once('dialog', lambda dialog: (dialogs.append(dialog.message), dialog.dismiss()))
                page.get_by_role('button', name='Unpair Siri Remote, Gen 3 (2)', exact=True).click()
                page.wait_for_function('() => !remotePending')
                assert dialogs == ['Unpair Siri Remote, Gen 3 (2)?'], dialogs
                fixture['remotes'] = remote_state(paired_remote(SIRI[0], '  '))
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteList .remote-name')).to_have_text(['Unnamed remote'])
                expect(page.get_by_role('button', name='Unpair Unnamed remote', exact=True)).to_be_enabled()
                passed('identical remote names are numbered in pairing order, and a nameless remote is Unnamed remote')
                fixture['remotes'] = remote_state()
                page.evaluate('() => refresh()')
                expect(page.locator('#remoteStatus')).to_have_text('Not paired')
                assert 'Hold Power and Volume Up' not in page.locator('#remotes').text_content()
                passed('Settings and Remote copy matches the requested wording')
                page.locator('[data-tab=matter]').click()
                expect(page.locator('#matterStatus')).to_have_text('Not paired')
                expect(page.locator('#matter .actions button')).to_have_count(1)
                page.locator('#toggleMatter').click()
                expect(page.locator('#matterStatus')).to_have_text('Ready to pair')
                expect(page.locator('#toggleMatter')).to_have_text('Stop pairing')
                expect(page.locator('#matterQr svg')).to_be_visible()
                expect(page.locator('#pairingCode')).to_have_text('Pairing code: 1234-567-8901')
                page.locator('#toggleMatter').click()
                expect(page.locator('#matterStatus')).to_have_text('Not paired')
                expect(page.locator('#toggleMatter')).to_have_text('Start pairing')
                expect(page.locator('#matterQr')).to_be_hidden()
                expect(page.locator('#pairingCode')).to_have_text('')
                passed('one Matter button opens and closes pairing and hides inactive QR codes')
                page.locator('#toggleMatter').click()
                expect(page.locator('#matterQr svg')).to_be_visible()
                fixture['matter']['commissioning'] = False
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('#matterQr')).to_be_hidden()
                expect(page.locator('#matterStatus')).to_have_text('Not paired')
                expect(page.locator('#toggleMatter')).to_have_text('Start pairing')
                passed('expired Matter pairing hides QR and resets the toggle')
                fixture['matter'] = {'commissioning': False, 'fabrics': [
                    {'index': 2, 'label': 'Home', 'vendor': 0x1349},
                    {'index': 3, 'label': '', 'vendor': 0x1384},
                    {'index': 4, 'label': 'Home', 'vendor': 0x6006}]}
                page.evaluate('() => refresh()')
                expect(page.locator('#matterStatus')).to_have_text('Connected')
                expect(page.locator('#fabricList button')).to_have_text(['Remove Apple Home', 'Remove Google Home'])
                passed('Apple Keychain is hidden alongside Apple Home and another platform')
                page.once('dialog', lambda dialog: dialog.dismiss())
                page.get_by_role('button', name='Remove Apple Home', exact=True).click()
                assert fixture['matter_remove_calls'] == []
                expect(page.locator('#fabricList button')).to_have_count(2)
                page.once('dialog', lambda dialog: dialog.accept())
                page.get_by_role('button', name='Remove Apple Home', exact=True).click()
                expect(page.locator('#fabricList button')).to_have_text(['Remove Google Home'])
                assert fixture['matter_remove_calls'] == [2]
                assert all(f['vendor'] != 0x1384 for f in fixture['matter']['fabrics'])
                passed('Apple removal requests only Home removal and lets firmware clean up Keychain')
                fixture['fail_matter_remove'] = True
                page.once('dialog', lambda dialog: dialog.accept())
                page.get_by_role('button', name='Remove Google Home', exact=True).click()
                expect(page.locator('#message')).to_have_text('Could not remove connection')
                expect(page.get_by_role('button', name='Remove Google Home', exact=True)).to_be_enabled()
                fixture['fail_matter_remove'] = False
                passed('failed connection removal retains the entry and permits retry')
                fixture['matter']['fabrics'] = [
                    {'index': 2, 'label': 'Main', 'vendor': 0x1349},
                    {'index': 5, 'label': 'Cabin', 'vendor': 0x1349},
                    {'index': 3, 'label': '', 'vendor': 0x1384}]
                page.evaluate('() => refresh()')
                expect(page.locator('#fabricList button')).to_have_text(['Remove Apple Home (Main)', 'Remove Apple Home (Cabin)'])
                page.once('dialog', lambda dialog: dialog.accept())
                page.get_by_role('button', name='Remove Apple Home (Main)', exact=True).click()
                expect(page.locator('#fabricList button')).to_have_text(['Remove Apple Home'])
                assert any(f['vendor'] == 0x1384 for f in fixture['matter']['fabrics'])
                passed('removing one of two Apple homes retains the hidden Keychain association')
                fixture['matter']['fabrics'] = [{'index': 3, 'label': '', 'vendor': 0x1384}, {'index': 9, 'label': 'Custom controller', 'vendor': 0xfff1}]
                page.evaluate('() => refresh()')
                expect(page.locator('#fabricList button')).to_have_text(['Remove Custom controller'])
                passed('orphan Keychain is hidden while unknown labeled controllers remain visible')
                fixture['matter']['fabrics'] = [{'index': 3, 'label': '', 'vendor': 0x1384}]
                page.evaluate('() => refresh()')
                expect(page.locator('#matterStatus')).to_have_text('Not paired')
                expect(page.locator('#fabricList button')).to_have_count(0)
                passed('Keychain alone never displays an association or Connected status')
                fixture['matter']['fabrics'] = []
                page.evaluate('() => refresh()')
                expect(page.locator('#matterStatus')).to_have_text('Not paired')
                expect(page.locator('#fabricList button')).to_have_count(0)
                passed('idle Remote and Matter tabs show Not paired before and after pairing operations')
                fixture['config'] = {'activities': []}
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.locator('#discover').click()
                expect(page.locator('#discoveryStatus')).to_have_text('Scanning HDMI…')
                fixture['status']['discovering'] = False
                fixture['status']['discovery_generation'] += 1
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('#activityList article')).to_have_count(0)
                expect(save).to_be_hidden()
                expect(page.locator('#recommendations')).to_be_visible()
                passed('current empty configuration offers scanned recommendations without overwriting saved activities')
                page.evaluate('() => { dirty=false; }')
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.locator('#discover').click()
                expect(page.locator('#discoveryStatus')).to_have_text('Scanning HDMI…')
                fixture['status']['discovering'] = False
                fixture['status']['discovery_generation'] += 1
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh()')
                expect(page.locator('#activityList article')).to_have_count(0)
                expect(page.locator('#recommendations')).to_be_visible()
                expect(save).to_be_hidden()
                passed('explicitly saved empty activities are preserved until recommendations are added')

                fixture['config'] = {'activities': [
                    {'name': 'Cinema', 'display': 'Offline TV', 'source': 'Player', 'audio': 'Offline Receiver',
                     'switch': {'device': 'HDMI Switch', 'input': 3}},
                    {'name': 'Games', 'display': 'Offline TV', 'source': 'Offline Console', 'audio': ''},
                    {'name': 'Quiet', 'display': 'Player', 'source': 'Player', 'audio': '   '}]}
                new_console = {'name': 'New Console', 'type': 4, 'address': 8}
                fixture['status']['devices'] = [device for device in fixture['status']['devices']
                                                 if device['name'] in ['Player', 'Receiver', 'TV']] + [new_console]
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                options = page.locator('#activities datalist option')
                def device_names():
                    return options.evaluate_all('(options) => [...new Set(options.map(option => option.value))].sort((a,b) => a.localeCompare(b))')
                expected_names = ['HDMI Switch', 'New Console', 'Offline Console', 'Offline Receiver', 'Offline TV', 'Player', 'Receiver', 'TV']
                assert device_names() == expected_names, device_names()
                passed('device suggestions merge the equipment of every activity with scan results, deduplicated without blank names')
                page.locator('#addActivity').click()
                expect(page.locator('#activityFields input[data-device-list$=DeviceNames]')).to_have_count(4)
                assert device_names() == expected_names
                page.locator('#cancelActivity').click()
                edit(1)
                expect(page.locator('#activityFields input[data-device-list$=DeviceNames]')).to_have_count(4)
                assert 'HDMI Switch' in device_names() and 'Offline Receiver' in device_names()
                page.locator('#cancelActivity').click()
                passed('create and edit dialogs offer device names saved in other activities, including optional switches')
                def role_names(role):
                    return page.locator('#'+role+'DeviceNames option').evaluate_all('(options) => options.map(option => option.value)')
                assert role_names('display') == ['Offline TV', 'Player', 'TV']
                assert role_names('source') == ['New Console', 'Offline Console', 'Player']
                assert role_names('audio') == ['Offline Receiver', 'Offline TV', 'Receiver', 'TV']
                assert role_names('switch') == ['HDMI Switch', 'Offline Receiver', 'Receiver']
                passed('equipment roles filter each dropdown and retain roles already used by saved activities')
                fixture['status']['devices'] += [
                    {'name': 'Recorder', 'type': 1, 'address': 1},
                    {'name': 'Tuner', 'type': 3, 'address': 3},
                    {'name': 'CEC Switch', 'type': 6, 'address': 4},
                    {'name': 'Video Processor', 'type': 7, 'address': 14},
                    {'name': 'Unknown', 'type': 255, 'address': 12},
                    {'name': 'Offline Receiver', 'type': 255, 'address': 13}]
                page.evaluate('() => refresh()')
                assert role_names('display') == ['Offline TV', 'Player', 'TV']
                assert role_names('source') == ['New Console', 'Offline Console', 'Player', 'Recorder', 'Tuner']
                assert role_names('audio') == ['Offline Receiver', 'Offline TV', 'Receiver', 'TV']
                assert role_names('switch') == ['CEC Switch', 'HDMI Switch', 'Offline Receiver', 'Receiver', 'Video Processor']
                assert 'Unknown' not in device_names()
                passed('recorder/tuner types are sources; switches/processors and receivers support switching; unknown devices use only saved roles')
                for open_dialog in [lambda: page.locator('#addActivity').click(), lambda: edit(1)]:
                    open_dialog()
                    lists = page.locator('#activityFields input[data-device-list]').evaluate_all('(inputs) => inputs.map(input => input.getAttribute("data-device-list"))')
                    assert lists == ['displayDeviceNames', 'sourceDeviceNames', 'audioDeviceNames', 'switchDeviceNames']
                    page.locator('#cancelActivity').click()
                passed('create and edit dialogs bind each field to its own filtered device list')
                fixture['status']['devices'] = []
                page.evaluate('() => refresh()')
                offline_names = ['HDMI Switch', 'Offline Console', 'Offline Receiver', 'Offline TV', 'Player']
                assert device_names() == offline_names
                page.evaluate('() => refresh()')
                assert device_names() == offline_names
                passed('saved device suggestions survive repeated refreshes with no scanned devices')
                page.locator('#activityList article').first.locator('[data-delete]').click()
                assert device_names() == offline_names
                fixture['fail_save'] = True
                save.click()
                expect(page.locator('#message')).to_have_text('Could not save configuration')
                assert device_names() == offline_names
                fixture['fail_save'] = False
                save.click()
                expect(save).to_be_hidden()
                assert device_names() == ['Offline Console', 'Offline TV', 'Player'], device_names()
                passed('equipment is suggested until the deletion of its last activity is saved')
                fixture['status']['devices'] = [new_console]
                page.evaluate('() => refresh()')
                offline_names = ['New Console', 'Offline Console', 'Offline TV', 'Player']
                assert device_names() == offline_names, device_names()
                rename('Offline equipment');expect(save).to_be_visible();discard.click()
                passed('saved equipment that is not found now stays valid while its activity is edited')
                edit()
                page.locator('#activityFields input').nth(2).fill('New Console')
                page.locator('#activityForm').get_by_role('button', name='OK', exact=True).click()
                assert device_names() == offline_names
                rename('Not at fault', 1)
                fixture['status']['devices'] = []
                poll()
                save.click()
                expect(page.locator('#message')).to_have_text('Games: Choose source from the device list, including its location.')
                fixture['status']['devices'] = [new_console]
                poll()
                passed('a save refused because chosen equipment is gone names the activity')
                discard.click()
                assert device_names() == offline_names
                edit()
                page.locator('#activityFields input').nth(2).fill('New Console')
                page.locator('#activityForm').get_by_role('button', name='OK', exact=True).click()
                save.click()
                expect(save).to_be_hidden()
                fixture['status']['devices'] = []
                used_names = ['New Console', 'Offline TV', 'Player']
                page.evaluate('() => refresh()')
                assert device_names() == used_names, device_names()
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                assert device_names() == used_names
                passed('suggestions follow the equipment that saved activities use, also after a reload; drafts do not change them')
                route_calls = []

                def missing(route):
                    route_calls.append((route.request.method, route.request.url.split('/api/', 1)[-1]))
                    route.fulfill(status=404, content_type='application/json',
                                  headers={'Retry-After': '7'},
                                  body=json.dumps({'error': route.request.method + ' endpoint is unavailable'}))

                for path in ('activity-editor/status', 'activity-editor/discover'):
                    page.route('**/api/' + path, missing)
                    try:
                        result = page.evaluate("""async path => {
                            const priorToken = token, priorStoredToken = sessionStorage.getItem('amityToken');
                            try { await (path.endsWith('status') ? readStatus() : request(path, {request_id: requestId()})); return {resolved: true}; }
                            catch (error) { return {status: error.status, message: error.message,
                                retryAfter: error.retryAfter, tokenRetained: token === priorToken,
                                storedTokenRetained: sessionStorage.getItem('amityToken') === priorStoredToken}; }
                        }""", path)
                        method = 'GET' if path.endswith('status') else 'POST'
                        assert result == {'status': 404, 'message': method + ' endpoint is unavailable',
                                          'retryAfter': 7, 'tokenRetained': True, 'storedTokenRetained': True}, result
                        assert route_calls.count((method, path)) == 1, route_calls
                    finally:
                        page.unroute('**/api/' + path, missing)
                    route_calls.clear()
                page.wait_for_function('() => !polling')
                page.evaluate("() => message('')")
                expect(page.locator('#admin')).to_be_visible()
                passed('activity editor GET and POST 404 report the first error once and preserve the session')
                page.locator('#addActivity').click();expect(page.locator('#activityEditor')).to_be_visible()
                fixture['expired'] = True
                page.wait_for_function('() => !polling && !activityActionPending')
                page.evaluate('() => refresh().catch(reportError)')
                expect(page.locator('#login')).to_be_visible()
                expect(page.locator('#message')).to_have_text('')
                expect(page.locator('#activityEditor')).to_be_hidden()
                passed('expired session closes the modal and returns to login without a prompt')
                fixture['setup_error'] = True
                page.reload()
                expect(page.locator('#message')).to_contain_text('Fixture startup failed')
                passed('startup failure reports its error')
                assert not errors, errors
                passed('no browser script exceptions')
            finally:
                browser.close()
    finally:
        if fixture['save_gate']:
            fixture['save_gate'].set()
        server.shutdown()
        server.server_close()
    (ROOT / 'test-results/web-activities-ui.json').write_text(json.dumps({'passed': checks}, indent=2) + '\n')


if __name__ == '__main__':
    main()
