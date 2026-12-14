#!/usr/bin/env bash
# ui-tour.sh — scripted, fully headless walk through the HyenaOS desktop.
#
# Boots the ARM64 VM (tools/arm-vm.sh, HVF, no window), drives keyboard and
# mouse, and saves a fixed set of screenshots.  Used for the README gallery and
# as a visual regression check at every milestone.
#
#   tools/ui-tour.sh [outdir]      (default: ../docs/screenshots)
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${1:-../docs/screenshots}
mkdir -p "$OUT"
V=tools/arm-vm.sh
shot() { $V shot "$OUT/$1.png" >/dev/null; echo "  $1.png"; }
crop() {  # name x y w h
  python3 -I - "$OUT/$1.png" "$2" "$3" "$4" "$5" <<'EOF'
import sys
from PIL import Image
p, x, y, w, h = sys.argv[1], *map(int, sys.argv[2:])
Image.open(p).crop((x, y, x + w, y + h)).save(p, optimize=True)
EOF
}

$V stop >/dev/null 2>&1 || true
$V start >/dev/null
sleep 7
$V move 1500 560; sleep 0.5
shot lock-screen

$V type "hyena"; $V key ret; sleep 2.5
$V type "uname -a; ls /bin | head -8; ps"; $V key ret; sleep 1.5
$V move 1500 600; sleep 0.3
shot desktop

# Launchpad
$V key f4; sleep 0.8; shot launchpad; $V key esc; sleep 0.5

# Spotlight: app search and calculator
$V key meta_l-spc; sleep 0.4; $V type "te"; sleep 0.5; shot spotlight
$V key ctrl-a >/dev/null 2>&1 || true
for _ in 1 2; do $V key backspace; done
$V type "(19+23)*1.5"; sleep 0.5; shot spotlight-calculator
crop spotlight-calculator 560 180 800 200
$V key esc; sleep 0.4

# Hyena menu
$V click 28 13; sleep 0.4; $V move 70 116; sleep 0.4; shot menu; crop menu 0 0 640 300
$V key esc; sleep 0.3

# Real Linux/ARM64 programs side by side: shell (left), browser (right), DOOM
$V click 700 300; sleep 0.3; $V key meta_l-left; sleep 0.8   # Terminal → left half
$V click 790 1035; sleep 14                                   # Web
$V key meta_l-right; sleep 0.8                                # browser → right half
$V click 1238 1035; sleep 7                                   # DOOM (centered, focused)
$V move 1880 700; sleep 0.4
shot hero
$V key esc; sleep 0.8; $V key ret; sleep 0.5; $V key ret; sleep 0.5; $V key ret; sleep 2.5
$V mon "sendkey up 900" >/dev/null; sleep 0.8; $V key ctrl; sleep 0.3
shot doom

# Dock magnification + tooltip
$V move 1046 1036; sleep 0.6; shot dock; crop dock 420 860 1080 220

# Mission Control
$V key f3; sleep 0.8; $V move 1500 300; sleep 0.3; shot mission-control; $V key esc; sleep 0.5

# Control Center
$V click 1782 13; sleep 0.5; shot control-center; crop control-center 1500 0 420 300
# Light appearance (View ▸ Toggle Dark Mode), then About HyenaOS
$V key esc; sleep 0.3
$V click 231 13; sleep 0.4; $V click 270 165; sleep 1.2
$V click 28 13; sleep 0.3; $V click 80 46; sleep 1.0; $V move 1500 900; sleep 0.3
shot light-mode

$V stop >/dev/null
echo "screenshots in $OUT"
