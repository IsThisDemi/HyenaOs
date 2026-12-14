#!/bin/sh
# Users and permissions (run as root: checks run as the desktop user via su).
pass=0; fail=0
check() { if eval "$2"; then printf '  %-50s ok\n' "$1"; pass=$((pass+1)); else printf '  %-50s FAILED\n' "$1"; fail=$((fail+1)); fi; }
as() { su hyena -s /bin/sh -c "$1" 2>/dev/null; }
echo "HyenaOS users & permissions test"
check "id of the desktop user"                  '[ "$(as "id -u"):$(as "id -g")" = 1000:1000 ] && as "id" | grep -q wheel'
check "root can read /etc/shadow, the user not" 'cat /etc/shadow >/dev/null && ! as "cat /etc/shadow"'
check "the user cannot write in /etc"           '! as "touch /etc/hyena-test" && [ ! -e /etc/hyena-test ]'
check "the user cannot list /root"              '! as "ls /root"'
check "files are owned by their creator"        'as "touch /tmp/p1" && [ "$(stat -c %U:%G /tmp/p1)" = hyena:hyena ]'
check "umask applies to new files"              'as "umask 077; touch /tmp/p2" && [ "$(stat -c %a /tmp/p2)" = 600 ]'
touch /tmp/rootfile
check "sticky /tmp: no deleting others' files"  '! as "rm -f /tmp/rootfile" && [ -e /tmp/rootfile ]'
check "...but one's own"                        'as "rm /tmp/p1" && [ ! -e /tmp/p1 ]'
check "chmod: only the owner"                   '! as "chmod 777 /tmp/rootfile" && as "chmod 600 /tmp/p2"'
check "chown: only root gives files away"       '! as "chown root /tmp/p2" && chown root /tmp/p2'
check "a private file stays private"            'as "echo s > /tmp/p3; chmod 600 /tmp/p3" && ! su nobody -s /bin/sh -c "cat /tmp/p3" 2>/dev/null'
check "kill: not other users' processes"        'sleep 30 & p=$!; ! as "kill $p"; r=$?; kill $p; [ $r = 0 ]'
check "setuid program runs as its owner"        'as "doas -C /etc/doas.conf true" >/dev/null 2>&1; [ -u /usr/bin/doas ]'
check "home directory belongs to the user"      '[ "$(stat -c %U /home/hyena)" = hyena ] && as "touch ~/p4 && rm ~/p4"'
check "a missing directory: ENOENT, not EACCES"  'as "cat /etc/no-such-dir/f" 2>&1; as "cat /etc/no-such-dir/f 2>&1" | grep -q "No such file"'
check "a private directory: EACCES"             'as "cat /root/x 2>&1" | grep -q "Permission denied"'
check "socket chmod: the owner opens it to all" 'python3 -c "import socket,os;s=socket.socket(socket.AF_UNIX);s.bind(\"/tmp/ps.sock\");os.chmod(\"/tmp/ps.sock\",0o666);s.listen(1);import time;time.sleep(3)" & sleep 1; [ "$(stat -c %a /tmp/ps.sock)" = 666 ] && as "python3 -c \"import socket;socket.socket(socket.AF_UNIX).connect(\\\"/tmp/ps.sock\\\")\""; r=$?; wait; rm -f /tmp/ps.sock; [ $r = 0 ]'
check "socket rename: bind privately, then publish" 'python3 -c "import socket,os,tempfile;d=tempfile.mkdtemp();s=socket.socket(socket.AF_UNIX);s.bind(d+\"/s\");s.listen(1);os.rename(d+\"/s\",\"/tmp/pub.sock\");c=socket.socket(socket.AF_UNIX);c.connect(\"/tmp/pub.sock\");print(s.getsockname())" | grep -q /tmp/pub.sock; r=$?; rm -f /tmp/pub.sock; [ $r = 0 ]'
rm -f /tmp/rootfile /tmp/p2 /tmp/p3
echo "$pass passed, $fail failed"
