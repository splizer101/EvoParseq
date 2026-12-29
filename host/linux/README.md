# EvoParseq Linux host

This experimental build shares a signed-in Linux desktop with a paired
EvoParseq client from the same development branch. Start with H.264, SDR,
one physical display, and PCM audio. Use the client settings to change the
stream after the first connection.

## Check this computer

Extract the Linux host tarball. Run these commands inside the extracted
directory from a terminal in the graphical session, as the desktop user.

```sh
./evoparseq-host doctor
./test-capture.sh h264
```

The first command reports the session environment, compiled video backends,
AAC availability, clipboard helpers, gamepad access and accessible DRM nodes.
It does not start a remote session. The second records 30 frames privately,
checks the first keyframe and deletes the file. Move a window while it runs.
On Wayland, approve the source prompt. To test additional supported codecs
run `./test-capture.sh hevc av1`. This checks encoder output, not decoding
or image quality. For manual inspection, `./evoparseq-host capture sample.h264
120 h264 1920 1080 60 20000000` keeps a new elementary stream on disk.
Treat it as private. Close sensitive windows before any recording.

If the loader reports a missing shared library, install the runtime package
for that library or build on this distribution. The prebuilt x86-64 GNU/Linux
package uses system libraries. Other architectures, older glibc versions and
different C libraries require a compatible native build. Driver, portal and
codec support vary independently of the distribution.

## Pair using the desktop window

If the package includes GTK 3 support, run `./evoparseq-host-tray` or open
**EvoParseq Host** from the application menu after installation. Unlock the
desktop keyring if prompted. The window creates an identity on first use.

1. Select **Copy host key** or **Show QR code** and give the host public key to
   the client. Verify both public keys over a trusted channel.
2. Paste each permitted client's complete public key on its own line and
   select **Save client keys**.
3. Select **Connect** to accept sessions. **Disconnect** ends the active
   session and stops listening. **Reconnect** restarts the listener.
4. Keep the window open or minimized while hosting. Desktop indicators
   require a compatible AppIndicator or Ayatana library and a panel that
   supports it. **Close tray** also stops hosting.

Saving an empty list revokes all clients. Saving changes during a session
restarts the listener. File logging is optional and bounded. **Start with
desktop session** creates a login entry for this executable, so install it
first if you plan to move the extracted directory. Update downloads open the
fork's Actions builds. Automatic release checks are unavailable. Use one
front end per profile. Stop any foreground or systemd host before opening
the tray. For view-only use the restricted terminal command below.

## Pair and start from a terminal

Use the same desktop account for every step. An unlocked Secret Service
keyring on the session bus holds the private key. The identity file holds
only its public pairing bundle. Back up the keyring separately if necessary.

```sh
umask 077
dir="$HOME/.config/evoparseq-host"
mkdir -p "$dir"
./evoparseq-host init "$dir/host.id"
```

Add the printed public key to **Add host** on the client. Verify both public
keys through a trusted channel. Copy the client's complete public key and
replace the quoted example below. Run `init` only once. Use `key` instead
of `init` to print the existing public key again after verifying access to its keyring entry.

```sh
./evoparseq-host pair "$dir/host.id" "$dir/host-settings.json" 'epq1:CLIENT_PUBLIC_KEY'
./evoparseq-host serve "$dir/host-settings.json"
```

Connect from the client. In full control mode, trusted clients can operate
the desktop, use its clipboard, and hear the default output. To restrict this
session, use `serve "$dir/host-settings.json" --view-only --no-audio`.
View-only disables remote input, clipboard, controllers and display changes.
Stop with Ctrl+C. Use `--diagnostics` only for troubleshooting. Session
status shows signaling and whether a client is connected.

The host accepts a single session at a time. The allowlist accepts up to
six distinct client keys as separate arguments to `pair`. To revoke access,
stop the host, run `pair` with the remaining keys and a **new** settings
filename, replace the old settings file, then restart. Leave hosting stopped
if no clients are permitted. Keep the directory private. Existing files are
never overwritten by `init`, `pair`, `capture` or `receive`. For diagnostic
reception, `receive <client-settings.json> <new-recording>` writes the remote
encoded video until Ctrl+C. It uses a paired local identity and the remote
host's public key in the client settings.

