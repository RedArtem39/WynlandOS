# The Canopy kernel

Written from scratch in C and assembly. It understands Linux x86_64 system calls, so it runs prebuilt Linux programs. The full list of calls: [docs/syscalls.md](https://github.com/RedArtem39/WynlandOS/blob/master/docs/syscalls.md).

## Processes

- Up to 16 CPU cores
- EEVDF scheduler that respects `nice`
- Threads, futexes, POSIX signals, process groups and sessions
- Copy-on-write `fork()`

A thread inside the kernel keeps its core until it sleeps or yields. The timer only switches user code.

## Memory

- A separate address space for each process
- Pages are allocated on first access
- File `mmap`, a page cache, swap

## Locks

There has been no big kernel lock since 26 December 2026. Each structure has its own:

| Kind | File | When |
|---|---|---|
| spinlock | `spinlock.h` | short sections, no sleeping |
| kmutex | `kmutex.h` | sleeping is allowed |
| krwlock | `krwlock.h` | many readers, one writer |

The locking order is described in `include/wynland/smp.h`. The `lockdep=1` option checks it while the system runs.

## Files

- ext2 with write-back caching
- Permissions, links, paths up to 4096 characters
- `/proc`, `/sys`, `/dev`
- inotify, epoll, eventfd, timerfd, memfd

## Network

- IPv4, TCP, UDP, DHCP, DNS
- Unix sockets with file descriptor passing

## Security

- seccomp-bpf, capabilities, chroot
- Namespaces: user, process, network, mount
- Browser sandboxes and bubblewrap run on these

There has been no independent audit. Known gaps: [SECURITY.md](https://github.com/RedArtem39/WynlandOS/blob/master/SECURITY.md).

## Drivers

| What | Driver |
|---|---|
| Graphics | virtio-gpu, Intel i915, NVIDIA (a module) |
| Disks | AHCI, NVMe: in QEMU only |
| USB | xHCI, keyboards, mice, sticks, phone tethering |
| Network | virtio-net, Intel Wi-Fi, Realtek RTL8125B |
| Sound | Intel HD Audio |
| Power | ACPI through uACPI |

## Modules

```bash
lsmod
ary insmod file.ko
ary rmmod name
```

These are Canopy modules; Linux modules do not fit. Example: [modules/hello.c](https://github.com/RedArtem39/WynlandOS/blob/master/modules/hello.c). Build with `make modules`; the result is in `build/devhost`.

## Not there

- IPv6, 32-bit programs, sleep
- Extended file attributes
- Real file locks: `flock` and `F_SETLK` always report success
