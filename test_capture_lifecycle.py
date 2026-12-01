"""Hermetic socket/session lifecycle test on a private D-Bus bus.

A test build of the preload library recognises a temporary host prefix
(compile-time only). The test program is a genuine executable inside that
prefix, named chrome-remote-desktop-host as the exact host identity requires,
so the real host-process and fcntl caller gates are exercised. It starts its own private
dbus-daemon (GTestDBus) and fake portal; the user's session bus, portal and
desktop are never contacted.
"""
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import unittest

from install import SOURCE, build, pkg_config


def stop_group(process):
    """Kill the test program and anything it spawned (its private bus)."""
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    if process.poll() is None:
        process.wait()


class CaptureLifecycleTests(unittest.TestCase):
    def test_sessions_sockets_cleanup_and_bounded_failures(self):
        if shutil.which('dbus-daemon') is None:
            self.skipTest('dbus-daemon is required for the private test bus')
        with tempfile.TemporaryDirectory(prefix='crd-lifecycle-test-') as temp:
            root = Path(temp).resolve()
            host = root / 'host'
            host.mkdir()
            prefix = str(host) + '/'
            self.assertFalse(set(prefix) & {'"', '\\'}, prefix)
            library = root / 'portal-monitor-test.so'
            build(library, test_host_prefix=prefix)
            # Test-only copy of the lifecycle program under the exact host
            # executable name the library's identity check accepts.
            program = host / 'chrome-remote-desktop-host'
            gio = ('gio-unix-2.0',)
            subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-O2', *pkg_config('--cflags', gio),
                            str(SOURCE / 'capture-lifecycle-test.c'), '-o', str(program),
                            *pkg_config('--libs', gio)], check=True)

            runtime = root / 'runtime'
            runtime.mkdir(mode=0o700)
            environment = {key: value for key, value in os.environ.items()
                           if not key.startswith('DBUS_') and key not in ('G_DEBUG', 'LD_PRELOAD')}
            environment.update(
                LD_PRELOAD=str(library),
                CRD_MONITOR_TOKEN_FILE=str(root / 'unused-token'),
                XDG_RUNTIME_DIR=str(runtime),
                TMPDIR=str(root),
                DBUS_SYSTEM_BUS_ADDRESS='unix:path=' + str(runtime / 'no-system-bus'),
            )
            process = subprocess.Popen([str(program)], env=environment, cwd=str(root),
                                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                       text=True, start_new_session=True)
            try:
                try:
                    output, errors = process.communicate(timeout=90)
                except subprocess.TimeoutExpired:
                    stop_group(process)
                    output, errors = process.communicate()
                    self.fail('lifecycle test timed out\n' + output + errors)
            finally:
                stop_group(process)
            self.assertEqual(process.returncode, 0, output + errors)
            self.assertIn('PASS:', output)
            self.assertIn('could not open an independent portal PipeWire connection', errors)


if __name__ == '__main__':
    unittest.main()
