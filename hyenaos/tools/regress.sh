#!/usr/bin/env bash
# regress.sh — smoke test di regressione per HyenaOS (PARALLELO).
#
# Avvia il kernel in QEMU (headless, seriale) con sequenze di comandi note e
# verifica l'output atteso.  I test girano in PARALLELO: ogni test usa copie
# private delle immagini disco (nessun conflitto) ed esce appena il pattern
# atteso compare (-w), invece di aspettare il timeout pieno.  Poi i check
# (grep sui log) sono istantanei.
#
# Uso:   tools/regress.sh            # REGRESS_PAR=N per il grado di parallelismo
# Exit:  0 se tutti i check passano, 1 altrimenti.
set -uo pipefail
cd "$(dirname "$0")/.."

[ -f hyenaos.iso ] || { echo "hyenaos.iso mancante — esegui 'make'"; exit 1; }

PAR="${REGRESS_PAR:-2}"                 # test QEMU concorrenti: 2 = affidabile su
                                        # questa macchina (TCG x86-su-ARM); valori
                                        # più alti vanno in contention → flaky.
                                        # Override con REGRESS_PAR=N su macchine scariche.
TMP="$(mktemp -d "${TMPDIR:-/tmp}/hyreg.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

echo "== HyenaOS regression (parallelo x$PAR) =="

# Immagini base pristine, costruite UNA volta; ogni test ne usa una copia.
rm -f disk.img ext2.img
make disk.img  >/dev/null 2>&1
make ext2.img  >/dev/null 2>&1
cp disk.img "$TMP/disk.base"
cp ext2.img "$TMP/ext2.base"

# run_test ID TIMEOUT WAIT_PATTERN NEEDS_EXT2 COMMANDS
# Esegue smoke.sh con copie private delle immagini; log in $TMP/ID.log.
run_test() {
  local id="$1" to="$2" wp="$3" ext2="$4" cmds="$5"
  # Tetto timeout generoso: sotto carico parallelo un'istanza può girare più
  # lenta; con -w l'uscita è comunque anticipata sui successi, quindi un cap
  # ampio non rallenta il caso buono, ma evita falsi negativi da starvation.
  [ "$to" -lt 45 ] && to=45
  cp "$TMP/disk.base" "$TMP/$id.disk"
  if [ "$ext2" = 1 ]; then
    cp "$TMP/ext2.base" "$TMP/$id.ext2"
    HYENA_DISK="$TMP/$id.disk" HYENA_EXT2="$TMP/$id.ext2" \
      tools/smoke.sh -t "$to" -w "$wp" -o "$TMP/$id.log" -c "$cmds" >/dev/null 2>&1
  else
    HYENA_DISK="$TMP/$id.disk" \
      tools/smoke.sh -t "$to" -w "$wp" -o "$TMP/$id.log" -c "$cmds" >/dev/null 2>&1
  fi
}

# Persistenza (M97-M100): DUE boot sullo STESSO disco (scrive poi rilegge) →
# sequenziale al suo interno, ma parallelo agli altri test.
run_persist() {
  cp "$TMP/disk.base" "$TMP/t4.disk"
  HYENA_DISK="$TMP/t4.disk" tools/smoke.sh -t 22 -w "prodbox:/mnt#" -o "$TMP/t4a.log" \
    -c 'config apptest 42|hostname prodbox|sync' >/dev/null 2>&1
  HYENA_DISK="$TMP/t4.disk" tools/smoke.sh -t 20 -w "apptest = 42" -o "$TMP/t4b.log" \
    -c 'config apptest' >/dev/null 2>&1
}

# Pool parallelo bounded (portabile bash 3.2: niente `wait -n`).
pool() { while [ "$(jobs -rp | wc -l)" -ge "$PAR" ]; do sleep 0.1; done; }

