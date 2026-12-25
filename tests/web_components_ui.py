#!/usr/bin/env python3
"""Exercise manual equipment entry through the shipped activity UI."""
from copy import deepcopy
import json
import os
import tempfile
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Event, Thread
from playwright.sync_api import sync_playwright, expect

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = Path(os.environ.get('AMITY_UI_TEST_OUTPUT') or tempfile.mkdtemp(prefix='amity-components-ui-'))
MAIN, MEMBER, GROUP, BOOT, ACTIVITY = (f'{n:032x}' for n in range(1, 6))


def component(name, roles, owner=MAIN, adapter=0, side='back'):
    return dict(value=f'{owner}:{adapter}:{side}:{name}', title=name, location='', roles=roles,
                qualified_name=dict(consortium_id=GROUP, octopus_id=owner, tentacle_id=adapter, side=side, osd_name=name))


FOUND = [component('TV', ['display', 'audio'], side='front'), component('Player', ['source']), component('Unused player', ['source'])]
TV, PLAYER, UNUSED = (choice['value'] for choice in FOUND)
fixture = dict(revision=1, owners=[dict(octopus_id=MAIN, name='amity-main', supported_tentacles=4)],
               found=FOUND, activities=[dict(activity_id=ACTIVITY, name='Watch', display=TV, source=PLAYER, audio='')],
               posts=[], fail_add=False, fail_save=False, scans=1)


def choices(*entered):
    """What a scan found and what activities use, located as Amity locates them."""
    result = deepcopy(fixture['found'])
    for row in fixture['activities']:
        for role in ('display', 'source', 'audio'):
            if row[role] and not any(choice['value'] == row[role] for choice in result):
                owner, adapter, side, name = row[role].split(':', 3)
                result.append(component(name, [role], owner, int(adapter), side))
    result += [choice for choice in deepcopy(entered) if not any(known['value'] == choice['value'] for known in result)]
    several = {item['qualified_name']['octopus_id'] for item in result if item['qualified_name']['tentacle_id']}
    for item in result:
        name = item['qualified_name']
        owner = next(o for o in fixture['owners'] if o['octopus_id'] == name['octopus_id'])
        item['location'] = ' · '.join(([owner['name']] if len(fixture['owners']) > 1 else []) +
                                    ([f'Adapter {name["tentacle_id"] + 1}'] if owner['octopus_id'] in several else []))
    return result


def editor():
    return dict(version=1, expected_config_revision=str(fixture['revision']), expected_presentation_revision='1',
                activities=deepcopy(fixture['activities']), device_choices=choices(), component_owners=deepcopy(fixture['owners']))


