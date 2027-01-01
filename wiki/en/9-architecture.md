# System architecture

## Layers

```
  Programs       Chromium, Firefox, terminal, programs from Ubuntu
  Shell          xvlet or Caelestia (Quickshell)
  Compositor     Zerp 2.0 (Wayland, Qt Quick)
  ─────────────────────────────────────────────  WNL
  Services       wynlogin, wifid, persistd, D-Bus
  init           wynrc
  Kernel         Canopy + drivers
  Bootloader     our own, UEFI
```

Programs talk to the kernel through Linux x86_64 system calls. Libraries, glibc included, come from Ubuntu and Debian.

## Booting from a stick

1. UEFI starts `EFI/BOOT/BOOTX64.EFI`.
2. The bootloader unpacks the system (LZ4) into memory.
3. It loads `kernel.elf` and hands control to the kernel.
4. The kernel brings up memory, CPU cores, drivers and the root filesystem.
5. `wynrc` starts and launches services in parallel.
6. `persist` restores the data saved on the stick.
7. `wynlogin` shows the login screen.
8. After login Zerp starts, and it starts the shell.

## Partitions on the stick

| Partition | What is there |
|---|---|
| 1, FAT | bootloader, kernel, the `logs` folder |
| 2 | the packed system |
| 3 | the kernel log and a slot for another kernel |
| 4 | your data |

## Services

They are described in `/etc/wynrc/services`; the ones to start are listed in `/etc/wynrc/runlevels`. Example:

```ini
description=Wi-Fi
type=daemon
exec=/usr/lib/wynland/wifid
restart=always
after=persist
```

| Key | Meaning |
|---|---|
| `type` | `daemon` keeps running, `oneshot` runs once |
| `need` | does not start without these services |
| `after` | waits for them if they are starting too |
| `when` | a condition to start |
| `restart` | `always`, `on-failure` or `no` |
| `user` | the account it runs as, root by default |

## Repository folders

| Folder | What is there |
|---|---|
| `boot/` | the bootloader |
| `kernel/` | the kernel |
| `drivers/` | drivers |
| `modules/` | loadable modules, NVIDIA included |
| `apps/` | Zerp, login, init, `leaf`, `ary`, files, terminal |
| `tests/` | tests |
| `tools/` | image building and debugging |
| `rootfs/` | files copied into the image |
