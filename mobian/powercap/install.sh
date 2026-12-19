#!/bin/sh
# Install s10e-powercap on the S10e: mobian/powercap/install.sh [root@host]
set -eu
H=${1:?usage: install.sh root@host}
SSH=${SSH:-ssh $H}
cd "$(dirname "$0")"
$SSH 'cat > /tmp/s10e-powercap' < s10e-powercap
$SSH 'cat > /tmp/s10e-powercap.conf' < s10e-powercap.conf
$SSH 'cat > /tmp/s10e-powercap.service' < s10e-powercap.service
$SSH 'cat > /tmp/60-s10e-wifi-powersave.conf' < 60-s10e-wifi-powersave.conf
$SSH 'set -e
install -m755 /tmp/s10e-powercap /usr/local/sbin/s10e-powercap
[ -e /etc/s10e-powercap.conf ] || install -m644 /tmp/s10e-powercap.conf /etc/s10e-powercap.conf
install -m644 /tmp/s10e-powercap.service /etc/systemd/system/s10e-powercap.service
install -m644 /tmp/60-s10e-wifi-powersave.conf /etc/NetworkManager/conf.d/60-s10e-wifi-powersave.conf
rm -f /tmp/s10e-powercap /tmp/s10e-powercap.conf /tmp/s10e-powercap.service /tmp/60-s10e-wifi-powersave.conf
systemctl daemon-reload
systemctl enable s10e-powercap.service >/dev/null 2>&1
systemctl restart s10e-powercap.service
systemctl try-restart NetworkManager.service || true
echo installed'
