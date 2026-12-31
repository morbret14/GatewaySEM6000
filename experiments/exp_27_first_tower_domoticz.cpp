/**
 * @file exp_27_first_tower_domoticz.cpp
 * @brief Expérience 27 : Première Tour de Contrôle Autonome (« nue », 0 prise assignée au pool)
 *        auto-découverte et pilotable en direct dans Domoticz v2026.3 via Mosquitto :
 *          - Démarrage 100 % autonome sans pause bloquante (permet de tester le bouton "Reboot" depuis Domoticz !).
 *          - UID technique matériel auto-généré (sem_tower_XXXXXX), servant de nom d'affichage au bootstrap
 *            puis de clé interne immuable après personnalisation via sem6000/towers/<uid>/config.
 *          - Wi-Fi double profil NVS (Primaire + Secondaire).
 *          - Auto-découverte du broker MQTT sur le LAN via mDNS (_sem6000-mqtt._tcp) + repli cache NVS
 *            (avec saisie assistée d'IP de secours si le routeur filtre le multicast mDNS).
 *          - Scan Passif BLE continu (0 % TX) remontant dans Domoticz les prises SEM6000 détectées à portée.
 *
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.5 (MANAGED_SEM6000_VERSION_HEX >= 0x000205)
 * @requires SEMControlTower >= v0.3.3 (SEM_CONTROL_TOWER_VERSION_HEX >= 0x000303)
 * @requires SEMTowerMqttNode >= v0.2.8 (SEM_TOWER_MQTT_NODE_VERSION_HEX >= 0x000208)
 */

#include <Arduino.h>
#include <WiFi.h>
#include <NimBLEDevice.h>
#include <ctime>
#include <cstring>
#include <cstdio>
#include "SEMControlTower.h"
#include "SEMTowerMqttNode.h"
#include "wifi_secrets.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000401,
              "exp_27_first_tower_domoticz.cpp requiert SEM6000Device >= v0.4.1");
static_assert(MANAGED_SEM6000_VERSION_HEX >= 0x000205,
              "exp_27_first_tower_domoticz.cpp requiert ManagedSEM6000 >= v0.2.5");
static_assert(SEM_CONTROL_TOWER_VERSION_HEX >= 0x000303,
              "exp_27_first_tower_domoticz.cpp requiert SEMControlTower >= v0.3.3");
static_assert(SEM_TOWER_MQTT_NODE_VERSION_HEX >= 0x000208,
              "exp_27_first_tower_domoticz.cpp requiert SEMTowerMqttNode >= v0.2.8");

// Dimensionnement généreux de la pile FreeRTOS de loopTask (16 Ko au lieu des 8 Ko par défaut Arduino-ESP32)
SET_LOOP_TASK_STACK_SIZE(16384);

#ifndef SEM_PARK_PIN_HEX
#define SEM_PARK_PIN_HEX 0x00000000UL
#endif

#ifndef WIFI_SSID_2
#define WIFI_SSID_2     ""
#endif
#ifndef WIFI_PASSWORD_2
#define WIFI_PASSWORD_2 ""
#endif
#ifndef MQTT_USER
#define MQTT_USER       ""
#endif
#ifndef MQTT_PASSWORD
#define MQTT_PASSWORD   ""
#endif

// Instances statiques (0 prise enregistrée dans le pool pour cette première étape !)
static SEMControlTower  g_tower(30000UL, 8000UL);
static SEMTowerMqttNode g_mqttNode(g_tower);

static void formatNowTimestamp(char* buf, size_t maxLen) {
    struct tm t = {};
    if (getLocalTime(&t, 10) && (t.tm_year + 1900) >= 2025) {
        strftime(buf, maxLen, "%Y-%m-%d %H:%M:%S", &t);
    } else {
        snprintf(buf, maxLen, "uptime+%lus", (unsigned long)(millis() / 1000UL));
    }
}

