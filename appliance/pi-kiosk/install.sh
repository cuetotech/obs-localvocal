#!/bin/sh
# Run only on a dedicated fresh Raspberry Pi OS Lite device.
set -eu
[ "$(id -u)" = 0 ] || { echo "Run with sudo on the dedicated Pi"; exit 1; }
cd "$(dirname "$0")"
case "$(dpkg --print-architecture)" in armhf|arm64) ;; *) echo "ARM Pi only"; exit 1;; esac
if systemctl is-active --quiet display-manager.service; then
  echo "Existing desktop detected; use Raspberry Pi OS Lite, no changes made."
  exit 1
fi
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends python3 python3-tk     xserver-xorg xserver-xorg-core xinit xauth x11-xserver-utils     xserver-xorg-input-libinput fonts-noto-cjk alsa-utils curl ca-certificates libpam-systemd
getent group localvocal-kiosk >/dev/null || groupadd --system localvocal-kiosk
id localvocal-kiosk >/dev/null 2>&1 || useradd --system -g localvocal-kiosk \
    --home-dir /var/lib/localvocal-kiosk --shell /usr/sbin/nologin localvocal-kiosk
install -d -m 0755 /opt/localvocal-kiosk
install -m 0644 kiosk.py /opt/localvocal-kiosk/kiosk.py
install -m 0755 launch.sh /opt/localvocal-kiosk/launch.sh
install -d -m 0750 -o root -g localvocal-kiosk /etc/localvocal-kiosk
if [ ! -e /etc/localvocal-kiosk/config.json ]; then
  install -m 0640 -o root -g localvocal-kiosk config.example.json /etc/localvocal-kiosk/config.json
fi
# Never read a credential from argv, stdout or an installer prompt transcript.
if [ ! -e /etc/localvocal-kiosk/openai.key ]; then
  install -m 0600 -o root -g root /dev/null /etc/localvocal-kiosk/openai.key
fi
chown root:root /etc/localvocal-kiosk/openai.key
chmod 0600 /etc/localvocal-kiosk/openai.key
install -m 0644 localvocal-kiosk.service /etc/systemd/system/localvocal-kiosk.service
systemctl daemon-reload
systemctl enable localvocal-kiosk.service
echo "Installed in offline demo mode by default. Test HDMI before enabling cloud mode."
echo "Set key via sudoedit /etc/localvocal-kiosk/openai.key and demo_mode=false in config.json."
echo "Then sudo systemctl start localvocal-kiosk.service (or reboot)."
