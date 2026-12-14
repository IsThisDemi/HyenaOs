#!/usr/bin/env bash
# apk-fetch.sh DEST PKG… — unpacks Alpine aarch64 packages (same release as the
# system disk) into DEST on the host: how the system disk gets the few tools
# the base image lacks (e2fsprogs for the installer).  No install scripts run,
# dependencies are listed by the caller.
set -euo pipefail
cd "$(dirname "$0")/.."
REL=v3.22
DEST=$1; shift
CACHE=prebuilt/alpine/apk-cache
mkdir -p "$CACHE" "$DEST"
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
for p in "$@"; do
  repo=main; v=$(version "$p" main)
  [ -z "$v" ] && { repo=community; v=$(version "$p" community); }
  [ -z "$v" ] && { echo "apk-fetch: missing package $p" >&2; exit 1; }
  apk="$CACHE/$p-$v.apk"
  [ -f "$apk" ] || curl -fsSL -o "$apk" "https://dl-cdn.alpinelinux.org/alpine/$REL/$repo/aarch64/$p-$v.apk"
  tar xzf "$apk" -C "$DEST" --exclude='.PKGINFO' --exclude='.SIGN.*' --exclude='.pre-*' --exclude='.post-*' 2>/dev/null || true
  echo "  $p $v"
done
