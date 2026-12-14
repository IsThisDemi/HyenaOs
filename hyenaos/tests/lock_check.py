# Record locks (fcntl) and SQLite on HyenaOS.
import fcntl, os, sqlite3, struct, time

ok = True
def check(name, cond):
    global ok
    print(f"  {name:<50} {'ok' if cond else 'FAILED'}", flush=True)
    ok = ok and bool(cond)

FL = "hhxxxxqqixxxx"                                      # struct flock (aarch64)
def getlk(fd, typ, start=0, ln=0):
    r = fcntl.fcntl(fd, fcntl.F_GETLK, struct.pack(FL, typ, 0, start, ln, 0))
    return struct.unpack(FL, r)

print("HyenaOS record-lock test")
path = "/tmp/locktest"
open(path, "wb").write(b"x" * 100)
fd = os.open(path, os.O_RDWR)
fcntl.lockf(fd, fcntl.LOCK_EX, 10, 0)                   # bytes 0-9, write lock
r, w = os.pipe()
pid = os.fork()
if pid == 0:                                            # the child probes the parent's lock
    c = os.open(path, os.O_RDWR)
    res = []
    try: fcntl.lockf(c, fcntl.LOCK_EX | fcntl.LOCK_NB, 10, 0); res.append(0)
    except OSError: res.append(1)
    t, _, s, l, p = getlk(c, fcntl.F_WRLCK)
    res.append(1 if (t == fcntl.F_WRLCK and p == os.getppid() and s == 0 and l == 10) else 0)
    try: fcntl.lockf(c, fcntl.LOCK_EX | fcntl.LOCK_NB, 10, 50); res.append(1)
    except OSError: res.append(0)
    os.write(w, bytes(res)); os._exit(0)
os.waitpid(pid, 0); res = os.read(r, 3)
check("a write lock excludes another process", res[0] == 1)
check("F_GETLK reports the holder and its range", res[1] == 1)
check("other ranges stay free", res[2] == 1)

fcntl.lockf(fd, fcntl.LOCK_UN, 10, 0)
t = getlk(fd, fcntl.F_WRLCK)[0]
check("F_GETLK on a free file: F_UNLCK", t == fcntl.F_UNLCK)

fcntl.lockf(fd, fcntl.LOCK_SH)
pid = os.fork()
if pid == 0:
    c = os.open(path, os.O_RDONLY)
    try: fcntl.lockf(c, fcntl.LOCK_SH | fcntl.LOCK_NB); os._exit(0)
    except OSError: os._exit(1)
_, st = os.waitpid(pid, 0)
check("read locks are shared", os.WEXITSTATUS(st) == 0)

fcntl.lockf(fd, fcntl.LOCK_EX)
other = os.open(path, os.O_RDONLY); os.close(other)    # POSIX: any close drops our locks
pid = os.fork()
if pid == 0:
    c = os.open(path, os.O_RDWR)
    try: fcntl.lockf(c, fcntl.LOCK_EX | fcntl.LOCK_NB); os._exit(0)
    except OSError: os._exit(1)
_, st = os.waitpid(pid, 0)
check("closing another descriptor releases POSIX locks", os.WEXITSTATUS(st) == 0)

a = os.open(path, os.O_RDWR); b = os.open(path, os.O_RDWR)
fcntl.fcntl(a, fcntl.F_OFD_SETLK, struct.pack(FL, fcntl.F_WRLCK, 0, 0, 0, 0))
try: fcntl.fcntl(b, fcntl.F_OFD_SETLK, struct.pack(FL, fcntl.F_WRLCK, 0, 0, 0, 0)); excl = False
except OSError: excl = True
check("OFD locks exclude other descriptions", excl)
os.close(a)
try: fcntl.fcntl(b, fcntl.F_OFD_SETLK, struct.pack(FL, fcntl.F_WRLCK, 0, 0, 0, 0)); freed = True
except OSError: freed = False
check("closing the description frees its OFD lock", freed)

db = "/tmp/locktest.db"
for f in (db, db + "-journal", db + "-wal", db + "-shm"):
    try: os.unlink(f)
    except FileNotFoundError: pass
con = sqlite3.connect(db); con.execute("create table t(x)"); con.commit(); con.close()
kids = []
for k in range(4):
    pid = os.fork()
    if pid == 0:
        c = sqlite3.connect(db, timeout=20)
        for i in range(25):
            c.execute("insert into t values (?)", (k * 100 + i,)); c.commit()
        os._exit(0)
    kids.append(pid)
for p in kids: os.waitpid(p, 0)
n = sqlite3.connect(db).execute("select count(*) from t").fetchone()[0]
check("SQLite: 4 processes x 25 committed inserts", n == 100)
con = sqlite3.connect(db); con.execute("pragma journal_mode=wal")
con.execute("insert into t values (1)"); con.commit()
check("SQLite WAL mode (shared memory + locks)", con.execute("select count(*) from t").fetchone()[0] == 101)
print("PASS" if ok else "FAIL")
