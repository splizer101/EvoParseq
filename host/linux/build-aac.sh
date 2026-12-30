#!/bin/sh
# Optional pinned codec for distributions without libvo-aacenc development packages.
# Do not install to system directories. Supply a new, private build prefix.
set -eu
case "${1:-}" in /*) ;; *) echo "Expected an absolute build directory." >&2; exit 1 ;; esac
mkdir "$1"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
curl --proto '=https' --proto-redir '=https' --retry 3 -fsSL \
    https://deb.debian.org/debian/pool/main/v/vo-aacenc/vo-aacenc_0.1.3.orig.tar.gz -o codec.tar.gz
echo "e51a7477a359f18df7c4f82d195dab4e14e7414cbd48cf79cc195fc446850f36  codec.tar.gz" | sha256sum -c -
tar -xzf codec.tar.gz
cd vo-aacenc-0.1.3
CFLAGS="-O2 -fPIC -std=gnu11" ./configure --prefix="$1" --disable-shared --enable-static
make -j2
make install
cp COPYING "$1/vo-aacenc-LICENSE.txt"
cp NOTICE "$1/vo-aacenc-NOTICE.txt"