LAN, VPN and Internet sessions use the existing authenticated signaling,
direct ICE and client-provided TURN paths. Ordinary use does not require
manual forwarding. Availability outside the LAN depends on the network,
signaling relays and client route configuration. A router mapping is
permitted only if the host owner creates an `allow-port-mapping` file beside
the settings and the client requests it. Leave it absent by default.
Tailcat requires the matching verified `libtailcat.so` beside the binary.
The Ubuntu packaging workflow builds that library. Local builds omit it.

## Optional installation and startup

The foreground command works without an init system. After pairing, stop any
foreground host and choose **one** method in the extracted directory.

| Command | Effect |
| --- | --- |
| `./install.sh` | Install the binary in `~/.local/bin` for manual use. |
| `./install.sh --autostart` | Also register an XDG desktop login entry. Sign out and back in to start. |
| `./install.sh --systemd` | Also enable the systemd user unit for graphical sessions. Start now with `systemctl --user start evoparseq-host`. |

The optional installer uses GNU coreutils. Both autostart methods use
`~/.config/evoparseq-host/host-settings.json` with full control and audio
enabled. Use the foreground command for restricted sessions, or customize
the start command before enabling autostart. The systemd user manager must
inherit the graphical session environment. On desktops without this
integration, use the XDG entry. Avoid starting two copies.

To update, stop the host and rerun the installer from the new package.
To disable automatic startup, remove the EvoParseq Host login entry or run
`systemctl --user disable --now evoparseq-host` as appropriate. To uninstall,
remove the binaries and any application entry under
`~/.local/share/applications/evoparseq-host.desktop`, the optional Tailcat library if installed only
for this host, and the corresponding entry under `$XDG_CONFIG_HOME`
(default `~/.config`) in `autostart` or `systemd/user`. This leaves the
identity and client allowlist intact. Delete those and their corresponding
Secret Service entries only if you intend to retire the identity.

## Platform requirements and limits

| Area | Linux behavior |
| --- | --- |
| Wayland | Uses the XDG RemoteDesktop and ScreenCast portals with PipeWire. Requires a compatible desktop portal backend and monitor DMA-BUF export. VA-API requests linear or implicit layouts. NVIDIA also negotiates per-format modifiers reported by EGL for ordinary textures. Shared memory, transformed and cropped streams are rejected. Input uses the granted portal session. |
| Xorg | Requires DRI3 1.2 pixmap export, a 24- or 30-bit root, XTEST for control, XFixes for cursor shape, and RandR 1.5 for monitor selection. Reconnect after hotplug. XWayland cannot capture the whole desktop. |
| GPU | Requires access to a DRM render node and a matching hardware driver. The client can select a specific host adapter. A GPU must support importing the captured buffer as well as the selected encoder profile. |
| VA-API | H.264 High or HEVC Main/Main10 with CBR, driver-generated headers and hardware video processing. HEVC dimensions must be multiples of eight. Intel and AMD support depends on the installed driver and firmware. |
| Intel AV1 | Requires oneVPL 2.8+ headers, the dispatcher and an Intel GPU runtime supporting hardware AV1 on the selected VA display. The host writes directly to the encoder’s NV12 or P010 input through VA video processing. |
| NVIDIA | Requires NVENC-enabled build, compatible `libnvidia-encode.so.1`, GBM, EGL DMA-BUF import and OpenGL. Supports requests for H.264, HEVC, AV1, ten-bit SDR, HEVC 4:4:4 and the experimental EvoHEVC profile subject to hardware and receiver limits. |
| Displays | The shared protocol can group up to three outputs. Xorg uses existing physical monitors. Wayland virtual outputs require portal support and may need a separate approval per output. Encoded dimensions scale the image. The host does not change physical monitor modes. |
| Audio | PulseAudio or PipeWire's Pulse server supplies the default output monitor at 48 kHz stereo. PCM works without an AAC library. The CI packages include AAC-LC. Native source builds can use the system `libvo-aacenc.so.0` or the optional pinned codec below. |
| Input | Keyboard, absolute and relative pointer, buttons and wheel. Virtual controllers and rumble use user access to `/dev/uinput`. That access can create other input devices, so keep it limited to trusted accounts. Do not run the host as root. |
| Clipboard | Text exchange needs GNU `timeout` and `xclip` on Xorg or `wl-copy` and `wl-paste` on a compatible Wayland compositor. The initial selection is excluded. |
| Decoding | The receiving Linux desktop client uses its existing Vulkan Video decoder. A host sending its desktop needs an encoder. The client must support the selected profile. |

