#!/bin/sh
# Builds libhyenadtk.so with the deepin runtime's glibc toolchain (run on
# HyenaOS after: hyena-deb install g++ qt6-base-dev qt6-base-dev-tools libdtk6widget-dev)
# and installs it as a Qt generic plugin.
set -e
cd "$(dirname "$0")"
export PKG_CONFIG_PATH=/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig
MOC=/usr/lib/qt6/libexec/moc
[ -x "$MOC" ] || MOC=/usr/lib/aarch64-linux-gnu/qt6/libexec/moc
"$MOC" hyenadtk.cpp -o hyenadtk.moc
CXX=${CXX:-/usr/bin/aarch64-linux-gnu-g++}
[ -x "$CXX" ] || CXX=$(ls /usr/bin/aarch64-linux-gnu-g++-* | head -1)
$CXX -std=c++17 -O2 -fPIC -shared -o libhyenadtk.so hyenadtk.cpp \
    $(pkg-config --cflags --libs Qt6Widgets dtk6gui)   # not dtk6widget: see isTitlebar()
$CXX -std=c++17 -O2 -fPIC -shared -o libhyenadtk-quick.so hyenadtk-quick.cpp \
    $(pkg-config --cflags --libs Qt6Quick)
mkdir -p /usr/lib/aarch64-linux-gnu/hyenaos
install -m 0644 libhyenadtk-quick.so /usr/lib/aarch64-linux-gnu/hyenaos/libhyenadtk-quick.so
DEST=/usr/lib/aarch64-linux-gnu/qt6/plugins/generic
mkdir -p "$DEST" && install -m 0644 libhyenadtk.so "$DEST/libhyenadtk.so"
echo "installed $DEST/libhyenadtk.so"
