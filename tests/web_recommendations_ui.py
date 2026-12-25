#!/usr/bin/env python3
"""Check which TV and audio device are recommended for sources on several adapters and Amities."""
import json
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread
from playwright.sync_api import expect, sync_playwright

ROOT = Path(__file__).resolve().parents[1]
GROUP, MAIN, BEDROOM, OFFICE, BOOT = (f'{n:032x}' for n in (1, 2, 3, 4, 5))
HOSTS = {MAIN: 'amity-main', BEDROOM: 'amity-bedroom', OFFICE: 'amity-office'}
KINDS = {0: (['display', 'audio'], 'front'), 4: (['source'], 'back'), 5: (['audio', 'switch'], 'front')}


def equipment(owner, adapter, title, kind, address=None, side=None, physical=0xffff):
    """One discovered device as (picker choice, status row)."""
    roles, usual_side = KINDS[kind]
    side = side or usual_side
    port = dict(consortium_id=GROUP, octopus_id=owner, tentacle_id=adapter, side=side, osd_name=title[:14])
    value = f'{owner}:{adapter}:{side}:{title[:14]}'
    return (dict(value=value, qualified_name=port, title=title, roles=roles),
            dict(name=value, title=title, bus=side, type=kind, address=kind if address is None else address,
                 physical_address=physical, vendor_id=1))


# The bedroom TV comes first, and the main's TV and receiver are reached
# through several of its adapters.
FOUND = [equipment(BEDROOM, 0, 'Bedroom TV', 0), equipment(MAIN, 0, 'TV', 0), equipment(MAIN, 1, 'TV', 0),
         equipment(MAIN, 1, 'Receiver', 5), equipment(MAIN, 2, 'Receiver', 5),
         equipment(MAIN, 0, 'Apple TV', 4), equipment(MAIN, 1, 'Player', 4, 8), equipment(MAIN, 2, 'Cable Box', 4, 3),
         equipment(BEDROOM, 0, 'Console', 4), equipment(OFFICE, 0, 'Streamer', 4)]


def theater(player, receiver=0x2000):
    """One TV: a console on its input 1, and on input 2 a receiver with a player and another Amity's streamer."""
    return [equipment(MAIN, 0, 'TV', 0, physical=0), equipment(MAIN, 0, 'Console', 4, physical=0x1000),
            equipment(MAIN, 1, 'TV', 0, physical=0), equipment(MAIN, 1, 'Receiver', 5, side='back', physical=receiver),
            equipment(MAIN, 2, 'Receiver', 5, physical=receiver), equipment(MAIN, 2, 'Player', 4, physical=player),
            equipment(OFFICE, 0, 'Streamer', 4, physical=0x2200)]


fixture = dict(found=FOUND, scans=1)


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
        # As the server does, labels name the adapter once an Amity's equipment is on another than its first.
        several = {choice['qualified_name']['octopus_id'] for choice, _ in fixture['found'] if choice['qualified_name']['tentacle_id']}
        choices, devices = [], []
        for choice, device in fixture['found']:
            port = choice['qualified_name']
            location = HOSTS[port['octopus_id']] + (f' · Adapter {port["tentacle_id"] + 1}' if port['octopus_id'] in several else '')
            choices.append(dict(choice, location=location))
            devices.append(dict(device, location=location))
        revisions = dict(expected_config_revision='1', expected_presentation_revision='1', device_choices=choices)
        values = {'/api/setup': dict(required=False, version='test'), '/api/activity-editor': dict(version=1, activities=[], **revisions),
                  '/api/activity-editor/status': dict(version='test', hostname=HOSTS[MAIN], ready=True, current_activity=-1, discovering=False,
                                                      discovery_generation=fixture['scans'], expected_state_revision='1', expected_boot_id=BOOT,
                                                      activity_settling=False, component_owners=[], devices=devices, **revisions),
                  '/api/config': dict(version=5, consortium_id=GROUP, controller_octopus_id=MAIN, activities=[],
                                      octopuses=[dict(octopus_id=o, supported_tentacles=4) for o in HOSTS]),
                  '/api/system': dict(octopus_id=MAIN, hostname=HOSTS[MAIN], named_devices=[dict(octopus_id=o, hostname=n) for o, n in HOSTS.items()],
                                      membership=dict(peers=[dict(octopus_id=o, enrolled=True, ready=True) for o in (BEDROOM, OFFICE)])),
                  '/api/remotes': dict(ready=True, max_remotes=2, remotes=[]), '/api/matter': dict(fabrics=[]), '/api/homekit': dict(available=False)}
        return self.reply(values[self.path]) if self.path in values else super().do_GET()

    def do_POST(self):
        self.rfile.read(int(self.headers.get('Content-Length', '0')))
        if self.path == '/api/login':
            return self.reply(dict(token='recommendation-fixture'))
        if self.path == '/api/activity-editor/discover':
            fixture['scans'] += 1
            return self.reply(dict(stage='complete'))
        return self.reply(dict(error='Unexpected mutation'), 404)


