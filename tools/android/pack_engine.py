#!/usr/bin/env python3
"""Makes the launcher's pack of this engine for Android: ppo-engine-dragoon-v<version>-android-arm64.zip.

    pack_engine.py --library libmain.so --runtime <folder> --version 0.0.1 --core 0.2.77 --out <folder>

The zip has lib/libmain.so, runtime/ and a ppo-engine.json with every file's SHA-256 (the launcher's
docs/adding-a-game-client.md). Not a name ending -Android-arm64.zip: the older Android app takes any release's file with
that ending for EmissaryRecomp's own pack.
"""
import argparse
import hashlib
import json
import re
import struct
import zipfile
from pathlib import Path

LIBRARY = 'lib/libmain.so'
# The features are taken from ppo-engine.json as they are: without core and readOnlyCard the launcher plays no one online.
AARCH64 = 183


def check_library(path):
    head = path.read_bytes()[:20]
    if len(head) < 20 or head[:4] != b'\x7fELF' or struct.unpack_from('<H', head, 18)[0] != AARCH64:
        raise SystemExit(f'{path} is not an arm64 ELF library')


def pack(library, runtime, version, core, out, features=(), commit=None):
    for text in (version, core):
        if not re.fullmatch(r'\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?', text):
            raise SystemExit(f'not a version: {text}')
    check_library(library)
    files = {LIBRARY: library}
    for path in sorted(p for p in runtime.rglob('*') if p.is_file() and p.name != '.DS_Store'):
        files[f'runtime/{path.relative_to(runtime).as_posix()}'] = path
    if len(files) == 1:
        raise SystemExit(f'no runtime files in {runtime}')
    manifest = {
        'v': 1, 'backend': 'dragoon', 'version': version, 'core': core, 'host': 'android-sdl', 'hostAbi': 1,
        'library': LIBRARY, 'features': {name: True for name in features},
        'sha256': {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in files.items()},
    }
    if commit:
        manifest['commit'] = commit
    out.mkdir(parents=True, exist_ok=True)
    target = out / f'ppo-engine-dragoon-v{version}-android-arm64.zip'
    with zipfile.ZipFile(target, 'w', zipfile.ZIP_DEFLATED) as zipped:
        zipped.writestr('ppo-engine.json', json.dumps(manifest, indent=2) + '\n')
        for name, path in files.items():
            zipped.write(path, name)
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--library', type=Path, required=True, help='the stripped libmain.so')
    parser.add_argument('--runtime', type=Path, required=True, help='the files the runtime reads')
    parser.add_argument('--version', required=True, help="this engine's version")
    parser.add_argument('--core', required=True, help="the launcher version whose online core it is built with")
    parser.add_argument('--feature', action='append', default=[], help='discImages, core, readOnlyCard, playback...')
    parser.add_argument('--commit')
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    print(pack(args.library, args.runtime, args.version, args.core, args.out, args.feature, args.commit))


if __name__ == '__main__':
    main()
