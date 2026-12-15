# Console Web de Supervision & Gouvernance — `SEMNetworkController` (`webapp/`)

Application Web métier autonome branchée directement sur **Mosquitto (MQTT)** pour administrer le réseau de tours **ESP32-S3 (`SEMControlTower`)** et le parc de prises **Voltcraft SEM6000** sans surcharger Domoticz.
Architecture détaillée : [`../docs/web_console_architecture.md`](../docs/web_console_architecture.md).

---

## 1. Essai immédiat depuis le PC Windows (connecté au Mosquitto du RPi 4)

Aucun fichier de mot de passe à éditer si `include/wifi_secrets.h` est déjà présent dans le projet (les identifiants `MQTT_USER` / `MQTT_PASSWORD` y sont lus automatiquement, et l'interface Ethernet Gigabit `.38` du RPi 4 est testée en priorité avant le Wi-Fi `.58`).

Dans un terminal **PowerShell** à la racine du projet :
```powershell
.\webapp\run_windows.ps1
```
Puis ouvrir dans votre navigateur : **`http://127.0.0.1:8090`**

---

## 2. Installation permanente sur le Raspberry Pi 4 (`systemd`, 100 % réversible)

### Installer
```bash
chmod +x webapp/deploy/install_rpi4.sh webapp/deploy/uninstall_rpi4.sh
./webapp/deploy/install_rpi4.sh
nano webapp/.env   # Renseigner SEM_MQTT_PASSWORD='...'
sudo systemctl restart sem6000-web
```
Puis ouvrir : **`http://<IP_DU_RPI4>:8090`**

### Désinstaller proprement en 1 commande (retour à l'état initial)
```bash
./webapp/deploy/uninstall_rpi4.sh
```
