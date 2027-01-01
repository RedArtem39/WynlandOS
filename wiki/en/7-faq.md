# FAQ

**Is it a Linux distribution?**
No. The Canopy kernel is written from scratch. It understands Linux system calls, so Linux programs run unmodified.

**Then why does `uname` say Linux?**
Many programs check that name and expect Linux.

**What are Canopy, WNL, Zerp, xvlet and leaf?**

| Name | What it is |
|---|---|
| WynlandOS | the whole system |
| Canopy | the kernel |
| WNL | the system layer: kernel, init, login, `ary`, `leaf` |
| Zerp | the Wayland compositor, manages windows |
| xvlet | the shell: bar, dock, launcher, settings |
| leaf | the package manager |

WNL stands for "Wynland is Not Linux".

**Can I install it to a disk?**
Not yet. It only runs from a USB stick.

**Will it touch Windows or Linux on my computer?**
There is no installer, and the system runs from memory and the stick. Still, back up important data before the first run of any experimental system.

**Can I use it as my main system?**
Not yet. It is young and has had no security audit. Do not keep your only copy of important files on it.

**Why does it need 16 GB of RAM?**
The whole system, about 8 GB, is read into memory. Programs need the rest.

**Do I lose my files after a reboot?**
Your home folder, accounts, Wi-Fi networks and `leaf` programs are kept. More: [what is kept](4-first-steps.md#what-is-kept).

**Can I run it in a virtual machine?**
Yes, in QEMU, when built from source: [how to](8-build.md). VirtualBox and VMware have not been tested.

**Do games work?**
Not in the ready 0.4.0 image. With [your own image with NVIDIA](8-build.md#an-image-with-nvidia) one game has been tested: Slime Rancher through Wine.

**What is the license?**
GPL-2.0-or-later. The xvlet shell is separate, under AGPL-3.0.

**How can I help?**
Try it on your hardware and [tell us how it went](https://github.com/RedArtem39/WynlandOS/issues). For code: [CONTRIBUTING.md](https://github.com/RedArtem39/WynlandOS/blob/master/CONTRIBUTING.md).
