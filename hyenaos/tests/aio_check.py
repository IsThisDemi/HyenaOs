# aio_check.py — on-target check of epoll, AF_UNIX, timers and TLS via Python asyncio.
import asyncio, time, selectors
print("selector:", type(selectors.DefaultSelector()).__name__)

async def main():
    async def handle(r, w):
        data = await r.read(100)
        w.write(data.upper()); await w.drain(); w.close()
    srv = await asyncio.start_unix_server(handle, "/tmp/aio.sock")
    r, w = await asyncio.open_unix_connection("/tmp/aio.sock")
    w.write(b"hello from asyncio"); await w.drain()
    print("unix echo :", (await r.read(100)).decode())
    w.close(); srv.close(); await srv.wait_closed()

    t = time.monotonic()
    await asyncio.gather(*(asyncio.sleep(0.25) for _ in range(20)))
    print("20 timers : %.2f s" % (time.monotonic() - t))

    t = time.monotonic()
    r, w = await asyncio.open_connection("example.com", 443, ssl=True)
    w.write(b"GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n"); await w.drain()
    status = (await r.readline()).decode().strip()
    body = await r.read()
    print("https     : %s, %d bytes in %.2f s" % (status, len(body), time.monotonic() - t))

asyncio.run(main())
