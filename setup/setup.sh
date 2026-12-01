#!/usr/bin/env bash
# BitwigOS setup: минимальный Debian для Bitwig Studio и живых выступлений.
#
# База: чистый Debian 12/13 (bookworm/trixie) netinst, без десктопа, без задач.
# Результат: Xorg + Openbox + PipeWire + USB audio/MIDI + панель xpanel.
#
# Использование:
#   sudo bash setup.sh [путь/к/bitwig.deb]
#
# Переменные окружения:
#   TARGET_USER=имя         пользователь автовхода (по умолчанию вызвавший sudo)
#   (Оконный менеджер: Openbox. xwm удалён.)
#   AUTOSTART_BITWIG=1      запускать Bitwig при входе (по умолчанию нет)
#   CPU_GOVERNOR=имя        режим CPU (по умолчанию performance)
#   FIRMWARE_PKGS="..."      пакеты прошивок (по умолчанию firmware-realtek intel-microcode)
#   NONFREE=1               включить non-free-firmware (по умолчанию 1)
#   WIFI_IFACE=имя          имя Wi-Fi интерфейса (автоопределение)
#   INSTALL_BITWIG=0        не ставить Bitwig даже если .deb найден
#
# Скрипт идемпотентен: повторный запуск не дублирует настройки.
# Рядом со скриптом (или в ../components/*/ ) должны лежать .deb пакеты
# xwm/xpanel/xfiles — скрипт ищет их автоматически.

set -euo pipefail

# ---------- аргументы и пользователь ----------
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

# ---------- пути ----------
SCRIPT_DIR="$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
HELPERS="$SCRIPT_DIR/helpers"
# Ищем .deb компонентов: сначала рядом со скриптом, потом в components/*/
find_deb() {
    local name="$1" d
    for d in "$SCRIPT_DIR" "$PROJECT_DIR" "$PROJECT_DIR/components/$name"; do
        ls -1 "$d"/${name}_*.deb 2>/dev/null | sort -V | tail -n1
    done | grep . | head -n1
}
# Путь к bitwig.deb
BITWIG_DEB="${1:-}"
if [[ -z "$BITWIG_DEB" ]]; then
    for d in "$SCRIPT_DIR" "$PROJECT_DIR"; do
        if [[ -f "$d/bitwig.deb" ]]; then BITWIG_DEB="$d/bitwig.deb"; break; fi
        # любой bitwig-studio*.deb
        f="$(ls -1 "$d"/bitwig-studio*.deb 2>/dev/null | head -n1 || true)"
        if [[ -n "$f" ]]; then BITWIG_DEB="$f"; break; fi
    done
fi
if [[ -n "$BITWIG_DEB" && ! -f "$BITWIG_DEB" ]]; then
    echo "Файл не найден: $BITWIG_DEB" >&2; exit 1
fi
[[ -n "$BITWIG_DEB" ]] && BITWIG_DEB="$(readlink -f "$BITWIG_DEB")"

# ---------- настройки ----------
CPU_GOVERNOR="${CPU_GOVERNOR:-performance}"
FIRMWARE_PKGS="${FIRMWARE_PKGS:-firmware-realtek intel-microcode}"
NONFREE="${NONFREE:-1}"
AUTOSTART_BITWIG="${AUTOSTART_BITWIG:-0}"
INSTALL_BITWIG="${INSTALL_BITWIG:-1}"
WIFI_IFACE="${WIFI_IFACE:-}"

export DEBIAN_FRONTEND=noninteractive
APT=(apt-get install -y --no-install-recommends)

log() { echo "==> $*"; }
run() { "$@" || echo "    (команда не отработала: $*)"; }

# ---------- [1] обновление списков ----------
log "[1/10] Обновление списков пакетов"
apt-get update

