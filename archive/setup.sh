#!/usr/bin/env bash
# Минимальный Debian для Bitwig Studio: Xorg + Openbox + PipeWire + USB audio/MIDI.
# Автовход на tty1 -> startx -> Openbox. Запускается на чистом Debian 13 (trixie).
#
# Использование:
#   sudo bash setup.sh
#
# Рядом со скриптом должны лежать (оба необязательны):
#   bitwig.deb        установщик Bitwig Studio
#   xpanel_*.deb      панель (собирается build-deb.sh)
#   xfiles_*.deb      файловый менеджер (обязателен)
#
# Можно указать другой файл Bitwig явно: sudo bash setup.sh /путь/к/файлу.deb
#
# Панель из xpanel_*.deb ставится в систему (/usr/bin/xpanel) и
# запускается при входе. Файловый менеджер из xfiles_*.deb ставится в
# /usr/bin/xfiles.
#
# Переменные окружения (необязательно):
#   TARGET_USER=имя        пользователь для автовхода (по умолчанию тот, кто вызвал sudo)
#   AUTOSTART_BITWIG=1     запускать Bitwig автоматически (по умолчанию запускается только xterm)
#   CPU_GOVERNOR=имя       режим процессора (по умолчанию performance)
#   FIRMWARE_PKGS="..."    пакеты прошивок (по умолчанию для Lenovo IdeaPad 110S)
#
# Скрипт можно запускать повторно, он не дублирует свои настройки.

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
  echo "Запустите через sudo: sudo bash $0" >&2
  exit 1
fi

TARGET_USER="${TARGET_USER:-${SUDO_USER:-}}"
if [[ -z "$TARGET_USER" || "$TARGET_USER" == "root" ]]; then
  echo "Не удалось определить обычного пользователя. Запустите так:" >&2
  echo "  sudo TARGET_USER=имя bash $0" >&2
  exit 1
fi
if ! id "$TARGET_USER" &>/dev/null; then
  echo "Пользователь '$TARGET_USER' не существует." >&2
  exit 1
fi

USER_HOME="$(getent passwd "$TARGET_USER" | cut -d: -f6)"
SCRIPT_DIR="$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")"
BITWIG_DEB="${1:-}"
# Без аргумента ищем bitwig.deb рядом со скриптом
if [[ -z "$BITWIG_DEB" && -f "$SCRIPT_DIR/bitwig.deb" ]]; then
  BITWIG_DEB="$SCRIPT_DIR/bitwig.deb"
fi

if [[ -n "$BITWIG_DEB" && ! -f "$BITWIG_DEB" ]]; then
  echo "Файл не найден: $BITWIG_DEB" >&2
  exit 1
fi
[[ -n "$BITWIG_DEB" ]] && BITWIG_DEB="$(readlink -f "$BITWIG_DEB")"

export DEBIAN_FRONTEND=noninteractive
APT=(apt-get install -y --no-install-recommends)

echo "==> [1/7] Обновление списков пакетов"
apt-get update

