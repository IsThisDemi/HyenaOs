# TCP conformance: loopback servers, refused connections, half-close,
# many concurrent connections and a large download (runs on HyenaOS).
import errno, hashlib, select, socket, ssl, threading, time, urllib.request

ok = True
def check(name, cond):
    global ok
    print(f"  {name:<52} {'ok' if cond else 'FAILED'}", flush=True)
    ok = ok and bool(cond)

print("HyenaOS TCP test")
# 1. loopback echo server, 1 MB through it
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", 0)); srv.listen(8)
port = srv.getsockname()[1]
def echo():
    c, _ = srv.accept()
    while True:
        d = c.recv(65536)
        if not d: break
        c.sendall(d)
    c.close()
th = threading.Thread(target=echo); th.start()
cl = socket.create_connection(("127.0.0.1", port))
blob = bytes(range(256)) * 4096                      # 1 MB
got = bytearray()
def reader():
    while len(got) < len(blob):
        d = cl.recv(65536)
        if not d: break
        got.extend(d)
rt = threading.Thread(target=reader); rt.start()
t0 = time.time(); cl.sendall(blob); rt.join(30); dt = time.time() - t0
check(f"loopback echo of 1 MB ({len(blob) / dt / 1e6:.1f} MB/s)", bytes(got) == blob)
check("getpeername / getsockname", cl.getpeername() == ("127.0.0.1", port) and cl.getsockname()[1] >= 32768)
cl.close(); th.join(5)

# 2. refused: blocking and non-blocking connect
s = socket.socket()
try: s.connect(("127.0.0.1", 1)); r = None
except OSError as e: r = e.errno
check("connect to a closed port: ECONNREFUSED", r == errno.ECONNREFUSED)
s = socket.socket(); s.setblocking(False)
r1 = s.connect_ex(("127.0.0.1", 1))
select.select([], [s], [], 2)
check("non-blocking connect: EINPROGRESS then SO_ERROR", r1 == errno.EINPROGRESS and s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) == errno.ECONNREFUSED)

# 3. half-close: the server still answers after our FIN
srv2 = socket.socket(); srv2.bind(("127.0.0.1", 0)); srv2.listen(1)
def upper():
    c, _ = srv2.accept(); d = b""
    while True:
        x = c.recv(100)
        if not x: break
        d += x
    c.sendall(d.upper()); c.close()
th = threading.Thread(target=upper); th.start()
c = socket.create_connection(srv2.getsockname()); c.sendall(b"half close"); c.shutdown(socket.SHUT_WR)
r = b""
while True:
    x = c.recv(100)
    if not x: break
    r += x
th.join(5)
check("shutdown(SHUT_WR): reply after our FIN, then EOF", r == b"HALF CLOSE")

# 4. many connections at once to the internet
res = []
def get(i):
    try:
        k = socket.create_connection(("example.com", 80), timeout=20)
        k.sendall(b"GET / HTTP/1.0\r\nHost: example.com\r\n\r\n")
        d = b""
        while True:
            x = k.recv(4096)
            if not x: break
            d += x
        res.append(b"200 OK" in d.split(b"\r\n")[0])
    except Exception as e:
        res.append(False)
t0 = time.time()
ts = [threading.Thread(target=get, args=(i,)) for i in range(24)]
[t.start() for t in ts]; [t.join(60) for t in ts]
check(f"24 concurrent HTTP requests ({time.time() - t0:.1f} s)", len(res) == 24 and all(res))

# 5. a large HTTPS download
t0 = time.time()
try:
    data = urllib.request.urlopen("https://dl-cdn.alpinelinux.org/alpine/v3.22/main/aarch64/APKINDEX.tar.gz", timeout=60).read()
    dt = time.time() - t0
    check(f"HTTPS download of {len(data) / 1e6:.1f} MB ({len(data) / dt / 1e6:.1f} MB/s)", len(data) > 500000)
except Exception as e:
    check(f"HTTPS download ({e})", False)
print("PASS" if ok else "FAIL")
