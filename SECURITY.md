# Security policy

## What WynlandOS is, and is not, yet

WynlandOS is a young operating system, written from scratch and developed
by one maintainer. It has real security mechanisms: separate address
spaces, users and permissions, W^X, seccomp-bpf, namespaces, a sandbox
that Chromium's own uses. They are not yet hardened or audited, though.
Do not trust it with data or machines that matter. Treat a live stick as a
test system.

Known gaps, which need no report:

- no Secure Boot, no measured boot, no disk encryption;
- the kernel's fine-grained locks are new (the one big lock went in December
  2026) and it has seen no fuzzing: denial of service (hangs, crashes) from a local program is
  expected to be possible;
- no KASLR, no SMAP/SMEP enforcement everywhere, no stack canaries in the
  kernel;
- no mitigations for Spectre and the like in the kernel;
- Bluetooth is a stub, and Wi-Fi is WPA2 only.

## Supported versions

Only the latest code on the `master` branch and the newest published image
get fixes. Older commits and images are not patched.

## What to report

Please report anything that breaks a boundary the system claims to keep:

- a program without privileges gaining root, another user's files, or
  kernel memory: a system call, `/proc`, `/sys`, a device node, `mmap`, a
  signal, a socket;
- escaping the sandbox (seccomp, namespaces, `no_new_privs`), or getting
  around W^X;
- passwords and accounts: `ary`, `wynlogin`, `chkpwd`, the lock screen,
  `/etc/shadow`;
- the network stack (TCP/IP, DNS, DHCP, TLS, Wi-Fi) taking harm from
  outside the machine: a crafted packet, a rogue access point, a server;
- `leaf` installing a package that is not what its repository signed or
  served;
- the live image's persistence (the data area on the stick) exposing or
  corrupting what it keeps.

Ordinary bugs (a crash with no security impact, a program that does not
run) go to the normal issue tracker.

## How to report

Open an [issue](https://github.com/RedArtem39/WynlandOS/issues) and put
**[security]** at the start of its title. Issues are the one place the
maintainer reads; there is no e-mail contact.

Please include:

- what the problem is, and what an attacker gains;
- the commit or image it affects;
- steps to reproduce it: a program, a command, a packet capture. A proof
  of concept that shows the boundary crossed is enough; there is no need
  to weaponise it;
- whether it needs local access, a user account, or only the network.

If you would rather not describe it in public, open an issue that only
says you found a security problem, and the details can go through a
private GitHub security advisory.

## What happens next

This is a project maintained in spare time, so the times below are goals,
not promises:

- an answer within **7 days**;
- a fix, or a plan for one, within **30 days** for serious issues;
- the fix on `master` and in the next image, crediting you in the commit
  (unless you prefer not to be named).

**There is no bug bounty.** The project has no money to pay for reports;
what it can give is the credit, and a thank-you.

## Code from other projects

Some parts come from other projects: uACPI (the AML interpreter), ports
of OpenBSD drivers, and the Ubuntu and Debian programs the system runs.
If the flaw is in that code itself, please also report it to that project.
If the flaw is in how WynlandOS uses it, report it here.
