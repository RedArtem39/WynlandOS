# Hardware

## Tested on (0.4.0)

| | ASUS Vivobook 15 laptop (i3-1115G4) | Desktop PC (Ryzen 5 7600X, B650 board) |
|---|---|---|
| Boot from USB | ✅ | ✅ |
| Display | ✅ | ✅ no acceleration |
| 3D | ✅ Intel: OpenGL ES 3.2, Vulkan | NVIDIA RTX 5060: only in [your own image](8-build.md#an-image-with-nvidia) |
| USB: keyboard, mouse, stick | ✅ | ✅ |
| Wi-Fi | ✅ Intel AX201, 2.4 and 5 GHz | not tested |
| Ethernet | no port | ✅ Realtek RTL8125B |
| Android USB tethering | ✅ | not tested |
| Sound | ✅ Intel HD Audio | not tested |
| Battery, lid, Fn keys | ✅ | not needed |

Other hardware may work but has not been tested.

## Graphics cards

| Card | State |
|---|---|
| Intel Tiger Lake | accelerated |
| NVIDIA RTX 5060 | accelerated, but the ready 0.4.0 image does not have the driver: [build your own](8-build.md#an-image-with-nvidia) |
| Others | picture works, no acceleration |

## Network

- Wi-Fi: Intel AX201, WPA2 only
- Ethernet: Realtek RTL8125B only
- Fallback: an Android phone with USB tethering

## Not supported

- Sleep
- Bluetooth
- Touchpads (use a mouse)
- IPv6
- 32-bit programs
- Installing to an internal disk
