# Сборка из исходников

Нужна Ubuntu 26.04: обычная или в WSL2, с KVM.

## Собрать и запустить

```bash
git clone https://github.com/RedArtem39/WynlandOS.git
git clone https://github.com/RedArtem39/xvlet-shell.git
cd WynlandOS
./setup.sh      # инструменты, QEMU, OVMF
make            # ядро, загрузчик, образ диска
make run-gl     # запуск в QEMU с 3D
```

`xvlet-shell` должна лежать рядом с `WynlandOS`, иначе образ соберётся без этой оболочки.

## Цели

| Команда | Что делает |
|---|---|
| `make` | всё сразу |
| `make kernel` | только ядро |
| `make run-gl` | QEMU с 3D, 4 ядра, 3 ГБ памяти |
| `make debug` | QEMU ждёт GDB на порту 1234 |
| `make live` | образ для флешки: `build/wynland-live.img` |
| `make modules` | модули ядра |
| `make nvidia` | драйвер NVIDIA |
| `make clean` | удалить всю папку `build` |

## Параметры run-gl

| Параметр | По умолчанию | Что это |
|---|---|---|
| `MEM` | `3072M` | память виртуальной машины |
| `SMP` | `4` | число ядер |
| `GPU_ADAPTER` | `NVIDIA` | видеокарта Windows для 3D в WSL2, например `AMD` |
| `UI` | `gtk` | окно QEMU: `gtk` или `sdl` |
| `AUDIO` | `pa` | звук: `pa`, `wav` или `none` |

## Образ для флешки

```bash
make live LIVE_USER=0 LIVE_GPU=1 TIMEZONE=Регион/Город
```

| Параметр | Что это |
|---|---|
| `LIVE_USER=0` | без готового аккаунта, он создаётся при первой загрузке. Без этого параметра будет аккаунт `live` с паролем `live` |
| `LIVE_GPU=1` | драйвер видеокарты Intel |
| `LIVE_SIZE_MB` | размер системы в памяти, по умолчанию 8192 |
| `NVIDIA=1` | драйвер NVIDIA, см. ниже |

Записать образ: [установка на флешку](2-install.md#2-записать).

## Собрать меньше

`WITH_WPE=0`, `WITH_GST=0`, `WITH_BROWSERS=0`, `WITH_CAELESTIA=0`, `WITH_DOOM=0`, `WITH_WIFI=0` убирают из образа соответствующие части.

## Образ с NVIDIA

```bash
make live NVIDIA=1 LIVE_USER=0 LIVE_GPU=1
```

Сборка сама скачает с серверов NVIDIA открытый драйвер, прошивку и библиотеки версии 620.73.04.

- Проверено только на RTX 5060.
- Файлы NVIDIA не входят в репозиторий и в готовый релиз. Такой образ собирай для себя.
- Если на видеокарте никто не смог войти в систему, следующая загрузка пойдёт без драйвера, а та, что после неё, снова попробует с ним.
