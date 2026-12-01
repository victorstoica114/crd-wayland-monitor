"""Exercise the built preload library without a portal, host or live service."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

from install import build, build_flags

HOST_NAME = 'chrome-remote-desktop-host'

# Mock "next" PipeWire provider, loaded with an explicit dlopen handle the
# way Google's host resolves PipeWire. It reports how the first parameter's
# video size arrived: 1 fixed Rectangle, 2 Choice_None, 3 Range (adapted).
MOCK_PIPEWIRE = '''
    #include <stdint.h>
    #include <spa/param/format.h>
    #include <spa/pod/iter.h>
    static int calls, kind = -1;
    static int size_kind(const struct spa_pod **params, uint32_t count) {
        if (!params || count < 1 || !params[0]) return -1;
        const struct spa_pod_prop *size = spa_pod_find_prop(params[0], NULL, SPA_FORMAT_VIDEO_size);
        if (!size) return 0;
        if (!spa_pod_is_choice(&size->value)) return size->value.type == SPA_TYPE_Rectangle ? 1 : -2;
        return SPA_POD_CHOICE_TYPE(&size->value) == SPA_CHOICE_Range ? 3 : 2;
    }
    int pw_stream_connect(void *stream, int direction, uint32_t target, int flags,
                          const struct spa_pod **params, uint32_t count) {
        (void)stream; (void)direction; (void)target; (void)flags;
        calls++; kind = size_kind(params, count); return 101;
    }
    int pw_stream_update_params(void *stream, const struct spa_pod **params, uint32_t count) {
        (void)stream; calls++; kind = size_kind(params, count); return 202;
    }
    void crd_mock_pw_last(int *count, int *last) { *count = calls; *last = kind; }
'''

# Built twice: inside the host directory (a Google library) and outside it.
# Sibling calls are disabled so dlsym sees this library as its caller.
LOOKUP_LIBRARY = '''
    #define _GNU_SOURCE
    #include <dlfcn.h>
    void *crd_library_lookup(void *handle, const char *name) {
        void *result = dlsym(handle, name);
        __asm__ volatile("" ::: "memory");
        return result;
    }
'''

# Built as the genuine test host and as an executable outside the host path.
IDENTITY_PROBE = '''
    #define _GNU_SOURCE
    #include <dlfcn.h>
    #include <fcntl.h>
    #include <stdint.h>
    #include <string.h>
    #include <sys/wait.h>
    #include <unistd.h>
    #include <spa/param/format.h>
    #include <spa/param/param.h>
    #include <spa/pod/builder.h>

    typedef void *(*Lookup)(void *, const char *);
    typedef int (*Connect)(void *, int, uint32_t, int, const struct spa_pod **, uint32_t);
    typedef int (*Update)(void *, const struct spa_pod **, uint32_t);
    typedef void (*Last)(int *, int *);

    static void *main_lookup(void *handle, const char *name) { return dlsym(handle, name); }

    static int from(void *function, const char *fragment) {
        Dl_info info;
        return function && dladdr(function, &info) && info.dli_fname &&
            strstr(info.dli_fname, fragment) != NULL;
    }

    /* Both entry points are adapted (wrapper in the preload, mock receives a
     * Range) or unmodified (mock's own functions, mock receives the fixed
     * Rectangle). */
    static int check(Lookup lookup, void *mock, int adapted) {
        Last last = (Last)dlsym(mock, "crd_mock_pw_last");
        if (!last) return 60;
        Connect connect_entry = (Connect)lookup(mock, "pw_stream_connect");
        Update update_entry = (Update)lookup(mock, "pw_stream_update_params");
        const char *owner = adapted ? "portal-monitor" : "libmockpw";
        if (!from((void *)connect_entry, owner)) return adapted ? 61 : 62;
        if (!from((void *)update_entry, owner)) return adapted ? 63 : 64;
        uint8_t buffer[512];
        struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        struct spa_rectangle size = SPA_RECTANGLE(1280, 657);
        const struct spa_pod *params[] = {spa_pod_builder_add_object(&builder,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size))};
        if (!params[0]) return 65;
        static int stream;
        int calls = 0, kind = -1, expected = adapted ? 3 : 1;
        if (connect_entry(&stream, 1, 42, 0, params, 1) != 101) return 66;
        last(&calls, &kind);
        if (kind != expected) return 67;
        if (update_entry(&stream, params, 1) != 202) return 68;
        last(&calls, &kind);
        if (kind != expected) return 69;
        return 0;
    }

    /* Ordinary descriptor operations through both preloaded wrappers. */
    static int descriptors(void) {
        typedef int (*Fcntl)(int, int, ...);
        const char *names[] = {"fcntl", "fcntl64"};
        int pipes[2];
        if (pipe(pipes)) return 20;
        for (unsigned n = 0; n < 2; n++) {
            Fcntl call = (Fcntl)dlsym(RTLD_DEFAULT, names[n]);
            if (!from((void *)call, "portal-monitor")) return 21 + n;
            for (int i = 0; i < 200; i++) {
                int flags = call(pipes[0], F_GETFD);
                if (flags < 0 || call(pipes[0], F_SETFD, flags | FD_CLOEXEC)) return 23;
                int status = call(pipes[0], F_GETFL);
                if (status < 0 || call(pipes[0], F_SETFL, status | O_NONBLOCK)) return 24;
                if (!(call(pipes[0], F_GETFL) & O_NONBLOCK)) return 25;
                int copy = call(pipes[0], F_DUPFD_CLOEXEC, 100);
                if (copy < 100) return 26;
                int copied = call(copy, F_GETFD);
                close(copy);
                if (copied < 0 || !(copied & FD_CLOEXEC)) return 27;
            }
        }
        close(pipes[0]); close(pipes[1]);
        return 0;
    }

    int main(int argc, char **argv) {
        if (argc < 2) return 1;
        if (!strcmp(argv[1], "fcntl")) return descriptors();
        if (argc < 3) return 1;
        void *mock = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
        if (!mock) return 2;
        if (!strcmp(argv[1], "adapted")) return check(main_lookup, mock, 1);
        if (!strcmp(argv[1], "unadapted")) return check(main_lookup, mock, 0);
        if (!strcmp(argv[1], "library") && argc == 5) {
            void *google = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
            void *other = dlopen(argv[4], RTLD_NOW | RTLD_LOCAL);
            if (!google || !other) return 3;
            Lookup google_lookup = (Lookup)dlsym(google, "crd_library_lookup");
            Lookup other_lookup = (Lookup)dlsym(other, "crd_library_lookup");
            if (!google_lookup || !other_lookup) return 4;
            int result = check(google_lookup, mock, 1);
            if (result) return result;
            result = check(other_lookup, mock, 0);
            return result ? 100 + result : 0;
        }
        if (!strcmp(argv[1], "fork")) {
            pid_t child = fork();
            if (child < 0) return 5;
            if (!child) _exit(check(main_lookup, mock, 0));
            int status = 0;
            if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return 6;
            if (WEXITSTATUS(status)) return 100 + WEXITSTATUS(status);
            return check(main_lookup, mock, 1);
        }
        return 7;
    }
'''


class PreloadTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix='crd-preload-test-')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.directory = Path(cls.temp.name)
        library = cls.directory / 'portal-monitor.so'
        build(library)
        cls.library = library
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
            # Mock "next" fcntl provider. It sits after the preload and before
            # libc in the global search order, so RTLD_NEXT from the preload
            # reaches it. Only the test command is intercepted.
            'mock_fcntl.c': '''
                #define _GNU_SOURCE
                #include <dlfcn.h>
                #include <stdarg.h>
                #define CRD_MOCK_COMMAND 0x7ead
                static const char *last_symbol;
                static int last_command = -1;
                static void *last_argument;
                void crd_mock_fcntl_last(const char **symbol, int *command, void **argument) {
                    *symbol = last_symbol; *command = last_command; *argument = last_argument;
                }
                static int mock(const char *symbol, int fd, int command, va_list args) {
                    void *argument = va_arg(args, void *);
                    if (command == CRD_MOCK_COMMAND) {
                        last_symbol = symbol; last_command = command; last_argument = argument;
                        return 4242;
                    }
                    typedef int (*Function)(int, int, ...);
                    Function next = (Function)dlsym(RTLD_NEXT, symbol);
                    return next ? next(fd, command, argument) : -1;
                }
                int fcntl(int fd, int command, ...) {
                    va_list args; va_start(args, command);
                    int result = mock("fcntl", fd, command, args);
                    va_end(args); return result;
                }
                int fcntl64(int fd, int command, ...) {
                    va_list args; va_start(args, command);
                    int result = mock("fcntl64", fd, command, args);
                    va_end(args); return result;
                }
            ''',
            'fcntl_main.c': '''
                #define _GNU_SOURCE
                #include <dlfcn.h>
                #include <stdint.h>
                #include <string.h>
                #define CRD_MOCK_COMMAND 0x7ead
                void crd_mock_fcntl_last(const char **symbol, int *command, void **argument);
                int main(void) {
                    typedef int (*Function)(int, int, ...);
                    const char *names[] = {"fcntl", "fcntl64"};
                    const uint64_t values[] = {UINT64_C(0x123456789abcdef0), UINT64_C(0xfedcba9876543210)};
                    for (unsigned i = 0; i < 2; i++) {
                        Function wrapper = (Function)dlsym(RTLD_DEFAULT, names[i]);
                        Dl_info information;
                        if (!wrapper || !dladdr((void *)wrapper, &information) ||
                            !information.dli_fname ||
                            !strstr(information.dli_fname, "portal-monitor.so"))
                            return 10 + i;
                        void *value = (void *)(uintptr_t)values[i];
                        if (wrapper(7, CRD_MOCK_COMMAND, value) != 4242) return 20 + i;
                        const char *symbol = NULL; int command = 0; void *argument = NULL;
                        crd_mock_fcntl_last(&symbol, &command, &argument);
                        if (!symbol || strcmp(symbol, names[i])) return 30 + i;
                        if (command != CRD_MOCK_COMMAND) return 40 + i;
                        if (argument != value) return 50 + i;
                    }
                    return 0;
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
        cls.fcntl_probe = None
        if platform.machine() == 'x86_64':
            subprocess.run([
                *compiler, '-fPIC', '-shared', str(cls.directory / 'mock_fcntl.c'),
                '-o', str(cls.directory / 'libmockfcntl.so'), '-ldl',
            ], check=True)
            cls.fcntl_probe = cls.directory / 'fcntl-main'
            subprocess.run([
                *compiler, str(cls.directory / 'fcntl_main.c'), '-o', str(cls.fcntl_probe),
                '-L' + str(cls.directory), '-Wl,--no-as-needed', '-lmockfcntl',
                '-Wl,-rpath,' + str(cls.directory), '-ldl',
            ], check=True)

        # Caller identity: a genuine host executable under a compile-time test
        # prefix (never /opt), plus the same probe outside that directory.
        cls.host_directory = cls.directory.resolve() / 'host'
        system = cls.directory / 'system'
        elsewhere = cls.directory / 'elsewhere'
        builds = cls.directory / 'builds'
        for directory in (cls.host_directory, system, elsewhere, builds):
            directory.mkdir()
        cls.host_library = cls.directory / 'portal-monitor-testhost.so'
        build(cls.host_library, test_host_prefix=str(cls.host_directory) + '/')
        cflags, _ = build_flags()
        for name, content in (('mock_pipewire.c', MOCK_PIPEWIRE), ('lookup_library.c', LOOKUP_LIBRARY),
                              ('identity_probe.c', IDENTITY_PROBE)):
            (cls.directory / name).write_text(textwrap.dedent(content))
        cls.mock_pipewire = system / 'libmockpw.so'
        subprocess.run([*compiler, *cflags, '-fPIC', '-shared', str(cls.directory / 'mock_pipewire.c'),
                        '-o', str(cls.mock_pipewire)], check=True)
        cls.google_library = cls.host_directory / 'libgoogle_probe.so'
        cls.other_library = system / 'libother_probe.so'
        for output in (cls.google_library, cls.other_library):
            subprocess.run([*compiler, '-fPIC', '-shared', '-fno-optimize-sibling-calls',
                            str(cls.directory / 'lookup_library.c'), '-o', str(output), '-ldl'], check=True)
        cls.host_builds = {}
        for variant, flags in (('pie', ['-fPIE', '-pie']), ('non-pie', ['-fno-pie', '-no-pie'])):
            output = builds / variant
            subprocess.run([*compiler, *cflags, *flags, str(cls.directory / 'identity_probe.c'),
                            '-o', str(output), '-ldl'], check=True)
            cls.host_builds[variant] = output
        cls.host_executable = cls.host_directory / HOST_NAME
        cls.outside_executable = elsewhere / 'claimed-host'
        shutil.copy2(cls.host_builds['pie'], cls.outside_executable)

    def use_host_build(self, variant):
        """Atomically place one probe build at the configured host path."""
        staging = self.host_directory / '.staging'
        shutil.copy2(self.host_builds[variant], staging)
        os.replace(staging, self.host_executable)

    def run_identity(self, executable, argv0, mode, library=None, extra_environment=None):
        environment = self.environment.copy()
        environment['LD_PRELOAD'] = str(library or self.host_library)
        environment.update(extra_environment or {})
        arguments = [argv0, mode, str(self.mock_pipewire), str(self.google_library), str(self.other_library)]
        result = subprocess.run(arguments, executable=str(executable), env=environment,
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, 'exit %d\n%s' % (result.returncode, result.stderr[-4000:]))
        return result

    def test_genuine_host_with_misleading_argv0_adapts_pipewire_lookups(self):
        for variant in self.host_builds:
            with self.subTest(variant=variant):
                self.use_host_build(variant)
                self.run_identity(self.host_executable, '/usr/bin/not-the-host', 'adapted')

    def test_spoofed_google_argv0_outside_host_is_not_adapted(self):
        self.run_identity(self.outside_executable, str(self.host_executable), 'unadapted')
        # The installed configuration, as in the original report.
        self.run_identity(self.outside_executable, '/opt/google/chrome-remote-desktop/claimed-host',
                          'unadapted', library=self.library)

    def test_host_path_is_compile_time_configuration(self):
        # The installed build only recognizes the real host directory.
        self.use_host_build('pie')
        self.run_identity(self.host_executable, HOST_NAME, 'unadapted', library=self.library)

    def test_host_library_callers_adapt_and_system_library_callers_do_not(self):
        self.use_host_build('pie')
        self.run_identity(self.host_executable, HOST_NAME, 'library')

    def test_post_fork_child_is_not_adapted(self):
        self.use_host_build('pie')
        self.run_identity(self.host_executable, HOST_NAME, 'fork')

    def test_descriptor_wrappers_use_cached_symbols_in_host_and_other_processes(self):
        # 2 symbols x 200 rounds x 7 fcntl calls. Uncached forwarding would
        # perform a loader lookup (and LD_DEBUG lines) on every call.
        self.use_host_build('pie')
        for executable in (self.host_executable, self.outside_executable):
            with self.subTest(executable=executable.name):
                result = self.run_identity(executable, HOST_NAME, 'fcntl',
                                           extra_environment={'LD_DEBUG': 'symbols'})
                self.assertIn('symbol=', result.stderr, 'LD_DEBUG produced no lookup trace')
                lookups = sum(line.count('symbol=fcntl;') + line.count('symbol=fcntl64;')
                              for line in result.stderr.splitlines())
                self.assertLess(lookups, 100, result.stderr[-4000:])

    def run_preloaded(self, arguments):
        result = subprocess.run(arguments, env=self.environment, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rtld_next_keeps_calling_library_scope(self):
        self.run_preloaded([str(self.probe), 'next'])

    def test_rtld_default_keeps_global_scope(self):
        self.run_preloaded([str(self.probe), 'default'])

    def test_non_google_pipewire_lookups_are_not_wrapped(self):
        self.run_preloaded([str(self.probe), 'pipewire'])

    def test_unknown_fcntl_word_is_forwarded_full_width_by_both_wrappers(self):
        if self.fcntl_probe is None:
            self.skipTest('full-width unknown fcntl argument check targets x86-64/glibc')
        self.run_preloaded([str(self.fcntl_probe)])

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
