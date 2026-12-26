#!/bin/bash
# Remove the OpenCPN plugin, the tray icon, the monitor service and the patched bluetoothd.
# ~/jk-bms-monitor (the cloned upstream project, its config and history) is kept.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

rm -f "$HOME/.local/lib/opencpn/libjkbms_pi.so"
pkill -f "[.]local/bin/jkbms-tray" 2>/dev/null
rm -f "$HOME/.local/bin/jkbms-tray" "$HOME/.config/autostart/jkbms-tray.desktop"

sudo systemctl disable --now jk-bms-monitor 2>/dev/null
sudo rm -f /etc/systemd/system/jk-bms-monitor.service
sudo systemctl daemon-reload

sudo "$here/bluez/bluez-patch.sh" uninstall
echo "done (~/jk-bms-monitor kept)"