class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT / 'components/web_admin/assets'), **kwargs)

    def log_message(self, *args):
        pass

    def reply(self, data, status=200):
        data = json.dumps(data).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if fixture.get('expired') and self.path.startswith('/api/') and self.path != '/api/setup':
            return self.reply(dict(error='Login required'), 401)
        available = choices()
        status = dict(version='test', hostname='amity-main', ready=True, current_activity=-1, discovering=False,
                      discovery_generation=fixture['scans'], expected_config_revision=str(fixture['revision']), expected_presentation_revision='1',
                      expected_state_revision='1', expected_boot_id=BOOT, activity_settling=False,
                      component_owners=deepcopy(fixture['owners']), device_choices=available,
                      devices=[dict(name=c['value'], title=c['title'], location=c['location'], bus=c['qualified_name']['side'],
                                    type=0 if c['value'] == TV else 4, address=0 if c['value'] == TV else 4, physical_address=0)
                               for c in available if c['value'] in (TV, PLAYER)])
        owners = fixture['owners']
        values = {'/api/setup': dict(required=False), '/api/activity-editor': editor(), '/api/activity-editor/status': status,
                  '/api/config': dict(version=5, controller_octopus_id=MAIN, octopuses=[dict(octopus_id=o['octopus_id'], supported_tentacles=o['supported_tentacles']) for o in owners],
                                      activities=[]),
                  '/api/system': dict(octopus_id=MAIN, hostname='amity-main', named_devices=[dict(octopus_id=o['octopus_id'], hostname=o['name']) for o in owners],
                                      membership=dict(peers=[dict(octopus_id=o['octopus_id'], enrolled=True, ready=True) for o in owners if o['octopus_id'] != MAIN])),
                  '/api/remotes': dict(ready=True, max_remotes=2, remotes=[]), '/api/matter': dict(fabrics=[]), '/api/homekit': dict(available=False)}
        if self.path in values:
            return self.reply(values[self.path])
        return super().do_GET()

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers.get('Content-Length', '0'))))
        if self.path == '/api/login':
            fixture['expired'] = False
            return self.reply(dict(token='component-fixture'))
        fixture['posts'].append((self.path, deepcopy(data)))
        if self.path == '/api/activity-editor':
            assert data['expected_config_revision'] == str(fixture['revision'])
            assert data['expected_presentation_revision'] == '1'
            assert len(data['request_id']) == 32
        if self.path == '/api/activity-editor/components':
            assert set(data) == {'octopus_id', 'tentacle_id', 'osd_name', 'side', 'role'}
            if fixture.get('add_gate'):
                assert fixture['add_gate'].wait(10), 'The scenario must release the held answer'
            if fixture['fail_add']:
                return self.reply(dict(error='Could not add component'), 500)
            owner = next(o for o in fixture['owners'] if o['octopus_id'] == data['octopus_id'])
            assert 0 <= data['tentacle_id'] < owner['supported_tentacles']
            assert data['side'] in ('front', 'back') and data['role'] in ('display', 'source', 'audio', 'switch')
            assert 1 <= len(data['osd_name'].encode()) <= 14 and all(32 <= ord(c) < 127 for c in data['osd_name'])
            entered = component(data['osd_name'], [data['role']], data['octopus_id'], data['tentacle_id'], data['side'])
            return self.reply(next(choice for choice in choices(entered) if choice['value'] == entered['value']))
        if self.path == '/api/activity-editor/discover':
            fixture['scans'] += 1
            return self.reply(dict(operation_id=data['request_id'], stage='applied'))
        if self.path == '/api/activity-editor':
            if fixture['fail_save']:
                return self.reply(dict(error='Could not save activities'), 500)
            fixture['activities'] = deepcopy(data['activities'])
            for i, row in enumerate(fixture['activities']):
                row.setdefault('activity_id', f'{100 + i:032x}')
                for role in ('display', 'source', 'audio'):
                    if row[role]:
                        owner, adapter, side, name = row[role].split(':', 3)
                        assert any(o['octopus_id'] == owner and int(adapter) < o['supported_tentacles'] for o in fixture['owners'])
                        assert side in ('front', 'back') and name
            fixture['revision'] += 1
            return self.reply(dict(operation_id=data['request_id'], stage='applied', saved=True))
        return self.reply(dict(error='Unexpected mutation'), 404)


