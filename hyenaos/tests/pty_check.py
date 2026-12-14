# pty_check.py — on-target check of pseudo-terminals (/dev/ptmx, /dev/pts/N).
import os, pty
pid, fd = pty.fork()
if pid == 0:
    os.execv("/bin/sh", ["sh", "-c", "echo tty=$(tty); stty size; read x; echo got:$x"])
os.write(fd, b"typed-on-master\n")
out = b""
while True:
    try:
        d = os.read(fd, 1024)
    except OSError:          # EIO once the slave side is gone
        break
    if not d:
        break
    out += d
_, st = os.waitpid(pid, 0)
print(out.decode().replace("\r", ""))
print("exit status", os.waitstatus_to_exitcode(st))
