# Build from source

You need Ubuntu 26.04, native or in WSL2, with KVM.

## Build and run

```bash
git clone https://github.com/RedArtem39/WynlandOS.git
git clone https://github.com/RedArtem39/xvlet-shell.git
cd WynlandOS
./setup.sh      # tools, QEMU, OVMF
make            # kernel, bootloader, disk image
make run-gl     # run in QEMU with 3D
```

`xvlet-shell` must be next to `WynlandOS`, or the image is built without that shell.

## Targets

| Command | What it does |
|---|---|
| `make` | everything |
| `make kernel` | the kernel only |
| `make run-gl` | QEMU with 3D, 4 cores, 3 GB of RAM |
| `make debug` | QEMU waits for GDB on port 1234 |
| `make live` | a USB stick image: `build/wynland-live.img` |
| `make modules` | kernel modules |
| `make nvidia` | the NVIDIA driver |
| `make clean` | delete the whole `build` folder |

## run-gl options

| Option | Default | What it is |
|---|---|---|
| `MEM` | `3072M` | the virtual machine's RAM |
| `SMP` | `4` | number of cores |
| `GPU_ADAPTER` | `NVIDIA` | the Windows graphics card for 3D in WSL2, for example `AMD` |
| `UI` | `gtk` | QEMU's window: `gtk` or `sdl` |
| `AUDIO` | `pa` | sound: `pa`, `wav` or `none` |

## A USB stick image

```bash
make live LIVE_USER=0 LIVE_GPU=1 TIMEZONE=Region/City
```

| Option | What it is |
|---|---|
| `LIVE_USER=0` | no ready account, you create one at the first boot. Without this option there is an account `live` with the password `live` |
| `LIVE_GPU=1` | the Intel graphics driver |
| `LIVE_SIZE_MB` | the system's size in memory, 8192 by default |
| `NVIDIA=1` | the NVIDIA driver, see below |

Write the image: [install to a USB stick](2-install.md#2-write-it).

## Build less

`WITH_WPE=0`, `WITH_GST=0`, `WITH_BROWSERS=0`, `WITH_CAELESTIA=0`, `WITH_DOOM=0` and `WITH_WIFI=0` leave those parts out of the image.

## An image with NVIDIA

```bash
make live NVIDIA=1 LIVE_USER=0 LIVE_GPU=1
```

The build downloads the open driver, firmware and libraries, version 620.73.04, from NVIDIA's own sources.

- Tested on an RTX 5060 only.
- NVIDIA's files are not in the repository or in the released image. Build such an image for yourself.
- If nobody managed to log in on the card, the next boot goes without the driver, and the one after that tries it again.