# ---------- [1b] non-free-firmware ----------
if [[ "$NONFREE" == "1" ]]; then
    if ! grep -rqs "non-free-firmware" /etc/apt/sources.list /etc/apt/sources.list.d/ 2>/dev/null; then
        log "[1b/10] Подключение non-free-firmware"
        for f in /etc/apt/sources.list.d/*.sources; do
            [[ -f "$f" ]] || continue
            sed -i '/^Components:/{/non-free-firmware/!s/main/main non-free-firmware/}' "$f"
        done
        if [[ -f /etc/apt/sources.list ]]; then
            sed -i '/^deb /{/non-free-firmware/!s/ main/ main non-free-firmware/}' /etc/apt/sources.list
        fi
        apt-get update
    fi
fi

# ---------- [2] прошивки ----------
log "[2/10] Прошивки"
for pkg in $FIRMWARE_PKGS; do
    "${APT[@]}" "$pkg" 2>/dev/null || echo "    (пакет $pkg не установился, пропускаю)"
done

# ---------- [3] базовые пакеты ----------
log "[3/10] Базовые пакеты (Xorg, сеть, утилиты)"
"${APT[@]}" \
    xserver-xorg-core xserver-xorg-input-libinput xinit x11-xserver-utils \
    libgl1-mesa-dri xterm xfonts-base fonts-dejavu-core \
    dbus-user-session dbus-x11 libpam-systemd \
    xdg-utils gvfs udisks2 exfatprogs ntfs-3g sudo \
    wpasupplicant wireless-tools \
    alsa-utils usbutils rtkit \
    nano less procps iproute2 \
    cp mv rm coreutils findutils \
    7zip zip unzip xz-utils tar ar \
    2>/dev/null || echo "    (часть пакетов не установилась)"

# Библиотеки для VST/CLAP-плагинов (JUCE и др.). GTK/WebKit не ставим.
log "    Библиотеки VST/CLAP"
for pkg in libasound2t64 libcurl4t64 libssl3t64 libfreetype6 libfontconfig1 \
           libpng16-16t64 libjpeg62-turbo zlib1g \
           libx11-6 libxext6 libxrandr2 libxinerama1 libxcursor1 libxcomposite1 \
           libxrender1 libxfixes3 libxi6 libxcb1 libxkbcommon0 libxkbcommon-x11-0 \
           libgl1 libglu1-mesa libegl1 libsndfile1 libfftw3-double3 libfftw3-single3; do
    "${APT[@]}" "$pkg" 2>/dev/null || true
done

# Виртуальные машины: гостевые дополнения
VIRT="$(systemd-detect-virt 2>/dev/null || true)"
IN_VM=0
if [[ -n "$VIRT" && "$VIRT" != "none" ]]; then
    IN_VM=1
    log "    Виртуализация: $VIRT"
    "${APT[@]}" spice-vdagent 2>/dev/null || true
fi

# ---------- [4] звук ----------
log "[4/10] Звук: PipeWire"
"${APT[@]}" \
    pipewire pipewire-audio pipewire-alsa pipewire-pulse pipewire-jack wireplumber \
    2>/dev/null || echo "    (PipeWire не установился полностью)"
systemctl --global enable pipewire.socket pipewire-pulse.socket wireplumber.service 2>/dev/null || true

# Приоритет USB-аудио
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

# ---------- [5] права и тюнинг ----------
log "[5/10] Права и тюнинг для аудио"
adduser "$TARGET_USER" audio >/dev/null 2>&1 || true
adduser "$TARGET_USER" video >/dev/null 2>&1 || true
adduser "$TARGET_USER" netdev >/dev/null 2>&1 || true

# udev: яркость для группы video
cat > /etc/udev/rules.d/90-backlight-video.rules <<'EOF'
SUBSYSTEM=="backlight", ACTION=="add", RUN+="/bin/chgrp video /sys/class/backlight/%k/brightness", RUN+="/bin/chmod g+w /sys/class/backlight/%k/brightness"
EOF
udevadm control --reload 2>/dev/null || true
udevadm trigger --subsystem-match=backlight --action=add 2>/dev/null || true

# limits
cat > /etc/security/limits.d/audio.conf <<'EOF'
@audio   -  rtprio     95
@audio   -  memlock    unlimited
EOF

# swappiness
cat > /etc/sysctl.d/99-audio.conf <<'EOF'
vm.swappiness = 10
EOF
sysctl -w vm.swappiness=10 >/dev/null 2>&1 || true

# cpu governor + usb autosuspend
GOV="$CPU_GOVERNOR"
if [[ -f "$HELPERS/audio-cpu-tuning" ]]; then
    sed "s|__GOV__|$GOV|" "$HELPERS/audio-cpu-tuning" > /usr/local/sbin/audio-cpu-tuning
else
    # fallback: генерируем на месте
    {
        echo '#!/bin/sh'
        echo 'for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do'
        echo "  [ -w \"\$f\" ] && echo \"$GOV\" > \"\$f\""
        echo 'done'
        echo '[ -w /sys/module/usbcore/parameters/autosuspend ] && echo -1 > /sys/module/usbcore/parameters/autosuspend'
        echo 'exit 0'
    } > /usr/local/sbin/audio-cpu-tuning
fi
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
systemctl enable --now audio-cpu-tuning.service 2>/dev/null || true

# параметры загрузки
if command -v update-grub >/dev/null 2>&1 && [[ -f /etc/default/grub ]]; then
    GRUB_EXTRA="usbcore.autosuspend=-1"
    if grep -qs "CONFIG_IRQ_FORCED_THREADING=y" "/boot/config-$(uname -r)" 2>/dev/null; then
        GRUB_EXTRA="$GRUB_EXTRA threadirqs"
    fi
    mkdir -p /etc/default/grub.d
    cat > /etc/default/grub.d/audio.cfg <<EOF
GRUB_CMDLINE_LINUX_DEFAULT="\$GRUB_CMDLINE_LINUX_DEFAULT $GRUB_EXTRA"
EOF
    update-grub 2>/dev/null || echo "    (update-grub не отработал)"
fi

# ---------- [6] Wi-Fi ----------
log "[6/10] Wi-Fi (wpa-roam, без NetworkManager)"
"${APT[@]}" wpasupplicant 2>/dev/null || true
setup_wifi_roam() {
    local IFACES="${IFACES_FILE:-/etc/network/interfaces}"
    local conf="${WPA_CONF_FILE:-/etc/wpa_supplicant/wpa_supplicant.conf}"
    local WL="$WIFI_IFACE"
    if [[ -z "$WL" ]]; then
        local d
        for d in /sys/class/net/*/wireless; do
            [[ -d "$d" ]] || continue
            WL="$(basename "$(dirname "$d")")"; break
        done
    fi
    [[ -z "$WL" ]] && { echo "    Wi-Fi адаптер не найден, пропускаю."; return 0; }
    if systemctl is-enabled NetworkManager >/dev/null 2>&1; then
        echo "    Сетью управляет NetworkManager, Wi-Fi не трогаю."; return 0
    fi
    [[ -f "$IFACES" ]] || { echo "    $IFACES не найден, пропускаю."; return 0; }
    grep -Eq '^[[:space:]]*wpa-roam[[:space:]]' "$IFACES" && { echo "    Wi-Fi ($WL) уже в режиме wpa-roam."; return 0; }

    # SSID/пароль из блока iface при установке
    _opt() { awk -v ifc="$WL" -v key="$1" '
        $1=="iface" { in_s = ($2==ifc && $3=="inet"); next }
        $1 ~ /^(auto|allow-[a-z-]+|mapping|source|source-directory|no-auto-down|no-scripts)$/ { in_s=0; next }
        in_s && $1==key { sub(/^[ \t]*[^ \t]+[ \t]+/, ""); sub(/[ \t\r]+$/, ""); print; exit }
    ' "$IFACES"; }
    local ssid psk block=""
    ssid="$(_opt wpa-ssid)"; psk="$(_opt wpa-psk)"
    [[ -n "$psk" ]] || psk="$(_opt wpa-passphrase)"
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
            hashed="$(wpa_passphrase "$ssid" "$psk" 2>/dev/null | awk -F= '$1 ~ /^[ \t]*psk$/ { print $2 }')"
            if [[ "$hashed" =~ ^[0-9A-Fa-f]{64}$ ]]; then
                block=$'\nnetwork={\n\tssid='"$hex"$'\n\tpsk='"$hashed"$'\n}\n'
            else
                echo "    Не удалось обработать пароль Wi-Fi."; return 0
            fi
        else
            echo "    Пароль Wi-Fi не похож на ключ WPA."; return 0
        fi
    fi

    mkdir -p "$(dirname "$conf")"
    if [[ -s "$conf" ]] && grep -q '^[[:space:]]*network=' "$conf"; then
        echo "    $conf уже содержит сети, оставляю как есть."
    else
        [[ ! -e "$conf" || -e "$conf.bitwig-backup" ]] || cp -p "$conf" "$conf.bitwig-backup"
        ( umask 077
          {
            echo "# Создано setup.sh (режим wpa-roam)."
            echo "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev"
            echo "update_config=1"
            printf '%s' "$block"
          } > "$conf" )
        chmod 600 "$conf"
    fi

    [[ -e "$IFACES.bitwig-backup" ]] || cp -p "$IFACES" "$IFACES.bitwig-backup"
    local tmp; tmp="$(mktemp)"
    awk -v ifc="$WL" '
        $1=="iface" { drop = ($2==ifc && $3=="inet"); if (!drop) print; next }
        $1 ~ /^(auto|allow-[a-z-]+|mapping|source|source-directory|no-auto-down|no-scripts)$/ { drop=0; print; next }
        drop { next }
        { print }
    ' "$IFACES" > "$tmp"
    {
        echo
        echo "# Wi-Fi: wpa-roam (настроено setup.sh)."
        grep -Eq "^[[:space:]]*(auto|allow-hotplug)[[:space:]]+.*\b$WL\b" "$tmp" || echo "allow-hotplug $WL"
        echo "iface $WL inet manual"
        printf '\twpa-roam %s\n' "$conf"
        echo
        grep -Eq '^[[:space:]]*iface[[:space:]]+default[[:space:]]' "$tmp" || echo "iface default inet dhcp"
    } >> "$tmp"
    install -m 644 "$tmp" "$IFACES"
    rm -f "$tmp"
    echo "    Wi-Fi ($WL): wpa-roam настроен. Вступит в силу после перезагрузки."
}
setup_wifi_roam

