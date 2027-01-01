# Install to a USB stick

## What you need

- An x86_64 computer with UEFI
- **16 GB of RAM**: the whole system is read into memory and does not start with less
- A USB stick of 8 GB or more

> Everything on the stick is erased. The computer's own disks are not needed, and nothing is installed on them.

## 1. Download

From the [release page](https://github.com/RedArtem39/WynlandOS/releases/latest):

- `WynlandOS-0.4.0-live.img.xz`
- `WynlandOS-0.4.0-live.img.xz.sha256`

Check the file on Windows (PowerShell) by comparing the result with the contents of `.sha256`:

```powershell
Get-FileHash WynlandOS-0.4.0-live.img.xz
```

On Linux:

```bash
sha256sum -c WynlandOS-0.4.0-live.img.xz.sha256
```

## 2. Write it

**Windows**

1. Unpack the `.img.xz` with [7-Zip](https://www.7-zip.org). You get an `.img` file.
2. Open [Rufus](https://rufus.ie), then choose the stick and the `.img` file.
3. If Rufus asks for a mode, choose **DD**.
4. Press Start.

**Linux**

```bash
xz -dc WynlandOS-0.4.0-live.img.xz | sudo dd of=/dev/sdX bs=4M status=progress
sync
```

Replace `/dev/sdX` with your stick. Find its name with `lsblk`. A wrong name erases another disk.

## 3. Boot

1. Turn **Secure Boot** off in the UEFI settings.
2. Open the boot menu (usually F12, F11, F8 or Esc) and choose the stick in UEFI mode.
3. Wait while the system is read into memory.
4. Create an account.

Leave the stick in until the computer is off: your data is saved to it.

Next: [first steps](4-first-steps.md).
