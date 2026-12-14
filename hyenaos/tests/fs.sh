#!/bin/sh
# Filesystem conformance test for HyenaOS (runs on the target with busybox).
pass=0; fail=0
check() { if eval "$2"; then printf '  %-42s ok\n' "$1"; pass=$((pass+1)); else printf '  %-42s FAILED\n' "$1"; fail=$((fail+1)); fi; }
cd /tmp && rm -rf fstest && mkdir fstest && cd fstest || exit 1
echo "HyenaOS filesystem test"
seq 1 200000 > big.txt
check "write 1.2 MB file (indirect blocks)" '[ "$(wc -l < big.txt)" = 200000 ] && [ "$(tail -1 big.txt)" = 200000 ]'
mkdir -p a/b
check "mkdir -p" '[ -d a/b ]'
mv big.txt a/b/renamed.txt
check "rename across directories" '[ ! -e big.txt ] && [ -f a/b/renamed.txt ]'
ln -s a/b/renamed.txt link
check "symlink + readlink" '[ -L link ] && [ "$(readlink link)" = a/b/renamed.txt ]'
check "read through a symlink" '[ "$(head -1 link)" = 1 ]'
ln a/b/renamed.txt hard
check "hard link" '[ "$(stat -c %h hard)" = 2 ]'
mv a c
check "rename a directory" '[ -d c/b ] && [ ! -e a ]'
rm hard link
check "unlink files" '[ ! -e hard ] && [ ! -e link ]'
rmdir c 2>/dev/null
check "rmdir refuses a non-empty dir" '[ -d c ]'
rm -r c
check "rm -r a tree" '[ ! -e c ]'
echo x > f; cp f g; cat f g > h
check "cp and redirection" '[ "$(cat h)" = "x
x" ]'
# shared file contents: other processes see data before the writer closes
(echo first; sleep 2; echo second) > live.txt &
sleep 1
check "data visible while still being written" '[ "$(cat live.txt)" = first ] && [ "$(stat -c %s live.txt)" = 6 ]'
wait
check "complete after the writer closes" '[ "$(wc -l < live.txt)" = 2 ]'
echo keep > gone.txt
exec 3< gone.txt
rm gone.txt
check "read an unlinked file through an open fd" '[ ! -e gone.txt ] && [ "$(cat <&3)" = keep ]'
exec 3<&-
# page cache coherence: closed files stay cached, so every way of changing
# a file on disk must reach readers
echo old > pc.txt; cat pc.txt >/dev/null
echo new > pc.tmp; mv pc.tmp pc.txt
check "rename over a cached file (package update)" '[ "$(cat pc.txt)" = new ]'
ln pc.txt pc.hard; echo both >> pc.hard
check "hard links share one cache entry" '[ "$(cat pc.txt)" = "new
both" ]'
rm pc.txt
check "the other link survives an unlink" '[ "$(cat pc.hard)" = "new
both" ]'
printf '#!/bin/sh\necho one\n' > run.sh; chmod +x run.sh; ./run.sh >/dev/null
printf '#!/bin/sh\necho two\n' > run.sh
check "exec sees a rewritten script" '[ "$(./run.sh)" = two ]'
cp /bin/busybox.static busybox; cp busybox bb2; rm busybox; mv bb2 busybox
check "a recreated binary runs" '[ "$(./busybox echo ok)" = ok ]'
head -c 300000 /dev/urandom > rnd; a=$(md5sum < rnd); dd if=rnd of=rnd2 bs=4096 2>/dev/null
check "large read-ahead copy is exact" '[ "$(md5sum < rnd2)" = "$a" ]'
cd / && rm -rf /tmp/fstest
check "cleanup" '[ ! -e /tmp/fstest ]'
echo "$pass passed, $fail failed"