def main():
    OUTPUT.mkdir(parents=True, exist_ok=True)
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    Thread(target=server.serve_forever, daemon=True).start()
    checks = []

    def passed(label):
        checks.append(label)
        print('PASS', label, flush=True)

    try:
        with sync_playwright() as p:
            browser = p.chromium.launch(headless=True)
            try:
                page = browser.new_page(viewport=dict(width=430, height=900))
                page.set_default_timeout(10000)
                errors = []
                page.on('pageerror', lambda error: errors.append(str(error)))
                page.goto(f'http://127.0.0.1:{server.server_port}/')
                page.locator('#password').fill('fixture')
                page.locator('#password').press('Enter')
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')

                options = lambda: page.locator('#sourceDeviceNames option').evaluate_all('(nodes) => nodes.map(n => n.value)')

                def source():
                    return page.locator('#activityFields [data-device-role=source]')

                def capture(name):
                    for width in (390, 816):
                        page.set_viewport_size(dict(width=width, height=900))
                        page.screenshot(path=str(OUTPUT / f'{name}-{width}.png'), full_page=True)
                    page.set_viewport_size(dict(width=430, height=900))

                def add_dialog(name, screenshot=None):
                    source().fill(name)
                    if screenshot:
                        capture(screenshot)
                    page.locator('.device-options:visible').get_by_role('option', name='Add component…', exact=True).click()
                    d = page.locator('#componentEditor')
                    expect(d).to_be_visible()
                    return d

                def cancel_component(d):
                    d.get_by_role('button', name='Cancel', exact=True).click()
                    expect(d).to_be_hidden()

                page.locator('#addActivity').click()
                expect(page.locator('#activityForm button[type=submit]')).to_have_text('Add')
                source().click()
                dropdown = page.locator('.device-options:visible')
                expect(dropdown.get_by_role('option', name='Unused player', exact=True)).to_be_visible()
                dropdown.get_by_role('option', name='Player', exact=True).click()
                expect(source()).to_have_value('Player')
                source().fill('Unused')
                source().press('ArrowDown')
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                source().press('Enter')
                expect(source()).to_have_value('Unused player')
                passed('found equipment stays selectable by mouse and keyboard through polling, also when no activity uses it')

                # The session ends while Amity still has to answer.
                d = add_dialog('LateBox')
                fixture['add_gate'] = Event()
                try:
                    with page.expect_request(lambda request: request.url.endswith('/api/activity-editor/components')):
                        d.get_by_role('button', name='Add', exact=True).click()
                    page.evaluate('() => window.amityInterface.close()')
                    with page.expect_response(lambda response: response.url.endswith('/api/activity-editor/components')):
                        fixture['add_gate'].set()
                finally:
                    fixture['add_gate'].set()
                    fixture['add_gate'] = None
                expect(page.locator('#componentEditor')).to_have_count(0)
                expect(source()).to_have_value('LateBox')
                page.evaluate('async () => { await readActivities(); renderDeviceNames(); }')
                assert 'LateBox' not in options() and 'Player' in options(), options()
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                page.locator('#addActivity').click()
                expect(page.locator('#activityFields input').first).to_have_value('New activity')
                expect(source()).to_have_value('')
                passed('an answer that arrives after the session ended adds no equipment')

                d = add_dialog('OfflineBox', 'equipment-dropdown')
                expect(page.get_by_role('dialog', name='Add component', exact=True)).to_be_visible()
                expect(d.locator('#componentOwner')).to_be_hidden()
                expect(d.get_by_role('combobox', name='Adapter', exact=True)).to_be_visible()
                expect(d.locator('#componentAdapter option')).to_have_text(['1', '2', '3', '4'])
                expect(d.locator('#componentAdapter')).to_have_value('0')
                expect(d.locator('#componentOsdName')).to_have_value('OfflineBox')
                expect(d.locator('#componentSide option')).to_have_text(['Source', 'Display'])
                assert d.locator('#componentSide option').evaluate_all('(nodes) => nodes.map(n => n.value)') == ['back', 'front']
                expect(d.locator('#componentSide')).to_have_value('back')
                assert d.locator('#componentOwner').evaluate('(e) => e.tagName') == 'SELECT'
                assert d.locator('#componentAdapter').evaluate('(e) => e.tagName') == 'SELECT'
                capture('add-component-single-owner')
                before = len(fixture['posts'])
                cancel_component(d)
                assert len(fixture['posts']) == before
                passed('arbitrary OSD opens prefilled dialog; the only Amity is not asked for and any of its adapters can be chosen; cancel saves nothing')

                d = add_dialog('ParentDraft')
                parent_name = page.locator('#activityFields input').first.input_value()
                d.locator('#componentOsdName').fill('DiscardThis')
                box = d.bounding_box()
                page.mouse.click(box['x'] + 5, box['y'] + 5)
                expect(d).to_be_visible()
                page.mouse.move(box['x'] + 5, box['y'] + 5)
                page.mouse.down()
                page.mouse.move(5, 5, steps=5)
                page.mouse.up()
                expect(d).to_be_visible()
                page.mouse.click(5, 5)
                expect(d).to_be_hidden()
                expect(page.locator('#activityEditor')).to_be_visible()
                expect(page.locator('#activityFields input').first).to_have_value(parent_name)
                expect(source()).to_have_value('ParentDraft')
                assert len(fixture['posts']) == before
                d = add_dialog('ParentDraft')
                expect(d.locator('#componentOsdName')).to_have_value('ParentDraft')
                cancel_component(d)
                passed('component backdrop cancels only the top dialog without saving; dialog padding and inside-to-outside drags preserve the draft')

                before_add = (fixture['revision'], deepcopy(fixture['activities']))
                d = add_dialog('OfflineBox')
                fixture['fail_add'] = True
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d.locator('#message')).to_have_text('Could not add component')
                expect(d.locator('#componentOsdName')).to_have_value('OfflineBox')
                expect(d.get_by_role('button', name='Add', exact=True)).to_be_enabled()
                fixture['fail_add'] = False
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d).to_be_hidden()
                expect(source()).to_have_value('OfflineBox')
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(source()).to_have_value('OfflineBox')
                assert 'OfflineBox' in options()
                page.locator('#cancelActivity').click()
                assert 'OfflineBox' in options()
                assert (fixture['revision'], fixture['activities']) == before_add
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                assert 'OfflineBox' not in options()
                passed('failed add retains edits; added equipment is offered on this page through polling, and is gone after a reload because no activity was saved with it')

                # Amity looks for the exact name that a device reports.
                spaced = component('Spaced box ', ['source'])
                fixture['found'].append(spaced)
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                page.locator('#addActivity').click()
                names = lambda: [data['osd_name'] for path, data in fixture['posts'] if path == '/api/activity-editor/components']
                osd = page.locator('#componentOsdName')
                d = add_dialog('NintendoSwitch ')
                expect(osd).to_have_value('NintendoSwitch')
                fixture['fail_add'] = True
                for typed, sent in ((None, 'NintendoSwitch'), (' AVR ', 'AVR'), ('Spaced box ', 'Spaced box ')):
                    if typed:
                        osd.fill(typed)
                    d.get_by_role('button', name='Add', exact=True).click()
                    expect(d.locator('#message')).to_have_text('Could not add component')
                    expect(osd).to_have_value(sent)
                    assert names()[-1] == sent, names()
                before = len(names())
                osd.fill('   ')
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d.locator('#message')).to_contain_text('Enter an OSD name')
                assert len(names()) == before
                cancel_component(d)
                fixture['fail_add'] = False
                d = add_dialog('Spaced box ')
                expect(osd).to_have_value('Spaced box ')
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d).to_be_hidden()
                assert names()[-1] == 'Spaced box '
                page.locator('#cancelActivity').click()
                fixture['found'].remove(spaced)
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                passed('spaces typed around an OSD name are left out, and the ones that a device reports are kept')

                page.locator('#addActivity').click()
                page.locator('#activityFields input').first.fill('Local box')
                source().fill('OfflineBox')
                page.locator('#activityForm').get_by_role('button', name='Add', exact=True).click()
                expect(page.locator('#activityEditor #message')).to_have_text('Choose source from the device list, including its location.')
                capture('unknown-equipment')
                page.locator('.device-options:visible').get_by_role('option', name='Add component…', exact=True).click()
                d = page.locator('#componentEditor')
                expect(d.locator('#componentOsdName')).to_have_value('OfflineBox')
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d).to_be_hidden()
                page.locator('#activityForm').get_by_role('button', name='Add', exact=True).click()
                page.locator('#saveActivities').click()
                expect(page.locator('#saveActivities')).to_be_hidden()
                assert fixture['activities'][-1]['source'] == f'{MAIN}:0:back:OfflineBox'
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                assert 'OfflineBox' in options()
                assert not any(path.endswith('/discover') for path, _ in fixture['posts'])
                passed('refused equipment can be added from the same field; saving an activity with added equipment keeps it on offer after a reload, without a scan or the equipment being found')

                page.locator('#addActivity').click()
                page.locator('#activityFields input').first.fill('Offline activity')
                page.locator('#activityFields [data-device-role=display]').fill('TV')
                d = add_dialog('RemoteBox')
                fixture['owners'].append(dict(octopus_id=MEMBER, name='amity-bedroom', supported_tentacles=4))
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                owner, adapter = d.locator('#componentOwner'), d.locator('#componentAdapter')
                expect(owner).to_be_visible()
                expect(page.locator('#activityFields [data-device-role=display]')).to_have_value('TV · amity-main')
                expect(owner.locator('option')).to_have_text(['amity-main', 'amity-bedroom'])
                owner.select_option(MEMBER)
                expect(adapter).to_be_visible()
                expect(d.get_by_role('combobox', name='Adapter', exact=True)).to_have_count(1)
                expect(d.get_by_role('combobox', name='Side', exact=True)).to_have_count(1)
                expect(adapter.locator('option')).to_have_text(['1', '2', '3', '4'])
                adapter.select_option(label='3')
                expect(adapter).to_have_value('2')
                d.locator('#componentSide').select_option('back')
                expect(d.locator('#componentOsdName')).to_have_value('RemoteBox')
                capture('add-component-multiple-owners')
                passed('membership changes reveal current fixed owner choices in an open dialog and select the owner firmware adapter capacity')

                for width in (320, 430, 816):
                    page.set_viewport_size(dict(width=width, height=900))
                    assert d.evaluate('(e) => e.scrollWidth <= e.clientWidth + 1')
                    page.screenshot(path=str(OUTPUT / f'add-component-{width}.png'), full_page=True)
                page.set_viewport_size(dict(width=430, height=900))
                expect(adapter).to_have_value('2')
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d).to_be_hidden()
                expect(source()).to_have_value('RemoteBox · amity-bedroom · Adapter 3')
                capture('activity-owning-amity')
                page.locator('#activityForm').get_by_role('button', name='Add', exact=True).click()
                page.locator('#saveActivities').click()
                expect(page.locator('#saveActivities')).to_be_hidden()
                assert fixture['activities'][-1]['source'] == f'{MEMBER}:2:back:RemoteBox'
                page.reload()
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                page.get_by_role('button', name='Edit Offline activity', exact=True).click()
                expect(page.locator('#activityForm button[type=submit]')).to_have_text('OK')
                expect(source()).to_have_value('RemoteBox · amity-bedroom · Adapter 3')
                assert 'OfflineBox · amity-main' in options()
                assert not any(path.endswith('/discover') for path, _ in fixture['posts'])
                passed('an activity saves the owning Amity, zero-based adapter, side and OSD name of equipment added by hand, and equipment of every activity shows its Amity after membership changes')

                d = add_dialog('RemoteBox')
                d.locator('#componentOwner').select_option(MEMBER)
                d.locator('#componentAdapter').select_option(label='3')
                d.locator('#componentSide').select_option('front')
                d.get_by_role('button', name='Add', exact=True).click()
                expect(d).to_be_hidden()
                expect(source()).to_have_value('RemoteBox · amity-bedroom · Adapter 3 · Display')
                assert 'RemoteBox · amity-bedroom · Adapter 3 · Source' in options()
                page.locator('#activityForm').get_by_role('button', name='OK', exact=True).click()
                page.locator('#saveActivities').click()
                expect(page.locator('#saveActivities')).to_be_hidden()
                assert fixture['activities'][-1]['source'] == f'{MEMBER}:2:front:RemoteBox'
                passed('equal OSD names on opposing HDMI connections display distinct friendly locations and save the intended component')

                # Equipment found on another adapter names the adapter in every
                # label of that Amity at once, and only of that Amity.
                devices = page.locator('#deviceList .device-location')
                page.locator('#discover').click()
                expect(devices).to_have_text(['amity-main', 'amity-main'])
                page.locator('#addActivity').click()
                display = page.locator('#activityFields [data-device-role=display]')
                page.locator('#activityFields input').first.fill('Two adapters')
                display.fill('TV · amity-main')
                source().fill('Player · amity-main')
                found = component('Console', ['source'], adapter=1)
                fixture['found'].append(found)
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(display).to_have_value('TV · amity-main · Adapter 1')
                expect(source()).to_have_value('Player · amity-main · Adapter 1')
                expect(devices).to_have_text(['amity-main · Adapter 1', 'amity-main · Adapter 1'])
                labels = options()
                assert 'Console · amity-main · Adapter 2' in labels and 'OfflineBox · amity-main · Adapter 1' in labels, labels
                assert all(' · Adapter ' in label for label in labels), labels
                fixture['found'].remove(found)
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(display).to_have_value('TV · amity-main')
                expect(source()).to_have_value('Player · amity-main')
                expect(devices).to_have_text(['amity-main', 'amity-main'])
                fixture['found'].append(found)
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh()')
                expect(source()).to_have_value('Player · amity-main · Adapter 1')
                page.locator('#activityForm button[type=submit]').click()
                page.locator('#saveActivities').click()
                expect(page.locator('#saveActivities')).to_be_hidden()
                assert fixture['activities'][-1]['display'] == TV and fixture['activities'][-1]['source'] == PLAYER
                passed('equipment found on another adapter relabels rows, choices and an open draft at once, and the draft still saves the same equipment')

                # Until the scan after a restart, only equipment that activities
                # use is known, so labels can differ from those before it.
                rows = page.locator('#activityList article')
                page.locator('#addActivity').click()
                page.locator('#activityFields input').first.fill('Entered by hand')
                d = add_dialog('KeptBox')
                d.get_by_role('button', name='Add', exact=True).click()
                expect(source()).to_have_value('KeptBox · amity-main · Adapter 1')
                page.locator('#activityForm button[type=submit]').click()
                rows.first.locator('[data-edit]').click()
                page.locator('#activityFields input').first.fill('Watch again')
                expect(source()).to_have_value('Player · amity-main · Adapter 1')
                page.locator('#activityForm button[type=submit]').click()
                count = rows.count()
                fixture['found'].remove(found)
                fixture['expired'] = True
                page.wait_for_function('() => !polling')
                page.evaluate('() => refresh().catch(reportError)')
                expect(page.locator('#login')).to_be_visible()
                page.locator('#password').fill('fixture')
                page.locator('#password').press('Enter')
                expect(page.locator('#admin')).to_be_visible()
                page.wait_for_function('() => !polling')
                expect(rows).to_have_count(count)
                expect(rows.first).to_contain_text('Watch again')
                rows.first.locator('[data-edit]').click()
                expect(source()).to_have_value('Player · amity-main')
                page.locator('#cancelActivity').click()
                rows.last.locator('[data-edit]').click()
                expect(page.locator('#activityFields input').first).to_have_value('Entered by hand')
                page.locator('#activityForm button[type=submit]').click()
                page.locator('#saveActivities').click()
                expect(page.locator('#saveActivities')).to_be_hidden()
                assert fixture['activities'][0]['name'] == 'Watch again' and fixture['activities'][0]['source'] == PLAYER
                assert fixture['activities'][-1]['source'] == f'{MAIN}:0:back:KeptBox'
                assert errors == [], errors
                passed('unsaved activities outlive a session that ends by itself, with equipment added by hand and under changed labels')
            finally:
                browser.close()
    finally:
        server.shutdown()
        server.server_close()
    (OUTPUT / 'results.json').write_text(json.dumps(dict(passed=checks), indent=2) + '\n')
    print('Artifacts:', OUTPUT)


if __name__ == '__main__':
    main()
