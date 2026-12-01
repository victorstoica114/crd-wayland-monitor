"""Exercise the built preload library without a portal, host or live service."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest

from install import build


class PreloadTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix='crd-preload-test-')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.directory = Path(cls.temp.name)
        library = cls.directory / 'portal-monitor.so'
        build(library)
        cls.environment = os.environ.copy()
        cls.environment['LD_PRELOAD'] = str(library)
        cls.environment['CRD_MONITOR_TOKEN_FILE'] = str(cls.directory / 'unused-token')

        sources = {
            'probe_a.c': '''
                #define _GNU_SOURCE
                #include <dlfcn.h>
                int crd_scope_probe(void) { return 11; }
                int crd_scope_next(void) {
                    typedef int (*Function)(void);
                    Function next = (Function)dlsym(RTLD_NEXT, "crd_scope_probe");
                    return next ? next() : -1;
                }
            ''',
            'probe_b.c': '''
                int crd_scope_probe(void) { return 29; }
            ''',
            'probe_main.c': '''
                #define _GNU_SOURCE
                #include <dlfcn.h>
                #include <string.h>
                int crd_scope_next(void);
                int main(int argc, char **argv) {
                    if (argc != 2) return 1;
                    if (!strcmp(argv[1], "next"))
                        return crd_scope_next() == 29 ? 0 : 2;
                    if (!strcmp(argv[1], "default")) {
                        typedef int (*Function)(void);
                        Function first = (Function)dlsym(RTLD_DEFAULT, "crd_scope_probe");
                        return first && first() == 11 ? 0 : 3;
                    }
                    if (!strcmp(argv[1], "pipewire")) {
                        void *pipewire = dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL);
                        if (!pipewire) return 4;
                        const char *names[] = {"pw_stream_connect", "pw_stream_update_params"};
                        for (unsigned i = 0; i < 2; i++) {
                            void *function = dlsym(pipewire, names[i]);
                            Dl_info information;
                            if (!function || !dladdr(function, &information) ||
                                !information.dli_fname ||
                                !strstr(information.dli_fname, "libpipewire-0.3.so"))
                                return 5;
                        }
                        dlclose(pipewire);
                        return 0;
                    }
                    return 6;
                }
            ''',
        }
        for name, content in sources.items():
            (cls.directory / name).write_text(textwrap.dedent(content))
        compiler = ['cc', '-Wall', '-Wextra', '-Werror', '-O2']
        for name in ('a', 'b'):
            subprocess.run([
                *compiler, '-fPIC', '-shared', str(cls.directory / f'probe_{name}.c'),
                '-o', str(cls.directory / f'libprobe_{name}.so'), '-ldl',
            ], check=True)
        cls.probe = cls.directory / 'probe-main'
        subprocess.run([
            *compiler, str(cls.directory / 'probe_main.c'), '-o', str(cls.probe),
            '-L' + str(cls.directory), '-Wl,--no-as-needed', '-lprobe_a', '-lprobe_b',
            '-Wl,-rpath,' + str(cls.directory), '-ldl',
        ], check=True)

    def run_preloaded(self, arguments):
        result = subprocess.run(arguments, env=self.environment, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rtld_next_keeps_calling_library_scope(self):
        self.run_preloaded([str(self.probe), 'next'])

    def test_rtld_default_keeps_global_scope(self):
        self.run_preloaded([str(self.probe), 'default'])

    def test_non_google_pipewire_lookups_are_not_wrapped(self):
        self.run_preloaded([str(self.probe), 'pipewire'])

    def test_ordinary_descriptor_operations_are_unchanged(self):
        self.run_preloaded([sys.executable, '-c', textwrap.dedent('''
            import ctypes
            import fcntl
            import os
            import tempfile

            class Flock(ctypes.Structure):
                _fields_ = [('type', ctypes.c_short), ('whence', ctypes.c_short),
                            ('start', ctypes.c_long), ('length', ctypes.c_long),
                            ('pid', ctypes.c_int)]

            with tempfile.TemporaryFile() as file:
                descriptor = file.fileno()
                fd_flags = fcntl.fcntl(descriptor, fcntl.F_GETFD)
                fcntl.fcntl(descriptor, fcntl.F_SETFD, fd_flags)
                assert fcntl.fcntl(descriptor, fcntl.F_GETFD) == fd_flags
                status = fcntl.fcntl(descriptor, fcntl.F_GETFL)
                fcntl.fcntl(descriptor, fcntl.F_SETFL, status)
                assert fcntl.fcntl(descriptor, fcntl.F_GETFL) == status
                duplicate = fcntl.fcntl(descriptor, fcntl.F_DUPFD_CLOEXEC, 128)
                try:
                    assert duplicate >= 128
                    assert fcntl.fcntl(duplicate, fcntl.F_GETFD) & fcntl.FD_CLOEXEC
                finally:
                    os.close(duplicate)
                fcntl.lockf(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
                fcntl.lockf(descriptor, fcntl.LOCK_UN)
                query = Flock(fcntl.F_WRLCK, os.SEEK_SET, 0, 0, 0)
                reply = fcntl.fcntl(descriptor, fcntl.F_GETLK, bytes(query))
                assert Flock.from_buffer_copy(reply).type == fcntl.F_UNLCK

            read_fd, write_fd = os.pipe()
            try:
                capacity = fcntl.fcntl(read_fd, fcntl.F_GETPIPE_SZ)
                assert fcntl.fcntl(write_fd, fcntl.F_SETPIPE_SZ, capacity) == capacity
            finally:
                os.close(read_fd)
                os.close(write_fd)
        ''')])


if __name__ == '__main__':
    unittest.main()
