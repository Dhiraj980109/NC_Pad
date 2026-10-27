#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
SERVICE_USER="${SUDO_USER:-$(id -un)}"
SERVICE_GROUP="$(id -gn "${SERVICE_USER}")"
SERVICE_FILE="/etc/systemd/system/nc-pad-dashboard.service"

if [[ ! -x "${PROJECT_DIR}/.venv/bin/python" ]]; then
    echo "Missing ${PROJECT_DIR}/.venv/bin/python. Create the virtual environment and install requirements first." >&2
    exit 1
fi

if ! id -nG "${SERVICE_USER}" | tr ' ' '\n' | grep -qx dialout; then
    usermod -aG dialout "${SERVICE_USER}"
fi

cat >"${SERVICE_FILE}" <<EOF
[Unit]
Description=NC_PAd charger dashboard
Wants=network-online.target
After=network-online.target

[Service]
Type=simple
User=${SERVICE_USER}
Group=${SERVICE_GROUP}
SupplementaryGroups=dialout
WorkingDirectory=${PROJECT_DIR}
Environment=NC_PAD_WEB_PIN=nc123
Environment=NC_PAD_WEB_PORT=8080
Environment=NC_PAD_SERIAL_PORT=/dev/serial0
ExecStart=${PROJECT_DIR}/.venv/bin/python ${PROJECT_DIR}/tools/pi/pi_dashboard.py
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
systemctl enable --now nc-pad-dashboard.service
systemctl restart nc-pad-dashboard.service
echo "Installed and started nc-pad-dashboard.service. Dashboard PIN is nc123."
echo "Check status with: sudo systemctl status nc-pad-dashboard.service"
echo "Open http://<pi-address>:8080 on the local network."
