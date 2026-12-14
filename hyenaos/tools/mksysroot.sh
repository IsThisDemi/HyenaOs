#!/usr/bin/env bash
# mksysroot.sh — aarch64 Alpine sysroot for cross-compiling dynamically linked
# HyenaOS userland (e.g. the Wayland compositor) on the host with
# aarch64-linux-musl-gcc.  Headers and .so files come from the same Alpine
# release as the system disk, so binaries link against what runs on target.
#
#   tools/mksysroot.sh            → prebuilt/alpine/sysroot/{usr/include,usr/lib}
set -euo pipefail
cd "$(dirname "$0")/.."

REL=v3.22
OUT=prebuilt/alpine/sysroot
PKGS="wayland-dev wayland-libs-server wayland-libs-client wayland-libs-cursor wayland-libs-egl
      wayland-protocols libffi libffi-dev libxkbcommon libxkbcommon-dev
      libxcb libxcb-dev libxcb-static libxau libxau-dev libxdmcp libxdmcp-dev xorgproto"
CACHE=prebuilt/alpine/apk-cache
mkdir -p "$OUT" "$CACHE"

index() {   # repo → index file
  local f="$CACHE/APKINDEX-$1"
  if [ ! -f "$f" ]; then
    local t; t=$(mktemp -d)
    curl -fsSL "https://dl-cdn.alpinelinux.org/alpine/$REL/$1/aarch64/APKINDEX.tar.gz" | tar xz -C "$t" 2>/dev/null || true
    mv "$t/APKINDEX" "$f"; rm -rf "$t"
  fi
  echo "$f"
}
version() {   # package repo → version (empty if absent)
  awk -v P="$1" 'BEGIN{RS="";FS="\n"} {n="";v="";for(i=1;i<=NF;i++){if($i~/^P:/)n=substr($i,3);if($i~/^V:/)v=substr($i,3)} if(n==P){print v; exit}}' "$(index "$2")"
}
for p in $PKGS; do
  repo=main; v=$(version "$p" main)
  [ -z "$v" ] && { repo=community; v=$(version "$p" community); }
  [ -z "$v" ] && { echo "missing package: $p" >&2; exit 1; }
  apk="$CACHE/$p-$v.apk"
  [ -f "$apk" ] || curl -fsSL -o "$apk" "https://dl-cdn.alpinelinux.org/alpine/$REL/$repo/aarch64/$p-$v.apk"
  tar xzf "$apk" -C "$OUT" --exclude='.PKGINFO' --exclude='.SIGN.*' --exclude='.pre-*' --exclude='.post-*' 2>/dev/null || true
  echo "  $p $v"
done
echo "sysroot: $OUT"
