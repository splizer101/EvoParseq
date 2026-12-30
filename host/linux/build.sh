#!/bin/sh
# Native Linux builds use the current system's ABI and pkg-config search paths.
set -eu
cd "$(dirname "$0")/../.."
target=$(rustc -vV | awk '/^host:/ {print $2}')
case "$target" in
    *-linux-musl*)
        # Upstream Rust defaults to a static C runtime on musl. Driver dispatch
        # and the native desktop libraries need dynamic linking.
        export RUSTFLAGS="${RUSTFLAGS:-} -C target-feature=-crt-static"
        ;;
    *-linux-*) ;;
    *) echo "A native Linux Rust toolchain is required." >&2; exit 1 ;;
esac
pkg-config --print-errors --exists libsecret-1 gio-unix-2.0 libpipewire-0.3 \
    libdrm libva-drm gbm epoxy xcb xcb-dri3 xcb-xtest xcb-randr xcb-xfixes libpulse
cargo build --release --locked --target "$target" --manifest-path host/Cargo.toml --bins
name=EvoParseq-Host-$target
mkdir -p dist
work=$(mktemp -d "dist/.host.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
stage="$work/$name"
mkdir "$stage"
cp "${CARGO_TARGET_DIR:-host/target}/$target/release/evoparseq-host" "$stage/"
if pkg-config --exists gtk+-3.0; then
    cp "${CARGO_TARGET_DIR:-host/target}/$target/release/evoparseq-host-tray" "$stage/"
    "$stage/evoparseq-host-tray" --version
fi
cp host/linux/evoparseq-virtual.service host/linux/evoparseq-virtual-desktop \
    host/linux/README.md host/linux/evoparseq-host.service host/linux/install.sh host/linux/test-capture.sh \
    LICENSE GPU-EXCEPTION.md THIRD-PARTY.txt host/THIRD_PARTY_NOTICES.md "$stage/"
if [ -n "${EVOPARSEQ_AAC_PREFIX:-}" ]; then
    cp "$EVOPARSEQ_AAC_PREFIX/vo-aacenc-LICENSE.txt" "$EVOPARSEQ_AAC_PREFIX/vo-aacenc-NOTICE.txt" "$stage/"
fi
if [ "${GITHUB_ACTIONS:-}" = true ] && [ -s libtailcat.so ]; then
    cp libtailcat.so "$stage/"
fi
"$stage/evoparseq-host" --version
tar -C "$work" -czf "$work/$name.tar.gz" "$name"
mv "$work/$name.tar.gz" dist/
printf 'Built %s\n' "$PWD/dist/$name.tar.gz"
