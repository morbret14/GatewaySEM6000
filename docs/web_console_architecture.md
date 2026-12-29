# Architecture de Supervision, d'Affectation & de Gouvernance Autonome — Réseau `GatewaySEM6000`

Ce document consigne la spécification architecturale de la **Console Web d'Administration & de Gouvernance Métier (`SEMNetworkController`)** branchée directement sur le bus nerveux **MQTT (Mosquitto)**, en complément de `docs/architecture.md` (protocole BLE SEM6000 et Couches 1/2/3 ESP32-S3).

---

## 1. Principes Directeurs & Arbitrages Structurants

### 1.1 Répartition des Responsabilités (« Agents Terrain Réflexes + Arbitre Central Léger »)
* **Les Tours ESP32-S3 (`SEMControlTower` + `SEMTowerMqttNode`) sont des agents terrain déterministes :** elles observent le spectre BLE en scan passif (`0 % TX`), publient leurs observations brutes sur MQTT et exécutent les affectations inscrites dans leurs topics `MQTT Retained`. Aucun dialogue pair-à-pair direct entre ESP32 afin d'éliminer tout risque de *Split-Brain* et de reflashage lors d'une évolution des règles de gouvernance.
* **Le service `SEMNetworkController` (`webapp/`, démon Python `FastAPI` + `paho-mqtt` sur Raspberry Pi 4 ou poste d'administration)** agrège les observations multi-tours, calcule les scores d'affinité explicables, émet les recommandations, exécute les décisions selon les politiques actives et sert la Console Web temps réel.
* **Survie hors ligne de la Console Web :** Toutes les décisions d'affectation, configurations et miroirs énergétiques résidant en **`MQTT Retained`** sur Mosquitto, l'arrêt temporaire du service Web n'interrompt ni les relevés BLE des Tours ni la remontée vers Domoticz.

### 1.2 Source de Vérité MQTT (`Retained`) vs Profondeur Temporelle (`SQLite`)
* **Mosquitto (`Retained`)** porte 100 % de la vérité de l'état présent (Tours, Prises, Politiques, Recommandations ouvertes, Décisions actives).
* **Base locale légère (`webapp/sem_network.db`, hors Git)** : conserve uniquement les séries glissantes RSSI (calcul de stabilité/écart-type et détection d'inactivité sur 14 jours) ainsi que le journal chronologique d'audit réversible.

### 1.3 Indépendance vis-à-vis de Domoticz lors des Transferts Inter-Tours
Les topics MQTT d'état d'une prise sont adressés par l'identifiant immuable de la prise (`sem6000/plugs/<plug_uid>/state/...`), jamais sous le préfixe d'une Tour. Le transfert d'une prise de la `Tour A` vers la `Tour B` est ainsi 100 % transparent pour les `IDX` et historiques Domoticz.

### 1.4 Gouvernance Humaine : Les 4 Piliers
« *Les prises peuvent être autonomes, mais elles ne doivent jamais devenir indépendantes de toute supervision. Le réseau doit pouvoir prendre des décisions seul, mais il doit toujours être capable d'expliquer ses décisions à un humain et de lui laisser le dernier mot lorsqu'il le souhaite.* »

| Pilier | Question métier | Émetteur | Emplacement MQTT |
| :--- | :--- | :--- | :--- |
| **1. État Observé** | *Que voit réellement le matériel en ce moment ?* | Tours ESP32 + Agrégateur | `sem6000/towers/+/passive_scan` & `sem6000/observed/radio_matrix` |
| **2. Politiques** | *Quelles règles et limites l'administrateur impose-t-il ?* | Administrateur | `sem6000/policies/global` (`Retained`) |
| **3. Recommandations** | *Que suggère le système et avec quelles preuves ?* | `SEMNetworkController` | `sem6000/recommendations/<rec_id>` (`Retained`) |
| **4. Décisions** | *Quel ordre est appliqué et comment l'annuler ?* | Admin ou Politique `AUTO` | `sem6000/decisions/assignments/<plug_uid>` (`Retained`) + Audit SQLite |

---

## 2. Arbre Normatif des Topics MQTT (`sem6000/...`)

### 2.1 Topics des Tours (`sem6000/towers/<tower_uid>/...`)
* `status` (`Retained`, LWT) : `"online"` | `"offline"`
* `telemetry` (Non-retained, ~20 s) : `uptime_s`, `free_heap_b`, `wifi_ssid`, `wifi_rssi`, `mode`, `pause_rem_s`, `ble_frames`, `sem_frames`, `gatt_sessions`, `skipped_silent`
* `passive_scan` (`Retained`, ~20 s) : inventaire des prises SEM6000 entendues (`mac`, `hw`, `rssi`, `avg_rssi`, `frames`, `age_s`)
* `config` (`Retained` ou ponctuel) : `friendly_name`, `poll_period_sec`, `adv_silence_sec`, `operating_mode`
* `config/current` (`Retained`) : configuration effective persistée en NVS par la Tour (`fw_version`, `ota_partition`, `park_pin_tag`, `active_wifi_slot`, `wifi_preferred`, `wifi_secondary_ssid`, `ip`, `broker`)
* `assigned_pool` (`Retained`) : liste des prises confiées en GATT à cette Tour (+ `release_pin_macs` pour remise à `0000` lors d'une exclusion volontaire)
* `active_pool` (`Retained`) : acquittement des prises effectivement verrouillées par cette Tour
* `health` (`Retained`, ~60 s) : boîte noire NVS (`boot_count`, `crash_count`, `last_reset`), SRAM/pile (`free_b`, `min_free_b`, `largest_block_b`, `stack_min_free_b`), réseau et compteurs GATT Niveau 1 (+ `plugs_l2` si mode Apprentissage Niveau 2 actif)
* `ota/status` (Non-retained) : progression temps réel d'une mise à jour firmware OTA (`queued`, `downloading`, `verifying`, `rebooting`, `error`)
* `cmd/mode`, `cmd/poll_sec`, `cmd/wifi`, `cmd/pin`, `cmd/ota`, `cmd/diag` (Non-retained : secrets Wi-Fi, PIN 32 bits et jetons OTA jamais stockés sur le broker)

### 2.2 Topics des Prises (`sem6000/plugs/<plug_uid>/...`)
*(où `<plug_uid>` est dérivé de la MAC normalisée : `sem_plug_b0b1136b43f0`)*
* `registry` (`Retained`) : `admin_state` (`DISCOVERED` | `MANAGED` | `IGNORED`), `friendly_name`, `profile` (`VE` | `CYCLIQUE` | `FROID` | `IT_MEDIA` | `LABO`), `pinned_tower_uid`, `notes`
* `hardware_config` (`Retained`, *Desired*) :
  * `sync_ble_name` (`true`), `led_ring_enabled` (`true`/`false`), `overload_pmax_w` (`3680`),
  * `tariff_policy` : `reduced_period_enabled` (**`false` par défaut** — adapté à la réforme française à 2 créneaux HC non gérable par le registre mono-créneau du firmware SEM6000), `standard_eur_per_kwh` (**`0.10` par défaut** pour calcul mental immédiat `1 € = 10 kWh`), `reduced_eur_per_kwh` (`0.10`), `single_window_start` (`"22:00"`), `single_window_end` (`"06:00"`).
* `hardware_config/current` (`Retained`, *Reported*) : état relu sur la prise via `requestSettings()` + statut `pin_locked_32` et purge des automatismes internes (`schedulers_clean`, `random_clean`, `timer_clean`).
* `energy_mirror` (`Retained`) : miroir inter-tours complet (`perpetual_wh`, `last_0400_wh`, `last_h23_wh`, `last_epoch`) hydraté atomiquement en RAM + NVS dès que `last_epoch` est plus récent que la NVS locale.
* `cmd/relay` (`"ON"` | `"OFF"`), `cmd/set_index_wh` (Non-retained, recalage administratif de l'index perpétuel).

### 2.3 Topics de Gouvernance
* `sem6000/observed/radio_matrix` (`Retained`) : matrice consolidée multi-tours + scores d'affinité `/100`.
* `sem6000/policies/global` (`Retained`) : seuils radio (`min_manageable_rssi_dbm: -90`, `handover_min_gain_db: 8`), capacité (`max_plugs_per_tower: 6`), délais (`tower_offline_failover_sec: 180`, `plug_abandon_recommend_days: 14`) et modes d'autonomie (`DISABLED` | `MANUAL_ONLY` | `RECOMMEND_ONLY` | `AUTO_EXECUTE`).
* `sem6000/policies/observability` (`Retained`) : les 4 paramètres sobres d'observabilité (`check_period_min: 5`, `domoticz_wh_tolerance: 15`, `gatt_warn_fail_pct: 15`, `learning_mode` avec auto-extinction TTL `24 h` / `7 j` et `learning_scope`).
* `sem6000/recommendations/<rec_id>` (`Retained`) : recommandations explicables ouvertes.
* `sem6000/decisions/assignments/<plug_uid>` (`Retained`) : décisions exécutoires avec `previous_tower_uid` pour `Rollback` en un clic.
* `sem6000/events/governance` (Non-retained) : flux temps réel des événements.

---

## 3. Score d'Affinité Explicable (`/100`) & Protocole de Handover

1. **Score `/100` d'un couple `(Tour, Prise)` :**
   * `< -90 dBm`, Tour `offline` **ou Tour en mode `Sommeil / Réserve` (radio BLE coupée)** : **Non éligible GATT (`0 pt`)**.
   * **Niveau RSSI moyen (0..60 pts)** : linéaire de `-90 dBm` (`15 pts`) à `-65 dBm` (`60 pts`).
   * **Stabilité & Présence (0..20 pts)** : continuité des annonces (`age_s <= 15 s`) et faible écart-type RSSI sur fenêtre glissante.
   * **Marge de Capacité Tour (0..20 pts)** : disponibilité dans le pool (`managed_count / max_plugs_per_tower`).
2. **État Global `Sommeil / Réserve Auto-Réveillable` & Condition de Pool Vide :**
   * Une Tour comporte un unique mode sommeil : **réserve dormante auto-réveillable** (radio BLE totalement éteinte : `0` scan passif, `0` session GATT ; réveillable manuellement ou automatiquement par la politique de *Failover* si une Tour principale tombe).
   * La mise en sommeil est **refusée** tant que la Tour gère un pool non nul de prises (`Pool > 0`), sauf via la procédure **`Drain & Sleep`** qui évacue préalablement les prises vers d'autres Tours en service éligibles (`>= -90 dBm`).
3. **Élagage des Widgets d'une Tour dans Domoticz (`SEMTowerMqttNode v0.1.2`) :**
   * Domoticz ne conserve pour chaque Tour que le **trio de santé long terme** : **`Statut` (`*_online`)**, **`Signal Wi-Fi` (`*_wifi_signal` en `dbm`)** et **`Free Heap` (`*_free_heap` en `kB`)**. Les widgets `Mode`, `Scan Passif BLE` et `Periode poll` sont purgés du broker et intégralement pris en charge par la Console Web.
4. **Anti-Oscillation :** Hystérésis `+8 dB` maintenue sur fenêtre glissante (`20 min`) + respect absolu de `pinned == true`.
5. **Handover Atomique en 3 Temps (Jalon 2) :** Retrait de `Tour A/assigned_pool` $\rightarrow$ publication finale `energy_mirror` + acquittement `Tour A/active_pool` $\rightarrow$ ajout dans `Tour B/assigned_pool`.

---

## 4. État de Réalisation & Déploiement Production (`Console v0.2.7`)

* **Jalon 1 (`LIVRÉ`) :** Démon Python `FastAPI` + `paho-mqtt` + `SQLite`, Matrice Sonar multi-tours à tri stable (`Par Tour puis Nom` / `Par Nom`), baptême & qualification `DISCOVERED / IGNORED`, pré-configuration matérielle LED/Tarif `0,10 €`, Flotte des Tours & Paramétrage complet MQTT + Double Wi-Fi pilotable à distance avec repli de sécurité.
* **Jalon 2 (`LIVRÉ`) :** Exécution dynamique de `assigned_pool`, `hardware_config`, verrouillage/libération automatique du **Code PIN binaire 32 bits** (`webapp/.env`, empreinte `#XXXX`) et hydratation atomique complète de `energy_mirror` (`SEMTowerMqttNode v0.2.5+` / `ManagedSEM6000 v0.2.4+`) + Handover atomique inter-tours + remontée Domoticz épurée (`Énergie + Puissance combinées`, `Relais`, et capteur consolidé `Réseau électrique SEM6000`).
* **Jalon 3 (`LIVRÉ`) :** Moteur de Recommandations explicables (`RECOMMEND_ONLY`), approbation/rejet, épinglage et `Rollback` + **Dépôt et déploiement Firmware OTA HTTP** à manifeste `.rodata` déterministe (`@@SEM6000_FW_MANIFEST|...|END@@`) + Déploiement en service `systemd` (`sem6000-web`) sur le **Raspberry Pi 4** protégé par authentification HTTP Basic.
* **Observabilité & Réconciliation Déterministe (`BKL-013`, `LIVRÉ v0.2.7`) :** Onglet **`🩺 Santé & Sondes`** à 2 niveaux (Surveillance permanente 5 min + Apprentissage à TTL), 6 invariants déterministes, réconciliation SQLite Domoticz + WAL par snapshot RAM `/dev/shm` sous `CAP_DAC_READ_SEARCH`, rétention étagée 30 j / 180 j et export `/api/diagnostics/bundle` (`tools/fetch_diag.ps1`).
* **Jalon 4 (`EN COURS`) :** Modes `AUTO_EXECUTE` opérationnels sur le parc complet (3 Tours, 10 prises gérées) ; restant à spécifier/implémenter : arbitrage énergétique `HOLD_DOMOTICZ` (`BKL-001`) et stratégie de gel monotone sur baisse d'index (`BKL-012`).
