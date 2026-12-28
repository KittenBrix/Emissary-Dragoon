#!/usr/bin/env python3
"""Checks a pack of tools/android/pack_engine.py before it is released, and again before it is promoted.

    check_pack.py <zip> --tag dragoon-android-v0.7.40-2 [--core 0.2.77] [--online]

The name, the tag and the manifest must say the same version; the manifest must be Dragoon's and name every file with its
SHA-256; the library must be for arm64. --online: it must have Brawl Online's core. Prints the core.
"""
import argparse
import hashlib
import json
import re
import struct
import sys
import zipfile
from pathlib import Path

# A rebuild of the same version for a newer core is -<n>, 1 to 99, as in the Android app's tags.
TAG = re.compile(r'dragoon-android-v(\d+\.\d+\.\d+(?:-(?!\d+(?:-|$))[0-9A-Za-z.]+)?)(?:-([1-9]\d?))?')
MANIFEST = 'ppo-engine.json'
AARCH64 = 183


class Refused(Exception):
    pass


def tag_version(tag):
    match = TAG.fullmatch(tag)
    if not match:
        raise Refused(f'{tag} is not dragoon-android-v<version>[-<rebuild>]')
    return match[1]


def pack_name(version):
    # Never -Android-arm64.zip: the older Android app takes any file with that ending for EmissaryRecomp's own pack.
    return f'ppo-engine-dragoon-v{version}-android-arm64.zip'


def check(path, tag, core=None, online=False):
    version = tag_version(tag)
    if path.name != pack_name(version):
        raise Refused(f'{path.name} is not {pack_name(version)}')
    with zipfile.ZipFile(path) as pack:
        names = [info.filename for info in pack.infolist() if not info.is_dir()]
        if len(names) != len(set(names)):
            raise Refused('a file is in it twice')
        if MANIFEST not in names:
            raise Refused(f'it has no {MANIFEST}')
        manifest = json.loads(pack.read(MANIFEST))
        said = {key: manifest.get(key) for key in ('v', 'backend', 'version', 'host', 'hostAbi', 'library')}
        wanted = {'v': 1, 'backend': 'dragoon', 'version': version, 'host': 'android-sdl', 'hostAbi': 1, 'library': 'lib/libmain.so'}
        if said != wanted:
            raise Refused(f'its manifest says {said}, not {wanted}')
        if not re.fullmatch(r'\d+\.\d+\.\d+', str(manifest.get('core'))):
            raise Refused(f'its core is no released version: {manifest.get("core")}')
        if core and manifest['core'] != core:
            raise Refused(f'its core is {manifest["core"]}, not {core}')
        if online and not all(manifest.get('features', {}).get(name) for name in ('core', 'readOnlyCard')):
            raise Refused("it has no online core (features core and readOnlyCard)")
        sums = manifest.get('sha256', {})
        if set(sums) != set(names) - {MANIFEST}:
            raise Refused(f'its manifest and its files differ: {sorted(set(sums) ^ (set(names) - {MANIFEST}))}')
        for name, listed in sums.items():
            data = pack.read(name)
            if hashlib.sha256(data).hexdigest() != listed:
                raise Refused(f'{name} is not the file its manifest names')
            if name == manifest['library'] and (data[:4] != b'\x7fELF' or struct.unpack_from('<H', data, 18)[0] != AARCH64):
                raise Refused(f'{name} is not an arm64 library')
    return manifest['core']


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('pack', type=Path)
    parser.add_argument('--tag', required=True)
    parser.add_argument('--core')
    parser.add_argument('--online', action='store_true')
    args = parser.parse_args()
    try:
        print(check(args.pack, args.tag, args.core, args.online))
    except (Refused, zipfile.BadZipFile, ValueError) as err:
        sys.exit(f'{args.pack.name}: {err}')


if __name__ == '__main__':
    main()
