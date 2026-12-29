#!/usr/bin/env bash
# Installation propre et isolée du service systemd sem6000-web sur Raspberry Pi 4 (Bookworm)
set -euo pipefail

WEBAPP_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SERVICE_NAME="sem6000-web"
RUN_USER="${SUDO_USER:-$USER}"

echo "[1/3] Préparation du virtualenv Python dans ${WEBAPP_DIR}/.venv ..."
sudo apt-get update -qq
sudo apt-get install -y python3-venv python3-pip

sudo -u "${RUN_USER}" python3 -m venv "${WEBAPP_DIR}/.venv"
sudo -u "${RUN_USER}" "${WEBAPP_DIR}/.venv/bin/pip" install --upgrade pip
sudo -u "${RUN_USER}" "${WEBAPP_DIR}/.venv/bin/pip" install -r "${WEBAPP_DIR}/requirements.txt"

if [ ! -f "${WEBAPP_DIR}/.env" ]; then
    sudo -u "${RUN_USER}" cp "${WEBAPP_DIR}/.env.example" "${WEBAPP_DIR}/.env"
    echo "⚠️  Pensez à renseigner SEM_MQTT_PASSWORD (et SEM_PARK_PIN_HEX ou via l'UI Web) dans ${WEBAPP_DIR}/.env puis relancez : sudo systemctl restart ${SERVICE_NAME}"
fi
chown "${RUN_USER}:${RUN_USER}" "${WEBAPP_DIR}/.env"
chmod 600 "${WEBAPP_DIR}/.env"

echo "[2/3] Création de l'unité systemd /etc/systemd/system/${SERVICE_NAME}.service ..."
sudo tee "/etc/systemd/system/${SERVICE_NAME}.service" >/dev/null <<EOF
[Unit]
Description=GatewaySEM6000 - Console Web & Controleur MQTT (SEMNetworkController)
After=network-online.target mosquitto.service
Wants=network-online.target

[Service]
Type=simple
User=${RUN_USER}
AmbientCapabilities=CAP_DAC_READ_SEARCH
WorkingDirectory=${WEBAPP_DIR}
ExecStart=${WEBAPP_DIR}/.venv/bin/uvicorn app:app --host 0.0.0.0 --port 8090 --timeout-graceful-shutdown 2
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

echo "[3/3] Activation et démarrage du service ${SERVICE_NAME} ..."
sudo systemctl daemon-reload
sudo systemctl enable --now "${SERVICE_NAME}.service"
sudo systemctl status "${SERVICE_NAME}.service" --no-pager
echo ""
echo "✅ Console Web accessible sur : http://$(hostname -I | awk '{print $1}'):8090"