echo "  lancio i test in parallelo…"
pool; run_test t1  26 "[ OK ] getcwd back to /mnt" 0 'exec hello|exec echo hello-world|exec seq 3|exec fstest|exec ls' &
pool; run_test t2  22 "task 1 terminato" 0 'fault ud' &
pool; run_test t3  20 "uptime:" 0 'fault badsys|uptime' &
pool; run_persist &
pool; run_test t5  22 "uptime:" 0 'fault ud|root|root|uptime|meminfo' &
pool; run_test t6  24 "permesso negato" 0 'useradd tester|testpass|su tester|testpass|whoami|rm /mnt/system/users' &
pool; run_test t7  22 "REGRESS-OK" 1 'ext2ls /|ext2cat /readme.txt|ext2write /rtest.txt REGRESS-OK|ext2cat /rtest.txt' &
pool; run_test t8  26 "ext2write: permesso negato" 1 'ext2cat /secret.txt|useradd bob|bobpass|su bob|bobpass|ext2cat /readme.txt|ext2cat /secret.txt|ext2write /x.txt hi' &
pool; run_test t9  22 "vero filesystem ext2 con permessi" 1 'ls /|ls /data|cd /data|cat readme.txt|ls /mnt' &
pool; run_test t10 22 "2 /data/etc/passwd" 1 'exec busybox echo BB OK MULTI|exec busybox grep alice /data/etc/passwd|exec busybox wc -l /data/etc/passwd' &
pool; run_test t11 20 "if-ok" 1 'exec busybox sh|echo SH-OK|for i in a b; do echo n-$i; done|x=7; if [ $x = 7 ]; then echo if-ok; fi|exit' &
pool; run_test t12 18 "sum(1..100) = 5050" 1 'exec busybox sh -c /data/bin/realtest' &
pool; run_test t13 16 "SYSTEM" 1 'exec busybox sh -c ls' &
pool; run_test t14 18 "printf with floats" 1 'exec busybox sh -c /data/bin/dynhello' &
pool; run_test t15 22 "counter = 4000" 1 'exec busybox sh -c /data/bin/pthreadtest' &
pool; run_test t16 15 "foo_add(20,22)=42" 1 'exec busybox sh -c /data/bin/multitest' &
pool; run_test t17 15 "cowtest done" 1 'exec busybox sh -c /data/bin/cowtest' &
pool; run_test t18 15 "dopo il segnale: got=2" 1 'exec busybox sh -c /data/bin/sigtest' &
pool; run_test t19 15 "mmap 256MB lazy ok: XYZ" 1 'exec busybox sh -c /data/bin/mmaptest' &
pool; run_test t20 16 "pipeline done" 1 'exec busybox sh -c /data/bin/pipetest' &
pool; run_test t21 16 "fbtest: pattern drawn" 1 'exec busybox sh -c /data/bin/fbtest' &
wait
echo "  tutti i boot completati — verifico gli output"

PASS=0; FAIL=0
check() {  # check "descrizione" "pattern_atteso" "file_log"
    if grep -qF -- "$2" "$3" 2>/dev/null; then
        printf "  [PASS] %s\n" "$1"; PASS=$((PASS+1))
    else
        printf "  [FAIL] %s  (atteso: %s)\n" "$1" "$2"; FAIL=$((FAIL+1))
    fi
}
check_absent() {
    if grep -qF -- "$2" "$3" 2>/dev/null; then
        printf "  [FAIL] %s  (trovato inatteso: %s)\n" "$1" "$2"; FAIL=$((FAIL+1))
    else
        printf "  [PASS] %s\n" "$1"; PASS=$((PASS+1))
    fi
}

echo "[1] Funzionalità (boot + programmi utente ELF + filesystem)"
check "boot raggiunge la shell"          "hyena:/mnt#"                 "$TMP/t1.log"
check "exec hello (SYS_WRITE)"           "Hello from ELF userspace!"   "$TMP/t1.log"
check "exec echo con argv"               "hello-world"                 "$TMP/t1.log"
check "exec seq output"                  "3"                           "$TMP/t1.log"
check "fstest: filesystem OK"            "[ OK ] getcwd back to /mnt"  "$TMP/t1.log"
check_absent "fstest: nessun fallimento" "[FAIL]"                      "$TMP/t1.log"
check_absent "nessuna eccezione spuria"  "[EXCEPTION]"                 "$TMP/t1.log"

echo "[2] Eccezioni CPU + isolamento task (M94)"
check "diagnostica eccezione #6"         "[EXCEPTION] #6 Invalid opcode" "$TMP/t2.log"
check "dump registri (RIP)"              "RIP="                          "$TMP/t2.log"
check "isolamento: task terminato"       "task 1 terminato"              "$TMP/t2.log"

echo "[3] Validazione puntatori syscall (M95)"
check "SYS_STAT(NULL) rifiutato"         "[OK: rifiutato]"              "$TMP/t3.log"
check "kernel sopravvive al rifiuto"     "uptime:"                      "$TMP/t3.log"

echo "[4] Persistenza tra riavvii (M97-M100)"
check "boot log mostra il disco dati montato" "Data disk: /mnt mounted" "$TMP/t4a.log"
check "config sopravvive al reboot"           "apptest = 42"            "$TMP/t4b.log"
check "hostname sopravvive al reboot (prompt)" "prodbox:/mnt#"          "$TMP/t4b.log"

echo "[5] Init & robustezza (M104)"
check "init respawna la shell dopo crash" "[init] shell terminata" "$TMP/t5.log"
check "shell operativa dopo il respawn"   "uptime:"                 "$TMP/t5.log"

