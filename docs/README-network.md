# Pi networking and the NC-Pad hotspot

The dashboard needs a network between the phone and the Pi. Charging does not: the STM32
runs the full charge sequence on its own, so without a network only monitoring, remote
controls and firmware updates are unavailable.

## Automatic Wi-Fi fallback

`ncpad-wifi-fallback.service` keeps the Pi on a known Wi-Fi network whenever one is in range,
and otherwise runs the Pi's own hotspot:

| Situation | What the Pi does | Dashboard address |
|---|---|---|
| A known Wi-Fi network is in range | Stays on it (normal NetworkManager behaviour) | `http://ncpad.local:8080` or the Pi's IP |
| No known Wi-Fi for 60 s (never in the first 90 s after boot) | Starts the hotspot **NC-Pad** | `http://10.42.0.1:8080` |
| Hotspot on, no phone connected | Every 5 min, switches the hotspot off for up to 45 s to look for known Wi-Fi; restarts the hotspot if none is found | |
| Hotspot on, a phone connected | Keeps the hotspot on | `http://10.42.0.1:8080` |

To use the hotspot: on the phone, join Wi-Fi **NC-Pad** with the hotspot password, then in the
NC-Pad app set the Pi address to `10.42.0.1:8080` (sidebar, *App settings: Pi address*).
Android may report "no internet" on this network; choose to stay connected.

The hotspot password is kept on the Pi in `/etc/default/ncpad-wifi` (root only):

```sh
sudo cat /etc/default/ncpad-wifi
```

## Install or change

From `~/NC_PAd` on the Pi:

```sh
sudo bash tools/pi/install_wifi_fallback.sh
```

Re-running keeps the existing name and password. To change them:

```sh
sudo NCPAD_HOTSPOT_SSID=NC-Pad NCPAD_HOTSPOT_PSK='new-password' bash tools/pi/install_wifi_fallback.sh
```

The installer adds a NetworkManager connection `ncpad-hotspot` (access point, `10.42.0.1/24`,
WPA2, autoconnect off) and the service. It does not touch the current Wi-Fi connection.

Timing can be tuned in `/etc/default/ncpad-wifi` (`OFFLINE_GRACE`, `RETRY_EVERY`), followed by
`sudo systemctl restart ncpad-wifi-fallback`.

## Adding another known network

```sh
sudo nmcli device wifi connect "<network name>" password "<password>"
```

NetworkManager remembers it and the Pi joins it automatically whenever it is in range,
including a phone's mobile hotspot.

## Checking

```sh
systemctl status ncpad-wifi-fallback
journalctl -u ncpad-wifi-fallback -f      # shows when the hotspot starts or Wi-Fi is found
nmcli device                              # wlan0: known network name, or ncpad-hotspot
```

## Other options without Wi-Fi

- **Phone hotspot**: add the phone's hotspot as a known network (above). The Pi's address then
  comes from the phone (see its hotspot settings); `ncpad.local` may not resolve there.
- **Ethernet**: connect the Pi to a laptop or router with a cable; use the Pi's wired IP.
- **Local screen**: an HDMI touchscreen on the Pi showing the dashboard needs no network.
