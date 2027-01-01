# Zerp и оболочка

**Zerp** управляет окнами. **xvlet** рисует панель, док, меню и настройки. Это отдельные программы.

## Настройки

| Что | Где |
|---|---|
| Клавиши | `~/.config/zerp2/keybinds.conf` |
| Раскладки | `~/.config/wynland/keyboard.conf` |
| Разрешение | `~/.config/wynland/display.conf` |
| Выбор оболочки | `~/.config/wynland/desktop` |
| Настройки xvlet | `~/.config/xvlet/config.json` |

Клавиши по умолчанию: [первые шаги](4-first-steps.md#клавиши).

## Разрешение

```bash
resolution              # текущее и доступные
resolution 1920x1080    # сменить, рабочий стол перезапустится
resolution reset        # вернуть исходное
```

При смене все окна закроются.

## Размытие

Zerp сам размывает фон под любым полупрозрачным окном. Программам ничего для этого делать не нужно.

## Меню программ

Открывается клавишей Super. Первый символ меняет режим:

| Символ | Режим |
|---|---|
| `>` | действия оболочки |
| `=` | калькулятор |
| `:` | эмодзи |
| `@` | обои |

## Другая оболочка

```bash
mkdir -p ~/.config/wynland
echo caelestia > ~/.config/wynland/desktop    # или xvlet
```

Выйди из системы и войди снова.

## Управление из терминала

Zerp отвечает на команды Hyprland:

```bash
hyprctl -j clients               # окна
hyprctl dispatch workspace 2     # рабочий стол 2
```

Поддерживаются не все команды Hyprland.

Части xvlet:

```bash
quickshell ipc -p /usr/share/xvlet call xvlet launcher
```

Вместо `launcher` можно: `qs`, `wallpapers`, `session`, `lock`, `settings look`, `dash clock`.

## Если оболочка не появилась

Лог лежит в `~/.cache/xvlet.log` или `~/.cache/caelestia.log`. После сбоя Zerp запускает оболочку заново, всего до пяти попыток.

Исходники xvlet: [xvlet-shell](https://github.com/RedArtem39/xvlet-shell).