# ---------- [7] USB автомонтирование ----------
log "[7/10] USB автомонтирование"
if [[ -f "$HELPERS/usb-automount" ]]; then
    sed "s|__OWNER__|$TARGET_USER|" "$HELPERS/usb-automount" > /usr/local/sbin/usb-automount
elif [[ -f "$SCRIPT_DIR/../setup/helpers/usb-automount" ]]; then
    sed "s|__OWNER__|$TARGET_USER|" "$SCRIPT_DIR/../setup/helpers/usb-automount" > /usr/local/sbin/usb-automount
else
    cat > /usr/local/sbin/usb-automount <<'EOF_AUTOMOUNT'
#!/bin/sh
PATH=/usr/sbin:/usr/bin:/sbin:/bin
OWNER_USER=@OWNER@
action="$1"; name="$2"; dev="/dev/$name"
log() { logger -t usb-automount -- "$*" 2>/dev/null; }
case "$action" in
add)
    fstype="$(blkid -o value -s TYPE "$dev" 2>/dev/null)"; [ -n "$fstype" ] || exit 0
    case "$fstype" in swap|crypto_LUKS|LVM2_member|linux_raid_member|zfs_member) exit 0 ;; esac
    grep -q "^$dev " /proc/mounts && exit 0
    label="$(blkid -o value -s LABEL "$dev" 2>/dev/null)"; [ -n "$label" ] || label="$(blkid -o value -s UUID "$dev" 2>/dev/null)"; [ -n "$label" ] || label="$name"
    dirname="$(printf '%s' "$label" | tr -d '\001-\037' | tr '/ ' '__' | sed 's/^\.*//')"; [ -n "$dirname" ] || dirname="$name"
    mp="/media/$dirname"; grep -q " $mp " /proc/mounts && mp="/media/$dirname-$name"
    own=""; opts=""
    case "$fstype" in vfat|msdos) own="--owner=$OWNER_USER"; opts="flush,fmask=0133,dmask=0022" ;; exfat|ntfs|ntfs3) own="--owner=$OWNER_USER"; opts="fmask=0133,dmask=0022" ;; udf|iso9660) own="--owner=$OWNER_USER" ;; esac
    if [ -n "$opts" ]; then systemd-mount --no-block --collect $own -o "$opts" "$dev" "$mp"; else systemd-mount --no-block --collect $own "$dev" "$mp"; fi
    log "$dev ($fstype) -> $mp" ;;
