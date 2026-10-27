#!/usr/bin/env bash
# Installs the NC-Pad Wi-Fi fallback: the Pi stays on known Wi-Fi when it can,
# and otherwise runs its own hotspot (default name "NC-Pad", dashboard at
# http://10.42.0.1:8080). Safe to run again; it keeps an existing password.
#
#   sudo bash tools/pi/install_wifi_fallback.sh
#   sudo NCPAD_HOTSPOT_SSID=MyPad NCPAD_HOTSPOT_PSK='new password' bash tools/pi/install_wifi_fallback.sh
#
# Settings and the hotspot password: /etc/default/ncpad-wifi (root only).
# Installing does not touch the current Wi-Fi connection.
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Run with sudo." >&2
    exit 1
fi

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
CONF=/etc/default/ncpad-wifi
CON=ncpad-hotspot
IFACE=wlan0

command -v nmcli >/dev/null || { echo "NetworkManager (nmcli) is required." >&2; exit 1; }
command -v iw >/dev/null || apt-get install -y iw

# Keep the existing SSID/password unless new ones are given.
SSID="NC-Pad"
PSK=""
if [[ -r $CONF ]]; then
    # shellcheck disable=SC1090
    . "$CONF"
    SSID="${NCPAD_HOTSPOT_SSID_SAVED:-$SSID}"
    PSK="${NCPAD_HOTSPOT_PSK_SAVED:-}"
fi
SSID="${NCPAD_HOTSPOT_SSID:-$SSID}"
PSK="${NCPAD_HOTSPOT_PSK:-$PSK}"
if [[ -z $PSK ]]; then
    # tr is cut off by head on purpose; don't let pipefail treat that as an error.
    PSK="$( (LC_ALL=C tr -dc 'A-HJ-NP-Za-km-z2-9' </dev/urandom || true) | head -c 12 )"
fi
if (( ${#PSK} < 8 || ${#PSK} > 63 )) || [[ $PSK == *"'"* || $SSID == *"'"* ]]; then
    echo "The hotspot password must be 8-63 characters, and neither it nor the name may contain '." >&2
    exit 1
fi

umask 077
cat >"$CONF" <<EOF
# NC-Pad Wi-Fi fallback settings (read by ncpad-wifi-fallback).
NCPAD_HOTSPOT_SSID_SAVED='$SSID'
NCPAD_HOTSPOT_PSK_SAVED='$PSK'
OFFLINE_GRACE=60
RETRY_EVERY=300
EOF
chmod 600 "$CONF"

# The hotspot never connects by itself (autoconnect no); only the fallback
# service starts it, so an existing Wi-Fi connection is never interrupted.
if nmcli -g NAME connection show | grep -qx "$CON"; then
    nmcli connection modify "$CON" 802-11-wireless.ssid "$SSID" wifi-sec.psk "$PSK"
else
    nmcli connection add type wifi ifname "$IFACE" con-name "$CON" autoconnect no ssid "$SSID" \
        802-11-wireless.mode ap 802-11-wireless.band bg 802-11-wireless.channel 6 \
        ipv4.method shared ipv4.addresses 10.42.0.1/24 ipv6.method disabled \
        wifi-sec.key-mgmt wpa-psk wifi-sec.proto rsn wifi-sec.pairwise ccmp wifi-sec.group ccmp \
        wifi-sec.psk "$PSK" >/dev/null
fi

install -m 755 "$SCRIPT_DIR/network/ncpad-wifi-fallback.sh" /usr/local/bin/ncpad-wifi-fallback
install -m 644 "$SCRIPT_DIR/network/ncpad-wifi-fallback.service" /etc/systemd/system/ncpad-wifi-fallback.service
systemctl daemon-reload
systemctl enable --now ncpad-wifi-fallback.service
systemctl restart ncpad-wifi-fallback.service

echo "Installed. Hotspot name: $SSID   password: in $CONF (sudo cat $CONF)"
echo "When the hotspot is on, the dashboard is at http://10.42.0.1:8080"
echo "Status: systemctl status ncpad-wifi-fallback   Log: journalctl -u ncpad-wifi-fallback -f"