static bool readLineWithTimeout(char* outBuf, size_t maxLen, uint32_t timeoutMs) {
    while (Serial.available()) Serial.read();
    size_t idx = 0;
    uint32_t t0 = millis();

    while ((millis() - t0) < timeoutMs) {
        while (Serial.available() > 0) {
            char c = (char)Serial.read();
            t0 = millis(); // Prolonge tant que l'utilisateur tape
            if (c == '\r' || c == '\n') {
                outBuf[idx] = '\0';
                Serial.println();
                return (idx > 0);
            } else if ((c == '\b' || c == 0x7F) && idx > 0) {
                idx--;
                Serial.print("\b \b");
            } else if (c >= 32 && idx + 1 < maxLen) {
                outBuf[idx++] = c;
                Serial.print(c);
            }
        }
        delay(25);
    }
    outBuf[0] = '\0';
    return false;
}

static const char* modeToStr(TowerOperatingMode m) {
    switch (m) {
        case TOWER_MODE_PAUSE_GATT_TTL: return "Pause_BLE_15m";
        case TOWER_MODE_STANDBY_SPARE:  return "Sommeil_Reserve (BLE OFF)";
        case TOWER_MODE_NOMINAL:
        default:                        return "Nominal";
    }
}

static void printTowerDiagnostics() {
    TowerPassiveScanStats st;
    g_tower.getPassiveScanStats(st);

    char ts[24];
    formatNowTimestamp(ts, sizeof(ts));
    IPAddress ip = WiFi.localIP();

    Serial.println("\n  ==============================================================================================================");
    Serial.printf("  🗼 ÉTAT TOUR DE CONTRÔLE [%s] — UID=%s | Nom=\"%s\"\n",
                  ts, g_mqttNode.getTowerUid(), g_mqttNode.getFriendlyName());
    Serial.printf("     Wi-Fi  : %s (\"%s\", IP=%u.%u.%u.%u, %ld dBm, Wi-Fi2=%s)\n",
                  g_mqttNode.isWifiConnected() ? "🟢 CONNECTÉ" : "🔴 COUPÉ",
                  g_mqttNode.getActiveWifiSsid(),
                  (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3],
                  (long)(g_mqttNode.isWifiConnected() ? WiFi.RSSI() : -100),
                  g_mqttNode.hasSecondaryWifi() ? "configuré" : "non configuré");
    Serial.printf("     MQTT   : %s -> Broker %s:%u | Heap libre = %.1f Ko\n",
                  g_mqttNode.isMqttConnected() ? "🟢 CONNECTÉ" : "🟡 EN ATTENTE",
                  g_mqttNode.getBrokerHost(),
                  (unsigned)g_mqttNode.getBrokerPort(),
                  (float)ESP.getFreeHeap() / 1024.0f);
    Serial.printf("     Mode   : %-15s (Pause rest.=%lus) | Période Poll = %lu s | Seuil Silence Adv = %lu s\n",
                  modeToStr(st.operatingMode),
                  (unsigned long)st.remainingPauseSec,
                  (unsigned long)(g_tower.getNominalPollPeriodMs() / 1000UL),
                  (unsigned long)(g_tower.getAdvSilenceThresholdMs() / 1000UL));
    Serial.printf("     Scan   : %s | Trames BLE=%lu | Trames SEM6000=%lu | Pool=%u prise(s)\n",
                  st.passiveScanActive ? "🟢 PASSIF ACTIF (0% TX)" : "⏸️ INACTIF",
                  (unsigned long)st.totalBleFramesInspected,
                  (unsigned long)st.totalSem6000FramesMatched,
                  (unsigned)g_tower.getManagedCount());

    size_t mCount = g_tower.getManagedCount();
    if (mCount > 0) {
        Serial.println("  --------------------------------------------------------------------------------------------------------------");
        Serial.printf("     PRISES DU POOL GÉRÉ EN GATT PAR CETTE TOUR (%u prise(s))\n", (unsigned)mCount);
        for (size_t i = 0; i < mCount; i++) {
            TowerManagedStatus ms;
            if (!g_tower.getManagedSlotStatus(i, ms)) continue;
            uint32_t ageS = (ms.lastSeenAgeMs == UINT32_MAX) ? 9999UL : (ms.lastSeenAgeMs / 1000UL);
            Serial.printf("       *%02u | %-18s | MAC=%s | HW %s | RSSI=%4d dBm (moy %5.1f) | Index=%7lu Wh | Âge=%lus%s\n",
                          (unsigned)(i + 1),
                          ms.label,
                          ms.mac,
                          ms.advIsHw3 ? "3.0" : "2.0",
                          (int)ms.lastRssiDbm,
                          ms.avgRssiDbm,
                          (unsigned long)ms.perpetualIndexWh,
                          (unsigned long)ageS,
                          ms.inGreyZone ? " [ZONE_GRISE]" : "");
        }
    }

    static TowerUnassignedPlug unassigned[SEMControlTower::MAX_UNASSIGNED_PLUGS];
    size_t uCount = 0;
    g_tower.getUnassignedPlugsSnapshot(unassigned, SEMControlTower::MAX_UNASSIGNED_PLUGS, uCount);

    for (size_t i = 0; i + 1 < uCount; i++) {
        for (size_t j = i + 1; j < uCount; j++) {
            if (unassigned[j].avgRssiDbm > unassigned[i].avgRssiDbm) {
                TowerUnassignedPlug tmp = unassigned[i];
                unassigned[i] = unassigned[j];
                unassigned[j] = tmp;
            }
        }
    }

    Serial.println("  --------------------------------------------------------------------------------------------------------------");
    Serial.printf("     PRISES SEM6000 HORS POOL DÉTECTÉES EN SCAN PASSIF (%u prise(s))\n", (unsigned)uCount);
    for (size_t i = 0; i < uCount; i++) {
        const TowerUnassignedPlug& u = unassigned[i];
        Serial.printf("       #%02u | MAC=%s | HW %s [%02X %02X] | RSSI=%4d dBm (moy %5.1f) | Annonces=%6lu | Âge=%lus\n",
                      (unsigned)(i + 1),
                      u.mac,
                      u.isHw3 ? "3.0" : "2.0",
                      (unsigned)u.mfgHeader[0], (unsigned)u.mfgHeader[1],
                      (int)u.lastRssiDbm, u.avgRssiDbm,
                      (unsigned long)u.advFrameCount,
                      (unsigned long)(u.lastSeenAgeMs / 1000UL));
    }
    Serial.println("  --------------------------------------------------------------------------------------------------------------");
    Serial.printf("  💡 Astuce MQTT pour baptiser ou configurer cette Tour à distance (topic Retained) :\n");
    Serial.printf("     Topic   : sem6000/towers/%s/config\n", g_mqttNode.getTowerUid());
    Serial.printf("     Payload : {\"friendly_name\":\"Tour Bureau\",\"poll_period_sec\":30}\n");
    Serial.println("  ==============================================================================================================\n");
}

