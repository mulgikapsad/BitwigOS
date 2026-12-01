1. Как смонтировать флешку.

lsblk -f

Найдите флешку по размеру и файловой системе, например sdb1. Дальше:

sudo mkdir -p /mnt/usb
sudo mount /dev/sdb1 /mnt/usb
cp /mnt/usb/setup.sh
sudo bash ./setup.sh

Сборка .deb пакета (нужны исходники main.cpp, CMakeLists.txt, README.md, build-deb.sh в одной папке, например ~/miniqtpanel):

sudo apt install --no-install-recommends build-essential cmake qt6-base-dev
cd ~/miniqtpanel
bash build-deb.sh

В этой же папке появится miniqtpanel_1.0_amd64.deb. Версию можно задать так: VERSION=1.1 bash build-deb.sh.

Дальше

Для чистой установки: положите .deb рядом с setup-bitwig-debian.sh и запустите скрипт как обычно. Он сам найдёт пакет и поставит.
На уже настроенную машину: sudo apt install ./miniqtpanel_1.0_amd64.deb. Пакет кладёт программу в /usr/bin/miniqtpanel. Если панель уже запущена, перезапустите её: pkill miniqtpanel; miniqtpanel &.
Строка автозапуска: на машине, где скрипт уже запускали, в ~/.config/openbox/autostart должна быть строка miniqtpanel &. Если её там нет, добавьте вручную.

Для быстрой проверки без установки: cmake -S . -B build && cmake --build build -j2 && ./build/miniqtpanel.


Если что-то не заработает с Wi-Fi или яркостью, пришлите, что показывает панель, и вывод wpa_cli -i wlan0 status или brightnessctl set 50%. По ним я смогу разобраться, в чём дело.





2. Как подключиться к виртуалке.

Шаг 1. В виртуалке (консоль Boxes)

ip -br a

Посмотрите адрес. Он будет вида 192.168.122.x или 10.0.2.x.

Шаг 2. Выберите способ

Способ A: HTTP-сервер на хосте (работает в обеих сетях, поэтому предпочтительный).

На Fedora, в папке, где лежат скрипт и .deb (например, ~/Downloads):

cd ~/Downloads
ls bitwig-studio-*.deb setup-bitwig-debian.sh
python3 -m http.server 8000

Оставьте это окно открытым. В виртуалке:

sudo apt install wget

Это работает, если в гостя доступен интернет. Адрес хоста зависит от сети:

при адресе 10.0.2.x хост доступен как 10.0.2.2;
при адресе 192.168.122.x хост доступен как 192.168.122.1.

Скачайте файлы (в URL нужно точное имя файла из ls, шаблон * не сработает):

wget http://10.0.2.2:8000/setup-bitwig-debian.sh
wget http://10.0.2.2:8000/bitwig-studio-ИМЯ.deb

Если соединение не проходит при 192.168.122.1, это может блокировать файрвол Fedora. Тогда временно откройте порт на хосте: sudo firewall-cmd --zone=libvirt --add-port=8000/tcp. Это правило пропадёт после перезагрузки файрвола, и я не проверял его именно на вашей системе. Когда закончите, остановите сервер на хосте через Ctrl+C.

Способ B: scp через SSH (только если адрес 192.168.122.x).

В виртуалке:

sudo apt install openssh-server

На хосте:

scp ./bitwig.deb ./setup.sh sinep@192.168.122.x:

Подставьте свой IP. При адресе 10.0.2.x хост напрямую до гостя не достанет, там нужен проброс порта, и тогда проще способ A.

Шаг 3. Запуск (в виртуалке)

sudo bash setup.sh ./bitwig.deb
sudo reboot

