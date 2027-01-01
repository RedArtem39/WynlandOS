# Zerp and the shell

**Zerp** manages windows. **xvlet** draws the bar, dock, launcher and settings. They are separate programs.

## Settings

| What | Where |
|---|---|
| Keys | `~/.config/zerp2/keybinds.conf` |
| Keyboard layouts | `~/.config/wynland/keyboard.conf` |
| Resolution | `~/.config/wynland/display.conf` |
| Choice of shell | `~/.config/wynland/desktop` |
| xvlet settings | `~/.config/xvlet/config.json` |

Default keys: [first steps](4-first-steps.md#keys).

## Resolution

```bash
resolution              # current and available
resolution 1920x1080    # change it, the desktop restarts
resolution reset        # back to the original
```

All windows close when it changes.

## Blur

Zerp itself blurs what is behind any see-through window. Programs do not have to do anything.

## Launcher

Opens with Super. The first character changes the mode:

| Character | Mode |
|---|---|
| `>` | shell actions |
| `=` | calculator |
| `:` | emoji |
| `@` | wallpapers |

## Another shell

```bash
mkdir -p ~/.config/wynland
echo caelestia > ~/.config/wynland/desktop    # or xvlet
```

Log out and log in again.

## Control from the terminal

Zerp answers Hyprland's commands:

```bash
hyprctl -j clients               # windows
hyprctl dispatch workspace 2     # workspace 2
```

Not every Hyprland command is supported.

Parts of xvlet:

```bash
quickshell ipc -p /usr/share/xvlet call xvlet launcher
```

Instead of `launcher`: `qs`, `wallpapers`, `session`, `lock`, `settings look`, `dash clock`.

## If the shell does not appear

Its log is `~/.cache/xvlet.log` or `~/.cache/caelestia.log`. After a crash Zerp starts the shell again, up to five tries in all.

xvlet's source code: [xvlet-shell](https://github.com/RedArtem39/xvlet-shell).
