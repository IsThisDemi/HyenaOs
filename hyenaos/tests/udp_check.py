# UDP sockets and DNS: per-socket ports and queues, loopback, concurrency.
import socket, time, threading
ok = True
def check(name, cond):
    global ok
    print(f"  {name:<46} {'ok' if cond else 'FAILED'}"); ok = ok and cond
t = time.time(); socket.getaddrinfo("www.mozilla.org", 443); dt = time.time() - t
check(f"DNS lookup ({dt:.2f} s, no retry stalls)", dt < 2.0)
res = {}
def look(h): res[h] = socket.getaddrinfo(h, 443, proto=socket.IPPROTO_TCP)
hosts = ["example.com", "www.mozilla.org", "mozilla.org", "www.google.com", "en.wikipedia.org", "github.com",
         "alpinelinux.org", "dl-cdn.alpinelinux.org"] * 2
t = time.time()
ths = [threading.Thread(target=look, args=(h,)) for h in hosts]; [x.start() for x in ths]; [x.join() for x in ths]
check(f"16 concurrent lookups ({time.time() - t:.2f} s)", len(res) == 8)
a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); a.bind(("127.0.0.1", 5353))
b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for i in range(5): b.sendto(b"msg%d" % i, ("127.0.0.1", 5353))
got = [a.recvfrom(100) for _ in range(5)]
check("loopback: 5 datagrams queued, in order", [g[0] for g in got] == [b"msg%d" % i for i in range(5)])
check("recvfrom reports the sender's port", got[0][1][1] == b.getsockname()[1] and b.getsockname()[1] >= 49152)
b.sendto(b"peek", ("127.0.0.1", 5353))
check("MSG_PEEK leaves the datagram", a.recv(10, socket.MSG_PEEK) == b"peek" and a.recv(10) == b"peek")
c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try: c.bind(("0.0.0.0", 5353)); dup = False
except OSError: dup = True
check("binding a used port: EADDRINUSE", dup)
a.setblocking(False)
try: a.recv(10); eag = False
except BlockingIOError: eag = True
check("non-blocking recv on an empty queue: EAGAIN", eag)
print("PASS" if ok else "FAIL")