On Xorg, list monitors with `xrandr --listactivemonitors`. Set
`EVOPARSEQ_X11_MONITOR=DP-1` to choose one physical monitor by its RandR
monitor name. A virtual or grouped request needs a local assignment such as
`EVOPARSEQ_X11_VIRTUAL_OUTPUTS=VIRTUAL1,VIRTUAL2`. Only list existing
monitors you intend to share. The host rejects a missing name or slot instead
of capturing the primary monitor. These variables do not create new outputs.

`EVOPARSEQ_CAPTURE=auto` prefers Wayland in mixed sessions. Use `x11` for
native Xorg, `portal` to require RemoteDesktop, or `screencast` for a
ScreenCast-only portal with input disabled. Set
`EVOPARSEQ_RESTORE_PROFILE=home` only if you want the portal to remember
sharing consent when supported. The profile selects protected restore
tokens by role, source type and output slot. Use a separate profile for
each local setup. The compositor still decides whether to prompt or revoke
access. Omit this variable for fresh consent requests.

This is a signed-in user-session host. It has no pre-login control, secure
desktop access, Xorg virtual display driver, or HDR
output. A ten-bit buffer alone cannot establish the required HDR transfer
function. AV1 on AMD and software video fallback are unavailable. Actual
driver interoperability and performance require measurements on hardware.

The application does not map raw desktop pixels into CPU memory. On Xorg
the server copies the selected root region into a DRI3-exportable pixmap.
PipeWire supplies the original DMA-BUF on Wayland. VA video processing
converts and scales into NV12 or P010. The NVIDIA path blits rotating
compositor buffers into a fixed registered OpenGL texture for NVENC. These
GPU operations cost memory bandwidth and synchronization. Only the
compressed output and small cursor metadata/images are read by the host.
Driver and compositor internal copies have not been measured.

## Build from source on a different distribution

Use Rust 1.98 or newer, Cargo, a GNU C++17 compiler, binutils, Linux UAPI
headers, pkg-config, tar and gzip. Install development packages for the
following pkg-config modules. The build uses these interfaces without
checking the distribution name.

```text
libsecret-1 gio-unix-2.0 libpipewire-0.3 libdrm libva-drm gbm epoxy
xcb xcb-dri3 xcb-xtest xcb-randr xcb-xfixes libpulse
```

For example, Debian 13 or Ubuntu 24.04 with the relevant repositories enabled
can use the following development packages.

```sh
sudo apt install build-essential pkg-config libsecret-1-dev libglib2.0-dev \
  libpipewire-0.3-dev libdrm-dev libva-dev libgbm-dev libepoxy-dev libxcb1-dev \
  libxcb-dri3-dev libxcb-xtest0-dev libxcb-randr0-dev libxcb-xfixes0-dev libpulse-dev
sudo apt install libvo-aacenc-dev libffmpeg-nvenc-dev libvpl-dev libgtk-3-dev
```

The second command supplies optional AAC support, NVENC and oneVPL headers, and GTK 3 for the tray.
The video path does not invoke or link FFmpeg. On other distributions use
`vo-aacenc` and NVIDIA Video Codec SDK 12+ headers in the compiler's include
path as `nvEncodeAPI.h` or `ffnvcodec/nvEncodeAPI.h`. For Fedora and Arch,
the package lists are in `.github/workflows/linux-host.yml`. Rebuild with a
fresh target directory after installing optional headers.

CI builds the optional VisualOn AAC-LC encoder from a pinned source archive
and includes its license and notice. To reproduce this on a distribution
without a system AAC package, run these commands in the source root before
building. The helper needs curl and sha256sum. It uses a private directory
and never installs system files.

```sh
export EVOPARSEQ_AAC_PREFIX="$(mktemp -d)/aac"
./host/linux/build-aac.sh "$EVOPARSEQ_AAC_PREFIX"
```

Run the following from the source root. The script explicitly selects the
native Rust host triple, overriding the repository's Windows default.

```sh
./host/linux/build.sh
tar xzf "dist/EvoParseq-Host-$(rustc -vV | awk '/^host:/ {print $2}').tar.gz"
```

The extracted directory contains the executable, installation and capture
scripts, user unit, notices and this guide. The Linux host CI matrix covers
builds and software tests. A release validation still needs live tests of
pairing, prompt denial and revocation, capture, decoded image quality,
keyboard release on disconnect, controller feedback, audio, clipboard,
multi-display transitions, and reconnection over LAN and relayed networks.
