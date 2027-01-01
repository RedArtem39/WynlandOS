#!/usr/bin/env python3
"""
WynlandOS - games: a Windows game's folder onto a live stick, for Wine there.

  python tools/games.py "C:\\...\\Slime Rancher" [more folders]    (Windows; asks for administrator)

They lie on the stick from 4 GiB on, past the system (2 GiB) and what it
keeps of yours (up to 4 GiB): writing a new image leaves them alone. One
header sector, then a plain tar. On the machine: /usr/bin/games.

Only a stick with WynlandOS on it is written to (its first sector says so),
and only past its 4 GiB. What was there from the last time is replaced.
"""
import ctypes
import os
import struct
import sys
import tarfile
import time
import zlib

AT = 4 << 30
HDR = struct.Struct('<8sQII')          # magic, the tar's length, its crc, this header's crc
MAGIC = b'WYNGAMES'
CHUNK = 4 << 20


class Out:
    """the tar as it is made: whole chunks to the disk, a crc of all"""
    def __init__(self, f, room, total):
        self.f, self.room, self.total = f, room, total
        self.buf, self.n, self.crc, self.t = bytearray(), 0, 0, time.time()

    def write(self, b):
        self.crc = zlib.crc32(b, self.crc)
        self.n += len(b)
        if self.n > self.room:
            raise SystemExit('the stick is too small for it')
        self.buf += b
        while len(self.buf) >= CHUNK:
            self.f.write(bytes(self.buf[:CHUNK]))
            del self.buf[:CHUNK]
            s = time.time() - self.t
            print(f'\r  {self.n >> 20} of about {self.total >> 20} MB, {self.n / 1e6 / max(s, .1):.0f} MB/s   ', end='', flush=True)
        return len(b)

    def end(self):
        self.f.write(bytes(self.buf) + bytes(-len(self.buf) % 512))
        self.buf = bytearray()


def size_of(f, path):
    if os.name != 'nt' or not path.startswith('\\\\.\\'):
        return os.path.getsize(path)
    import msvcrt
    out, got = ctypes.c_uint64(), ctypes.c_uint32()
    ok = ctypes.windll.kernel32.DeviceIoControl(ctypes.c_void_p(msvcrt.get_osfhandle(f.fileno())), 0x7405C, None, 0,
                                                ctypes.byref(out), 8, ctypes.byref(got), None)     # IOCTL_DISK_GET_LENGTH_INFO
    if not ok:
        raise OSError('the disk does not say its size')
    return out.value


def ours(path):
    try:
        with open(path, 'rb', buffering=0) as f:
            s = f.read(512)
            return s[:14] == b'WYNLANDOS-DISK' and s[510:] == b'\x55\xaa' and size_of(f, path)
    except OSError:
        return 0


def write(path, dirs):
    total = sum(os.path.getsize(os.path.join(d, n)) for g in dirs for d, _, ns in os.walk(g) for n in ns)
    with open(path, 'r+b', buffering=0) as f:
        size = size_of(f, path)
        if size < AT + total + (16 << 20):
            raise SystemExit(f'the stick is too small: {size >> 20} MB, needed {(AT + total) >> 20}')
        f.seek(AT)
        f.write(bytes(512))                                # (half-written is not taken for whole)
        o = Out(f, size - AT - 512, total)
        with tarfile.open(fileobj=o, mode='w|', format=tarfile.GNU_FORMAT, bufsize=1 << 20) as t:
            for g in dirs:
                t.add(g, os.path.basename(os.path.normpath(g)))
        o.end()
        print('\n  reading it back...')
        f.seek(AT + 512)
        left, crc = o.n, 0
        while left:
            b = f.read(min(CHUNK, (left + 511) // 512 * 512))
            if not b:
                break
            b = b[:left]
            crc, left = zlib.crc32(b, crc), left - len(b)
        if crc != o.crc or left:
            raise SystemExit('READ BACK DIFFERENT: the stick did not take it')
        h = HDR.pack(MAGIC, o.n, o.crc, 0)[:-4]
        f.seek(AT)
        f.write((h + struct.pack('<I', zlib.crc32(h))).ljust(512, b'\0'))
        os.fsync(f.fileno())
    print(f'  done: {o.n >> 20} MB, read back the same')


def main():
    a = sys.argv[1:]
    disk = None
    if a[:1] == ['--disk']:                                # (a file, for a test)
        disk, a = a[1], a[2:]
    a = [os.path.abspath(d) for d in a]
    if not a or not all(os.path.isdir(d) for d in a):
        raise SystemExit(__doc__)
    if not disk:
        if not ctypes.windll.shell32.IsUserAnAdmin():
            args = ' '.join(f'"{x}"' for x in [os.path.abspath(__file__)] + a)
            r = ctypes.windll.shell32.ShellExecuteW(None, 'runas', sys.executable, args, None, 1)
            raise SystemExit('in the other window' if r > 32 else 'it needs the administrator')
        found = [p for p in (f'\\\\.\\PhysicalDrive{i}' for i in range(32)) if ours(p)]
        if len(found) != 1:
            raise SystemExit('no WynlandOS stick here' if not found else 'more than one WynlandOS stick: leave one')
        disk = found[0]
    elif not ours(disk):
        raise SystemExit('not a WynlandOS stick')
    print(f'{", ".join(os.path.basename(d) for d in a)} -> {disk}')
    write(disk, a)


if __name__ == '__main__':
    code = 0
    try:
        main()
    except SystemExit as e:
        code = e.code
        if isinstance(code, str):
            print(code)
    except Exception as e:
        code = 1
        print(f'{type(e).__name__}: {e}')
    if os.name == 'nt' and '--disk' not in sys.argv and ctypes.windll.shell32.IsUserAnAdmin():
        input('Enter closes this window')
    sys.exit(1 if code else 0)
