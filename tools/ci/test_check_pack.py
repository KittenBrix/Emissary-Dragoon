"""python3 -m unittest discover -s tools/ci -p 'test_*.py'"""
import json
import struct
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / 'android')]
from check_pack import Refused, check, pack_name, tag_version  # noqa: E402
from pack_engine import pack  # noqa: E402


class Packs(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        (self.dir / 'runtime').mkdir()
        (self.dir / 'runtime/a.txt').write_text('abc')
        self.library(183)

    def library(self, machine):
        (self.dir / 'libmain.so').write_bytes(b'\x7fELF' + bytes(14) + struct.pack('<H', machine) + bytes(40))

    def pack(self, version='0.7.40', core='0.2.77', features=('core', 'readOnlyCard')):
        return pack(self.dir / 'libmain.so', self.dir / 'runtime', version, core, self.dir, features)

    def changed(self, change):
        """The pack with its files (name to bytes) changed."""
        path = self.pack()
        with zipfile.ZipFile(path) as zipped:
            files = {name: zipped.read(name) for name in zipped.namelist()}
        change(files)
        with zipfile.ZipFile(path, 'w') as zipped:
            for name, data in files.items():
                zipped.writestr(name, data)
        return path

    def refused(self, why, path, tag='dragoon-android-v0.7.40', **asked):
        with self.assertRaisesRegex(Refused, why):
            check(path, tag, **asked)

    def test_what_pack_engine_makes_passes(self):
        path = self.pack()
        self.assertEqual(path.name, 'ppo-engine-dragoon-v0.7.40-android-arm64.zip')
        self.assertFalse(path.name.endswith('-Android-arm64.zip'))
        self.assertEqual(check(path, 'dragoon-android-v0.7.40-3', '0.2.77', online=True), '0.2.77')
        self.assertEqual(check(self.pack('0.7.40-dev.1'), 'dragoon-android-v0.7.40-dev.1'), '0.2.77')

    def test_tags(self):
        for tag, version in {'dragoon-android-v0.7.40': '0.7.40', 'dragoon-android-v0.7.40-12': '0.7.40',
                             'dragoon-android-v0.7.40-dev.1': '0.7.40-dev.1', 'dragoon-android-v0.7.40-dev.1-2': '0.7.40-dev.1'}.items():
            self.assertEqual(tag_version(tag), version)
        for tag in ('android-v0.7.40', 'dragoon-ios-v0.7.40', 'v0.7.40', 'dragoon-android-v0.7', 'dragoon-android-v0.7.40-0',
                    'dragoon-android-v0.7.40-100', 'dragoon-android-v0.7.40-1-2', 'dragoon-android-v0.7.40\n'):
            with self.assertRaises(Refused, msg=tag):
                tag_version(tag)

    def test_another_clients_or_versions_pack_is_refused(self):
        path = self.pack()
        self.refused('is not ppo-engine-dragoon-v0.7.41', path, 'dragoon-android-v0.7.41')
        self.refused('its core is 0.2.77, not 0.2.78', path, core='0.2.78')
        self.refused('no online core', self.pack(features=('discImages',)), online=True)
        emissary = path.rename(self.dir / 'EmissaryRecomp-v0.7.40-Android-arm64.zip')
        self.refused('is not ppo-engine-dragoon', emissary)
        # Emissary's own pack under Dragoon's name.
        with zipfile.ZipFile(self.dir / pack_name('0.7.40'), 'w') as zipped:
            zipped.writestr('manifest.json', '{}')
        self.refused('no ppo-engine.json', self.dir / pack_name('0.7.40'))

        def other(files):
            files['ppo-engine.json'] = files['ppo-engine.json'].replace(b'"dragoon"', b'"emissary"')
        self.refused("'backend': 'emissary'", self.changed(other))

    def test_changed_files_are_refused(self):
        self.refused('runtime/a.txt is not the file', self.changed(lambda files: files.update({'runtime/a.txt': b'abd'})))
        self.refused('differ: .*b.txt', self.changed(lambda files: files.update({'runtime/b.txt': b''})))
        self.refused('differ: .*a.txt', self.changed(lambda files: files.pop('runtime/a.txt')))

        def intel(files):
            import hashlib
            files['lib/libmain.so'] = b'\x7fELF' + bytes(14) + struct.pack('<H', 62) + bytes(40)
            manifest = json.loads(files['ppo-engine.json'])
            manifest['sha256']['lib/libmain.so'] = hashlib.sha256(files['lib/libmain.so']).hexdigest()
            files['ppo-engine.json'] = json.dumps(manifest)
        self.refused('not an arm64 library', self.changed(intel))


if __name__ == '__main__':
    unittest.main()