echo "==> [1b/7] Прошивки (non-free-firmware)"
# Подключаем раздел non-free-firmware, если он ещё не подключён.
if ! grep -rqs "non-free-firmware" /etc/apt/sources.list /etc/apt/sources.list.d/ 2>/dev/null; then
  for f in /etc/apt/sources.list.d/*.sources; do
    if [[ -f "$f" ]]; then
      sed -i '/^Components:/{/non-free-firmware/!s/main/main non-free-firmware/}' "$f"
    fi
  done
  if [[ -f /etc/apt/sources.list ]]; then
    sed -i '/^deb /{/non-free-firmware/!s/ main/ main non-free-firmware/}' /etc/apt/sources.list
  fi
  apt-get update
fi

# Прошивки и микрокод только под Lenovo IdeaPad 110S (Celeron N3060, Intel HD 400,
# Wi-Fi Realtek RTL8821AE):
#   firmware-realtek: прошивка Wi-Fi rtl8821ae (и Bluetooth Realtek, если он там есть)
#   intel-microcode: обновления микрокода процессора Intel
# Прошивки видео (i915) и звука для этой платформы не нужны.
# Для другого железа задайте свой список: FIRMWARE_PKGS="firmware-iwlwifi intel-microcode"
FIRMWARE_PKGS="${FIRMWARE_PKGS:-firmware-realtek intel-microcode}"
for pkg in $FIRMWARE_PKGS; do
  "${APT[@]}" "$pkg" || echo "    (пакет $pkg не установился, пропускаю)"
done

echo "==> [2/7] Графика: Xorg + Openbox"
"${APT[@]}" \
  xserver-xorg-core xserver-xorg-input-libinput xinit x11-xserver-utils \
  libgl1-mesa-dri openbox xterm \
  dbus-user-session dbus-x11 libpam-systemd \
  fonts-dejavu-core xfonts-base xdg-utils \
  ntfs-3g sudo

# Утилиты, которые вызывает xfiles для архивов (отдельных программ для
# пользователя нет). Ставятся по одной: если какого-то пакета нет
# в репозитории, скрипт не падает, а пропускает его.
echo "    Утилиты для архивов в xfiles"
for pkg in zip unzip p7zip-full 7zip tar binutils; do
  "${APT[@]}" "$pkg" || echo "    (пакет $pkg не установился, пропускаю)"
done

# Библиотеки, которые часто требуются VST3/VST2/CLAP-плагинам (JUCE и др.).
# GTK и WebKit намеренно не ставятся. Недоступные пакеты пропускаются.
echo "    Библиотеки для VST/CLAP-плагинов"
for pkg in libasound2t64 libcurl4t64 libssl3t64 libfreetype6 libfontconfig1 \
           libpng16-16t64 libjpeg62-turbo zlib1g \
           libx11-6 libxext6 libxrandr2 libxinerama1 libxcursor1 libxcomposite1 \
           libxrender1 libxfixes3 libxi6 libxcb1 libxcb-util1 libxkbcommon0 libxkbcommon-x11-0 \
           libgl1 libglu1-mesa libegl1 libsndfile1 libfftw3-double3 libfftw3-single3; do
  "${APT[@]}" "$pkg" || echo "    (пакет $pkg не установился, пропускаю)"
done

echo "==> [2b/7] Сеть и панель: wpa_supplicant (wpa-roam) + xpanel"
# Wi-Fi управляется только через wpa_cli (NetworkManager не ставится).
"${APT[@]}" wpasupplicant || echo "    (wpasupplicant не установился, пропускаю)"
getent group netdev >/dev/null || groupadd -r netdev

# Wi-Fi: установщик Debian пишет в /etc/network/interfaces строки wpa-ssid/wpa-psk.
# В этом режиме wpa_supplicant запускается без группы для управляющего сокета
# (по документации wpa_supplicant доступ получает только root), поэтому
# wpa_cli и панель работать не могут. Переводим Wi-Fi на штатный режим wpa-roam
# (README.Debian пакета wpasupplicant): сокет доступен группе netdev, сети
# сохраняются, адрес по DHCP получает ifupdown, когда wpa_supplicant подключился.
# Изменения применяются после перезагрузки (скрипт не обрывает текущую сеть).
_wifi_opt() {  # значение опции $1 из блока "iface <wl> inet ..." в interfaces
  awk -v ifc="$WL" -v key="$1" '
    $1=="iface" { in_s = ($2==ifc && $3=="inet"); next }
    $1 ~ /^(auto|allow-[a-z-]+|mapping|source|source-directory|no-auto-down|no-scripts)$/ { in_s=0; next }
    in_s && $1==key { sub(/^[ \t]*[^ \t]+[ \t]+/, ""); sub(/[ \t\r]+$/, ""); print; exit }
  ' "$IFACES"
}

setup_wifi_roam() {
  IFACES="${IFACES_FILE:-/etc/network/interfaces}"
  local conf="${WPA_CONF_FILE:-/etc/wpa_supplicant/wpa_supplicant.conf}"
  WL="${WIFI_IFACE:-}"
  if [[ -z "$WL" ]]; then
    local d
    for d in /sys/class/net/*/wireless; do
      [[ -d "$d" ]] || continue
      WL="$(basename "$(dirname "$d")")"
      break
    done
  fi
  if [[ -z "$WL" ]]; then
    echo "    Wi-Fi адаптер не найден, настройка Wi-Fi пропущена."
    return 0
  fi
  if systemctl is-enabled NetworkManager >/dev/null 2>&1; then
    echo "    Сетью управляет NetworkManager, настройку Wi-Fi не трогаю."
    return 0
  fi
  if [[ ! -f "$IFACES" ]]; then
    echo "    Файл $IFACES не найден, настройка Wi-Fi пропущена."
    return 0
  fi
  if grep -Eq '^[[:space:]]*wpa-roam[[:space:]]' "$IFACES"; then
    echo "    Wi-Fi ($WL) уже настроен в режиме wpa-roam."
    return 0
  fi

  # Сеть, которую выбрали при установке системы
  local ssid psk block=""
  ssid="$(_wifi_opt wpa-ssid)"
  psk="$(_wifi_opt wpa-psk)"
  [[ -n "$psk" ]] || psk="$(_wifi_opt wpa-passphrase)"
  [[ "$ssid" == \"*\" ]] && ssid="${ssid:1:${#ssid}-2}"
  [[ "$psk" == \"*\" ]] && psk="${psk:1:${#psk}-2}"

  if [[ -n "$ssid" ]]; then
    local hex hashed
    hex="$(printf '%s' "$ssid" | od -An -v -tx1 | tr -d ' \n')"
    if [[ -z "$psk" ]]; then
      block=$'\nnetwork={\n\tssid='"$hex"$'\n\tkey_mgmt=NONE\n}\n'
    elif [[ "$psk" =~ ^[0-9A-Fa-f]{64}$ ]]; then
      block=$'\nnetwork={\n\tssid='"$hex"$'\n\tpsk='"$psk"$'\n}\n'
    elif (( ${#psk} >= 8 && ${#psk} <= 63 )); then
      hashed="$(wpa_passphrase "$ssid" "$psk" 2>/dev/null \
                | awk -F= '$1 ~ /^[ \t]*psk$/ { print $2 }')"
      if [[ ! "$hashed" =~ ^[0-9A-Fa-f]{64}$ ]]; then
        echo "    Не удалось обработать пароль Wi-Fi, настройка сети не изменена."
        return 0
      fi
      block=$'\nnetwork={\n\tssid='"$hex"$'\n\tpsk='"$hashed"$'\n}\n'
    else
      echo "    Пароль Wi-Fi в $IFACES не похож на ключ WPA, настройка сети не изменена."
      return 0
    fi
  fi

  # Конфигурация wpa_supplicant: сокет для группы netdev, сохранение сетей из панели
  mkdir -p "$(dirname "$conf")"
  if [[ -s "$conf" ]] && grep -q '^[[:space:]]*network=' "$conf"; then
    echo "    $conf уже содержит сети, оставляю как есть."
    echo "    В нём должны быть строки: ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev"
    echo "    и update_config=1 (иначе панель не сможет управлять сетью)."
  else
    [[ ! -e "$conf" || -e "$conf.bitwig-backup" ]] || cp -p "$conf" "$conf.bitwig-backup"
    ( umask 077
      {
        echo "# Создано setup.sh (режим wpa-roam, см. README.Debian пакета wpasupplicant)."
        echo "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev"
        echo "update_config=1"
        printf '%s' "$block"
      } > "$conf" )
    chmod 600 "$conf"
  fi

  # /etc/network/interfaces: убираем блок интерфейса с wpa-ssid/wpa-psk
  # и добавляем блок wpa-roam. Адрес по DHCP получает блок "default".
  [[ -e "$IFACES.bitwig-backup" ]] || cp -p "$IFACES" "$IFACES.bitwig-backup"
  local tmp
  tmp="$(mktemp)"
  awk -v ifc="$WL" '
    $1=="iface" { drop = ($2==ifc && $3=="inet"); if (!drop) print; next }
    $1 ~ /^(auto|allow-[a-z-]+|mapping|source|source-directory|no-auto-down|no-scripts)$/ { drop=0; print; next }
    drop { next }
    { print }
  ' "$IFACES" > "$tmp"
  {
    echo
    echo "# Wi-Fi: wpa_supplicant в режиме wpa-roam (настроено setup.sh)."
    echo "# Сети добавляются и сохраняются из панели; адрес по DHCP получает блок default."
    grep -Eq "^[[:space:]]*(auto|allow-hotplug)[[:space:]]+.*\b$WL\b" "$tmp" || echo "allow-hotplug $WL"
    echo "iface $WL inet manual"
    printf '\twpa-roam %s\n' "$conf"
    echo
    grep -Eq '^[[:space:]]*iface[[:space:]]+default[[:space:]]' "$tmp" || echo "iface default inet dhcp"
  } >> "$tmp"
  install -m 644 "$tmp" "$IFACES"
  rm -f "$tmp"
  echo "    Wi-Fi ($WL): wpa-roam настроен. Изменения вступят в силу после перезагрузки."
}

setup_wifi_roam
if ! command -v dhclient >/dev/null && ! command -v dhcpcd >/dev/null && ! command -v udhcpc >/dev/null; then
  echo "    ВНИМАНИЕ: DHCP-клиент не найден, адрес по Wi-Fi может не выдаваться."
fi

# Готовый пакет панели ищем рядом со скриптом. apt сам подтянет его зависимости.
PANEL_DEB="$(ls -1 "$SCRIPT_DIR"/xpanel_*.deb 2>/dev/null | sort -V | tail -n1 || true)"
if [[ -n "$PANEL_DEB" ]]; then
  echo "    Устанавливаю панель: $PANEL_DEB"
  apt-get install -y --no-install-recommends --reinstall "$PANEL_DEB" \
    || echo "    (панель не установилась, пропускаю)"
else
  echo "    xpanel_*.deb рядом со скриптом не найден, панель не ставится."
fi

# Файловый менеджер xfiles (Xlib, без зависимостей) — тоже готовым пакетом рядом со скриптом.
FM_DEB="$(ls -1 "$SCRIPT_DIR"/xfiles_*.deb 2>/dev/null | sort -V | tail -n1 || true)"
if [[ -n "$FM_DEB" ]]; then
  echo "    Устанавливаю файловый менеджер: $FM_DEB"
  apt-get install -y --no-install-recommends --reinstall "$FM_DEB" \
    || { echo "ОШИБКА: xfiles не установился." >&2; exit 1; }
else
  echo "ОШИБКА: xfiles_*.deb рядом со скриптом не найден (файловый менеджер обязателен)." >&2
  exit 1
fi

echo "==> [3/7] Звук: PipeWire + USB-аудио и MIDI"
# USB-аудио и USB-MIDI обслуживает ядро (snd-usb-audio), отдельные драйверы не нужны.
# alsa-utils: aconnect, amidi, aplay. usbutils: lsusb.
"${APT[@]}" \
  pipewire pipewire-audio pipewire-alsa pipewire-pulse pipewire-jack wireplumber \
  alsa-utils usbutils rtkit
systemctl --global enable pipewire.socket pipewire-pulse.socket wireplumber.service \
  2>/dev/null || true

# Клавиши громкости: volume-key up|down|mute. Действует на устройство вывода по
# умолчанию (USB-карта, если она подключена, иначе встроенная: выбор делает
# WirePlumber, см. ниже). После изменения будит панель сигналом SIGUSR1, чтобы
# значение на ней обновилось сразу, а не через несколько секунд.
cat > /usr/local/bin/volume-key <<'EOF_VOL'
#!/bin/sh
case "$1" in
  up)   wpctl set-mute @DEFAULT_AUDIO_SINK@ 0
        wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+ ;;
  down) wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%- ;;
  mute) wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle ;;
  *)    echo "Использование: $0 up|down|mute" >&2; exit 2 ;;
esac
pidfile="${XDG_RUNTIME_DIR:-/tmp}/xpanel-$(id -u).pid"
if [ -r "$pidfile" ]; then kill -USR1 "$(cat "$pidfile")" 2>/dev/null; fi
exit 0
EOF_VOL
chmod 755 /usr/local/bin/volume-key
rm -f /usr/local/bin/sound-ctl   # старый помощник для пунктов меню, больше не нужен

# Автопереключение звука: USB-звуковые карты получают приоритет выше встроенной.
# Подключили USB-карту: звук идёт через неё; отключили: возвращается на встроенную.
# (WirePlumber 0.5: фрагмент конфигурации. Работает, пока устройство по умолчанию
# не выбрано вручную через wpctl set-default или микшер: тогда выбор запоминается.)
mkdir -p /etc/wireplumber/wireplumber.conf.d
cat > /etc/wireplumber/wireplumber.conf.d/51-usb-audio-priority.conf <<'EOF'
monitor.alsa.rules = [
  {
    matches = [
      { node.name = "~alsa_output.usb-.*" }
      { node.name = "~alsa_input.usb-.*" }
    ]
    actions = {
      update-props = {
        priority.session = 3000
        priority.driver = 3000
      }
    }
  }
]
EOF

echo "==> [4/7] Права реального времени и настройки для аудио (пользователь $TARGET_USER)"
adduser "$TARGET_USER" audio >/dev/null
# video: регулировка яркости из панели без sudo (панель пишет в sysfs напрямую)
adduser "$TARGET_USER" video >/dev/null
# Файл яркости по умолчанию доступен только root: даём запись группе video.
# (Пакет brightnessctl в Debian этого правила не содержит, поэтому свое.)
cat > /etc/udev/rules.d/90-backlight-video.rules <<'EOF_UDEV'
SUBSYSTEM=="backlight", ACTION=="add", RUN+="/bin/chgrp video /sys/class/backlight/%k/brightness", RUN+="/bin/chmod g+w /sys/class/backlight/%k/brightness"
EOF_UDEV
udevadm control --reload 2>/dev/null || true
udevadm trigger --subsystem-match=backlight --action=add 2>/dev/null || true
# Автомонтирование USB-флешек: udev-правило + небольшой скрипт. Монтирование идёт
# через systemd-mount (то есть в системном пространстве имён, а не в песочнице udev)
# и не требует ни polkit, ни udisks, ни графической программы.
# Флешка появляется в /media/<метка>; владельцем файлов на FAT/exFAT/NTFS становится $TARGET_USER.
if ! command -v systemd-mount >/dev/null; then
  echo "    Внимание: systemd-mount не найден, автомонтирование флешек не будет работать."
fi
cat > /usr/local/sbin/usb-automount <<'EOF_AUTOMOUNT'
#!/bin/sh
# usb-automount add|remove <имя устройства, например sdb1>   (вызывается из udev)
PATH=/usr/sbin:/usr/bin:/sbin:/bin
OWNER_USER="@OWNER_USER@"
action="$1"
name="$2"
dev="/dev/$name"
log() { logger -t usb-automount -- "$*" 2>/dev/null; }

case "$action" in
add)
    fstype="$(blkid -o value -s TYPE "$dev" 2>/dev/null)"
    [ -n "$fstype" ] || exit 0
    case "$fstype" in
        swap|crypto_LUKS|LVM2_member|linux_raid_member|zfs_member) exit 0 ;;
    esac
    # уже смонтировано (например, вручную): ничего не делаем
    if grep -q "^$dev " /proc/mounts; then exit 0; fi
    label="$(blkid -o value -s LABEL "$dev" 2>/dev/null)"
    [ -n "$label" ] || label="$(blkid -o value -s UUID "$dev" 2>/dev/null)"
    [ -n "$label" ] || label="$name"
    # в имени каталога убираем только опасное (управляющие символы, «/» и пробелы);
    # кириллица и прочие буквы остаются как есть
    dirname="$(printf '%s' "$label" | tr -d '\001-\037' | tr '/ ' '__' | sed 's/^\.*//')"
    [ -n "$dirname" ] || dirname="$name"
    mp="/media/$dirname"
    # такое имя уже занято другим устройством
    if grep -q " $mp " /proc/mounts; then mp="/media/$dirname-$name"; fi
    own=""
    opts=""
    case "$fstype" in
        vfat|msdos) own="--owner=$OWNER_USER"; opts="flush,fmask=0133,dmask=0022" ;;
        exfat|ntfs|ntfs3) own="--owner=$OWNER_USER"; opts="fmask=0133,dmask=0022" ;;
        udf|iso9660) own="--owner=$OWNER_USER" ;;
    esac
    if [ -n "$opts" ]; then
        systemd-mount --no-block --collect $own -o "$opts" "$dev" "$mp"
    else
        systemd-mount --no-block --collect $own "$dev" "$mp"
    fi
    log "$dev ($fstype) -> $mp (код $?)"
    ;;
remove)
    # после извлечения устройства снимаем «осиротевшую» точку монтирования
    mp="$(awk -v d="$dev" '$1==d && index($2,"/media/")==1 {print $2}' /proc/mounts | head -n 1)"
    [ -n "$mp" ] || exit 0
    systemd-mount --umount "$mp" >/dev/null 2>&1
    log "$dev извлечено, размонтировано $mp"
    ;;