void setup() {
    Serial.begin(115200);
    uint32_t t0 = millis();
    while (!Serial && (millis() - t0 < 3000UL)) {
        delay(50);
    }
    delay(400);

    Serial.println("\n##############################################################################################################");
    Serial.println(" 🗼 DÉMARRAGE AUTONOME — TOUR DE CONTRÔLE SEMControlTower v" SEM_CONTROL_TOWER_VERSION_STR
                   " / SEMTowerMqttNode v" SEM_TOWER_MQTT_NODE_VERSION_STR " (POOL DYNAMIQUE)");
    Serial.println("##############################################################################################################");

    SEMTowerBootstrapSeed seed = {};
    seed.wifiPrimarySsid    = WIFI_SSID;
    seed.wifiPrimaryPass    = WIFI_PASSWORD;
    seed.wifiSecondarySsid  = WIFI_SSID_2;
    seed.wifiSecondaryPass  = WIFI_PASSWORD_2;
    seed.mqttUser           = MQTT_USER;
    seed.mqttPassword       = MQTT_PASSWORD;
    seed.fallbackBrokerHost = "";
    seed.fallbackBrokerPort = 1883;
    seed.initialParkPin32   = (uint32_t)SEM_PARK_PIN_HEX;

    // 1. Pré-chargement NVS (restaure op_mode = Sommeil/Réserve AVANT l'init BLE pour rester à 0 % scan au boot)
    g_mqttNode.preloadNvsConfig(seed);

    // 2. Initialisation BLE + Scan Passif de la Tour (0 prise assignée au pool)
    NimBLEDevice::init("SEMControlTower");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    g_tower.begin();

    // 3. Démarrage du nœud réseau (Wi-Fi Primaire/Secondaire + NTP + mDNS Avahi + Client MQTT Auto-Discovery)
    while (!g_mqttNode.begin(seed)) {
        if (g_mqttNode.isWifiConnected() && g_mqttNode.getBrokerHost()[0] == '\0') {
            Serial.println("\n  ⚠️  Aucune annonce mDNS (_sem6000-mqtt._tcp) reçue sur le réseau Wi-Fi !");
            Serial.println("     (Soit Avahi n'a pas encore chargé le service sur le RPi 4, soit votre box isole le multicast Wi-Fi/LAN).");
            Serial.print("  👉 Entrez l'adresse IP du Raspberry Pi 4 (ex: 192.168.1.XX) sous 25 s [ou laissez expirer pour réessayer mDNS] : ");
            char ipBuf[64] = {0};
            if (readLineWithTimeout(ipBuf, sizeof(ipBuf), 25000UL)) {
                g_mqttNode.setCachedBrokerAddress(ipBuf, 1883);
            } else {
                Serial.println("\n  🔄 Nouvel essai de découverte automatique mDNS...");
            }
        } else {
            Serial.println("  🔄 Nouvelle tentative d'initialisation réseau dans 5 s...");
            delay(5000);
        }
    }

    Serial.println("\n  💡 Commandes Console : [S]=État complet Tour & Scan | [P]=Publier MQTT immédiat | [B]=Changer IP Broker NVS");
}

