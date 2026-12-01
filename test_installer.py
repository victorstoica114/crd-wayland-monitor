import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import types
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location('crd_installer', Path(__file__).resolve().parent / 'install.py')
installer = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(installer)

class InstallerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='crd-installer-test-')
        self.addCleanup(self.temp.cleanup)
        home = Path(self.temp.name) / 'home with spaces'
        home.mkdir()
        for name, value in {'HOME': home, 'DEST': home / '.local/lib/crd-wayland-monitor',
                'STATE': home / '.local/state/crd-wayland-monitor',
                'CONFIG': home / '.config', 'DATA': home / '.local/share'}.items():
            replacement = patch.object(installer, name, value)
            replacement.start(); self.addCleanup(replacement.stop)
        self.host = home / '.config/chrome-remote-desktop/host#test.json'
        self.host.parent.mkdir(parents=True)
        self.args = types.SimpleNamespace(host_config=None, restore_previous=False)

    def registration(self, suffix=''):
        path = self.host.with_name('host#test' + suffix + '.json')
        path.write_text(json.dumps({'host_id': 'fake-host', 'host_name': 'Test computer',
            'private_key': 'TEST-PRIVATE-KEY-DO-NOT-COPY', 'oauth_refresh_token': 'TEST-TOKEN-DO-NOT-COPY'}))
        return path

    def test_missing_or_ambiguous_registration_does_not_touch_services(self):
        with patch.object(installer, 'verify_requirements'), patch.object(installer, 'userctl') as ctl:
            with self.assertRaises(SystemExit): installer.install(self.args)
            ctl.assert_not_called()
            self.registration(); self.registration('second')
            with self.assertRaises(SystemExit): installer.install(self.args)
            ctl.assert_not_called()

    def test_explicit_registration_and_no_credentials_copied(self):
        path = self.registration(); self.registration('second')
        self.args.host_config = str(path)
        def fake_build(output): output.write_bytes(b'test-library')
        with patch.object(installer, 'verify_requirements'), patch.object(installer, 'build', side_effect=fake_build), \
             patch.object(installer, 'userctl') as ctl, patch.object(installer, 'stop_previous_system_host'), \
             patch.object(installer, 'run'), patch.object(installer.time, 'sleep'):
            installer.install(self.args)
            installer.install(self.args)
        settings = (installer.DEST / 'settings.json').read_text()
        self.assertNotIn('PRIVATE', settings)
        self.assertNotIn('TOKEN', settings)
        self.assertEqual(json.loads(settings)['host_id'], 'fake-host')
        self.assertEqual((installer.DEST / 'settings.json').stat().st_mode & 0o777, 0o600)
        self.assertTrue((installer.DATA / 'applications' / installer.APP).is_file())
        self.assertTrue((installer.CONFIG / 'systemd/user' / installer.UNIT).is_file())
        self.assertIn(unittest.mock.call('restart', installer.UNIT), ctl.call_args_list)

    def test_build_failure_leaves_old_services_untouched(self):
        self.registration()
        with patch.object(installer, 'verify_requirements'), \
             patch.object(installer, 'build', side_effect=subprocess.CalledProcessError(1, 'test-compiler')), \
             patch.object(installer, 'stop_previous_system_host') as stop, patch.object(installer, 'userctl') as ctl:
            with self.assertRaises(subprocess.CalledProcessError): installer.install(self.args)
            stop.assert_not_called(); ctl.assert_not_called()

    @staticmethod
    def fake_pkg_config(missing=()):
        def fake(args, **kwargs):
            if args[0] != 'pkg-config':
                raise AssertionError('unexpected command: %r' % (args,))
            packages = args[2:]
            absent = [name for name in packages if name in missing]
            if absent:
                return subprocess.CompletedProcess(args, 1, '', 'Package %s was not found' % absent[0])
            if args[1] == '--cflags':
                output = ' '.join('-I/test/include/' + name for name in packages)
            else:
                output = ' '.join('-l' + name.split('-')[0] for name in packages)
            return subprocess.CompletedProcess(args, 0, output + '\n', '')
        return fake

    def test_pipewire_headers_are_compiled_but_not_linked(self):
        with patch.object(installer.subprocess, 'run', side_effect=self.fake_pkg_config()) as pkg, \
             patch.object(installer, 'run') as compiler:
            installer.build(Path(self.temp.name) / 'portal-monitor.so')
        queries = [call.args[0] for call in pkg.call_args_list]
        self.assertIn(['pkg-config', '--cflags', 'gio-unix-2.0', 'libpipewire-0.3'], queries)
        self.assertIn(['pkg-config', '--libs', 'gio-unix-2.0'], queries)
        self.assertFalse(any('--libs' in query and 'libpipewire-0.3' in query for query in queries))
        command = compiler.call_args.args[0]
        self.assertIn('-I/test/include/libpipewire-0.3', command)
        self.assertIn('-I/test/include/gio-unix-2.0', command)
        self.assertIn('-lgio', command)
        self.assertIn('-ldl', command)
        self.assertFalse(any(flag.startswith('-l') and 'pipewire' in flag for flag in command))
        # Every runtime module is built; the installed build keeps the real host path.
        self.assertEqual(set(installer.LIBRARY_SOURCES), {'portal-monitor.c', 'capture-registry.c',
                                                          'physical-resolution.c', 'host-identity.c'})
        self.assertEqual(set(installer.LIBRARY_HEADERS), {'capture-registry.h', 'physical-resolution.h',
                                                          'host-identity.h'})
        for name in installer.LIBRARY_SOURCES:
            self.assertIn(str(installer.SOURCE / name), command)
        self.assertFalse(any('CRD_HOST_PREFIX' in flag for flag in command))

    def test_missing_development_files_exit_clearly_before_services(self):
        self.registration()
        with patch.object(installer, 'verify_requirements'), \
             patch.object(installer.subprocess, 'run', side_effect=self.fake_pkg_config({'libpipewire-0.3'})), \
             patch.object(installer, 'run') as compiler, \
             patch.object(installer, 'stop_previous_system_host') as stop, patch.object(installer, 'userctl') as ctl:
            with self.assertRaises(SystemExit) as raised: installer.install(self.args)
            message = str(raised.exception.code)
            self.assertIn('libpipewire-0.3', message)
            self.assertIn('pacman', message)
            compiler.assert_not_called(); stop.assert_not_called(); ctl.assert_not_called()
        self.assertFalse((installer.CONFIG / 'systemd/user' / installer.UNIT).exists())

    def test_missing_pkg_config_exits_clearly(self):
        with patch.object(installer.subprocess, 'run', side_effect=FileNotFoundError('pkg-config')):
            with self.assertRaises(SystemExit) as raised: installer.build_flags()
        self.assertIn('pkg-config', str(raised.exception.code))

    def test_uninstall_preserves_registration_and_private_state(self):
        self.registration()
        installer.STATE.mkdir(parents=True)
        token = installer.STATE / 'portal-token'; token.write_text('test-private-token')
        with patch.object(installer, 'userctl'):
            installer.uninstall(self.args)
        self.assertTrue(self.host.exists())
        self.assertEqual(token.read_text(), 'test-private-token')

if __name__ == '__main__':
    unittest.main()
