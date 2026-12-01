# Сборка ISO (remastering)

На Debian/Ubuntu-хосте с установленными `live-build`, `debootstrap`, `xorriso`,
`squashfs-tools`:

    cd iso
    lb config --distribution trixie --architectures amd64 \
              --debian-installer live --archive-areas "main contrib non-free non-free-firmware"
    lb build

В `iso/` появится `live-image-amd64.hybrid.iso`. Компоненты (xwm/xpanel/xfiles)
и setup.sh добавляются в ISO через `config/includes.chroot` (скопируйте туда
папку проекта) либо через хуки в `config/hooks/normal/`.

Примечание: на Fedora-хосте live-build недоступен; используйте Debian VM/контейнер.