echo "[6] Sicurezza & multiutente (M107)"
check "utente non-root ha uid != 0"        "tester (uid 100"        "$TMP/t6.log"
check "non-root non può toccare /mnt/system" "permesso negato"       "$TMP/t6.log"

echo "[7] Filesystem ext2 read+write + permessi (M108/M109)"
check "volume ext2 montato (slave)"       "ext2: volume montato"                 "$TMP/t7.log"
check "permessi Unix letti (644)"         "-rw-r--r--"                           "$TMP/t7.log"
check "permessi Unix letti (600)"         "-rw-------"                           "$TMP/t7.log"
check "lettura file da ext2"              "vero filesystem ext2 con permessi"    "$TMP/t7.log"
check "scrittura ext2 (create+read)"      "REGRESS-OK"                           "$TMP/t7.log"

echo "[8] Enforcement permessi ext2 (M110)"
check "root bypassa i permessi (legge 600)"  "contenuto segreto"          "$TMP/t8.log"
check "non-root legge un 644"                "vero filesystem ext2"       "$TMP/t8.log"
check "non-root negato su un 600"            "ext2cat: permesso negato"   "$TMP/t8.log"
check "non-root non scrive in dir di root"   "ext2write: permesso negato" "$TMP/t8.log"

echo "[9] VFS unificato: mount + ls/cat/cd (M111)"
check "mount table elenca ext2 su /data"     "/data  [ext2]"                     "$TMP/t9.log"
check "ls unificato su ext2 (permessi)"       "-rw-------"                        "$TMP/t9.log"
check "cd+cat unificato su ext2"              "vero filesystem ext2 con permessi" "$TMP/t9.log"

echo "[10] busybox: veri comandi Unix (M112)"
check "busybox echo (argv multi-arg)"     "BB OK MULTI"                 "$TMP/t10.log"
check "busybox grep legge ext2 via VFS"   "alice:x:1001"               "$TMP/t10.log"
check "busybox wc -l"                      "2 /data/etc/passwd"         "$TMP/t10.log"

echo "[11] busybox sh: shell POSIX (M113)"
check "busybox sh: builtin echo"          "SH-OK"    "$TMP/t11.log"
check "busybox sh: for loop"              "n-a"      "$TMP/t11.log"
check "busybox sh: if/test + variabili"   "if-ok"    "$TMP/t11.log"

echo "[12] fork+execve+wait4: processi figli (M114)"
check "busybox sh forka+execve un ELF esterno" "=== Real musl-libc" "$TMP/t12.log"
check "il figlio gira fino a completamento"    "sum(1..100) = 5050" "$TMP/t12.log"

echo "[13] PATH + symlink: risoluzione comandi (M115)"
check "sh trova 'ls' via PATH→symlink→busybox" "SYSTEM" "$TMP/t13.log"

echo "[14] Dynamic linking via ld-musl (M116)"
check "ELF dinamico caricato+rilocato dall'interprete" "=== Real musl-libc" "$TMP/t14.log"
check "libc condivisa funziona (malloc/float)"          "printf with floats" "$TMP/t14.log"

echo "[15] Thread POSIX: pthread_create/mutex/join (M118)"
check "i 4 thread completano"              "thread 3 done"          "$TMP/t15.log"
check "mutex corretto (counter=4000)"      "counter = 4000"         "$TMP/t15.log"

echo "[16] mmap file-backed + multi-lib dynamic (M119/M120)"
check "programma dinamico multi-lib gira"  "foo_add(20,22)=42"      "$TMP/t16.log"

echo "[17] fork copy-on-write (M121)"
check "child scrive la sua copia"          "child: buf[0]=C"        "$TMP/t17.log"
check "parent isolato (CoW corretto)"      "parent: buf[0]=A"       "$TMP/t17.log"

echo "[18] segnali POSIX: handler + delivery + rt_sigreturn (M122)"
check "handler SIGINT eseguito"            "dopo il segnale: got=2"  "$TMP/t18.log"

echo "[19] demand paging: mmap 256MB lazy (M123)"
check "mmap 256MB lazy + touch sparso"     "mmap 256MB lazy ok: XYZ" "$TMP/t19.log"

echo "[20] pipeline reale a 2 processi: echo | cat (M124/M125)"
check "pipeline cmd1|cmd2 (pipe+dup2+exec+wait)" "PIPELINE-OK" "$TMP/t20.log"

echo "[21] /dev/fb0 framebuffer (open+ioctl+mmap) (M128)"
check "fbdev: risoluzione via ioctl"        "fb: 800x600"               "$TMP/t21.log"
check "fbdev: mmap + disegno"               "fbtest: pattern drawn"     "$TMP/t21.log"

echo "== Risultato: $PASS PASS, $FAIL FAIL =="
[ "$FAIL" -eq 0 ]
