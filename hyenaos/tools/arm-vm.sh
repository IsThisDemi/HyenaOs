#!/usr/bin/env bash
# arm-vm.sh — drives HyenaOS ARM64 COMPLETELY HEADLESS (native HVF).
#
# No window ever opens on the Mac: QEMU runs with -display none, the framebuffer
# is read with `screendump` from the QEMU monitor (unix socket) and keyboard/mouse
# are injected with sendkey / input-send-event (absolute tablet).
#
#   tools/arm-vm.sh start [extra qemu args]   start the VM in the background
#   tools/arm-vm.sh boot                      start, wait for the desktop, unlock and
#                                             wait for the session (no fixed sleeps)
#   tools/arm-vm.sh run "cmd" [timeout]       run cmd in the serial-console shell: its
#                                             output streams here (heartbeat while it is
#                                             silent) and its exit code becomes ours;
#                                             works whatever window has the focus
#   tools/arm-vm.sh intr                      ^C to the serial-console shell
#   tools/arm-vm.sh trun "cmd" [timeout]      same as run, but typed into the focused
#                                             Terminal window (tests the GUI path)
#   tools/arm-vm.sh wait-log PATTERN [secs]   wait until the serial log matches
#   tools/arm-vm.sh shot  FILE.png            framebuffer screenshot
#   tools/arm-vm.sh key   KEY...              keys and combos (ret, a, shift-a, meta_l-c)
#   tools/arm-vm.sh type  "text"              type a string (batched QMP key events)
#   tools/arm-vm.sh move  X Y                 move the pointer (1920x1080 pixels)
#   tools/arm-vm.sh click X Y [btn]           click (left|right|middle)
#   tools/arm-vm.sh drag  X1 Y1 X2 Y2         drag with the left button
#   tools/arm-vm.sh scroll N                  wheel (N>0 up, N<0 down)
#   tools/arm-vm.sh mon   "cmd"               raw HMP monitor command
#   tools/arm-vm.sh log                       tail of the serial log
#   tools/arm-vm.sh stop                      stop the VM
#
# HYENA_UEFI=1 boots through UEFI firmware and the disk's own boot loader (a
# tools/mkdisk.py image, e.g. build/hyenaos-installer.img) instead of -kernel;
# HYENA_DISK2=FILE attaches a second disk (always persistent: an install target);
# HYENA_GPU=ramfb|bochs replaces the virtio GPU (the firmware's framebuffer);
# HYENA_GIC=3 gives the machine a GICv3, HYENA_ACPI=1 (UEFI) describes it with ACPI only;
# HYENA_DISK_IF / HYENA_DISK2_IF=nvme|usb attach a disk as NVMe or a USB stick instead of
# virtio; HYENA_USB=1 puts the keyboard and the tablet on USB.
# HYENA_ACCEL=tcg selects pure emulation (slow, but guest faults are reported by
# the kernel instead of aborting HVF).  HYENA_DISK overrides the system disk;
# HYENA_PERSIST=1 writes guest changes to it (default: discarded on stop).
set -uo pipefail
cd "$(dirname "$0")/.."

RUN=${HYENA_RUN:-/tmp/hyena-arm}
mkdir -p "$RUN"
MON="$RUN/mon.sock"; QMP="$RUN/qmp.sock"; PIDF="$RUN/qemu.pid"; LOG="$RUN/serial.log"; SER="$RUN/serial.sock"
ELF=${HYENA_KERNEL:-kernel/arch/arm64/hyenaos-arm64.elf}   # HYENA_KERNEL: another kernel image
SW=1920; SH=1080

hmp() { python3 - "$MON" "$1" <<'EOF'
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(0.3)
def drain():
    out = b""
    try:
        while True:
            d = s.recv(65536)
            if not d: break
            out += d
    except Exception: pass
    return out
drain(); s.sendall(sys.argv[2].encode() + b"\n"); time.sleep(0.15)
r = drain().decode(errors="replace")
lines = [l for l in r.replace("\r", "").split("\n") if l and not l.startswith("(qemu)") and sys.argv[2] not in l]
if lines: print("\n".join(lines))
EOF
}

qmp() { python3 - "$QMP" "$1" <<'EOF'
import socket, sys, json
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile("rw")
f.readline(); f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
f.write(sys.argv[2] + "\n"); f.flush()
while True:
    l = f.readline()
    if not l or '"return"' in l or '"error"' in l:
        if '"error"' in (l or ""): print(l.strip(), file=sys.stderr)
        break
EOF
}

