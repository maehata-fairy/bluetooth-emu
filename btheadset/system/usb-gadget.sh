#!/bin/bash
# Create a USB composite gadget: 2x CDC-ACM serial
#   ttyGS0 : btheadset command port
#   ttyGS1 : login console (getty)
set -e
G=/sys/kernel/config/usb_gadget/btheadset

stop() {
  [ -d "$G" ] || return 0
  echo "" > "$G/UDC" 2>/dev/null || true
  rm -f "$G"/configs/c.1/acm.* 2>/dev/null || true
  rmdir "$G"/configs/c.1/strings/0x409 "$G"/configs/c.1 2>/dev/null || true
  rmdir "$G"/functions/acm.* 2>/dev/null || true
  rmdir "$G"/strings/0x409 "$G" 2>/dev/null || true
}

if [ "$1" = "stop" ]; then stop; exit 0; fi

modprobe libcomposite
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config

UDC=$(ls /sys/class/udc 2>/dev/null | head -n1)
if [ -z "$UDC" ]; then
  echo "no UDC found (dtoverlay=dwc2,dr_mode=peripheral needed + reboot)" >&2
  exit 0
fi

stop
mkdir -p "$G"
cd "$G"
echo 0x1d6b > idVendor        # Linux Foundation
echo 0x0104 > idProduct       # Multifunction Composite Gadget
echo 0x0100 > bcdDevice
echo 0x0200 > bcdUSB
echo 0xEF > bDeviceClass      # Misc / IAD (needed by Windows for composite ACM)
echo 0x02 > bDeviceSubClass
echo 0x01 > bDeviceProtocol

SERIAL=$(awk '/^Serial/{print $3}' /proc/cpuinfo)
mkdir -p strings/0x409
echo "${SERIAL:-0000000000000000}" > strings/0x409/serialnumber
echo "RaspberryPi"               > strings/0x409/manufacturer
echo "BT Headset Emulator"       > strings/0x409/product

mkdir -p configs/c.1/strings/0x409
echo "CDC ACM x2" > configs/c.1/strings/0x409/configuration
echo 250 > configs/c.1/MaxPower

mkdir -p functions/acm.usb0 functions/acm.usb1
ln -s functions/acm.usb0 configs/c.1/
ln -s functions/acm.usb1 configs/c.1/

echo "$UDC" > UDC
echo "gadget bound to $UDC"
systemctl start --no-block serial-getty@ttyGS1.service || true
