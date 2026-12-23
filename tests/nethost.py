#!/usr/bin/python3
# WynlandOS - the other end of tests/nettest.c, on the machine that runs QEMU
# (its user network shows it to the guest as 10.0.2.2). Listens on 127.0.0.1
# only.
#
# Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
import asyncio

def pattern(off, n):
    return bytes((((off + i) * 2654435761 & 0xFFFFFFFF) >> 23) & 0xFF for i in range(n))


BIG = b"".join(pattern(o, 1 << 20) for o in range(0, 16 << 20, 1 << 20))


async def echo(r, w):
    try:
        while b := await r.read(65536):
            w.write(b)
            await w.drain()
        w.close()
    except OSError:
        w.close()


async def send_big(r, w):
    try:
        w.write(BIG)
        await w.drain()
    except OSError:
        pass
    w.close()


async def slow(r, w):
    try:
        w.transport.pause_reading()
        await asyncio.sleep(2)
        w.transport.resume_reading()
        n = s = 0
        while b := await r.read(1 << 20):
            n += len(b)
            s += sum(b)
        w.write(b"%d %d" % (n, s & 0xFFFFFFFF))
        await w.drain()
    except OSError:
        pass
    w.close()


class Udp(asyncio.DatagramProtocol):
    def connection_made(self, t):
        self.t = t

    def datagram_received(self, d, a):
        if d.startswith(b"burst "):
            for _ in range(int(d[6:])):
                self.t.sendto(b"q" * 1200, a)
        else:
            self.t.sendto(d, a)


async def main():
    for port, f in ((9101, echo), (9102, send_big), (9103, slow)):
        await asyncio.start_server(f, "127.0.0.1", port, backlog=1024, limit=1 << 16)
    await asyncio.get_running_loop().create_datagram_endpoint(Udp, ("127.0.0.1", 9104))
    print("ready", flush=True)
    await asyncio.Event().wait()


asyncio.run(main())
