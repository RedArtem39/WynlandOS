# Software

## Included

- Chromium, Firefox and our own WebKit browser
- Terminals, a file manager, a music player
- Python 3.14, Node.js 22, clang, make, CMake, git, curl, nano, fish

## leaf

Installs packages from the Ubuntu 26.04 archive and checks signatures and checksums. It asks for the administrator's password itself.

```bash
leaf update            # refresh the package lists
leaf search WORD       # find
leaf show PACKAGE      # details
leaf install PACKAGE   # install
leaf remove PACKAGE    # remove
leaf upgrade           # upgrade what is installed
leaf list --installed  # what is installed
leaf files PACKAGE     # a package's files
leaf owner PATH        # which package a file is from
```

Without recommended packages: `leaf install --no-install-recommends PACKAGE`.

## Repositories

They are listed in `/etc/leaf/sources`. Besides Ubuntu, Mozilla (Firefox) and xtradeb (Chromium) are already there.

## Tested programs

| Program | Tested on |
|---|---|
| Chromium | laptop, PC |
| Firefox | laptop |
| KCalc, VLC, GNOME Text Editor, Mousepad | QEMU |

## X11 programs

```bash
xrun xterm
XRUN_SIZE=1600x900 xrun xterm
```

## Windows programs

Wine is not in the 0.4.0 image. Games have been tested only on NVIDIA with [your own image](8-build.md#an-image-with-nvidia): Slime Rancher on an RTX 5060 runs in 2K at over 110 frames per second through Wine and DXVK.

## Does not work

- 32-bit programs
- snap packages
- Linux drivers and kernel modules: the kernel is our own
