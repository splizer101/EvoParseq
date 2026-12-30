#!/bin/sh
# Use an isolated Xorg dummy server. No capture, screen access or real devices.
set -eu
test "${GITHUB_ACTIONS:-}" = true
umask 077
work=$(mktemp -d)
cleanup() {
    if [ -n "${server:-}" ]; then
        kill "$server" 2>/dev/null || true
        wait "$server" || true
    fi
    rm -rf "$work"
}
trap cleanup EXIT
export DISPLAY=:90 XAUTHORITY="$work/auth"
touch "$XAUTHORITY"
xauth add "$DISPLAY" . "$(mcookie)"
cat >"$work/dummy.conf" <<'CONFIG'
Section "ServerFlags"
    Option "AutoAddDevices" "false"
    Option "AutoAddGPU" "false"
EndSection
Section "Device"
    Identifier "Virtual"
    Driver "dummy"
    VideoRam 65536
EndSection
Section "Monitor"
    Identifier "Screen"
    HorizSync 10.0-150.0
    VertRefresh 25.0-120.0
    Modeline "1280x720" 74.25 1280 1390 1430 1650 720 725 730 750
    Modeline "1024x768" 65.0 1024 1048 1184 1344 768 771 777 806
EndSection
Section "Screen"
    Identifier "Test"
    Device "Virtual"
    Monitor "Screen"
    DefaultDepth 24
    SubSection "Display"
        Depth 24
        Modes "1280x720" "1024x768"
        Virtual 4096 2160
    EndSubSection
EndSection
CONFIG
/usr/lib/xorg/Xorg "$DISPLAY" -config "$work/dummy.conf" -logfile "$work/Xorg.log" \
    -noreset -nolisten tcp -auth "$XAUTHORITY" &
server=$!
for _ in $(seq 1 100); do
    if xdpyinfo >/dev/null 2>&1; then break; fi
    sleep 0.1
done
if ! xdpyinfo >/dev/null; then cat "$work/Xorg.log"; exit 1; fi
name=$(xrandr --query | awk '$2=="connected" {print $1; exit}')
test -n "$name"
xrandr --output "$name" --mode 1280x720 --fb 1280x720
xrandr --listactivemonitors
"$1" --dummy
