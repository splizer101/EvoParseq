#!/bin/sh
# Local smoke test, using the real capture and encoder adapters. Do not store recordings.
set -eu
cd "$(dirname "$0")"
umask 077
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
./evoparseq-host doctor
if [ "$#" = 0 ]; then set -- h264; fi
for codec do
    case "$codec" in
        h264|hevc|av1|evohevc|hevc-10|av1-10|hevc-444|hevc-444-10|hevc-hdr|hevc-444-hdr|av1-hdr) ;;
        *) echo "Unknown codec" >&2; exit 1 ;;
    esac
    printf 'Move a window in the shared display during %s capture.\n' "$codec"
    ./evoparseq-host capture "$work/frames" 30 "$codec" 1280 720 60 8000000
    test -s "$work/frames"
    rm "$work/frames"
done