# Keyboard through QMP input-send-event: one connection, events in batches
# (sendkey costs a monitor round trip and a pause per key).
#   keys type "text"      keys keys ret meta_l-c shift-a
keys() { python3 - "$QMP" "$@" <<'PYEOF'
import socket, sys, json, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile("rw")
f.readline(); f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
def send(events):
    f.write(json.dumps({"execute": "input-send-event", "arguments": {"events": events}}) + "\n"); f.flush()
    while True:
        l = f.readline()
        if not l or '"return"' in l or '"error"' in l: break
def ev(k, down): return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": k}}}
def combo(spec):                 # "meta_l-c": press meta_l, c; release c, meta_l
    parts = spec.split("-")
    mods, k = parts[:-1], parts[-1]
    return [ev(x, True) for x in mods] + [ev(k, True), ev(k, False)] + [ev(x, False) for x in reversed(mods)]
m = {' ': 'spc', '\n': 'ret', '.': 'dot', '/': 'slash', '-': 'minus', '=': 'equal', ',': 'comma',
     ';': 'semicolon', "'": 'apostrophe', '[': 'bracket_left', ']': 'bracket_right', '\\': 'backslash',
     '`': 'grave_accent', ':': 'shift-semicolon', '_': 'shift-minus', '+': 'shift-equal', '?': 'shift-slash',
     '"': 'shift-apostrophe', '!': 'shift-1', '@': 'shift-2', '#': 'shift-3', '$': 'shift-4', '%': 'shift-5',
     '^': 'shift-6', '&': 'shift-7', '*': 'shift-8', '(': 'shift-9', ')': 'shift-0', '<': 'shift-comma',
     '>': 'shift-dot', '|': 'shift-backslash', '~': 'shift-grave_accent', '{': 'shift-bracket_left',
     '}': 'shift-bracket_right'}
def name(c):
    if c in m: return m[c]
    return 'shift-' + c.lower() if c.isupper() else c
specs = [name(c) for c in sys.argv[3]] if sys.argv[2] == "type" else sys.argv[3:]
import os
# small batches: the guest's input queues stay short (a USB keyboard's holds 16
# events and gives one per report, like a real one: one key at a time)
usb = os.environ.get("HYENA_USB") == "1"
step, pause = (1, 0.05) if usb else (12, 0.03)
for i in range(0, len(specs), step):
    batch = []
    for sp in specs[i:i + step]: batch += combo(sp)
    send(batch); time.sleep(pause)
PYEOF
}

abs_ev() {  # x y → absolute tablet events (0..32767)
  local ax=$(( $1 * 32767 / (SW - 1) )) ay=$(( $2 * 32767 / (SH - 1) ))
  qmp "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":$ax}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":$ay}}]}}"
}
btn_ev() {  # btn down(true/false)
  qmp "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":$2,\"button\":\"$1\"}}]}}"
}