void loop() {
    static uint32_t lastConsoleDiagMs = millis();

    // 1. Commandes console non-bloquantes
    if (Serial.available() > 0) {
        char c = (char)Serial.read();
        if (c == 's' || c == 'S') {
            printTowerDiagnostics();
            lastConsoleDiagMs = millis();
        } else if (c == 'p' || c == 'P') {
            Serial.println("  [CONSOLE] Publication immédiate de l'état complet vers Mosquitto / Domoticz...");
            g_mqttNode.publishFullStateNow();
        } else if (c == 'b' || c == 'B') {
            Serial.print("\n  👉 Nouvelle adresse IP du Broker MQTT (Entrée pour annuler) : ");
            char ipBuf[64] = {0};
            if (readLineWithTimeout(ipBuf, sizeof(ipBuf), 30000UL)) {
                g_mqttNode.setCachedBrokerAddress(ipBuf, 1883);
                Serial.printf("  ✅ IP Broker mise à jour en NVS (%s) -> Redémarrage...\n", ipBuf);
                delay(400);
                ESP.restart();
            }
        }
    }

    // 2. Automate local de la Tour (Scan passif BLE + TTL mode)
    struct tm espTm = {};
    getLocalTime(&espTm, 10);

    static TowerTickEvent ev;
    if (g_tower.tick(espTm, ev)) {
        char ts[24];
        formatNowTimestamp(ts, sizeof(ts));

        if (ev.type == TOWER_EVENT_UNASSIGNED_SEEN) {
            Serial.printf("  [%s] [SCAN PASSIF] Nouvelle prise SEM6000 hors pool détectée : MAC=%s | HW %s | %d dBm\n",
                          ts, ev.targetMac, ev.targetIsHw3 ? "3.0" : "2.0", (int)ev.advRssiDbm);
        } else if (ev.type == TOWER_EVENT_OP_MODE_CHANGED) {
            Serial.printf("  [%s] [MODE TOUR] Fin automatique de temporisation -> retour au mode %s\n",
                          ts, modeToStr(ev.newMode));
        } else if (ev.type == TOWER_EVENT_RELAY_EXECUTED) {
            Serial.printf("  [%s] ⚡ [RELAIS] \"%s\" (%s) -> %s (%s en %lu ms)\n",
                          ts,
                          ev.targetLabel,
                          ev.targetMac,
                          ev.relayTargetState ? "ON" : "OFF",
                          ev.relayCommandSuccess ? "OK" : "ÉCHEC",
                          (unsigned long)ev.sessionDurationMs);
        } else if (ev.type == TOWER_EVENT_ADV_RETURN_SEEN) {
            Serial.printf("  [%s] 🔔 [RETOUR BLE] \"%s\" (%s) de nouveau entendue (%d dBm) -> Contrôle d'hygiène programmé !\n",
                          ts, ev.targetLabel, ev.targetMac, (int)ev.advRssiDbm);
        } else if (ev.type == TOWER_EVENT_POLL_SKIPPED_SILENT) {
            Serial.printf("  [%s] 🔇 [SILENCE BLE] \"%s\" (%s) non reçue récemment -> Session GATT évitée (0 ms)\n",
                          ts, ev.targetLabel, ev.targetMac);
        } else if (ev.type == TOWER_EVENT_POLL_COMPLETED) {
            const ManagedPollReport& r = ev.pollReport;
            if (r.pollSuccess) {
                Serial.printf("  [%s] 📊 [POLL OK] \"%s\" (%s, HW %s) en %lu ms | Relais=%s | P=%.2f W | Index=%lu Wh (%.3f kWh) | U=%u V | f=%u Hz\n",
                              ts,
                              ev.targetLabel,
                              ev.targetMac,
                              r.isHw3 ? "3.0" : "2.0",
                              (unsigned long)ev.sessionDurationMs,
                              r.relayOn ? "ON " : "OFF",
                              r.powerWatts,
                              (unsigned long)r.perpetualIndexWh,
                              (double)r.perpetualIndexWh / 1000.0,
                              (unsigned)r.voltageVolts,
                              (unsigned)r.frequencyHz);
                if (r.sanitize.executedThisCycle || r.sanitize.pinChangedThisCycle) {
                    Serial.printf("       🧹 [HYGIÈNE & PIN] PIN32=%s%s | LED=%s | Pmax=%uW | HC=%s | Tarif=%uc | SchedPurgés=%u | Random=%s | Timer=%s\n",
                                  r.sanitize.pinLocked32 ? "🔒 VERROUILLÉ" : "🔓 0000",
                                  r.sanitize.pinChangedThisCycle ? " (MIGRÉ CE CYCLE !)" : "",
                                  r.sanitize.reportedLedEnabled ? "ON" : "OFF",
                                  (unsigned)r.sanitize.reportedMaxPowerW,
                                  r.sanitize.reportedReducedMode ? "ON" : "OFF",
                                  (unsigned)r.sanitize.reportedStdPriceCents,
                                  (unsigned)r.sanitize.schedulersPurged,
                                  r.sanitize.randomClean ? "OFF" : "?",
                                  r.sanitize.timerClean ? "OFF" : "?");
                }
            } else {
                Serial.printf("  [%s] ⚠️ [POLL ÉCHEC] \"%s\" (%s) après %lu ms\n",
                              ts, ev.targetLabel, ev.targetMac, (unsigned long)ev.sessionDurationMs);
            }
        }

        // Propagation systématique de l'événement vers Mosquitto / Domoticz / Console Web
        g_mqttNode.notifyTowerEvent(ev);
    }

    // 3. Automate réseau MQTT & Auto-Discovery Domoticz
    g_mqttNode.tick();

    // 4. Point de situation console périodique toutes les 60 s
    if ((millis() - lastConsoleDiagMs) >= 60000UL) {
        lastConsoleDiagMs = millis();
        printTowerDiagnostics();
    }

    delay(15);
}
