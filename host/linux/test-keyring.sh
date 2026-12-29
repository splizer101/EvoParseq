#!/bin/sh
# Run under a disposable dbus-run-session, never on the user's session bus.
set -eu
test "${GITHUB_ACTIONS:-}" = true
umask 077
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export HOME="$work" XDG_RUNTIME_DIR="$work/run" XDG_DATA_HOME="$work/data" XDG_CONFIG_HOME="$work/config"
mkdir "$XDG_RUNTIME_DIR" "$XDG_DATA_HOME" "$XDG_CONFIG_HOME"
printf '%s' disposable | gnome-keyring-daemon --unlock --components=secrets
gnome-keyring-daemon --start --components=secrets >/dev/null
host=$("$1" init "$work/host.id")
client=$("$1" init "$work/client.id")
test "$("$1" key "$work/host.id")" = "$host"
test "$host" != "$client"
"$1" pair "$work/host.id" "$work/settings.json" "$client"
test "$(stat -c %a "$work/settings.json")" = 600
test "$(cat "$work/host.id")" = "$host"
if "$1" pair "$work/host.id" "$work/self" "$host"; then exit 1; fi
test ! -e "$work/self"
