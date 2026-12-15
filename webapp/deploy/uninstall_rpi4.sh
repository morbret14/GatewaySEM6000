#!/usr/bin/env bash
# Désinstallation complète et propre du service sem6000-web sur Raspberry Pi 4
set -euo pipefail

SERVICE_NAME="sem6000-web"

echo "Arrêt et suppression du service systemd ${SERVICE_NAME} ..."
sudo systemctl disable --now "${SERVICE_NAME}.service" 2>/dev/null || true
sudo rm -f "/etc/systemd/system/${SERVICE_NAME}.service"
sudo systemctl daemon-reload
echo "✅ Service ${SERVICE_NAME} intégralement retiré du système."