esac
exit 0
EOF_AUTOMOUNT
sed -i "s|@OWNER_USER@|$TARGET_USER|" /usr/local/sbin/usb-automount
chmod 755 /usr/local/sbin/usb-automount
cat > /etc/udev/rules.d/99-usb-automount.rules <<'EOF_UDEV2'
# Только флешки и внешние диски на шине USB, и только разделы с файловой системой.
ACTION=="add", SUBSYSTEM=="block", SUBSYSTEMS=="usb", ENV{ID_FS_USAGE}=="filesystem", RUN+="/usr/local/sbin/usb-automount add %k"
ACTION=="remove", SUBSYSTEM=="block", ENV{ID_FS_USAGE}=="filesystem", RUN+="/usr/local/sbin/usb-automount remove %k"
EOF_UDEV2
mkdir -p /media
udevadm control --reload 2>/dev/null || true
# Безопасное извлечение флешки из панели. Размонтировать должен root, поэтому есть
# отдельный скрипт и одно правило sudo (без пароля) только для него.
cat > /usr/local/sbin/usb-eject <<'EOF_EJECT'
#!/bin/sh
# usb-eject /media/<имя>: размонтирует все разделы этой USB-флешки и отключает её.
PATH=/usr/sbin:/usr/bin:/sbin:/bin
mp="$1"
case "$mp" in /media/?*) ;; *) echo "Not a mount point under /media" >&2; exit 1 ;; esac
case "$mp" in */../*|*/..) echo "Bad path" >&2; exit 1 ;; esac
dev="$(awk -v m="$mp" '$2==m {d=$1} END{print d}' /proc/mounts)"
case "$dev" in /dev/*) ;; *) echo "Not mounted" >&2; exit 1 ;; esac
base="${dev#/dev/}"
sys="$(readlink -f "/sys/class/block/$base")"
[ -d "$sys" ] || { echo "Unknown device" >&2; exit 1; }
if [ -f "$sys/partition" ]; then disk="$(basename "$(dirname "$sys")")"; else disk="$base"; fi
case "$(readlink -f "/sys/class/block/$disk")" in
    */usb[0-9]*/*) ;;
    *) echo "Not a USB device" >&2; exit 1 ;;
esac
sync
for d in $(awk -v disk="/dev/$disk" '$1==disk || $1 ~ "^" disk "[0-9]+$" {print $1}' /proc/mounts | sort -u); do
    for m in $(awk -v d="$d" '$1==d {print $2}' /proc/mounts); do
        umount "$m" || { echo "Cannot unmount $m (files in use?)" >&2; exit 1; }
        case "$m" in /media/?*) rmdir "$m" 2>/dev/null ;; esac
    done
done
sync
# отключаем устройство в ядре: после этого флешку можно вынимать
if [ -w "/sys/block/$disk/device/delete" ]; then echo 1 > "/sys/block/$disk/device/delete"; fi
exit 0
EOF_EJECT
chmod 755 /usr/local/sbin/usb-eject
echo "$TARGET_USER ALL=(root) NOPASSWD: /usr/local/sbin/usb-eject *" > /etc/sudoers.d/usb-eject
chmod 440 /etc/sudoers.d/usb-eject
if command -v visudo >/dev/null && ! visudo -cf /etc/sudoers.d/usb-eject >/dev/null; then
  echo "    Внимание: правило sudo для usb-eject не прошло проверку, удаляю его."
  rm -f /etc/sudoers.d/usb-eject
fi
# netdev: управление Wi-Fi из панели без пароля (доступ к сокету wpa_supplicant)
adduser "$TARGET_USER" netdev >/dev/null 2>&1 || true
cat > /etc/security/limits.d/audio.conf <<'EOF'
@audio   -  rtprio     95
@audio   -  memlock    unlimited
EOF

# Настройки системы для низкой задержки (по рекомендациям wiki.linuxaudio.org)
# 1) vm.swappiness = 10: реже уходить в своп
cat > /etc/sysctl.d/99-audio.conf <<'EOF'
vm.swappiness = 10
EOF
sysctl -w vm.swappiness=10 >/dev/null 2>&1 || true

# 2) Режим процессора "performance" при каждой загрузке.
#    Для батарейных устройств можно выбрать другой: CPU_GOVERNOR=schedutil
GOV="${CPU_GOVERNOR:-performance}"
{
  echo '#!/bin/sh'
  echo 'for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do'
  echo "  [ -w \"\$f\" ] && echo \"$GOV\" > \"\$f\""
  echo 'done'
  # 4) Отключение автоприостановки USB (для USB-звуковых карт и MIDI)
  echo '[ -w /sys/module/usbcore/parameters/autosuspend ] && echo -1 > /sys/module/usbcore/parameters/autosuspend'
  echo 'exit 0'
} > /usr/local/sbin/audio-cpu-tuning
chmod 755 /usr/local/sbin/audio-cpu-tuning

cat > /etc/systemd/system/audio-cpu-tuning.service <<'EOF'
[Unit]
Description=CPU governor and tuning for low-latency audio

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/audio-cpu-tuning
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl enable --now audio-cpu-tuning.service || true

# 5) Параметры загрузки: usbcore.autosuspend=-1 (USB без засыпания),
#    threadirqs (обработчики прерываний как потоки, если ядро это умеет).
#    Только если загрузчик GRUB; отдельным файлом, основной конфиг не правим.
if command -v update-grub >/dev/null 2>&1 && [[ -f /etc/default/grub ]]; then
  GRUB_EXTRA="usbcore.autosuspend=-1"
  if grep -qs "CONFIG_IRQ_FORCED_THREADING=y" "/boot/config-$(uname -r)"; then
    GRUB_EXTRA="$GRUB_EXTRA threadirqs"
  fi
  mkdir -p /etc/default/grub.d
  cat > /etc/default/grub.d/audio.cfg <<EOF
GRUB_CMDLINE_LINUX_DEFAULT="\$GRUB_CMDLINE_LINUX_DEFAULT $GRUB_EXTRA"
EOF
  update-grub || echo "    (update-grub не отработал, параметры загрузки не применены)"
else
  echo "    GRUB не найден, параметры загрузки пропущены."
fi

echo "==> [5/7] Гостевые дополнения (только в виртуальной машине)"
VIRT="$(systemd-detect-virt 2>/dev/null || true)"
IN_VM=0
if [[ -n "$VIRT" && "$VIRT" != "none" ]]; then
  IN_VM=1
  echo "    Обнаружена виртуализация: $VIRT"
  "${APT[@]}" spice-vdagent || echo "    (spice-vdagent не установился, пропускаю)"
fi

echo "==> [6/7] Автовход на tty1 и автозапуск X"
mkdir -p /etc/systemd/system/getty@tty1.service.d
cat > /etc/systemd/system/getty@tty1.service.d/autologin.conf <<EOF
[Service]
ExecStart=
ExecStart=-/sbin/agetty --autologin $TARGET_USER --noclear %I \$TERM
EOF
systemctl daemon-reload

# ~/.profile: запуск X на tty1
MARK="# >>> bitwig-setup: автозапуск X >>>"
if ! grep -qF "$MARK" "$USER_HOME/.profile" 2>/dev/null; then
  cat >> "$USER_HOME/.profile" <<'EOF'

# >>> bitwig-setup: автозапуск X >>>
if [ -z "${DISPLAY:-}" ] && [ "$(tty)" = "/dev/tty1" ]; then
  exec startx
fi
# <<< bitwig-setup <<<
EOF
fi

# ~/.xinitrc
cat > "$USER_HOME/.xinitrc" <<'EOF'
# цвета xterm (тёмный фон, светлый текст)
[ -f "$HOME/.Xresources" ] && xrdb -merge "$HOME/.Xresources"
exec openbox-session
EOF

# ~/.Xresources: xterm в цветах xfiles и xpanel
cat > "$USER_HOME/.Xresources" <<'EOF'
XTerm*background: #1e1e1e
XTerm*foreground: #eeeeee
XTerm*cursorColor: #eeeeee
XTerm*pointerColor: #eeeeee
XTerm*pointerColorBackground: #1e1e1e
XTerm*scrollBar: false
! тот же шрифт, что у xfiles и xpanel (misc-fixed 14 px)
XTerm*font: -misc-fixed-medium-r-normal--14-*-*-*-c-*-iso10646-1
! синий по умолчанию (#0000ee) на тёмном фоне не читается
XTerm*color4: #6a9fe0
XTerm*color12: #8ab4f0
EOF
chown "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.Xresources"

# Openbox: автозапуск и меню по правому клику
mkdir -p "$USER_HOME/.config/openbox"

{
  echo "# Создано setup.sh"
  if [[ $IN_VM -eq 1 ]]; then
    echo "spice-vdagent &"
  fi
  # Панель xpanel (пакет xpanel, /usr/bin), если она установлена.
  if command -v xpanel >/dev/null; then
    echo "xpanel &"
  fi
  echo "xterm -maximized &"
  if [[ "${AUTOSTART_BITWIG:-0}" == "1" ]]; then
    echo "bitwig-studio &"
  fi
} > "$USER_HOME/.config/openbox/autostart"

cat > "$USER_HOME/.config/openbox/menu.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu xmlns="http://openbox.org/3.4/menu">
  <menu id="root-menu" label="Openbox">
    <item label="bitwig">
      <action name="Execute"><command>bitwig-studio</command></action>
    </item>
    <item label="xfiles">
      <action name="Execute"><command>xfiles</command></action>
    </item>
    <item label="xterm">
      <action name="Execute"><command>xterm -geometry 116x38</command></action>
    </item>
  </menu>
</openbox_menu>
EOF

# Тема Openbox xtheme: без рамок, только заголовок окна, цвета как у xfiles/xpanel
mkdir -p "$USER_HOME/.themes/xtheme/openbox-3"
cat > "$USER_HOME/.themes/xtheme/openbox-3/themerc" <<'EOF_THEME'
# xtheme: плоская тема в цветах xpanel/xfiles: заголовок активного окна #444444, неактивного #222222, рамка 1 px #555555
*.font: shadow=n
border.width: 1
padding.width: 6
padding.height: 3
window.handle.width: 0
window.client.padding.width: 0
window.client.padding.height: 0
window.label.text.justify: left

window.active.title.bg: flat solid
window.active.title.bg.color: #444444
window.inactive.title.bg: flat solid
window.inactive.title.bg.color: #222222
window.active.label.bg: parentrelative
window.inactive.label.bg: parentrelative
window.active.label.text.color: #eeeeee
window.inactive.label.text.color: #999999
window.active.border.color: #555555
window.inactive.border.color: #555555
window.active.client.color: #222222
window.inactive.client.color: #222222
window.active.title.separator.color: #444444
window.inactive.title.separator.color: #222222

window.active.button.*.bg: parentrelative
window.inactive.button.*.bg: parentrelative
window.active.button.hover.bg: flat solid
window.active.button.hover.bg.color: #555555
window.active.button.pressed.bg: flat solid
window.active.button.pressed.bg.color: #666666
window.inactive.button.hover.bg: flat solid
window.inactive.button.hover.bg.color: #444444
window.inactive.button.pressed.bg: flat solid
window.inactive.button.pressed.bg.color: #555555
window.active.button.*.image.color: #eeeeee
window.inactive.button.*.image.color: #999999

menu.border.width: 1
menu.border.color: #555555
menu.overlap: 0
menu.title.bg: flat solid
menu.title.bg.color: #252525
menu.title.text.color: #999999
menu.title.text.justify: left
menu.items.bg: flat solid
menu.items.bg.color: #252525
menu.items.text.color: #eeeeee
menu.items.disabled.text.color: #777777
menu.items.active.bg: flat solid border
menu.items.active.bg.color: #444444
menu.items.active.bg.border.color: #888888
menu.items.active.text.color: #eeeeee
menu.separator.width: 1
menu.separator.padding.width: 6
menu.separator.padding.height: 3
menu.separator.color: #555555

# окно Alt-Tab
osd.border.width: 1
osd.border.color: #555555
osd.bg: flat solid
osd.bg.color: #252525
osd.label.bg: flat solid
osd.label.bg.color: #252525
osd.label.text.color: #eeeeee
osd.hilight.bg: flat solid border
osd.hilight.bg.color: #444444
osd.hilight.bg.border.color: #888888
osd.unhilight.bg: flat solid
osd.unhilight.bg.color: #252525
osd.active.label.bg: parentrelative
osd.inactive.label.bg: parentrelative
osd.active.label.text.color: #eeeeee
osd.inactive.label.text.color: #999999
EOF_THEME
chown -R "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.themes"

# Openbox rc.xml: клавиши громкости и правило для панели.
# Если rc.xml ещё нет, берём системный.
RC="$USER_HOME/.config/openbox/rc.xml"
if [[ ! -f "$RC" && -f /etc/xdg/openbox/rc.xml ]]; then
  cp /etc/xdg/openbox/rc.xml "$RC"
fi
if [[ -f "$RC" ]]; then
  [[ -e "$RC.bitwig-backup" ]] || cp -p "$RC" "$RC.bitwig-backup"
  if ! grep -q 'volume-key' "$RC"; then
    KEYS='    <keybind key="XF86AudioRaiseVolume"><action name="Execute"><command>volume-key up</command></action></keybind>
    <keybind key="XF86AudioLowerVolume"><action name="Execute"><command>volume-key down</command></action></keybind>
    <keybind key="XF86AudioMute"><action name="Execute"><command>volume-key mute</command></action></keybind>'
    INS="$KEYS" awk '!d && /<\/keyboard>/ { print ENVIRON["INS"]; d=1 } { print }' "$RC" > "$RC.new" \
      && mv "$RC.new" "$RC"
  fi
  # Запасной вариант: панель не попадает в Alt-Tab и лежит под окнами, даже если
  # её окно само не задаст это.
  if ! grep -q 'name="xpanel"' "$RC"; then
    APP='    <application name="xpanel">
      <decor>no</decor><focus>no</focus><skip_taskbar>yes</skip_taskbar>
      <skip_pager>yes</skip_pager><layer>below</layer>
    </application>'
    INS="$APP" awk '!d && /<\/applications>/ { print ENVIRON["INS"]; d=1 } { print }' "$RC" > "$RC.new" \
      && mv "$RC.new" "$RC"
  fi
  # Тема xtheme; в заголовке окна название, свернуть в заголовок (S) и закрыть;
  # без анимации сворачивания, один рабочий стол (без всплывающей подсказки при смене)
  perl -0pi -e 's|(<theme>\s*<name>)[^<]*(</name>)|${1}xtheme${2}|; s|<titleLayout>[^<]*</titleLayout>|<titleLayout>LSC</titleLayout>|; s|(<animateIconify>)[^<]*(</animateIconify>)|${1}no${2}|; s|(<desktops>.*?<number>)[^<]*(</number>)|${1}1${2}|s; s|(<popupTime>)[^<]*(</popupTime>)|${1}0${2}|' "$RC"
  # Клавиша Win поднимает панель поверх окон; Alt-Tab показывает переключатель
  # окон панели (список без иконок, тонкая белая рамка). Без xpanel стандартный
  # Alt-Tab Openbox остаётся как есть.
  if command -v xpanel >/dev/null && ! grep -q 'xpanel --switch' "$RC"; then
    perl -0pi -e 's|<keybind key="A-Tab">.*?</keybind>|<keybind key="A-Tab"><action name="Execute"><command>xpanel --switch</command></action></keybind>|s; s|<keybind key="A-S-Tab">.*?</keybind>|<keybind key="A-S-Tab"><action name="Execute"><command>xpanel --switch-back</command></action></keybind>|s' "$RC"
    KEYS='    <keybind key="Super_L"><action name="Execute"><command>xpanel --toggle</command></action></keybind>
    <keybind key="Super_R"><action name="Execute"><command>xpanel --toggle</command></action></keybind>'
    INS="$KEYS" awk '!d && /<\/keyboard>/ { print ENVIRON["INS"]; d=1 } { print }' "$RC" > "$RC.new" \
      && mv "$RC.new" "$RC"
  fi
fi

chown "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.profile" "$USER_HOME/.xinitrc"
chown "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.config"
chown -R "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.config/openbox"

echo "==> [7/7] Bitwig Studio"
# Установщик Bitwig (в том числе 6.1.x) требует 32-битные библиотеки (:i386)
dpkg --add-architecture i386
apt-get update

if [[ -n "$BITWIG_DEB" ]]; then
  # apt сам подтянет все зависимости пакета Bitwig (в том числе GTK-библиотеки,
  # которые нужны ему для системных диалогов). Рекомендуемые пакеты включаем явно.
  apt-get install -y --install-recommends "$BITWIG_DEB"
else
  echo "    bitwig.deb рядом со скриптом не найден, этот шаг пропущен."
  echo "    Скачайте установщик в аккаунте на bitwig.com, переименуйте в bitwig.deb,"
  echo "    положите рядом со скриптом и выполните: sudo apt install ./bitwig.deb"
fi

cat <<EOF

Готово.
  Пользователь автовхода: $TARGET_USER
  После перезагрузки система сама войдёт в Openbox (правый клик: меню).

Перезагрузитесь:  sudo reboot

Проверка после загрузки (в xterm):
  wpctl status      PipeWire и звуковые карты
  lsusb             USB-устройства
  aconnect -l       MIDI-порты
  groups            должна быть группа audio
EOF
