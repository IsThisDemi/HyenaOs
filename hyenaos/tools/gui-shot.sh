#!/usr/bin/env bash
# gui-shot.sh — HyenaOS GUI screenshot via QEMU monitor.
#
# Avvia HyenaOS headless con virtio-GPU + VNC, espone il monitor QEMU su una
# socket TCP, attende il boot del desktop, inietta eventuali eventi mouse e
# cattura uno screendump del framebuffer, convertendolo in PNG (leggibile).
#
# Uso:
#   tools/gui-shot.sh                          # screenshot desktop -> /tmp/hyena.png
#   tools/gui-shot.sh -o /tmp/desk.png         # output personalizzato
#   tools/gui-shot.sh -w 15                     # attesa boot (default 12s)
#   tools/gui-shot.sh -m 'mouse_move 300 200|mouse_button 1|mouse_button 0'
#                                              # inietta click prima dello screendump
#
# Opzioni:
#   -o FILE   PNG di output (default /tmp/hyena.png)
#   -w SEC    secondi di attesa per il boot del desktop (default 12)
#   -m CMDS   comandi monitor QEMU separati da '|' (mouse_move/mouse_button/mouse_set/sendkey)
#   -p PORT   porta TCP del monitor (default 55565; 55555 è spesso occupata)
#   -k        mantieni QEMU in esecuzione dopo lo screenshot (default: termina)
#
# La coordinata mouse in QEMU (mouse_move) usa il sistema assoluto 0..32767
# quando il device è una tablet; con virtio/PS2 relativo usa mouse_set + delta.
set -uo pipefail
cd "$(dirname "$0")/.."

OUT=/tmp/hyena.png
WAIT=12
MON=""
PORT=55565
KEEP=0
CMD=""

while [ $# -gt 0 ]; do
  case "$1" in
    -o) OUT="$2"; shift 2 ;;
    -w) WAIT="$2"; shift 2 ;;
    -m) MON="$2"; shift 2 ;;
    -p) PORT="$2"; shift 2 ;;
    -c) CMD="$2"; shift 2 ;;
    -k) KEEP=1; shift ;;
    *)  echo "opzione sconosciuta: $1" >&2; exit 2 ;;
  esac
done
SPORT=$((PORT+1))

[ -f hyenaos.iso ] || { echo "hyenaos.iso mancante — esegui 'make' prima" >&2; exit 1; }
[ -f disk.img ]    || make disk.img >/dev/null

PPM="/tmp/hyena_shot_$$.ppm"; rm -f "$PPM"

# Avvia QEMU in background con monitor su socket TCP (readline).
qemu-system-x86_64 \
  -m "${HYENA_RAM:-2048}" \
  -cdrom hyenaos.iso \
  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
  ${HYENA_EXT2:+-drive file=$HYENA_EXT2,format=raw,if=ide,index=1,media=disk} \
  -boot d -vga none \
  -device virtio-gpu-pci,xres=1920,yres=1080 \
  -display none -vnc 127.0.0.1:10 \
  -chardev socket,id=mon,host=127.0.0.1,port=${PORT},server=on,wait=off \
  -mon chardev=mon,mode=readline \
  -chardev socket,id=ser,host=127.0.0.1,port=${SPORT},server=on,wait=off \
  -serial chardev:ser \
  -netdev user,id=net0 -device rtl8139,netdev=net0 \
  -no-reboot -no-shutdown &
QPID=$!
trap '[ "$KEEP" = 0 ] && kill $QPID 2>/dev/null' EXIT

echo "== gui-shot: QEMU pid=$QPID  attesa boot ${WAIT}s  monitor tcp:$PORT ==" >&2
sleep "$WAIT"

mon() { printf '%s\n' "$1" | nc -w 1 127.0.0.1 "$PORT" >/dev/null 2>&1 || true; }

# Auto-login (root/root) + esecuzione comando via seriale.  Connessione TCP
# PERSISTENTE (bash /dev/tcp): niente disconnessioni che perdono dati come nc.
if [ -n "$CMD" ]; then
  exec 4<>"/dev/tcp/127.0.0.1/$SPORT" || { echo "serial connect FAILED" >&2; exit 1; }
  printf 'root\r'   >&4; sleep 1
  printf 'root\r'   >&4; sleep 1.5
  printf '%s\r' "$CMD" >&4; sleep "${HYENA_CMDWAIT:-9}"
  exec 4>&-
fi

# Inietta eventuali eventi mouse/tastiera.
if [ -n "$MON" ]; then
  IFS='|'; for c in $MON; do mon "$c"; sleep 0.3; done; unset IFS
  sleep 0.5
fi

# Cattura lo screendump del framebuffer.
mon "screendump $PPM"
sleep 1.5

if [ ! -s "$PPM" ]; then
  echo "ERRORE: screendump vuoto (boot non completato? aumenta -w)" >&2
  exit 1
fi

# PPM -> PNG con sips (nativo macOS).
sips -s format png "$PPM" --out "$OUT" >/dev/null 2>&1 || {
  echo "ERRORE: conversione sips fallita" >&2; exit 1; }
rm -f "$PPM"

echo "== screenshot salvato in $OUT ==" >&2
