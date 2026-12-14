#!/usr/bin/env bash
# build-wayland.sh — host wayland-scanner + static libwayland-server for the
# HyenaOS compositor (userland/hyena-wl), from the official Wayland release.
#
#   vendor/wl-host/wayland-scanner        host tool (macOS, libexpat)
#   vendor/wl-arm64/libwayland-server.a   aarch64 musl, static
#   vendor/wl-arm64/proto/*.{c,h}         generated protocol code
set -euo pipefail
cd "$(dirname "$0")/.."

VER=1.23.1
SRC=vendor/wayland-$VER
OUT=vendor/wl-arm64
SYSROOT=prebuilt/alpine/sysroot
CC=${ARM64_UCC:-aarch64-linux-musl-gcc}
PROTO=$SYSROOT/usr/share/wayland-protocols

[ -d "$SYSROOT/usr/include" ] || tools/mksysroot.sh >/dev/null
if [ ! -d "$SRC" ]; then
  curl -fsSL -o "vendor/wayland-$VER.tar.xz" \
    "https://gitlab.freedesktop.org/wayland/wayland/-/releases/$VER/downloads/wayland-$VER.tar.xz"
  echo "864fb2a8399e2d0ec39d56e9d9b753c093775beadc6022ce81f441929a81e5ed  vendor/wayland-$VER.tar.xz" | shasum -a 256 -c - >/dev/null
  tar xJf "vendor/wayland-$VER.tar.xz" -C vendor
fi
sed -e "s/@WAYLAND_VERSION_MAJOR@/1/;s/@WAYLAND_VERSION_MINOR@/23/;s/@WAYLAND_VERSION_MICRO@/1/;s/@WAYLAND_VERSION@/$VER/" \
    "$SRC/src/wayland-version.h.in" > "$SRC/src/wayland-version.h"

# host scanner
mkdir -p vendor/wl-host
SCANNER=vendor/wl-host/wayland-scanner
[ -x "$SCANNER" ] || cc -O2 -w -DPACKAGE_VERSION="\"$VER\"" -I"$SRC/src" -o "$SCANNER" \
    "$SRC/src/scanner.c" "$SRC/src/wayland-util.c" -lexpat

# protocol code
mkdir -p "$OUT/proto" "$OUT/obj"
gen() {   # xml name
  "$SCANNER" server-header "$1" "$OUT/proto/$2-server-protocol.h"
  "$SCANNER" client-header "$1" "$OUT/proto/$2-client-protocol.h"
  "$SCANNER" private-code  "$1" "$OUT/proto/$2-protocol.c"
}
"$SCANNER" server-header "$SRC/protocol/wayland.xml" "$OUT/proto/wayland-server-protocol.h"
"$SCANNER" public-code   "$SRC/protocol/wayland.xml" "$OUT/proto/wayland-protocol.c"
gen "$PROTO/stable/xdg-shell/xdg-shell.xml" xdg-shell
gen "$PROTO/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" xdg-decoration-unstable-v1
gen userland/hyena-wl/protocol/server-decoration.xml server-decoration

cat > "$SRC/config.h" <<'H'
#define HAVE_ACCEPT4 1
#define HAVE_MKOSTEMP 1
#define HAVE_POSIX_FALLOCATE 1
#define HAVE_PRCTL 1
#define HAVE_MEMFD_CREATE 1
#define HAVE_MREMAP 1
#define HAVE_STRNDUP 1
#define HAVE_SYS_PRCTL_H 1
#define HAVE_XUCRED_CR_PID 0
#define HAVE_BROKEN_MSG_CMSG_CLOEXEC 0
H

CFLAGS="-O2 -fPIC -D_GNU_SOURCE -fvisibility=hidden -I$OUT/proto -I$SRC -I$SRC/src -I$SYSROOT/usr/include -include $SRC/config.h -w"
for f in event-loop connection wayland-os wayland-server wayland-shm wayland-util; do
  $CC $CFLAGS -c "$SRC/src/$f.c" -o "$OUT/obj/$f.o"
done
$CC $CFLAGS -c "$OUT/proto/wayland-protocol.c" -o "$OUT/obj/wayland-protocol.o"
rm -f "$OUT/libwayland-server.a"
aarch64-linux-musl-ar rcs "$OUT/libwayland-server.a" "$OUT"/obj/*.o 2>/dev/null || ar rcs "$OUT/libwayland-server.a" "$OUT"/obj/*.o
echo "built $OUT/libwayland-server.a"
