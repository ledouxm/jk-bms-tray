#!/bin/bash
# One-shot setup on a Raspberry Pi (Raspberry Pi OS desktop, labwc + wf-panel-pi).
# Run as the desktop user, not as root (sudo is asked for when needed):
#
#   ./install.sh                     find the BMS by scanning, install everything
#   ./install.sh --address C8:47:..  use this BMS address
#   ./install.sh --no-bluez-patch    skip the patched bluetoothd (if your BMS does not need it)
#
# Installs:
#   1. jk-bms-monitor (upstream project) in ~/jk-bms-monitor, as a systemd service
#   2. the tray icon, started with the desktop session
#   3. the patched bluetoothd (see bluez/bluez-patch.sh)
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MONITOR_DIR="$HOME/jk-bms-monitor"
MONITOR_REPO=https://github.com/TeckOfficial/jk-bms-monitor.git
ADDRESS=""
BLUEZ_PATCH=1

while [ $# -gt 0 ]; do
    case "$1" in
        --address|-a) ADDRESS="$2"; shift 2 ;;
        --no-bluez-patch) BLUEZ_PATCH=0; shift ;;
        *) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
    esac
done
[ "$(id -u)" != 0 ] || { echo "run as your normal user, not root"; exit 1; }
log() { echo; echo "==> $*"; }

log "system packages"
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -q \
    git python3-venv bluetooth bluez python3-gi python3-cairo >/dev/null

# The patch goes first: without it, affected BMS units expose no services at all.
if [ "$BLUEZ_PATCH" = 1 ]; then
    log "patched bluetoothd"
    sudo "$here/bluez/bluez-patch.sh" install
fi

log "jk-bms-monitor"
if [ ! -d "$MONITOR_DIR/.git" ]; then
    git clone -q "$MONITOR_REPO" "$MONITOR_DIR"
fi
[ -x "$MONITOR_DIR/venv/bin/python" ] || python3 -m venv "$MONITOR_DIR/venv"
"$MONITOR_DIR/venv/bin/pip" install -q -r "$MONITOR_DIR/requirements.txt"

if [ -z "$ADDRESS" ] && [ -f "$MONITOR_DIR/config.json" ]; then
    ADDRESS="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("address",""))' "$MONITOR_DIR/config.json")"
fi
if [ -z "$ADDRESS" ]; then
    sudo systemctl stop jk-bms-monitor 2>/dev/null || true     # a connected BMS does not advertise
    echo "scanning for the BMS (close the JK app on your phone) ..."
    scan="$(cd "$MONITOR_DIR" && venv/bin/python monitor.py --scan)"
    echo "$scan"
    ADDRESS="$(echo "$scan" | grep 'looks like a JK BMS' | head -1 | awk '{print $1}')"
    [ -n "$ADDRESS" ] || { echo "no JK BMS found: rerun with --address"; exit 1; }
    echo "using $ADDRESS"
fi
if [ -f "$MONITOR_DIR/config.json" ]; then
    python3 - "$MONITOR_DIR/config.json" "$ADDRESS" <<'EOF'
import json, sys
p, a = sys.argv[1:]
c = json.load(open(p)); c["address"] = a
json.dump(c, open(p, "w"), indent=2)
EOF
else
    printf '{\n  "address": "%s",\n  "host": "0.0.0.0",\n  "port": 8000\n}\n' "$ADDRESS" > "$MONITOR_DIR/config.json"
fi

sed -e "s|^User=.*|User=$USER|" -e "s|/home/pi/jk-bms-monitor|$MONITOR_DIR|g" \
    "$MONITOR_DIR/jk-bms-monitor.service" | sudo tee /etc/systemd/system/jk-bms-monitor.service >/dev/null
sudo systemctl daemon-reload
sudo systemctl enable -q jk-bms-monitor
sudo systemctl restart jk-bms-monitor

log "tray icon"
install -D -m755 "$here/tray/jkbms_tray.py" "$HOME/.local/bin/jkbms-tray"
mkdir -p "$HOME/.config/autostart"
respawn=""; [ -x /usr/bin/lwrespawn ] && respawn="/usr/bin/lwrespawn "
sed "s|@EXEC@|${respawn}$HOME/.local/bin/jkbms-tray|" "$here/tray/jkbms-tray.desktop" \
    > "$HOME/.config/autostart/jkbms-tray.desktop"
# start it now in the running session, if there is one
pkill -f "[.]local/bin/jkbms-tray" 2>/dev/null || true
uid="$(id -u)"
if [ -S "/run/user/$uid/bus" ]; then
    DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$uid/bus" XDG_RUNTIME_DIR="/run/user/$uid" \
    WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}" \
        setsid nohup "$HOME/.local/bin/jkbms-tray" >/dev/null 2>&1 < /dev/null &
fi

log "done"
echo "dashboard: http://$(hostname -I | awk '{print $1}'):8000"
echo "monitor log: journalctl -u jk-bms-monitor -f"
[ "$BLUEZ_PATCH" = 1 ] && echo "bluez patch: sudo jkbms-bluez-patch status"
exit 0
