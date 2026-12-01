# BitwigOS

[![Build](https://github.com/mulgikapsad/BitwigOS/actions/workflows/build.yml/badge.svg)](https://github.com/mulgikapsad/BitwigOS/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![Platform: Linux](https://img.shields.io/badge/Platform-Linux-blue.svg)](https://www.debian.org/)
[![Arch: x86_64](https://img.shields.io/badge/Arch-x86__64-lightgrey.svg)]()

Минимальный дистрибутив Linux для работы со звуком и живых выступлений на базе
Bitwig Studio. Основа — Debian stable (netinst, без десктопа). Цель — суперлёгкая
система без лишних компонентов: только Xorg, Openbox, PipeWire, USB audio/MIDI
и набор своих минималистичных утилит.

## Состав

- **xpanel** — панель на Xlib: яркость, громкость, Wi-Fi, батарея, флешки
- **xfiles** — файловый менеджер на Xlib (без тулкитов), со встроенным текстовым редактором и архивами
- **setup.sh** — установщик/настройщик поверх чистого Debian (WM: Openbox)

## Сборка компонентов

На Debian/Ubuntu/Fedora (нужны `build-essential`/`gcc`, `libx11-dev`):

    make            # собрать xpanel и xfiles
    make clean      # очистить

Результат — `.deb` в `components/*/`. На хостах без `dpkg-deb` (например Fedora)
пакеты собираются напрямую через `ar + tar + xz`.

## Установка системы

1. Установите Debian stable netinst (без десктопа, без задач).
2. Скопируйте папку проекта (или релизный архив) на целевую машину.
3. Запустите:

       sudo bash setup.sh [путь/к/bitwig.deb]

   или с переменными:

       sudo AUTOSTART_BITWIG=1 bash setup.sh ./bitwig.deb

4. Перезагрузитесь.

## Переменные окружения

| Переменная | По умолчанию | Описание |
|---|---|---|
| `TARGET_USER` | вызвавший sudo | пользователь автовхода |
| `AUTOSTART_BITWIG` | `0` | запускать Bitwig при входе |
| `CPU_GOVERNOR` | `performance` | режим CPU |
| `FIRMWARE_PKGS` | `firmware-realtek intel-microcode` | прошивки |
| `NONFREE` | `1` | подключать non-free-firmware |
| `WIFI_IFACE` | авто | имя Wi-Fi интерфейса |
| `INSTALL_BITWIG` | `1` | ставить Bitwig если .deb найден |

## Структура

    components/   исходники и сборка xpanel, xfiles
    setup/        setup.sh и модули/хелперы
    docs/         документация
    iso/          конфигурация live-build для сборки ISO (запускается на Debian)
    archive/      оригинальные черновики

## Сборка ISO (remastering)

Конфигурация live-build лежит в `iso/`. На Debian-машине:

    cd iso && lb config && lb build

(требуется `live-build`, `debootstrap`, `xorriso`, `squashfs-tools`).

## Лицензия

MIT. Компоненты на Xlib, без внешних тулкитов.