cmd=${1:-}; shift || true
case "$cmd" in
  start)
    [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null && { echo "VM already running"; exit 0; }
    [ -f "$ELF" ] || make arm64 >/dev/null
    rm -f "$MON" "$QMP" "$LOG" "$SER"
    DISK=${HYENA_DISK:-build/rootfs.img}
    # Tests run on a throw-away overlay; HYENA_PERSIST=1 keeps what the guest
    # writes (installed packages, files) in $DISK.
    SNAP=on; [ "${HYENA_PERSIST:-0}" = 1 ] && SNAP=off
    # A disk the guest writes to is checked first when the system last stopped
    # without shutting down (the kernel marks it clean only on poweroff): writing
    # on top of inconsistent block bitmaps would hand out blocks still in use.
    if [ "$SNAP" = off ] && [ "${HYENA_UEFI:-0}" != 1 ]; then
      FSCK=$(command -v e2fsck || ls /opt/homebrew/opt/e2fsprogs/sbin/e2fsck 2>/dev/null)
      if [ -n "$FSCK" ]; then
        "$FSCK" -p "$DISK" >"$RUN/fsck.out" 2>&1; rc=$?
        if [ $rc -ge 4 ]; then "$FSCK" -fy "$DISK" >>"$RUN/fsck.out" 2>&1; rc=$?; fi
        [ $rc -ne 0 ] && echo "e2fsck: $DISK repaired (rc $rc, see $RUN/fsck.out)" >&2
      fi
    fi
    ACCEL="-cpu host -accel hvf"
    [ "${HYENA_ACCEL:-hvf}" = tcg ] && ACCEL="-cpu max -accel tcg,thread=multi"
    # HYENA_UEFI=1: boot like a real machine, through UEFI firmware and the
    # disk's own boot loader (tools/mkdisk.py images); HYENA_DISK2: a second disk
    # HYENA_GIC=3: a GICv3 (most real machines); HYENA_ACPI=1 (UEFI): the
    # firmware describes the machine with ACPI only, as on real machines
    MACH=virt; [ "${HYENA_GIC:-2}" = 3 ] && MACH=$MACH,gic-version=3
    BOOT=(-M "$MACH" -kernel "$ELF")
    if [ "${HYENA_UEFI:-0}" = 1 ]; then
      FW=$(ls /opt/homebrew/share/qemu/edk2-aarch64-code.fd /usr/share/qemu/edk2-aarch64-code.fd 2>/dev/null | head -1)
      [ "${HYENA_ACPI:-0}" = 1 ] || MACH=$MACH,acpi=off
      BOOT=(-M "$MACH" -bios "$FW")
    fi
    # HYENA_GPU=ramfb|bochs: no virtio GPU, the firmware's framebuffer (UEFI)
    case "${HYENA_GPU:-virtio}" in
      ramfb) GPU=(-device ramfb) ;;
      bochs) GPU=(-device bochs-display) ;;
      *)     GPU=(-device virtio-gpu-device,xres=$SW,yres=$SH) ;;
    esac
    # HYENA_DISK_IF / HYENA_DISK2_IF=nvme: the disk is an NVMe drive (PCIe) instead of virtio
    # HYENA_USB=1: keyboard and tablet on a USB (xHCI) controller instead of virtio;
    # a disk with _IF=usb is a USB stick on it
    USB=(); INPUT=(-device virtio-keyboard-device -device virtio-tablet-device)
    if [ "${HYENA_USB:-0}" = 1 ] || [ "${HYENA_DISK_IF:-}" = usb ] || [ "${HYENA_DISK2_IF:-}" = usb ]; then USB=(-device qemu-xhci,id=xhci); fi
    [ "${HYENA_USB:-0}" = 1 ] && INPUT=(-device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0)
    blkdev() {
      case "$1" in
        nvme) echo "-device nvme,drive=$2,serial=hyena$2" ;;
        usb)  echo "-device usb-storage,bus=xhci.0,drive=$2" ;;
        *)    echo "-device virtio-blk-device,drive=$2" ;;
      esac
    }
    DEV0=($(blkdev "${HYENA_DISK_IF:-virtio}" hd0))
    DISK2=()
    if [ -n "${HYENA_DISK2:-}" ]; then
      DISK2=(-drive file="$HYENA_DISK2",if=none,format=raw,id=hd1,snapshot=off $(blkdev "${HYENA_DISK2_IF:-virtio}" hd1))
    fi
    NET=(-netdev user,id=n0 -device virtio-net-device,netdev=n0); RNG=(-device virtio-rng-device)
    [ -n "${HYENA_NIC:-}" ] && NET=(-netdev user,id=n0 -device "$HYENA_NIC",netdev=n0)
    # HYENA_MACHINE=sbsa: QEMU's SBSA reference board — a server-class ARM PC
    # with real firmware (TF-A + edk2 from Linaro: tools/sbsa-firmware.sh),
    # ACPI only, a GICv3 with an ITS, RAM at 1 TB, nothing virtio: the disk is
    # NVMe, keyboard and tablet USB, the network an Intel e1000e, the screen the
    # firmware's.  Fully emulated (TCG): slow.
    if [ "${HYENA_MACHINE:-virt}" = sbsa ]; then
      FWD=${HYENA_SBSA_FW:-$HOME/.cache/hyenaos/sbsa}
      [ -f "$FWD/SBSA_FLASH0.fd" ] || { echo "no sbsa-ref firmware: run tools/sbsa-firmware.sh" >&2; exit 1; }
      cp "$FWD/SBSA_FLASH0.fd" "$RUN/sbsa0.fd"; [ -f "$RUN/sbsa1.fd" ] || cp "$FWD/SBSA_FLASH1.fd" "$RUN/sbsa1.fd"
      BOOT=(-M sbsa-ref -drive if=pflash,format=raw,file="$RUN/sbsa0.fd" -drive if=pflash,format=raw,file="$RUN/sbsa1.fd")
      ACCEL="-cpu ${HYENA_SBSA_CPU:-neoverse-n2} -accel tcg,thread=multi"
      GPU=(); RNG=()
      [ "${HYENA_DISK_IF:-}" = "" ] && DEV0=($(blkdev nvme hd0))
      [ ${#USB[@]} -eq 0 ] && USB=(-device qemu-xhci,id=xhci)
      INPUT=(-device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0)
      NET=(-netdev user,id=n0 -device "${HYENA_NIC:-e1000e}",netdev=n0)
    fi
    qemu-system-aarch64 "${BOOT[@]}" -m "${HYENA_RAM:-4096}" $ACCEL \
      -smp 1 -display none -rtc base=localtime "${USB[@]}" \
      -drive file="$DISK",if=none,format=raw,id=hd0,snapshot=$SNAP "${DEV0[@]}" "${DISK2[@]}" \
      "${NET[@]}" \
      "${GPU[@]}" \
      "${INPUT[@]}" "${RNG[@]}" \
      -monitor unix:"$MON",server=on,wait=off \
      -qmp unix:"$QMP",server=on,wait=off \
      -chardev socket,id=ser0,path="$SER",server=on,wait=off,logfile="$LOG" -serial chardev:ser0 \
      "$@" </dev/null >"$RUN/qemu.out" 2>&1 &
    echo $! > "$PIDF"
    for _ in 1 2 3 4 5 6 7 8 9 10; do [ -S "$QMP" ] && break; sleep 0.2; done
    echo "VM started (pid $(cat "$PIDF")) — log: $LOG, qemu: $RUN/qemu.out"
    ;;
  shot)
    OUT=${1:-/tmp/hyena-arm.png}; PPM="$RUN/shot.ppm"; rm -f "$PPM"
    hmp "screendump $PPM" >/dev/null
    for _ in 1 2 3 4 5 6 7 8 9 10; do [ -s "$PPM" ] && break; sleep 0.2; done
    sleep 0.3
    sips -s format png "$PPM" --out "$OUT" >/dev/null 2>&1 && echo "$OUT" || { echo "screendump failed" >&2; exit 1; }
    ;;
  key)  keys keys "$@" ;;
  type) keys type "$1" ;;
  wait-log)
    python3 - "$LOG" "$1" "${2:-60}" <<'PYEOF'
