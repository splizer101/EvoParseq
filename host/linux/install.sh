#!/bin/sh
# Per-user installation from an extracted package. No changes to system policy.
set -eu
umask 077
cd "$(dirname "$0")"
case "${1:-}" in
    ""|--systemd|--autostart|--virtual) ;;
    *) echo "Usage: ./install.sh [--systemd|--autostart|--virtual]" >&2; exit 1 ;;
esac
test "$#" -le 1
if [ "$(id -u)" = 0 ]; then
    echo "Install as the desktop user." >&2
    exit 1
fi
bin=$HOME/.local/bin
settings=$HOME/.config/evoparseq-host
config=${XDG_CONFIG_HOME:-$HOME/.config}
unit=$config/systemd/user/evoparseq-host.service
entry=$config/autostart/evoparseq-host.desktop
./evoparseq-host --version
mkdir -p "$bin" "$settings"
# Replace the executable atomically, even if the old one is still running.
tmp=$(mktemp -d "$bin/.epq.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
install -m 755 evoparseq-host "$tmp/evoparseq-host"
install -m 755 evoparseq-virtual-desktop "$tmp/evoparseq-virtual-desktop"
mv -f "$tmp/evoparseq-virtual-desktop" "$bin/"
if [ -x evoparseq-host-tray ]; then
    install -m 755 evoparseq-host-tray "$tmp/evoparseq-host-tray"
    mv -f "$tmp/evoparseq-host-tray" "$bin/"
    case "$bin" in
        *[!A-Za-z0-9_./\ -]*) echo "Run the tray directly with this home path." >&2 ;;
        *)
            cat >"$tmp/tray.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=EvoParseq Host
Exec="$bin/evoparseq-host-tray"
Icon=computer
Categories=Network;RemoteAccess;
Terminal=false
EOF
            install -Dm644 "$tmp/tray.desktop" "${XDG_DATA_HOME:-$HOME/.local/share}/applications/evoparseq-host.desktop"
            ;;
    esac
fi
if [ -f libtailcat.so ]; then
    install -m 755 libtailcat.so "$tmp/libtailcat.so"
    mv -f "$tmp/libtailcat.so" "$bin/"
fi
mv -f "$tmp/evoparseq-host" "$bin/"
case "${1:-}" in
    --virtual)
        install -Dm644 evoparseq-virtual.service "$config/systemd/user/evoparseq-virtual.service"
        systemctl --user daemon-reload
        echo "Installed virtual user unit. Pair the separate host before enabling it."
        ;;
    --systemd)
        if [ -e "$entry" ]; then
            echo "Disable the XDG autostart entry first." >&2
            exit 1
        fi
        install -Dm644 evoparseq-host.service "$unit"
        systemctl --user daemon-reload
        systemctl --user enable evoparseq-host.service
        ;;
    --autostart)
        if [ -e "$unit" ] && systemctl --user is-enabled --quiet evoparseq-host.service; then
            echo "Disable the systemd unit first." >&2
            exit 1
        fi
        # Desktop Entry Exec uses its own quoting rules. No shell processes these paths.
        case "$HOME" in
            /*) ;;
            *) echo "Expected an absolute home directory." >&2; exit 1 ;;
        esac
        case "$HOME" in
            *[!A-Za-z0-9_./\ -]*) echo "Use the foreground command with this home path." >&2; exit 1 ;;
        esac
        cat >"$tmp/host.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=EvoParseq Host
Exec="$bin/evoparseq-host" serve "$settings/host-settings.json"
Terminal=false
EOF
        install -Dm600 "$tmp/host.desktop" "$entry"
        ;;
esac
printf 'Installed %s\n' "$bin/evoparseq-host"
