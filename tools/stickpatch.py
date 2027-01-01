#!/usr/bin/env python3
"""
WynlandOS - stickpatch: a patch of tools/livepatch.c onto a live stick
(Windows; asks for the administrator), or onto an image file.

  python tools/stickpatch.py PATCH [IMAGE]     what it did: PATCH.txt

Nothing is written unless every place holds the old bytes (or the new ones
already); all is read back.
"""
import ctypes
import os
import struct
import sys


def records(p):
    d, i, out = open(p, 'rb').read(), 0, []
    while i < len(d):
        at, n = struct.unpack_from('<QI', d, i)
        i += 12
        out.append((at, d[i:i + n], d[i + n:i + 2 * n]))
        i += 2 * n
    return out


def read(f, at, n):
    f.seek(at)
    b = b''
    while len(b) < n:
        c = f.read(n - len(b))
        if not c:
            break
        b += c
    return b


def apply(path, recs):
    with open(path, 'r+b', buffering=0) as f:
        for at, was, now in recs:
            if read(f, at, len(was)) not in (was, now):
                return f'NOT the image this patch is for (at {at}): nothing written'
        for at, _, now in recs:
            f.seek(at)
            f.write(now)
        os.fsync(f.fileno())
        for at, _, now in recs:
            if read(f, at, len(now)) != now:
                return f'READ BACK DIFFERENT at {at}'
    return f'done: {sum(len(r[2]) for r in recs) >> 10} KB in {len(recs)} places, read back the same'


def sticks():
    for i in range(32):
        try:
            with open(f'\\\\.\\PhysicalDrive{i}', 'rb', buffering=0) as f:
                if f.read(512)[:14] == b'WYNLANDOS-DISK':
                    yield f'\\\\.\\PhysicalDrive{i}'
        except OSError:
            pass


if __name__ == '__main__':
    patch = os.path.abspath(sys.argv[1])
    if len(sys.argv) > 2:
        print(apply(sys.argv[2], records(patch)))
    elif not ctypes.windll.shell32.IsUserAnAdmin():
        ctypes.windll.shell32.ShellExecuteW(None, 'runas', sys.executable, f'"{os.path.abspath(__file__)}" "{patch}"', None, 0)
    else:
        try:
            s = list(sticks())
            r = apply(s[0], records(patch)) if len(s) == 1 else f'{len(s)} WynlandOS sticks here, one is needed'
        except Exception as e:
            r = f'failed: {e!r}'
        with open(patch + '.txt', 'w') as f:
            f.write(r + '\n')