import sys, time, re
log, pat, to = sys.argv[1], re.compile(sys.argv[2]), float(sys.argv[3])
t0 = time.time()
while time.time() - t0 < to:
    try:
        if pat.search(open(log, errors="replace").read()): sys.exit(0)
    except FileNotFoundError: pass
    time.sleep(0.2)
print(f"wait-log: '{sys.argv[2]}' not seen after {to:.0f}s", file=sys.stderr); sys.exit(1)
PYEOF
    ;;
  boot)
    "$0" start >/dev/null || exit 1
    "$0" wait-log 'WM-OK' 60 || exit 1
    sleep 1.5; keys keys ret                                   # unlock the lock screen
    "$0" wait-log 'hyena-wl: Wayland' 15 2>/dev/null || true    # session services are up
    sleep 1; echo "booted: desktop unlocked, Terminal focused"
    ;;
  run|intr)
    # The serial port is a terminal (kernel/arch/arm64/serial.c): the command
    # goes to its shell and the output comes back on the same socket.
    to=${2:-300}; mark="@@HYENA-DONE-$$-$RANDOM"
    if [ "$cmd" = intr ]; then line=$'\x03'; to=1; else line=$'\x15'"{ $1
} 2>&1; echo \"$mark rc=\$?\""$'\n'; fi
    python3 - "$SER" "$line" "$mark" "$to" "$cmd" <<'PYEOF'
import socket, sys, time, re, codecs
sock, line, mark, to, cmd = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4]), sys.argv[5]
ansi = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b[()][0-9A-Za-z]|\x1b[=>78]")
s = socket.socket(socket.AF_UNIX); s.connect(sock); s.settimeout(0.2)
s.sendall(line.encode())          # QEMU feeds it to the UART as the guest reads
echo = line.lstrip("\x15").split("\n", 1)[0]
dec = codecs.getincrementaldecoder("utf-8")(errors="replace")   # chunks split characters
t0 = last = time.time(); buf = ""
while True:
    try:
        data = s.recv(65536)
        if not data: print("[serial connection closed]"); sys.exit(1)
        buf += dec.decode(data)
        if "\n" in buf: buf = buf.replace("\r\n", "\n")
    except socket.timeout: pass
    while "\n" in buf:
        ln, buf = buf.split("\n", 1)
        ln = ansi.sub("", ln.rsplit("\r", 1)[-1])      # what a terminal would show
        mm = re.search(re.escape(mark) + r" rc=(\d+)", ln)
        if mm:
            print(f"[done in {time.time() - t0:.1f}s, exit {mm.group(1)}]"); sys.exit(int(mm.group(1)))
        if mark in ln or cmd == "intr" or ln.endswith(echo): continue   # the shell's echo
        print(ln, flush=True); last = time.time()
    if time.time() - t0 > to:
        if cmd == "intr": sys.exit(0)
        print(f"[timeout after {to:.0f}s — 'tools/arm-vm.sh intr' sends ^C]"); sys.exit(124)
    if time.time() - last > 15:            # heartbeat, with the line being drawn (progress bars)
        tail = ansi.sub("", buf.rsplit("\r", 1)[-1]).strip()[-80:]
        print(f"[... still running, {time.time() - t0:.0f}s]" + (f"  {tail}" if tail else ""), flush=True)
        last = time.time()
