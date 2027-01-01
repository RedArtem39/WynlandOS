# Программы

## Уже в системе

- Chromium, Firefox и свой браузер на WebKit
- Терминалы, файловый менеджер, музыкальный плеер
- Python 3.14, Node.js 22, clang, make, CMake, git, curl, nano, fish

## leaf

Ставит пакеты из архива Ubuntu 26.04, проверяя подписи и контрольные суммы. Пароль администратора спросит сам.

```bash
leaf update            # обновить списки пакетов
leaf search СЛОВО      # найти
leaf show ПАКЕТ        # сведения
leaf install ПАКЕТ     # поставить
leaf remove ПАКЕТ      # удалить
leaf upgrade           # обновить поставленное
leaf list --installed  # что поставлено
leaf files ПАКЕТ       # файлы пакета
leaf owner ПУТЬ        # чей это файл
```

Без рекомендованных пакетов: `leaf install --no-install-recommends ПАКЕТ`.

## Репозитории

Список в `/etc/leaf/sources`. Кроме Ubuntu там уже есть Mozilla (Firefox) и xtradeb (Chromium).

## Проверенные программы

| Программа | Где проверена |
|---|---|
| Chromium | ноутбук, ПК |
| Firefox | ноутбук |
| KCalc, VLC, GNOME Text Editor, Mousepad | QEMU |

## Программы X11

```bash
xrun xterm
XRUN_SIZE=1600x900 xrun xterm
```

## Программы Windows

В 0.4.0 Wine не входит в образ. Игры проверены только на NVIDIA со [своим образом](8-build.md#образ-с-nvidia): Slime Rancher на RTX 5060 идёт в 2K быстрее 110 кадров в секунду через Wine и DXVK.

## Не работает

- 32-битные программы
- snap-пакеты
- Драйверы и модули ядра Linux: ядро здесь своё
