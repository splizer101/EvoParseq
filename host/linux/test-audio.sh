#!/bin/sh
# Run only on a disposable CI worker. No real sound devices or credentials.
set -eu
test "${GITHUB_ACTIONS:-}" = true
umask 077
work=$(mktemp -d)
cleanup() {
    if [ -n "${player:-}" ]; then kill "$player" 2>/dev/null || true; fi
    if [ -n "${server:-}" ]; then kill "$server" 2>/dev/null || true; fi
    wait || true
    rm -rf "$work"
}
trap cleanup EXIT
# The mounted CI home is owned by a different UID. PulseAudio requires
# a per-user home. Keep Cargo's existing cache and toolchain locations.
export CARGO_HOME="${CARGO_HOME:-$HOME/.cargo}" RUSTUP_HOME="${RUSTUP_HOME:-$HOME/.rustup}"
export HOME="$work" XDG_CONFIG_HOME="$work/config" XDG_RUNTIME_DIR="$work/run"
mkdir "$XDG_CONFIG_HOME" "$XDG_RUNTIME_DIR"
export PULSE_RUNTIME_PATH="$XDG_RUNTIME_DIR" PULSE_COOKIE="$work/cookie"
pulseaudio --daemonize=no --exit-idle-time=-1 --use-pid-file=no -n \
    --load="module-native-protocol-unix socket=$work/native" \
    --load="module-null-sink sink_name=epq_ci rate=48000 channels=2" &
server=$!
export PULSE_SERVER="unix:$work/native"
for _ in $(seq 1 50); do
    if pactl get-default-sink 2>/dev/null | grep -qx epq_ci; then break; fi
    sleep 0.1
done
test "$(pactl get-default-sink)" = epq_ci
pacat --playback --device=epq_ci --rate=48000 --channels=2 --format=s16le </dev/zero &
player=$!
EVOPARSEQ_ISOLATED_AUDIO=1 cargo test --locked --lib --features devices,nvenc,native-encoders \
    isolated_audio_monitor -- --ignored --test-threads=1