PYEOF
    ;;
  trun)
    # The command runs in the focused Terminal; tee copies its output to the
    # kernel log (/dev/kmsg → serial port), streamed here until the marker.
    to=${2:-300}; mark="@@HYENA-DONE-$$-$RANDOM"
    off=$(stat -f %z "$LOG" 2>/dev/null || echo 0)
    keys type "{ $1 ; echo \"$mark rc=\$?\"; } 2>&1 | tee /dev/kmsg"
    keys keys ret
    python3 - "$LOG" "$off" "$mark" "$to" <<'PYEOF'
import sys, time, re
log, off, mark, to = sys.argv[1], int(sys.argv[2]), sys.argv[3], float(sys.argv[4])
t0 = last = time.time(); buf = ""
while True:
    with open(log, "rb") as f:
        f.seek(off); data = f.read(); off += len(data)
    buf += data.decode(errors="replace").replace("\r", "")
    while "\n" in buf:
        line, buf = buf.split("\n", 1)
        mm = re.search(re.escape(mark) + r" rc=(\d+)", line)
        if mm:
            print(f"[done in {time.time() - t0:.1f}s, exit {mm.group(1)}]"); sys.exit(int(mm.group(1)))
        print(line, flush=True); last = time.time()
    if time.time() - t0 > to:
        print(f"[timeout after {to:.0f}s]"); sys.exit(124)
    if time.time() - last > 15:
        print(f"[... still running, {time.time() - t0:.0f}s]", flush=True); last = time.time()
    time.sleep(0.2)
PYEOF
    ;;
  move)  abs_ev "$1" "$2" ;;
  click)
    b=${3:-left}; abs_ev "$1" "$2"; sleep 0.08
    btn_ev "$b" true; sleep 0.08; btn_ev "$b" false ;;
  drag)
    # like a hand: a first nudge past the drag threshold, a pause (clients that
    # hand the move to the window server — startSystemMove — need the round trip
    # while the button is still down), then the path, then a short hold
    abs_ev "$1" "$2"; sleep 0.08; btn_ev left true; sleep 0.1
    abs_ev $(( $1 + ($3 > $1 ? 12 : -12) )) $(( $2 + ($4 > $2 ? 12 : -12) )); sleep 0.4
    for i in $(seq 1 16); do
      abs_ev $(( $1 + ($3 - $1) * i / 16 )) $(( $2 + ($4 - $2) * i / 16 )); sleep 0.05
    done
    sleep 0.2; btn_ev left false ;;
  scroll)
    n=$1; dir=wheel-up; [ "$n" -lt 0 ] && { dir=wheel-down; n=$(( -n )); }
    for _ in $(seq "$n"); do btn_ev $dir true; btn_ev $dir false; sleep 0.04; done ;;
  mon)   hmp "$1" ;;
  log)   tail -n "${1:-40}" "$LOG" ;;
  stop)
    # an orderly shutdown (the page cache is written and the disk marked clean),
    # then, if the guest does not answer, QEMU is killed
    if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF")" 2>/dev/null; then
      python3 - "$SER" <<'PYEOF' 2>/dev/null
import socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"\x15sync; poweroff -f\n")
PYEOF
      for _ in $(seq 1 50); do kill -0 "$(cat "$PIDF")" 2>/dev/null || break; sleep 0.2; done
      kill -0 "$(cat "$PIDF")" 2>/dev/null && { kill "$(cat "$PIDF")" 2>/dev/null; echo "VM killed (no orderly shutdown)"; }
    fi
    rm -f "$PIDF"; echo "VM stopped" ;;
  *) sed -n '2,20p' "$0"; exit 2 ;;
esac
