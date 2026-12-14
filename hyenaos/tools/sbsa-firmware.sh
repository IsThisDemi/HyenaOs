#!/bin/sh
# sbsa-firmware.sh — the firmware of QEMU's SBSA reference board (TF-A +
# edk2), as Linaro builds it for QEMU's own tests (the URLs and SHA-256 sums
# of tests/functional/aarch64/test_sbsaref.py).  Into ~/.cache/hyenaos/sbsa.
set -e
D=${HYENA_SBSA_FW:-$HOME/.cache/hyenaos/sbsa}
mkdir -p "$D"; cd "$D"
get() {   # file url sha256
  [ -f "$1" ] && return
  curl -sL -o "$1.xz" "$2"
  echo "$3  $1.xz" | shasum -a 256 -c - >/dev/null || { echo "$1: checksum mismatch" >&2; rm -f "$1.xz"; exit 1; }
  xz -df "$1.xz"; truncate -s 256M "$1"
}
get SBSA_FLASH0.fd 'https://share.linaro.org/downloadFile?id=kyoMLGC9zXa4oA7' 76eb89d42eebe324e4395329f47447cda9ac920aabcf99aca85424609c3384a5
get SBSA_FLASH1.fd 'https://share.linaro.org/downloadFile?id=Dj1HRXnDnKtU6Nj' f850f243bd8dbd49c51e061e0f79f1697546938f454aeb59ab7d93e5f0d412fc
echo "sbsa-ref firmware in $D"
