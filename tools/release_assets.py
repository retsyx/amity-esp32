#!/usr/bin/env python3
"""Collect the downloadable release assets and their checksums in a release directory.

Run from the repository root after the firmware and provisioner builds.
RELEASE_TAG is the release tag, or empty for an ordinary build. A tag must
match the built firmware version; the attached README.md then links to that
tag instead of main.

With --board, build/ holds another board profile's firmware. Its firmware
files are added under names that start with amity-<board> instead of amity.
SHA256SUMS always covers every file in the release directory.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import zipfile

FIRMWARE = ('amity.bin', 'amity-update.bin', 'amity.release.json', 'amity.elf', 'amity.map', 'amity-firmware.zip')


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--board', help='board profile of the firmware in build/; omit for the default profile')
    parser.add_argument('--release', type=Path, default=Path('build/release'), help='release directory')
    args = parser.parse_args()
    build = Path('build')
    with zipfile.ZipFile(build / 'amity-firmware.zip') as package:
        version = json.loads(package.read('manifest.json'))['firmware_version']
    tag = os.environ['RELEASE_TAG']
    if tag and tag != 'v' + version:
        raise SystemExit('Built firmware version does not match release tag')
    names = list(FIRMWARE)
    if (build / 'amity.release.sig').exists():
        names.append('amity.release.sig')
    prefix = f'amity-{args.board}' if args.board else 'amity'
    assets = [(build / name, prefix + name[len('amity'):]) for name in names]
    if not args.board:
        assets.append((Path('README.md'), 'README.md'))
        assets.extend((build / 'amity-provision' / f'amity-provision-{system}-{arch}.zip',
                       f'amity-provision-{system}-{arch}.zip')
                      for system in ('darwin', 'windows', 'linux')
                      for arch in ('amd64', 'arm64'))
    destination = args.release
    destination.mkdir(exist_ok=True)
    for source, name in assets:
        target = destination / name
        shutil.copyfile(source, target)
        if tag and name == 'README.md':
            guide = target.read_bytes()
            for kind in ('blob', 'tree'):
                guide = guide.replace(
                    f'https://github.com/retsyx/amity-esp32/{kind}/main/'.encode(),
                    f'https://github.com/retsyx/amity-esp32/{kind}/{tag}/'.encode())
            target.write_bytes(guide)
    checksums = [f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}'
                 for path in sorted(destination.iterdir())
                 if path.is_file() and path.name != 'SHA256SUMS']
    (destination / 'SHA256SUMS').write_text('\n'.join(checksums) + '\n')


if __name__ == '__main__':
    main()
