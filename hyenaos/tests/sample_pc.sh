#!/bin/sh
# usage: sample_pc.sh PID [N] — where the busiest thread of PID is running:
# samples its user PC N times and names the mapping (library) of each sample.
p=$1; n=${2:-20}
t=$(for d in /proc/$p/task/*; do echo "$(cut -d' ' -f14 $d/stat) ${d##*/}"; done | sort -rn | head -1 | cut -d' ' -f2)
echo "pid $p, busiest thread $t"
i=0
while [ $i -lt $n ]; do
  set -- $(cat /proc/$p/task/$t/syscall)
  if [ "$1" = "-1" ]; then
    pc=$(printf '%d' $3)
    awk -v pc=$pc '{ split($1, r, "-"); s = strtonum("0x" r[1]); e = strtonum("0x" r[2]);
                     if (pc >= s && pc < e) { printf "0x%x  %s +0x%x\n", pc, ($6 ? $6 : "anon"), pc - s; exit } }' /proc/$p/maps
  else echo "in syscall $1"; fi
  i=$((i + 1)); sleep 0.2
done | sort | uniq -c | sort -rn | head -15
