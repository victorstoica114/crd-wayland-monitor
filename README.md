# Chrome Remote Desktop — Existing Wayland Monitor

[Türkçe](README.tr.md)

This fork builds on [Nyvrane/crd-wayland-monitor](https://github.com/Nyvrane/crd-wayland-monitor)
(MIT, upstream commit `7601ac5`). It adds independent physical-monitor capture,
reconnection fixes, and support for the client's **Resize desktop to fit** option.
The upstream license and history are preserved.

Use an existing Chrome Remote Desktop registration to share your **current KDE Plasma Wayland desktop**, instead of creating a separate desktop or routing the screen through RDP.

This is an independent, experimental compatibility helper, not an official Google or KDE product. It is currently tested on one Arch-derived KDE Plasma Wayland installation with CRD **157.0.8103.19**. It is not a general promise of compatibility with every Arch desktop or future host release.

## What it does

- Runs Google's unmodified persistent host binary inside your logged-in Wayland session.
- Starts that host with a small helper library in `LD_PRELOAD` (only for this per-user service; nothing is installed system-wide). It changes the screen-source request from a virtual monitor to a physical monitor. `LD_PRELOAD` is inherited, so child processes the host starts load the library too; its adaptations activate only in the genuine host executable itself (see below).
- Exposes selected physical monitors as separate video streams, with normal monitor selection and input control in the CRD client.
- Opens a fresh portal-authorized PipeWire connection for each capture context, avoiding shared-socket failures across monitors and reconnections. Each fresh connection comes from the same portal session and D-Bus connection that delivered the original socket (see [Capture sessions and errors](#capture-sessions-and-errors)).
- Lets the compositor's actual capture size win when the client requests an arbitrary window size. **Resize desktop to fit** scales the displayed image; this helper does not change your physical monitors' resolutions.
- Requests a persistent RemoteDesktop portal grant, stores the returned token privately, and rotates it when reused.
- Keeps your existing Google registration, PIN and paired clients.
- Adds a desktop application identity so KDE displays **Chrome Remote Desktop (Wayland)** instead of “Unknown application”.
- Starts when your Plasma desktop session starts. It does **not** log you into Linux, unlock the lock screen, or provide access before a local desktop session exists.
- Keeps KDE's sharing indicator and permission controls intact. No RDP server, firewall rule, or global portal pre-authorization is added.

## Requirements

- Arch Linux or a derivative on **x86-64 with glibc**, KDE Plasma on Wayland.
- A working `xdg-desktop-portal` / KDE backend with RemoteDesktop interface version 2, PipeWire and EIS support.
- The `chrome-remote-desktop` host installed separately and already registered to your Google account.
- `python`, `base-devel`, `glib2`, `pkgconf`, and PipeWire development headers (`pipewire` on Arch).
- A C compiler supporting `[[gnu::musttail]]`, tested with GCC 16.2.1. This attribute is required to preserve dynamic-symbol lookup scope; unsupported compilers fail the build before the installer touches any services.

To install build requirements using your normal package-management workflow:

```sh
sudo pacman -S --needed base-devel glib2 python pkgconf pipewire
```

Google binaries and your registration credentials are not included. For first-time registration use [Google's setup page](https://remotedesktop.google.com/headless), then return to this installer. Registration and the first screen-sharing approval require user interaction.

## Install

Download the repository's source archive from GitHub, extract it, and open **Install.desktop** from that extracted folder. KDE may ask you to trust/allow the launcher. Alternatively, from that folder:

```sh
sh install.sh
```

Run as your desktop user, **not with sudo**. The installer compiles the helper locally and installs a per-user service. If a separate CRD system service is enabled, it disables/stops it using your system's normal authorization prompt; it records its earlier state for rollback.

Approve the screen-sharing dialog once, choosing the physical displays you want to share. For a multi-monitor desktop, select each display separately rather than a combined-workspace source. The portal's remembered permission is reused at future starts. Existing grants made under “Unknown application” may need approval once more after the new application identity is installed. If you revoke permission or a display becomes unavailable, the portal can request approval again.

Then connect to your existing device entry at [Chrome Remote Desktop](https://remotedesktop.google.com/access), including from your phone. Standard Google/PIN authentication still applies.

If multiple host configurations exist, select one explicitly:

```sh
sh install.sh --host-config /absolute/path/to/host-configuration.json
```

The repository provides a **single-launch installer for an already configured host**, not unattended Google account setup or a bundled AUR package installer.

## Status and recovery

```sh
sh install.sh --status
journalctl --user -u app-local.crd.WaylandMonitor.service -n 60 --no-pager
```

Successful startup includes `selecting physical monitors as separate video streams`, `Portal remote desktop session initialization succeeded`, and on subsequent starts `restoring saved portal permission`. During capture, `opened a fresh portal PipeWire connection for video capture` confirms the independent connection path is active. `could not open an independent portal PipeWire connection` means the portal refused or did not answer in time; that capture stream fails (see [Capture sessions and errors](#capture-sessions-and-errors)). Check that the portal is running, then reconnect.

```sh
sh install.sh --uninstall --restore-previous
```

This removes the user service and desktop entry, and restores the previous system-service state if requested. The helper library and private state are retained for recovery; Google account registration is unchanged.

Your state is stored under `$XDG_STATE_HOME/crd-wayland-monitor` (normally `~/.local/state/crd-wayland-monitor`) with private permissions. **Never publish this directory, `settings.json`, any host JSON, or portal tokens.** The source repository does not need any of these files.

## Capture sessions and errors

The helper remembers each PipeWire socket the portal returns to the host's
`OpenPipeWireRemote` request, together with the portal session and D-Bus
connection that made that request. Several sessions and connections can be
active at once (for example during a reconnect) without affecting each other,
and replies are matched to their own request even if they arrive or are
processed out of order.

A remembered socket is forgotten when the portal reports `Session.Closed`, when
the host closes the session itself, or when the D-Bus connection closes. Other
sessions keep working. A reply that arrives after its session was closed is
still passed to the host unchanged, but it is not remembered.

When Google's host duplicates a remembered socket, the helper asks the portal
for a new independent connection, waiting at most 1.5 seconds. If the portal
returns an error or does not answer in time, the duplication fails (`ETIMEDOUT`
for a timeout, or `EIO` for a portal error or invalid reply) and a warning is
logged. If the final local descriptor copy fails, its native `fcntl` error
(such as `EINVAL` or `EMFILE`) is preserved. The new descriptor is
close-on-exec and respects the caller's minimum descriptor number. Sockets that
were not returned by such a request, other descriptor operations and other
callers behave normally.

**There is intentionally no fallback to duplicating the original socket.** A
duplicate is the same PipeWire protocol connection, not a new one. Two capture
contexts on one connection interfere with each other; that was the original
cause of the multi-monitor and reconnection failures. A clear, logged failure
is safer than a capture that appears to work and then breaks.

## Tested behavior and implementation limits

Manually tested on Manjaro x86-64, Plasma/KWin **6.8.2**, PipeWire **1.6.11**,
CRD **157.0.8103.19**, and NVIDIA graphics, with two physical 1920×1080 displays:

- Separate monitor selection, live video, mouse input and keyboard input.
- Disconnecting and reconnecting to the same registered host.
- Client-window resizing and reconnecting with **Resize desktop to fit** enabled.

The connection fix adapts Google's `F_DUPFD_CLOEXEC` calls for the specific
portal socket. Ordinary descriptor operations and other callers retain normal
behavior. The size fix adapts Google's dynamically resolved `pw_stream_connect`
and `pw_stream_update_params` calls without storing per-stream state. In each
video `EnumFormat` parameter, only a fixed requested size (for example a saved
client-window size on reconnect) becomes a 1×1–16384×16384 range, keeping the
request as the default; 16384 is WebRTC's maximum screen-cast dimension. The
compositor then negotiates the stream's real buffer size, which can differ from
the portal's logical monitor size under display scaling. Existing size ranges
and choices, the negotiated format, frame rate, pixel formats and DMA-BUF
modifiers, and non-video parameters are passed through unchanged. Sources larger
than 16384 pixels in either dimension cannot be negotiated. The scaled-display
case is covered by unit tests only, not by the manual tests above.
Other PipeWire callers are not wrapped. The `dlsym` forwarding shim currently
uses the x86-64 glibc symbol version; other architectures and libc implementations
are deliberately rejected at build time.

Scope of the preloaded library: every process that inherits the service's
`LD_PRELOAD` loads it, and its `dlsym`, `fcntl`/`fcntl64` and GLib D-Bus
wrappers are present there. Outside the host they only forward to the next
definition, using pointers resolved once and cached, so ordinary descriptor
operations do not go through the dynamic loader on each call. The portal and
capture adaptations activate only when `/proc/self/exe` is the configured
`/opt/google/chrome-remote-desktop/chrome-remote-desktop-host` (`argv[0]` is
ignored), only for callers in that executable or in libraries loaded from its
directory (not GLib, libpipewire or other system libraries), and not in a
child created by `fork()`. In such a child only new symbol lookups, descriptor
adaptations and portal-session bookkeeping are bypassed; PipeWire or D-Bus
objects the host had already acquired before the fork are not made usable or
safe in the child. Limitations remain: the wrappers are still
interposed in every inheriting process; opening a fresh portal connection
performs D-Bus calls, allocates and locks, so that path is not
async-signal-safe; and host identification assumes the host package is not
replaced by an untrusted file at that path.

This remains a compatibility workaround for one tested CRD version. Other monitor
layouts, fractional scaling, hotplug, lock-screen access and a full reboot have
not been validated by these tests. The helper still requires an existing local
Wayland session.

## Sharing indicator

The indicator belongs to KDE's desktop portal. Hiding an entry using Plasma's system-tray visibility settings can remove it from the main panel while sharing continues; it may remain in the expanded tray. This project does not suppress the portal's indicator, disguise the application, or automatically change tray visibility.

## Development

```sh
python3 run_checks.py
```

Checks exercise request rewriting, multi-monitor selection, stateless
capture-size negotiation through the wrapped connect/update entry points
(including a simulated native-4K producer), immutable and pass-through
format parameters, isolation from unrelated D-Bus
calls, malformed-message handling, private token storage and restoration, host
selection, and installer failure behavior. Subprocess integration tests preload
the built library and check `RTLD_NEXT`/`RTLD_DEFAULT` lookup scope, ordinary file
descriptor operations, and unmodified PipeWire lookups outside Google's host.
Test-only builds compile in a temporary host directory in place of
`/opt/google/chrome-remote-desktop/`; this is a compile-time setting with no
runtime override, and the installer never uses it. One set of tests checks host
identification with PIE and non-PIE test executables: a genuine host with a
misleading `argv[0]` is adapted (through a mock PipeWire provider), an
executable elsewhere claiming a Google `argv[0]` is not, host-directory
libraries are adapted while other libraries and post-fork children are not,
and the descriptor wrappers do not repeat loader lookups.
A lifecycle test starts its own private `dbus-daemon` (skipped if `dbus-daemon`
is not installed) with a fake portal that returns socket pairs. Its test
program is placed in the temporary host directory under the host executable's
name so the real identity and caller checks apply. It covers overlapping
sessions on separate connections, out-of-order and deferred replies, session
and connection cleanup, portal errors and timeouts.
The suite does not connect to your real portal or change live services.

The helper relies on Google's GLib D-Bus implementation. A future CRD update can change that implementation; check logs and reconnect after upgrades. If injection no longer applies, do not assume that an online device entry means the desired physical monitor is captured.

## References

- [XDG RemoteDesktop persistence](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html)
- [KDE portal application identification](https://develop.kde.org/docs/administration/portal-permissions/)
- [Chromium physical vs virtual monitor selection](https://chromium.googlesource.com/chromium/src/+/HEAD/remoting/host/linux/portal_capture_stream_manager.cc)
- [WebRTC PipeWire capture implementation](https://webrtc.googlesource.com/src/+/refs/heads/main/modules/desktop_capture/linux/wayland/shared_screencast_stream.cc)

## License

MIT, retaining the original project's copyright notice. Google Chrome Remote Desktop remains separately licensed and is not redistributed.
