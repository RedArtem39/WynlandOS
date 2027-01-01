# Troubleshooting

## It does not boot

| What you see | What to do |
|---|---|
| The stick is not in the boot menu | Write it again in **DD** mode, enable UEFI boot |
| A signature or Secure Boot error | Turn Secure Boot off |
| `not enough memory` | 16 GB of RAM is needed |
| `reading the system failed` | Check the checksum, write it again, try another port or stick |
| The splash screen stays for long | Press any key to see the boot text |

## No network

1. Check that your card is on the [hardware](3-hardware.md) list.
2. Wi-Fi: the network must support WPA2. WPA3-only networks do not work.
3. Connect an Android phone with USB tethering.

## Sites do not open, certificate errors

Check the date with `date`. It comes from the computer's clock.

## The time is off by some hours

`timezone Region/City`

## The picture is slow

On cards without acceleration the CPU does the drawing. See the cards in [hardware](3-hardware.md).

## A command is gone after a reboot

A known bug in 0.4.0 with some `leaf` packages. Install it again:

```bash
leaf remove PACKAGE
leaf install PACKAGE
```

## The latest files are gone

The computer was turned off before they were saved. Shut down from the power menu, or run `persist save` first.

## The laptop runs warm

A known limit of 0.4.0: with a terminal open, the CPU stays about a third busy even when idle.

## A service does not work

```bash
rc-status                     # all services
ary rc-service NAME restart   # restart one
```

## Logs

They are on the stick itself in the `logs` folder, which Windows can open too:

| File | What it is |
|---|---|
| `klog-N.log` | the kernel log of the previous run |
| `loader-N.log` | the bootloader log |

The kernel log is put there **at the next boot** from this stick. After a hang, boot once more and then take the file.

## Reporting a problem

Open an [issue](https://github.com/RedArtem39/WynlandOS/issues) with:

1. The WynlandOS version
2. CPU, graphics card, amount of RAM, laptop or board model
3. What you did and what happened
4. Whether it happens again
5. Logs or a photo of the screen

> Logs may contain the names of Wi-Fi networks near you. Remove them before posting.
