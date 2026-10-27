#!/usr/bin/env bash
# NC-Pad Wi-Fi fallback (runs as ncpad-wifi-fallback.service).
#
# Stays on a known Wi-Fi network whenever one is in range. When the Pi has had
# no Wi-Fi for OFFLINE_GRACE seconds, it starts the NC-Pad hotspot so a phone
# can still reach the dashboard (http://10.42.0.1:8080). While nobody is
# connected to the hotspot, it periodically switches it off for a moment to
# look for known networks again, so the Pi returns to normal Wi-Fi by itself.
#
# Settings: /etc/default/ncpad-wifi (written by install_wifi_fallback.sh).

set -u

HOTSPOT_CON=ncpad-hotspot
IFACE=wlan0
BOOT_GRACE=90       # never start the hotspot within this many seconds of boot
OFFLINE_GRACE=60    # seconds without Wi-Fi before the hotspot starts
RETRY_EVERY=300     # while the hotspot is idle, look for known Wi-Fi this often
RETRY_WINDOW=45     # seconds to wait for a known network during a retry
POLL=10

[ -r /etc/default/ncpad-wifi ] && . /etc/default/ncpad-wifi

log() { echo "$*"; }    # stdout goes to the journal

uptime_s() { cut -d. -f1 /proc/uptime; }
now() { date +%s; }

active_con() { nmcli -g GENERAL.CONNECTION device show "$IFACE" 2>/dev/null; }
dev_state() { nmcli -g GENERAL.STATE device show "$IFACE" 2>/dev/null | cut -d' ' -f1; }   # 100 = connected

hotspot_active() { [ "$(active_con)" = "$HOTSPOT_CON" ]; }
on_known_wifi() { [ "$(dev_state)" = "100" ] && [ "$(active_con)" != "$HOTSPOT_CON" ]; }
hotspot_clients() { iw dev "$IFACE" station dump 2>/dev/null | grep -c '^Station' || true; }

start_hotspot() {
    log "No known Wi-Fi for ${OFFLINE_GRACE}s: starting hotspot '$HOTSPOT_CON'"
    nmcli connection up "$HOTSPOT_CON" >/dev/null 2>&1 || log "Could not start the hotspot"
}

# Briefly stops the hotspot so NetworkManager can join a known network.
# Restarts the hotspot if none appears within RETRY_WINDOW.
retry_known_wifi() {
    log "Hotspot idle: looking for known Wi-Fi"
    nmcli connection down "$HOTSPOT_CON" >/dev/null 2>&1
    local deadline=$(( $(now) + RETRY_WINDOW ))
    while [ "$(now)" -lt "$deadline" ]; do
        sleep 5
        if on_known_wifi; then
            log "Joined known Wi-Fi '$(active_con)'"
            return
        fi
    done
    start_hotspot
}

if ! nmcli -g NAME connection show | grep -qx "$HOTSPOT_CON"; then
    log "Connection '$HOTSPOT_CON' does not exist; run install_wifi_fallback.sh"
    exit 1
fi

offline_since=""
last_retry=$(now)
log "Watching $IFACE (offline grace ${OFFLINE_GRACE}s, retry every ${RETRY_EVERY}s)"

while true; do
    if hotspot_active; then
        offline_since=""
        if [ $(( $(now) - last_retry )) -ge "$RETRY_EVERY" ]; then
            if [ "$(hotspot_clients)" -eq 0 ]; then
                retry_known_wifi
            fi
            last_retry=$(now)
        fi
    elif on_known_wifi; then
        offline_since=""
    else
        offline_since=${offline_since:-$(now)}
        if [ $(( $(now) - offline_since )) -ge "$OFFLINE_GRACE" ] && [ "$(uptime_s)" -ge "$BOOT_GRACE" ]; then
            start_hotspot
            last_retry=$(now)
            offline_since=""
        fi
    fi
    sleep "$POLL"
done
