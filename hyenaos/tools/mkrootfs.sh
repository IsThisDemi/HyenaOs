#!/usr/bin/env bash
# mkrootfs.sh — builds the ARM64 system disk (build/rootfs.img, ext2).
#
# Layout (macOS-like, Unix underneath):
#   /System/Library/Desktop Pictures/   wallpapers (PNG)
#   /System/Library/Icons/              app icons (PNG, several sizes)
#   /System/Library/Symbols/            menu-bar symbols (PNG, white + alpha)
#   /System/Library/Fonts/              TTF fonts for userspace apps
#   /System/Library/Users/              user pictures
#   /bin, /etc, /lib, /usr, /home/hyena Unix side: an Alpine Linux userland
#                                       (minirootfs: musl, busybox, apk)
#
# Requires e2fsprogs (brew install e2fsprogs) and Pillow/numpy for the assets.
set -euo pipefail
cd "$(dirname "$0")/.."

MKE2FS=${MKE2FS:-$(command -v mke2fs 2>/dev/null || echo /opt/homebrew/opt/e2fsprogs/sbin/mke2fs)}
OUT=build/rootfs.img
STAGE=build/rootfs
SIZE_MB=${ROOTFS_MB:-2048}
MINIROOTFS=prebuilt/alpine/minirootfs.tar.gz

[ -d build/assets ] || python3 tools/gen_assets.py build/assets >/dev/null

rm -rf "$STAGE"
mkdir -p "$STAGE"
# Base system: Alpine Linux minirootfs (dynamically linked against musl).
ALPINE=0
if [ -f "$MINIROOTFS" ]; then tar xzf "$MINIROOTFS" -C "$STAGE"; ALPINE=1; fi
mkdir -p "$STAGE"/{bin,etc,tmp,home/hyena/{Desktop,Documents,Downloads,Pictures}}
mkdir -p "$STAGE/System/Library/"{"Desktop Pictures",Icons,Symbols,Fonts,Users}

