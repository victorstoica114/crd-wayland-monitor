#!/usr/bin/python3
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from install import build_flags

ROOT = Path(__file__).resolve().parent
cflags, libs = build_flags()
with tempfile.TemporaryDirectory(prefix='crd-checks-') as temp:
    output = Path(temp) / 'portal-monitor-test'
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-O2', '-DSELF_TEST', *cflags,
        str(ROOT / 'portal-monitor.c'), str(ROOT / 'physical-resolution.c'), '-o', str(output), *libs], check=True)
    env = os.environ.copy(); env['CRD_MONITOR_TOKEN_FILE'] = str(Path(temp) / 'token')
    subprocess.run([str(output)], env=env, check=True)
    assert (Path(temp) / 'token').stat().st_mode & 0o777 == 0o600
suite = unittest.defaultTestLoader.discover(str(ROOT), pattern='test_*.py')
if not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful():
    raise SystemExit(1)