def main():
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        with sync_playwright() as p:
            browser = p.chromium.launch(headless=True)
            page = browser.new_page(viewport=dict(width=320, height=800))
            page.set_default_timeout(10000)
            errors = []
            page.on('pageerror', lambda error: errors.append(str(error)))

            page.goto(f'http://127.0.0.1:{server.server_port}/')
            page.locator('#password').fill('fixture')
            page.locator('#password').press('Enter')

            def scan(found):
                fixture['found'] = found
                generation = fixture['scans'] + 1
                page.locator('#discover').click()
                page.wait_for_function('generation => scanGeneration === generation', arg=generation)
                expect(page.locator('[data-recommendation]')).to_have_count(sum(entry[1]['type'] == 4 for entry in found))

            fields, hint = page.locator('#activityFields input'), page.locator('#activityHint')

            def edit(name):
                row = page.locator('[data-recommendation]').filter(has=page.get_by_text(name, exact=True))
                expect(row).to_have_count(1)
                row.get_by_role('button', name=f'Edit {name}', exact=True).click()
                return tuple(fields.nth(i).input_value() for i in (1, 2, 3))

            scan(FOUND)
            first, second, third = (f'amity-main · Adapter {n}' for n in (1, 2, 3))
            general = 'A TV or receiver can be listed more than once. Choose the entry that the source is connected through.'
            for name, expected in {
                    # The TV on the source's own adapter; the receiver on another adapter of the same Amity.
                    'Watch Apple TV': (f'TV · {first}', f'Apple TV · {first}', f'Receiver · {second}'),
                    'Watch Player': (f'TV · {second}', f'Player · {second}', f'Receiver · {second}'),
                    # No TV on its adapter: one on the same Amity, and the receiver on its own adapter.
                    'Watch Cable Box': (f'TV · {first}', f'Cable Box · {third}', f'Receiver · {third}'),
                    # Another Amity's receiver is not in this source's room.
                    'Watch Console': ('Bedroom TV · amity-bedroom', 'Console · amity-bedroom', 'Bedroom TV · amity-bedroom'),
                    # No TV on its Amity: the first TV found, with that TV's audio.
                    'Watch Streamer': ('Bedroom TV · amity-bedroom', 'Streamer · amity-office', 'Bedroom TV · amity-bedroom')}.items():
                offered = edit(name)
                assert offered == expected, (name, offered)
                expect(hint).to_have_text(general)
                page.locator('#cancelActivity').click()
            print('PASS each source is recommended with the TV and audio device nearest to it')

            edit('Watch Player')
            fields.nth(1).fill(f'TV · {first}')
            expect(hint).to_have_text(f'TV is listed more than once. For this source, choose TV · {second}.')
            assert page.locator('#activityEditor').evaluate('e => e.scrollWidth <= e.clientWidth')
            box, actions = hint.bounding_box(), page.locator('#activityForm .actions').last.bounding_box()
            assert box['x'] >= 0 and box['x'] + box['width'] <= 320 and box['y'] + box['height'] <= actions['y']
            # A different TV is the user's choice, not a wrong entry of the same one.
            fields.nth(1).fill('Bedroom TV · amity-bedroom')
            expect(hint).to_have_text(general)
            fields.nth(1).fill(f'TV · {second}')
            expect(hint).to_have_text(general)
            page.locator('#cancelActivity').click()
            print('PASS the editor names the entry to choose for a TV on several adapters, also on a 320 px screen')

            # The player's own adapter has no TV. The receiver found on both adapters
            # shows which TV entry leads to it, also when the player's address is unknown.
            for address in (0x2100, 0xffff):
                scan(theater(address))
                for name, expected in {
                        'Watch Console': (f'TV · {first}', f'Console · {first}', f'Receiver · {second}'),
                        'Watch Player': (f'TV · {second}', f'Player · {third}', f'Receiver · {third}')}.items():
                    offered = edit(name)
                    assert offered == expected, (name, address, offered)
                    expect(hint).to_have_text(general)
                    page.locator('#cancelActivity').click()
                edit('Watch Player')
                fields.nth(1).fill(f'TV · {first}')
                expect(hint).to_have_text(f'TV is listed more than once. For this source, choose TV · {second}.')
                page.locator('#cancelActivity').click()
            # No entry is called the right one while addresses disagree, or while two
            # TVs of one model both have the player's input.
            for found in (theater(0x1000) + [equipment(BEDROOM, 0, 'TV', 0, physical=0)], theater(0x1100, receiver=0x1000)):
                scan(found)
                edit('Watch Player')
                for display in (first, second, 'amity-bedroom'):
                    if any(HOSTS[choice['qualified_name']['octopus_id']] in display and choice['title'] == 'TV' for choice, _ in found):
                        fields.nth(1).fill(f'TV · {display}')
                        expect(hint).to_have_text(general)
                page.locator('#cancelActivity').click()
            print('PASS a source behind other equipment gets the TV entry that leads to it')

            # An Amity with only a source, connected through equipment on another Amity.
            scan(theater(0x2100))
            offered = edit('Watch Streamer')
            assert offered == (f'TV · {second}', 'Streamer · amity-office', f'Receiver · {second}'), offered
            fields.nth(1).fill(f'TV · {first}')
            expect(hint).to_have_text(f'TV is listed more than once. For this source, choose TV · {second}.')
            page.locator('#cancelActivity').click()
            print('PASS a source alone on its Amity gets the TV and the receiver of the Amity it is connected through')

            scan([FOUND[0], FOUND[1], FOUND[5], FOUND[8]])
            assert edit('Watch Apple TV') == ('TV · amity-main', 'Apple TV · amity-main', 'TV · amity-main')
            expect(hint).to_have_text('')
            assert hint.bounding_box()['height'] == 0
            page.locator('#cancelActivity').click()
            print('PASS equipment listed once needs no explanation')

            # The same TV model in two rooms, each on the first adapter: labels name only the Amity.
            rooms = [equipment(MAIN, 0, 'TV', 0), equipment(MAIN, 0, 'Apple TV', 4), equipment(BEDROOM, 0, 'TV', 0), equipment(BEDROOM, 0, 'Console', 4)]
            scan(rooms)
            assert edit('Watch Console') == ('TV · amity-bedroom', 'Console · amity-bedroom', 'TV · amity-bedroom')
            expect(hint).to_have_text(general)
            fields.nth(1).fill('TV · amity-main')
            expect(hint).to_have_text('TV is listed more than once. For this source, choose TV · amity-bedroom.')
            # Equipment found on another adapter renames the labels in the open editor and in its explanation.
            fixture['found'] = rooms + [equipment(BEDROOM, 1, 'Radio', 4)]
            page.wait_for_function('() => !polling')
            page.evaluate('refresh()')
            expect(hint).to_have_text('TV is listed more than once. For this source, choose TV · amity-bedroom · Adapter 1.')
            page.locator('#cancelActivity').click()
            print('PASS the explanation uses the same labels as the lists, with or without adapters')
            assert not errors, errors
            browser.close()
    finally:
        server.shutdown()


if __name__ == '__main__':
    main()
