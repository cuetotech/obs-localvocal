#!/bin/sh
set -eu
/usr/bin/xset s off
/usr/bin/xset -dpms || true
/usr/bin/xset s noblank
exec /usr/bin/python3 /opt/localvocal-kiosk/kiosk.py --supervise