remove)
    mp="$(awk -v d="$dev" '$1==d && index($2,"/media/")==1 {print $2}' /proc/mounts | head -n 1)"; [ -n "$mp" ] || exit 0
    systemd-mount --umount "$mp" >/dev/null 2>&1; log "$dev извлечено" ;;
esac
exit 0
EOF_AUTOMOUNT
    sed -i "s|@OWNER@|$TARGET_USER|" /usr/local/sbin/usb-automount
fi
chmod 755 /usr/local/sbin/usb-automount 2>/dev/null || true
chmod 755 /usr/local/sbin/usb-automount 2>/dev/null || true
if [[ -f "$HELPERS/usb-eject" ]]; then
    install -m 755 "$HELPERS/usb-eject" /usr/local/sbin/usb-eject
elif [[ ! -f /usr/local/sbin/usb-eject ]]; then
    cat > /usr/local/sbin/usb-eject <<'EOF_EJECT'
#!/bin/sh
PATH=/usr/sbin:/usr/bin:/sbin:/bin
mp="$1"
case "$mp" in /media/?*) ;; *) echo "Not a mount point under /media" >&2; exit 1 ;; esac
dev="$(awk -v m="$mp" '$2==m {d=$1} END{print d}' /proc/mounts)"
case "$dev" in /dev/*) ;; *) echo "Not mounted" >&2; exit 1 ;; esac
base="${dev#/dev/}"; sys="$(readlink -f "/sys/class/block/$base")"
[ -d "$sys" ] || { echo "Unknown device" >&2; exit 1; }
if [ -f "$sys/partition" ]; then disk="$(basename "$(dirname "$sys")")"; else disk="$base"; fi
sync
for d in $(awk -v disk="/dev/$disk" '$1==disk || $1 ~ "^" disk "[0-9]+$" {print $1}' /proc/mounts | sort -u); do
    for m in $(awk -v d="$d" '$1==d {print $2}' /proc/mounts); do
        umount "$m" || { echo "Cannot unmount $m" >&2; exit 1; }
        case "$m" in /media/?*) rmdir "$m" 2>/dev/null ;; esac
    done
done
sync
[ -w "/sys/block/$disk/device/delete" ] && echo 1 > "/sys/block/$disk/device/delete"
exit 0
EOF_EJECT
    chmod 755 /usr/local/sbin/usb-eject
fi
cat > /etc/udev/rules.d/99-usb-automount.rules <<'EOF'
ACTION=="add", SUBSYSTEM=="block", SUBSYSTEMS=="usb", ENV{ID_FS_USAGE}=="filesystem", RUN+="/usr/local/sbin/usb-automount add %k"
ACTION=="remove", SUBSYSTEM=="block", ENV{ID_FS_USAGE}=="filesystem", RUN+="/usr/local/sbin/usb-automount remove %k"
EOF
mkdir -p /media
udevadm control --reload 2>/dev/null || true
# sudo-правило для извлечения
echo "$TARGET_USER ALL=(root) NOPASSWD: /usr/local/sbin/usb-eject *" > /etc/sudoers.d/usb-eject
chmod 440 /etc/sudoers.d/usb-eject
if command -v visudo >/dev/null && ! visudo -cf /etc/sudoers.d/usb-eject >/dev/null 2>&1; then
    echo "    Внимание: правило sudo не прошло проверку, удаляю."
    rm -f /etc/sudoers.d/usb-eject
fi

# ---------- [8] установка компонентов (xwm/xpanel/xfiles) ----------
log "[8/10] Компоненты BitwigOS (xpanel, xfiles)"
for comp in xpanel xfiles; do
    deb="$(find_deb "$comp")"
    if [[ -n "$deb" && -f "$deb" ]]; then
        echo "    Устанавливаю $comp: $(basename "$deb")"
        apt-get install -y --no-install-recommends --reinstall "$deb" 2>/dev/null \
            || echo "    ($comp не установился, пропускаю)"
    else
        echo "    $comp .deb не найден, пропускаю."
    fi
done

# volume-key helper
if [[ -f "$HELPERS/volume-key" ]]; then
    install -m 755 "$HELPERS/volume-key" /usr/local/bin/volume-key
elif [[ ! -f /usr/local/bin/volume-key ]]; then
    cat > /usr/local/bin/volume-key <<'EOF_VOL'
#!/bin/sh
case "$1" in
  up)   wpctl set-mute @DEFAULT_AUDIO_SINK@ 0; wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+ ;;
  down) wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%- ;;
  mute) wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle ;;
  *)    echo "Использование: $0 up|down|mute" >&2; exit 2 ;;
esac
pidfile="${XDG_RUNTIME_DIR:-/tmp}/xpanel-$(id -u).pid"
[ -r "$pidfile" ] && kill -USR1 "$(cat "$pidfile")" 2>/dev/null
exit 0
EOF_VOL
    chmod 755 /usr/local/bin/volume-key
fi

# ---------- [9] сессия и автовход ----------
log "[9/10] Сессия и автовход (Openbox)"

# автовход на tty1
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
[ -f "$HOME/.Xresources" ] && xrdb -merge "$HOME/.Xresources"
exec openbox-session
EOF

# ~/.Xresources
cat > "$USER_HOME/.Xresources" <<'EOF'
XTerm*background: #1e1e1e
XTerm*foreground: #eeeeee
XTerm*cursorColor: #eeeeee
XTerm*scrollBar: false
XTerm*font: -misc-fixed-medium-r-normal--14-*-*-*-c-*-iso10646-1
XTerm*color4: #6a9fe0
XTerm*color12: #8ab4f0
EOF
chown "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.Xresources"

# Openbox + панель + файловый менеджер
"${APT[@]}" openbox obconf-qt pcmanfm-qt 2>/dev/null || true
    mkdir -p "$USER_HOME/.config/openbox"
    {
        echo "# Создано setup.sh"
        [[ $IN_VM -eq 1 ]] && echo "spice-vdagent &"
        command -v xpanel >/dev/null && echo "xpanel &"
        echo "xterm -maximized &"
        [[ "$AUTOSTART_BITWIG" == "1" ]] && echo "bitwig-studio &"
    } > "$USER_HOME/.config/openbox/autostart"

    # тема и rc.xml — упрощённо: копируем системный rc.xml если нет
    RC="$USER_HOME/.config/openbox/rc.xml"
    if [[ ! -f "$RC" && -f /etc/xdg/openbox/rc.xml ]]; then
        cp /etc/xdg/openbox/rc.xml "$RC"
    fi
    chown -R "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.config/openbox" 2>/dev/null || true

chown "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.profile" "$USER_HOME/.xinitrc"
chown -R "$TARGET_USER":"$TARGET_USER" "$USER_HOME/.config" 2>/dev/null || true

# ---------- [10] Bitwig Studio ----------
log "[10/10] Bitwig Studio"
if [[ "$INSTALL_BITWIG" == "1" ]]; then
    dpkg --add-architecture i386 2>/dev/null || true
    apt-get update 2>/dev/null || true
    if [[ -n "$BITWIG_DEB" ]]; then
        echo "    Устанавливаю: $(basename "$BITWIG_DEB")"
        apt-get install -y --install-recommends "$BITWIG_DEB" 2>/dev/null \
            || echo "    (установка Bitwig не отработала)"
    else
        echo "    bitwig.deb не найден. Скачайте установщик, переименуйте в bitwig.deb,"
        echo "    положите рядом со скриптом и выполните: sudo apt install ./bitwig.deb"
    fi
fi

# ---------- финал ----------
cat <<EOF

Готово.
  Пользователь автовхода: $TARGET_USER
  Оконный менеджер: Openbox
  После перезагрузки система сама войдёт в сессию (правый клик: меню xpanel).

Перезагрузитесь:  sudo reboot

Проверка после загрузки (в xterm):
  wpctl status      PipeWire и звуковые карты
  lsusb             USB-устройства
  aconnect -l       MIDI-порты
  groups            должна быть группа audio
EOF