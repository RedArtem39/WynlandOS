#!/usr/bin/env python3
"""
WynlandOS - devupdate: Zerp, the shell and Iskra for a running live system,
without flashing an image.

  python3 tools/devupdate.py       build/devhost/update.tar.gz of what is built
  test-wyn up                      on the machine: installs it (build/devhost/update)
  test-wyn up off                  forgets it: the image's own files at the next boot

Kept over reboots by persistd, as leaf's packages are; an image built later
wins (boot.cfg "built=", apps/persist/persistd).
"""
import io
import os
import sys
import tarfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHELL = os.environ.get('XVLET_DIR') or os.path.join(ROOT, '..', 'xvlet-shell')
ISKRA = os.environ.get('ISKRA_DIR') or os.path.join(ROOT, '..', 'Iskra')


def files():
    yield 'build/zerp2.elf', '/usr/bin/zerp2', 0o755
    yield 'apps/zerp2/keybinds.conf', '/etc/zerp2/keybinds.conf', 0o644
    for n in sorted(os.listdir(os.path.join(ROOT, 'apps/zerp2/qml'))):
        if n.endswith('.qml'):
            yield 'apps/zerp2/qml/' + n, '/usr/share/zerp2/qml/' + n, 0o644
    yield 'rootfs/etc/os-release', '/etc/os-release', 0o644
    yield 'rootfs/etc/xdg/fastfetch/config.jsonc', '/etc/xdg/fastfetch/config.jsonc', 0o644
    # the shell's code (its pictures and fonts came with the image)
    yield os.path.join(SHELL, 'shell.qml'), '/usr/share/xvlet/shell.qml', 0o644
    for top in ('components', 'glass', 'lib', 'modules', 'services'):
        for d, dirs, names in os.walk(os.path.join(SHELL, top)):
            dirs.sort()
            for n in sorted(names):
                p = os.path.join(d, n)
                yield p, '/usr/share/xvlet/' + os.path.relpath(p, SHELL).replace(os.sep, '/'), 0o644
    if os.path.exists(os.path.join(ISKRA, 'target/linux/iskra')):
        for n in ('iskra', 'icat'):
            yield os.path.join(ISKRA, 'target/linux', n), '/usr/bin/' + n, 0o755
        yield os.path.join(ISKRA, 'assets/linux/iskra.desktop'), '/usr/share/applications/iskra.desktop', 0o644
        yield os.path.join(ISKRA, 'assets/linux/iskra.png'), '/usr/share/icons/hicolor/256x256/apps/iskra.png', 0o644


def main() -> int:
    now = int(time.time())
    out = os.path.join(ROOT, 'build/devhost/update.tar.gz')
    n = 0
    with tarfile.open(out + '.tmp', 'w:gz', compresslevel=6) as t:
        def add(name, data, mode):
            i = tarfile.TarInfo(name.lstrip('/'))
            i.size, i.mode, i.mtime = len(data), mode, now
            t.addfile(i, io.BytesIO(data))
        add('UPDATE', str(now).encode(), 0o644)
        for src, dest, mode in files():
            with open(os.path.join(ROOT, src), 'rb') as f:
                add(dest, f.read(), mode)
            n += 1
    os.replace(out + '.tmp', out)
    with open(os.path.join(ROOT, 'tools/devupdate-install.py'), 'rb') as f, \
            open(os.path.join(ROOT, 'build/devhost/update'), 'wb') as g:
        g.write(f.read().replace(b'\r\n', b'\n'))     # what `test-wyn up` runs
    print(f'{out}: {n} files, {os.path.getsize(out) / 1e6:.1f} MB')
    return 0


if __name__ == '__main__':
    sys.exit(main())