cp build/assets/wallpapers/*.png "$STAGE/System/Library/Desktop Pictures/"
cp build/assets/icons/*.png      "$STAGE/System/Library/Icons/"
cp build/assets/symbols/*.png    "$STAGE/System/Library/Symbols/"
cp build/assets/avatar.png       "$STAGE/System/Library/Users/hyena.png"
cp assets/fonts/*.ttf assets/fonts/*.txt "$STAGE/System/Library/Fonts/"

# ARM64 userland available so far (static musl binaries).
for b in armtest armhttps armwm armbrowser threadtest evtest cowfork shmtest futextest mprottest seccomptest nstest sysvshmtest mapprivtest binfmttest randtest inotifytest mmthreadtest; do
  [ -f "test/$b" ] && cp "test/$b" "$STAGE/bin/$b"
done
# Alpine Linux busybox, static build (GPLv2): kept as /bin/busybox.static so a
# shell is available even without the dynamic loader.  Without the
# minirootfs it becomes /bin/busybox with one symlink per applet.
mkdir -p "$STAGE/usr/bin" "$STAGE/sbin" "$STAGE/root" "$STAGE/var/log"
if [ -f prebuilt/alpine/busybox ]; then
  cp prebuilt/alpine/busybox "$STAGE/bin/busybox.static"; chmod 755 "$STAGE/bin/busybox.static"
  if [ "$ALPINE" = 0 ]; then
    cp prebuilt/alpine/busybox "$STAGE/bin/busybox"
    for a in $("$STAGE/bin/busybox.static" --list 2>/dev/null || echo sh ls cat cp mv rm mkdir); do
      ln -sf /bin/busybox "$STAGE/bin/$a"
    done
  fi
fi
# Wayland compositor bridge + XKB keymaps (generated on HyenaOS by xkbcli).
if [ -f userland/hyena-wl/hyena-wl ]; then
  mkdir -p "$STAGE/usr/bin" "$STAGE/usr/share/hyena-wl/xkb"
  cp userland/hyena-wl/hyena-wl "$STAGE/usr/bin/hyena-wl"
  cp assets/xkb/*.xkb "$STAGE/usr/share/hyena-wl/xkb/"
fi
# Desktop integration for Linux apps: system fonts, foot and GTK defaults
# that match HyenaOS (fonts, colours, macOS-style window buttons on the left).
H="$STAGE/home/hyena/.config"
mkdir -p "$H/fontconfig" "$H/foot" "$H/gtk-3.0"
cat > "$H/fontconfig/fonts.conf" <<'XML'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "fonts.dtd">
<fontconfig>
  <dir>/System/Library/Fonts</dir>
  <alias><family>sans-serif</family><prefer><family>Inter</family></prefer></alias>
  <alias><family>monospace</family><prefer><family>JetBrains Mono</family></prefer></alias>
</fontconfig>
XML
cat > "$H/foot/foot.ini" <<'INI'
[main]
font=JetBrains Mono:size=10.5
pad=10x8
[colors]
background=1e1e21
foreground=e6e6ea
INI
# GTK: the HyenaOS theme (Adwaita + macOS-style window controls) for every
# user, so apps drawing their own title bar (Firefox, header bars) match.
mkdir -p "$STAGE/usr/share/themes" "$STAGE/etc/gtk-3.0" "$STAGE/etc/gtk-4.0" "$H/gtk-4.0" \
         "$STAGE/root/.config/gtk-4.0" "$STAGE/etc/skel/.config/gtk-4.0"
cp -R assets/gtk/HyenaOS "$STAGE/usr/share/themes/"
cp assets/gtk/settings.ini "$STAGE/etc/gtk-3.0/settings.ini"
cp assets/gtk/settings.ini "$STAGE/etc/gtk-4.0/settings.ini"
mkdir -p "$STAGE/usr/share/glib-2.0/schemas"
cp assets/gsettings/90_hyenaos.gschema.override "$STAGE/usr/share/glib-2.0/schemas/"
cp assets/gtk/settings.ini "$H/gtk-3.0/settings.ini"
for d in "$H" "$STAGE/root/.config" "$STAGE/etc/skel/.config"; do cp assets/gtk/gtk-4.0/gtk.css "$d/gtk-4.0/gtk.css"; done
# ALSA: a null default device until there is sound hardware support.
cp assets/alsa/asound.conf "$STAGE/etc/asound.conf"
# binfmt_misc: Windows programs open through Wine (once "apk add wine").
mkdir -p "$STAGE/etc/binfmt.d"
cp assets/binfmt/wine.conf "$STAGE/etc/binfmt.d/wine.conf"
# Firefox integration (in place before "apk add firefox"): defaults, and an
# AutoConfig stylesheet giving its own window buttons the HyenaOS look.
mkdir -p "$STAGE/usr/lib/firefox/defaults/pref" "$STAGE/usr/lib/firefox/browser/defaults/preferences"
cp assets/firefox/hyenaos.js "$STAGE/usr/lib/firefox/browser/defaults/preferences/hyenaos.js"
cp assets/firefox/autoconfig.js "$STAGE/usr/lib/firefox/defaults/pref/autoconfig.js"
cp assets/firefox/mozilla.cfg "$STAGE/usr/lib/firefox/mozilla.cfg"
# On-target test scripts.
mkdir -p "$STAGE/usr/share/hyena-tests"
cp tests/*.sh tests/*.py "$STAGE/usr/share/hyena-tests/" 2>/dev/null; chmod 755 "$STAGE"/usr/share/hyena-tests/* 2>/dev/null
# DOOM (doomgeneric, GPLv2) + the shareware IWAD.
[ -f test/armdoom ] && cp test/armdoom "$STAGE/bin/doom"
[ -f test/doom1.wad ] && cp test/doom1.wad "$STAGE/doom1.wad"
# Desktop entries of the programs built with the system (Launchpad, Dock, Spotlight)
mkdir -p "$STAGE/usr/share/applications"
cp assets/applications/*.desktop "$STAGE/usr/share/applications/"
mkdir -p "$STAGE/etc/xdg"
cp assets/applications/mimeapps.list "$STAGE/etc/xdg/mimeapps.list"
# hyena-deb: deepin 25 (Debian-format, glibc) packages next to Alpine's.
install -m 0755 userland/hyena-deb/hyena-deb "$STAGE/usr/bin/hyena-deb"
# System Settings, App Store and their administration service (Python, GTK 4 +
# libadwaita: apk add python3 py3-gobject3 libadwaita).
install -m 0755 userland/hyena-settings/hyena-settings "$STAGE/usr/bin/hyena-settings"
install -m 0755 userland/hyena-store/hyena-store "$STAGE/usr/bin/hyena-store"
install -m 0755 userland/hyena-admind/hyena-admind "$STAGE/usr/bin/hyena-admind"
install -m 0755 userland/hyena-logind/hyena-logind "$STAGE/usr/bin/hyena-logind"
# The installer (kernel/wm/installer.c runs it): copies the system image to a
# disk, then checks and grows its file system with e2fsprogs.
mkdir -p "$STAGE/usr/libexec"
install -m 0755 build/hyena-install "$STAGE/usr/libexec/hyena-install"
if [ "$ALPINE" = 1 ]; then
  tools/apk-fetch.sh "$STAGE" e2fsprogs e2fsprogs-extra e2fsprogs-libs libcom_err libblkid libuuid libeconf >/dev/null
fi
mkdir -p "$STAGE/usr/lib/hyenaos" "$STAGE/usr/share/dbus-1/system.d"
install -m 0755 userland/hyena-logind/system-bus "$STAGE/usr/lib/hyenaos/system-bus"
install -m 0644 assets/dbus/org.freedesktop.login1.conf "$STAGE/usr/share/dbus-1/system.d/org.freedesktop.login1.conf"
mkdir -p "$STAGE/usr/share/dbus-1/system-services"
install -m 0644 assets/dbus/org.freedesktop.login1.service assets/dbus/org.freedesktop.timedate1.service "$STAGE/usr/share/dbus-1/system-services/"
mkdir -p "$STAGE/usr/lib/hyenaos/python"
install -m 0644 userland/hyenaos-python/hyenaos_common.py "$STAGE/usr/lib/hyenaos/python/hyenaos_common.py"
# HYENA_DEEPIN=1: preinstall deepin's apps (file manager, editor, viewers…).
# Needs a case-sensitive build volume; ~700 MB download, ~2 GB installed.
if [ "${HYENA_DEEPIN:-0}" = 1 ]; then
  python3 userland/hyena-deb/hyena-deb --root "$STAGE" update
  python3 userland/hyena-deb/hyena-deb --root "$STAGE" --cache build/deb-cache install -y libc-bin \
    dde-qt6integration deepin-icon-theme qt6-wayland dde-file-manager deepin-editor deepin-image-viewer \
    deepin-calculator deepin-system-monitor deepin-terminal deepin-compressor deepin-music deepin-movie \
    deepin-reader deepin-draw deepin-album
fi
# The browser looks for its font here.
mkdir -p "$STAGE/fonts" && cp assets/DejaVuSans.ttf "$STAGE/fonts/DejaVuSans.ttf"

if [ "$ALPINE" = 1 ]; then
  # keep Alpine's system accounts, add the desktop user
  printf 'hyena:x:1000:1000:Hyena:/home/hyena:/bin/sh\n' >> "$STAGE/etc/passwd"
  printf 'hyena:x:1000:\n' >> "$STAGE/etc/group"
  sed -i '' 's/^wheel:x:10:root$/wheel:x:10:root,hyena/' "$STAGE/etc/group"
  # The desktop user's password (HYENA_PASSWORD, default "hyena"): asked by
  # doas for administration, as macOS asks for an administrator's password.
  HASH=$(openssl passwd -6 "${HYENA_PASSWORD:-hyena}")
  printf 'hyena:%s:20000:0:::::\n' "$HASH" >> "$STAGE/etc/shadow"
  # doas: members of wheel may run commands as root after their password.
  for a in prebuilt/alpine/doas-*.apk; do [ -f "$a" ] && tar xzf "$a" -C "$STAGE" 2>/dev/null; done
  rm -f "$STAGE/.PKGINFO" "$STAGE"/.SIGN.* "$STAGE"/.pre-* "$STAGE"/.post-*
  printf 'permit persist :wheel\npermit nopass root\n' > "$STAGE/etc/doas.conf"
  chmod 0400 "$STAGE/etc/doas.conf"
  mkdir -p "$STAGE/run" "$STAGE/etc/skel"
else
  printf 'root:x:0:0:root:/root:/bin/sh\nhyena:x:1000:1000:Hyena:/home/hyena:/bin/sh\n' > "$STAGE/etc/passwd"
  printf 'root:x:0:\nwheel:x:10:hyena\nhyena:x:1000:\n' > "$STAGE/etc/group"
  printf 'export PATH=/bin:/usr/bin:/sbin:/usr/sbin\nfor f in /etc/profile.d/*.sh; do [ -r "$f" ] && . "$f"; done\n' > "$STAGE/etc/profile"
fi
printf 'hyena\n' > "$STAGE/etc/hostname"
printf '127.0.0.1\tlocalhost hyena\n::1\t\tlocalhost\n' > "$STAGE/etc/hosts"
mkdir -p "$STAGE/etc/profile.d"
cat > "$STAGE/etc/profile.d/hyena.sh" <<'PROFILE'
export PAGER=less
alias ll='ls -la'
alias la='ls -A'
PROFILE
printf '\n  Welcome to HyenaOS 0.9 \342\200\224 an operating system written from scratch.\n  The userland is Alpine Linux (musl, busybox, apk), running unmodified on the\n  HyenaOS kernel.  Try: uname -a, cat /etc/alpine-release, ps, top, ldd /bin/busybox\n\n' > "$STAGE/etc/motd"
printf 'Welcome to HyenaOS.\n' > "$STAGE/home/hyena/Documents/Welcome.txt"
printf 'This file lives on a real ext2 filesystem.\n' > "$STAGE/readme.txt"
chmod 1777 "$STAGE/tmp"

rm -f "$OUT"
"$MKE2FS" -F -q -t ext2 -b 4096 -r 1 -d "$STAGE" "$OUT" "${SIZE_MB}M"

# mke2fs -d keeps the host's uid/gid: make everything root:root, and the user's
# home hyena:hyena (1000:1000), like a freshly installed system.
DEBUGFS=${DEBUGFS:-$(dirname "$MKE2FS")/debugfs}
CMDS=build/rootfs.debugfs
: > "$CMDS"
(cd "$STAGE" && find . -mindepth 1) | sed 's|^\.||' | while read -r p; do
  case "$p" in /home/hyena*) u=1000 ;; *) u=0 ;; esac
  printf 'sif "%s" uid %s\nsif "%s" gid %s\n' "$p" "$u" "$p" "$u" >> "$CMDS"
done
# Modes a tar or cp on the host cannot give: sticky /tmp, setuid doas,
# a private /root and shadow file.
cat >> "$CMDS" <<'MODES'
sif /tmp mode 041777
sif /root mode 040700
sif /etc/shadow mode 0100640
sif /usr/bin/doas mode 0104755
MODES
"$DEBUGFS" -w -f "$CMDS" "$OUT" >/dev/null 2>&1 || echo "warning: debugfs ownership pass failed"
echo "rootfs: $OUT (${SIZE_MB} MB)"
