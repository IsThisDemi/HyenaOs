#!/usr/bin/env bash
# smoke.sh — HyenaOS headless serial smoke test.
#
# Avvia HyenaOS in QEMU senza display, con la console seriale (COM1) su stdio,
# opzionalmente inviando una sequenza di comandi shell, e cattura tutto l'output.
#
# Uso:
#   tools/smoke.sh                       # solo boot, nessun comando (default 20s)
#   tools/smoke.sh -c 'ls /|meminfo|ps'  # comandi separati da '|'
#   tools/smoke.sh -f cmds.txt           # comandi da file (uno per riga)
#   echo -e 'ls /\nmeminfo' | tools/smoke.sh -   # comandi da stdin
#   tools/smoke.sh -t 40 -c 'wget http://example.com'   # timeout personalizzato
#
# Opzioni:
#   -c CMDS   comandi shell separati da '|'
#   -f FILE   file con un comando per riga
#   -         legge i comandi da stdin
#   -t SEC    timeout di esecuzione (default 20)
#   -o FILE   salva il log seriale su FILE (default /tmp/hyena_serial.log)
#
# Exit code: 0 se QEMU è stato avviato e terminato dal timeout (comportamento
# atteso, il kernel non fa shutdown), non-zero su errore di avvio.
set -uo pipefail
cd "$(dirname "$0")/.."

TIMEOUT=20
CMDS=""
LOG=/tmp/hyena_serial.log
WAIT_PAT=""
TIMEOUT_BIN="$(command -v gtimeout || command -v timeout || true)"

while [ $# -gt 0 ]; do
  case "$1" in
    -c) CMDS="$2"; shift 2 ;;
    -f) CMDS="$(tr '\n' '|' < "$2")"; shift 2 ;;
    -)  CMDS="$(tr '\n' '|' )"; shift ;;          # da stdin
    -t) TIMEOUT="$2"; shift 2 ;;
    -o) LOG="$2"; shift 2 ;;
    -w) WAIT_PAT="$2"; shift 2 ;;                 # esci appena appare il pattern
    *)  echo "opzione sconosciuta: $1" >&2; exit 2 ;;
  esac
done

[ -f hyenaos.iso ] || { echo "hyenaos.iso mancante — esegui 'make' prima" >&2; exit 1; }
[ -f disk.img ]    || make disk.img >/dev/null

# Costruisce lo stream di input seriale. Un '\r\n' iniziale assorbe il carattere
# che la shell perde durante l'inizializzazione (boot race), poi i comandi.
build_input() {
  printf '\r\n'
  # La shell richiede autenticazione: login come root (default) prima dei comandi.
  # Override con HYENA_USER / HYENA_PASS per testare altri utenti.
  printf '%s\r\n%s\r\n' "${HYENA_USER:-root}" "${HYENA_PASS:-root}"
  if [ -n "$CMDS" ]; then
    local IFS='|'
    for c in $CMDS; do printf '%s\r\n' "$c"; done
  fi
}

QEMU=(qemu-system-x86_64
  -accel "tcg,tb-size=${HYENA_TBSIZE:-512}"
  -m "${HYENA_RAM:-2048}"
  -cdrom hyenaos.iso
  -drive "file=${HYENA_DISK:-disk.img},format=raw,if=ide,index=0,media=disk"
  -boot d -display none -serial stdio
  -netdev user,id=net0 -device rtl8139,netdev=net0
  -no-reboot -no-shutdown)

# Disco ext2 opzionale come slave (drive 1): HYENA_EXT2=<img>.
if [ -n "${HYENA_EXT2:-}" ]; then
  QEMU+=(-drive "file=${HYENA_EXT2},format=raw,if=ide,index=1,media=disk")
fi

echo "== smoke: timeout=${TIMEOUT}s  cmds=[${CMDS}]  wait=[${WAIT_PAT}] ==" >&2

# Input EXPECT-style via FIFO: invio le credenziali/comandi solo DOPO aver visto
# i prompt (login:, Password:, Benvenuto).  Immune alla race del boot sotto
# carico parallelo (dove l'input inviato tutto in una volta veniva perso).
# Con -w esce appena il pattern atteso compare nel log; il timeout è il tetto.
FIFO="$(mktemp -u)"; mkfifo "$FIFO"; : > "$LOG"
"${QEMU[@]}" < "$FIFO" > "$LOG" 2>&1 &
QPID=$!
exec 3> "$FIFO"; rm -f "$FIFO"          # fd 3 = stdin seriale del guest

gw() {  # gw PATTERN MAX_SEC — attende il pattern nel log (o QEMU morto/timeout)
  local pat="$1" max="$2" j
  for ((j = 0; j < max * 20; j++)); do
    grep -qF -- "$pat" "$LOG" 2>/dev/null && return 0
    kill -0 "$QPID" 2>/dev/null || return 1
    sleep 0.05
  done
  return 1
}

gw "login:"   40 && printf '%s\r\n' "${HYENA_USER:-root}" >&3
gw "Password" 15 && printf '%s\r\n' "${HYENA_PASS:-root}" >&3
if [ -n "$CMDS" ]; then
  gw "Benvenuto" 15                     # login completato → shell pronta
  oldIFS="$IFS"; IFS='|'
  for c in $CMDS; do printf '%s\r\n' "$c" >&3; done
  IFS="$oldIFS"
fi

reason=timeout
for ((i = 0; i < TIMEOUT * 20; i++)); do
  kill -0 "$QPID" 2>/dev/null || { reason=exit; break; }
  if [ -n "$WAIT_PAT" ] && grep -qF -- "$WAIT_PAT" "$LOG" 2>/dev/null; then reason=pattern; break; fi
  sleep 0.05
done
exec 3>&-                               # chiudi lo stdin del guest
kill "$QPID" 2>/dev/null; wait "$QPID" 2>/dev/null
echo "== fine: $reason dopo ~$(awk "BEGIN{printf \"%.1f\", $i*0.05}")s ==" >&2

echo "== log salvato in $LOG ($(wc -l < "$LOG") righe) ==" >&2
