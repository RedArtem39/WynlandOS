#!/usr/bin/env python3
"""
WynlandOS - klog: the last boot's kernel log off a live stick, on Windows,
without booting it once more (reads only; asks for the administrator).

  python tools/klog.py [FILE]      build/netlog/stick-klog.log by default
"""
import ctypes
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main(out):
    for i in range(32):
        try:
            with open(f'\\\\.\\PhysicalDrive{i}', 'rb', buffering=0) as f:
                m = f.read(512)
                if m[:14] != b'WYNLANDOS-DISK' or m[0x1DE + 4] != 0x7F:
                    continue
                f.seek(struct.unpack_from('<I', m, 0x1DE + 8)[0] * 512)
                h = f.read(512)
                n = struct.unpack_from('<Q', h, 8)[0] if h[:8] == b'WYNKLOG1' else 0
                n = min(n, (4 << 20) - 512)
                d = b''
                while len(d) < n:
                    b = f.read(1 << 20)
                    if not b:
                        break
                    d += b
                return d[:n] or h
        except OSError:
            continue
    return b'no stick\n'


if __name__ == '__main__':
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'build/netlog/stick-klog.log'))
    if not ctypes.windll.shell32.IsUserAnAdmin():
        ctypes.windll.shell32.ShellExecuteW(None, 'runas', sys.executable, f'"{os.path.abspath(__file__)}" "{out}"', None, 0)
    else:
        with open(out, 'wb') as f:
            f.write(main(out))
