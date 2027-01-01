# First steps

## Right after logging in

- **Wi-Fi**: quick settings in the bar → Wi-Fi.
- **Time zone**: `timezone Region/City`. List: `timezone --list`.
- **Another keyboard layout**: `keyboard add de`, for example. Switch with Alt+Shift.
- **Wallpaper and theme**: in Settings. Colours follow the wallpaper.

The shell's interface is in Russian only for now.

## Keys

| Keys | Action |
|---|---|
| Super | launcher |
| Super+T | Iskra terminal |
| Super+Enter | simple terminal |
| Super+E | files |
| Super+W | browser |
| Super+Q | close the window |
| Super+F | fullscreen |
| Super+arrows | go to the next window over |
| Alt+Tab | switch windows |
| Super+1…0 | workspace 1…10 |
| Super+Alt+1…0 | move the window to a workspace |
| Super+L | lock the screen |
| Ctrl+Alt+Delete | power menu |
| Print | screenshot |
| Shift+Print | screenshot of an area or a window |

Screenshots are saved in `~/Pictures/Screenshots`.

## Infinite canvas

**Alt+G** turns it on and off for the current workspace.

| Action | How |
|---|---|
| Move the view | drag the empty space or scroll |
| Zoom | Ctrl+scroll |
| Move a window | Alt+left button |
| Resize a window | Alt+right button |
| Show all windows | Alt+W |

## Your own keys

```bash
mkdir -p ~/.config/zerp2
cp /etc/zerp2/keybinds.conf ~/.config/zerp2/
nano ~/.config/zerp2/keybinds.conf
```

The format is Hyprland's. This file fully replaces the system one.

## Administrator rights

`ary` works like `sudo`:

```bash
ary COMMAND    # one command as root
ary -s         # a root shell
```

## Accounts

```bash
passwd                # change your password
ary useradd NAME      # a new user
ary useradd -a NAME   # a new administrator
ary userdel -r NAME   # remove an account and its home folder
```

## What is kept

The stick keeps:

- your home folder, except `~/.cache`
- accounts
- Wi-Fi networks
- programs installed with `leaf`

Other changes to system folders are lost after a reboot.

Data is saved every 10 minutes and at shutdown. Save now: `persist save`. Check the state: `persist status`. There is room for up to 2 GB of compressed data.

Writing a new image to the stick deletes this data. Copy what matters first.
