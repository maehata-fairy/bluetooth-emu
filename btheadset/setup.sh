#!/bin/bash
# btheadset installer (run with sudo)
set -euo pipefail
[ "$EUID" -eq 0 ] || { echo "run: sudo $0"; exit 1; }
DIR=$(cd "$(dirname "$0")" && pwd)
U=${SUDO_USER:-kenta}
UIDN=$(id -u "$U")

echo "== USB device mode (dwc2 peripheral)"
CFG=/boot/firmware/config.txt
[ -f "$CFG.bak-btheadset" ] || cp "$CFG" "$CFG.bak-btheadset"
if ! grep -q '^dtoverlay=dwc2,dr_mode=peripheral' "$CFG"; then
  printf '\n[all]\n# btheadset: USB-C port as USB device (gadget)\ndtoverlay=dwc2,dr_mode=peripheral\n' >> "$CFG"
fi
printf 'dwc2\nlibcomposite\n' > /etc/modules-load.d/btheadset.conf
install -m755 "$DIR/system/usb-gadget.sh" /usr/local/sbin/btheadset-usb-gadget
install -m644 "$DIR/system/btheadset-usb-gadget.service" /etc/systemd/system/

echo "== Bluetooth"
rfkill unblock bluetooth || true
# systemd-rfkill restores a saved "blocked" state at boot -> reset it and unblock on every start
for f in /var/lib/systemd/rfkill/*:bluetooth; do [ -e "$f" ] && echo 0 > "$f"; done
mkdir -p /etc/systemd/system/bluetooth.service.d
printf '[Service]\nExecStartPre=-/usr/sbin/rfkill unblock bluetooth\n' > /etc/systemd/system/bluetooth.service.d/btheadset-unblock.conf
MC=/etc/bluetooth/main.conf
[ -f "$MC.bak-btheadset" ] || cp "$MC" "$MC.bak-btheadset"
sed -i -E \
  -e 's/^#?Name = .*/Name = Pi Headset/' \
  -e 's/^#?Class = .*/Class = 0x240404/' \
  -e 's/^#?DiscoverableTimeout = .*/DiscoverableTimeout = 0/' \
  -e 's/^#?JustWorksRepairing = .*/JustWorksRepairing = always/' \
  -e 's/^#?FastConnectable = .*/FastConnectable = true/' \
  "$MC"

echo "== user session (linger) for PipeWire"
loginctl enable-linger "$U"
usermod -aG bluetooth,dialout,audio "$U" 2>/dev/null || usermod -aG dialout,audio "$U"

echo "== daemon service"
cat > /etc/systemd/system/btheadsetd.service <<EOF
[Unit]
Description=Bluetooth headset emulator control daemon
After=bluetooth.service user@${UIDN}.service btheadset-usb-gadget.service
Wants=bluetooth.service user@${UIDN}.service

[Service]
User=${U}
Environment=XDG_RUNTIME_DIR=/run/user/${UIDN}
Environment=DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/${UIDN}/bus
Environment=PYTHONUNBUFFERED=1
AmbientCapabilities=CAP_NET_RAW CAP_NET_ADMIN
ExecStartPre=-+/usr/sbin/rfkill unblock bluetooth
ExecStartPre=/bin/sh -c 'for i in \$(seq 30); do [ -S /run/user/${UIDN}/pipewire-0 ] && exit 0; sleep 1; done; exit 0'
ExecStart=/usr/bin/python3 ${DIR}/btheadsetd.py
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
systemctl enable btheadset-usb-gadget.service btheadsetd.service
systemctl restart bluetooth
systemctl start btheadset-usb-gadget.service || true
systemctl restart btheadsetd.service
echo "done. reboot to enable USB device mode."
