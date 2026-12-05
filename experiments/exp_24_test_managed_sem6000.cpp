/**
 * @file exp_24_test_managed_sem6000.cpp
 * @brief Expérience 24 (v2) : Banc de qualification et de résistance de la Couche 2
 *        ManagedSEM6000 v0.2.0 (Architecture Simplifiée & Monotone) sur VÉLO (HW 3.0) + THÉOULE (HW 2.0) :
 *          - Lien Wi-Fi actif + synchronisation NTP en référentiel monotone UTC+1 fixe (sans DST).
 *          - Cycle unifié séquentiel : Connect -> Auth -> setDateTime systématique -> Collect -> Disconnect.
 *          - File prioritaire ZONE_GRISE autour des heures piles (58:30 -> 00:30, puis débouclage sécurisé
 *            dès que T_prise a elle aussi franchi HH:00:00).
 *          - Calcul d'Index Perpétuel 100 % gouverné par les données + Rattrapage post-absence (lastCounterEpoch).
 *          - Console interactive non-bloquante : [K]=Arrêt propre | [P]=Poll immédiat | [R]=Nouvelle histoire NVS | [S]=Sauver NVS.
 * @requires SEM6000Device >= v0.4.0 (SEM6000_DEVICE_VERSION_HEX >= 0x000400)
 * @requires ManagedSEM6000 >= v0.2.0 (MANAGED_SEM6000_VERSION_HEX >= 0x000200)
 */

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include <ctime>
#include "SEM6000Device.h"
#include "ManagedSEM6000.h"
#include "wifi_secrets.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000400,
              "exp_24_test_managed_sem6000.cpp requiert SEM6000Device >= v0.4.0");
static_assert(MANAGED_SEM6000_VERSION_HEX >= 0x000200,
              "exp_24_test_managed_sem6000.cpp requiert ManagedSEM6000 >= v0.2.0");

static const int      BUTTON_BOOT_PIN        = 0;
static const char*    FILE_NAME_BANNER       = "exp_24_test_managed_sem6000.cpp";
static const char*    TEST_SUITE_TITLE       = "EXPÉRIENCE 24 : QUALIFICATION ManagedSEM6000 v0.2.0 (ARCHITECTURE SIMPLIFIÉE & ZONE GRISE)";
static const uint32_t NOMINAL_POLL_PERIOD_MS = 30000UL; // Scrutation nominale toutes les 30 s (réglable avec [I])
static const uint32_t GREY_ZONE_RETRY_MS     = 5000UL;  // Scrutation prioritaire toutes les 5 s en sortie de ZONE_GRISE

static const char*    MAC_VELO_HW3           = "a3:00:00:00:45:25";
static const char*    MAC_THEOULE_HW2        = "94:a9:a8:1a:37:0c";

// Instances statiques de Couche 2 (Zéro allocation dynamique dans loop() - GEMINI.md Section 5.A)
static ManagedSEM6000 g_velo("VELO (HW 3.0)", MAC_VELO_HW3, (uint32_t)0x00000000, 3600UL);
static ManagedSEM6000 g_theoule("THEOULE (HW 2.0)", MAC_THEOULE_HW2, (uint32_t)0x00000000, 3600UL);

static uint32_t g_pollIntervalMs            = NOMINAL_POLL_PERIOD_MS;
static uint32_t g_sessionStartIndexVelo     = 0;
static uint32_t g_sessionStartIndexTheoule  = 0;
static uint32_t g_sessionStartMillis        = 0;
static uint32_t g_cycleCount                = 0;

static void readLineFromSerial(char* outBuf, size_t maxLen, bool maskEcho = false) {
    while (Serial.available()) Serial.read();
    size_t idx = 0;
    while (true) {
        while (Serial.available() > 0) {
            char c = (char)Serial.read();
            if (c == '\r' || c == '\n') {
                if (idx > 0) {
                    outBuf[idx] = '\0';
                    Serial.println();
                    while (Serial.available()) Serial.read();
                    return;
                }
            } else if ((c == '\b' || c == 0x7F) && idx > 0) {
                idx--;
                Serial.print("\b \b");
            } else if (c >= 32 && idx < maxLen - 1) {
                outBuf[idx++] = c;
                Serial.print(maskEcho ? '*' : c);
            }
        }
        delay(20);
    }
}

static void promptAndSaveWifiCredentials(char* ssidBuf, size_t ssidMax, char* passBuf, size_t passMax) {
    Serial.println("\n  ======================================================================================");
    Serial.println("  📶 CONFIGURATION WI-FI (Sauvegardée en mémoire NVS ESP32-S3 'wifi_cfg')");
    Serial.println("  ======================================================================================");
    Serial.print("  👉 Entrez le SSID Wi-Fi puis appuyez sur [Entrée] : ");
    readLineFromSerial(ssidBuf, ssidMax, false);
    Serial.print("  🔑 Entrez le mot de passe Wi-Fi puis appuyez sur [Entrée] : ");
    readLineFromSerial(passBuf, passMax, true);

    Preferences prefs;
    if (prefs.begin("wifi_cfg", false)) {
        prefs.putString("ssid", ssidBuf);
        prefs.putString("pass", passBuf);
        prefs.end();
        Serial.printf("  ✅ Identifiants Wi-Fi sauvegardés en NVS pour SSID=\"%s\" !\n", ssidBuf);
    }
}

static bool connectWifiAndSyncNtp(bool forceReconfig = false) {
    char ssid[64] = {0};
    char pass[64] = {0};

    if (!forceReconfig && strlen(WIFI_SSID) > 0) {
        strncpy(ssid, WIFI_SSID, sizeof(ssid) - 1);
        strncpy(pass, WIFI_PASSWORD, sizeof(pass) - 1);
    } else if (!forceReconfig) {
        Preferences prefs;
        if (prefs.begin("wifi_cfg", true)) {
            prefs.getString("ssid", ssid, sizeof(ssid));
            prefs.getString("pass", pass, sizeof(pass));
            prefs.end();
        }
    }

    if (forceReconfig || strlen(ssid) == 0) {
        promptAndSaveWifiCredentials(ssid, sizeof(ssid), pass, sizeof(pass));
    }

    Serial.printf("\n  [Wi-Fi] Connexion à \"%s\" en cours", ssid);
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid, pass);

    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - t0 < 15000)) {
        delay(400);
        Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("  ❌ Échec de connexion Wi-Fi (15 s). Voulez-vous saisir de nouveaux identifiants ?");
        promptAndSaveWifiCredentials(ssid, sizeof(ssid), pass, sizeof(pass));
        WiFi.disconnect(true);
        delay(300);
        WiFi.begin(ssid, pass);
        t0 = millis();
        while (WiFi.status() != WL_CONNECTED && (millis() - t0 < 15000)) {
            delay(400);
            Serial.print(".");
        }
        Serial.println();
        if (WiFi.status() != WL_CONNECTED) {
            Serial.println("  ❌ Connexion Wi-Fi impossible.");
            return false;
        }
    }

    Serial.printf("  ✅ Wi-Fi connecté ! IP = %s | RSSI = %d dBm\n",
                  WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());

    // Référentiel monotone invariant UTC+1 fixe (gmtOffset = 3600 s, daylightOffset = 0 s)
    Serial.print("  [NTP] Synchronisation NTP (Référentiel monotone UTC+1 fixe, DST=0)");
    configTime(3600, 0, "pool.ntp.org", "fr.pool.ntp.org", "time.nist.gov");

    struct tm timeinfo;
    int retry = 0;
    while (!getLocalTime(&timeinfo, 1000) || (timeinfo.tm_year + 1900) < 2025) {
        Serial.print(".");
        retry++;
        if (retry >= 15) {
            Serial.println("\n  ❌ Échec de synchronisation NTP.");
            return false;
        }
    }

    char ts[24];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &timeinfo);
    Serial.printf("\n  ✅ Heure ESP32 synchronisée (UTC+1 fixe monotone) : %s\n", ts);
    return true;
}

static void waitForStartWithHeartbeat() {
    while (Serial.available()) Serial.read();
    uint32_t lastPrintMs = 0;

    while (true) {
        uint32_t nowMs = millis();
        if (lastPrintMs == 0 || (nowMs - lastPrintMs >= 3500)) {
            lastPrintMs = nowMs;
            Serial.println("\n------------------------------------------------------------------------------------------------------------------------");
            Serial.printf(" 🟢 [ESP32-S3 PRÊT & EN ATTENTE] — Fichier : %s (Uptime : %lu s)\n",
                          FILE_NAME_BANNER, (unsigned long)(nowMs / 1000UL));
            Serial.printf(" 📌 Série de tests : %s\n", TEST_SUITE_TITLE);
            Serial.println(" 👉 Appuyez sur le bouton BOOT (GPIO 0) ou tapez [Entrée] pour LANCER la surveillance...");
            Serial.println("    (Ou tapez [W] + [Entrée] pour configurer/modifier le SSID Wi-Fi en NVS)");
            Serial.println("------------------------------------------------------------------------------------------------------------------------");
        }

        if (digitalRead(BUTTON_BOOT_PIN) == LOW) {
            delay(50);
            if (digitalRead(BUTTON_BOOT_PIN) == LOW) {
                while (digitalRead(BUTTON_BOOT_PIN) == LOW) delay(20);
                Serial.println("\n>>> 🚀 Lancement validé via le bouton BOOT (GPIO 0) !");
                return;
            }
        }

        if (Serial.available() > 0) {
            char c = (char)Serial.read();
            while (Serial.available()) Serial.read();
            if (c == 'w' || c == 'W') {
                char ssid[64] = {0};
                char pass[64] = {0};
                promptAndSaveWifiCredentials(ssid, sizeof(ssid), pass, sizeof(pass));
                lastPrintMs = 0;
            } else {
                Serial.println("\n>>> 🚀 Lancement validé via le Moniteur Série !");
                return;
            }
        }
        delay(30);
    }
}

static const char* loadStateToStr(ManagedLoadState st) {
    switch (st) {
        case LOAD_NOMINAL:      return "OK";
        case LOAD_WARNING_85:   return "WARN>85%";
        case LOAD_OVERLOAD_100: return "OVERLOAD!";
        default:                return "??";
    }
}

static const char* syncStatusToStr(ManagedSyncStatus st) {
    switch (st) {
        case SYNC_PERFORMED_NOMINAL: return "SYNC_OK";
        case SYNC_PERFORMED_UNBLOCK: return "DEBOUCLÉ!";
        case SYNC_DEFERRED_ESP_GUARD:return "GRISE:ESP";
        case SYNC_DEFERRED_PLUG_LAGGING: return "GRISE:RETARD";
        case SYNC_SKIPPED_USER_TIMER:return "TIMER_USR";
        default:                     return "?";
    }
}

static const char* indexModeToStr(ManagedIndexMode m) {
    switch (m) {
        case INDEX_WAIT_GREY_ZONE:    return "ATTENTE_GRISE";
        case INDEX_INITIAL_SEED:      return "INIT_NVS";
        case INDEX_NOMINAL_SAME_HOUR: return "NOMINAL";
        case INDEX_NOMINAL_ROLLOVER:  return "HEURE_PILE";
        case INDEX_NOMINAL_RAM_RESET: return "RESET_H23_ABSORBÉ";
        case INDEX_ABSENCE_RECOVERY:  return "RATTRAPAGE_ABSENCE";
        case INDEX_NEEDS_DECISION:    return "ALERTE_DECISION!";
        default:                      return "?";
    }
}

static void formatEpochShort(uint32_t ep, char* outBuf, size_t maxLen) {
    if (ep == 0) {
        snprintf(outBuf, maxLen, "jamais");
        return;
    }
    time_t t = (time_t)ep;
    struct tm tmVal;
    localtime_r(&t, &tmVal);
    strftime(outBuf, maxLen, "%d/%m %H:%M:%S", &tmVal);
}

static void printDeviceCycleLine(const struct tm& espTime, const ManagedSEM6000& dev, const ManagedPollReport& r) {
    char ts[24];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &espTime);

    if (!r.pollSuccess) {
        Serial.printf("  [%s] ❌ %-17s | INJOIGNABLE (Prise débranchée ou hors de portée -> sera rattrapée au retour)\n",
                      ts, dev.getLabel());
        return;
    }

    if (r.indexMode == INDEX_WAIT_GREY_ZONE) {
        Serial.printf("  [%s] ⏳ %-17s | [ZONE GRISE PRIORITAIRE — %s] Attente franchissement bascule HH:00 (Dérive lue=%+ld s) | PERP_NVS=%lu Wh\n",
                      ts, dev.getLabel(), syncStatusToStr(r.syncStatus),
                      (long)r.plugDriftAtUnblockSec, (unsigned long)r.perpetualIndexWh);
        return;
    }

    if (r.syncStatus == SYNC_PERFORMED_UNBLOCK) {
        Serial.printf("  [%s] 🟢 %-17s | [SORTIE DE ZONE GRISE VALIDÉE] T_prise avait franchi HH:00 (écart=%+ld s) -> setDateTime appliqué !\n",
                      ts, dev.getLabel(), (long)r.plugDriftAtUnblockSec);
    }
    if (r.indexMode == INDEX_NOMINAL_ROLLOVER) {
        Serial.printf("  [%s] 🕛 %-17s | [ROTATION HORAIRE DÉTECTÉE PAR LES DONNÉES] H[22]=%u Wh | Nouvel H[23]=%u Wh\n",
                      ts, dev.getLabel(), (unsigned)r.rawH22Wh, (unsigned)r.rawH23Wh);
    } else if (r.indexMode == INDEX_NOMINAL_RAM_RESET) {
        Serial.printf("  [%s] 🔌 %-17s | [COUPURE EN COURS D'HEURE ABSORBÉE] H[23] reparti de %u Wh -> Monotonie préservée (%lu Wh)\n",
                      ts, dev.getLabel(), (unsigned)r.rawH23Wh, (unsigned long)r.perpetualIndexWh);
    } else if (r.indexMode == INDEX_ABSENCE_RECOVERY) {
        Serial.printf("  [%s] 🧭 %-17s | [RATTRAPAGE POST-ABSENCE ΔT=%lu s] +%ld Wh reconstitués depuis la Flash de la prise !\n",
                      ts, dev.getLabel(), (unsigned long)r.elapsedSinceLastCounterSec, (long)r.deltaWhThisCycle);
    } else if (r.needsUserDecision) {
        Serial.printf("  [%s] 🚨 %-17s | [DRAPEAU 'NOUVELLE HISTOIRE' ACTIF] Rupture critique détectée -> décision utilisateur requise ([R])\n",
                      ts, dev.getLabel());
    }

    Serial.printf("  [%s] ✅ %-17s | %-3s | %6.1f W (%3uV/%5.3fA | %4.1f%% %-8s) | H22/23=%3u/%3u Wh | Brut=%6lu Wh | PERP_NVS=%6lu Wh (%+3ld) | Δt=%4lus | %-9s | %-18s | NVS=%s\n",
                  ts,
                  dev.getLabel(),
                  r.relayOn ? "ON" : "OFF",
                  r.powerWatts,
                  (unsigned)r.voltageVolts,
                  r.currentAmperes,
                  r.loadPercent,
                  loadStateToStr(r.loadState),
                  (unsigned)r.rawH22Wh,
                  (unsigned)r.rawH23Wh,
                  (unsigned long)r.rawPlugApparentWh,
                  (unsigned long)r.perpetualIndexWh,
                  (long)r.deltaWhThisCycle,
                  (unsigned long)r.elapsedSinceLastCounterSec,
                  syncStatusToStr(r.syncStatus),
                  indexModeToStr(r.indexMode),
                  r.nvsSavedThisCycle ? "SAVED" : "cache");
}

static void printNvsSummaryBanner(const char* title) {
    Serial.println("\n  ======================================================================================================================");
    Serial.printf("  💾 ÉTAT PERSISTANT NVS — ManagedSEM6000 v%s (%s)\n", MANAGED_SEM6000_VERSION_STR, title);
    Serial.println("  ----------------------------------------------------------------------------------------------------------------------");
    Serial.println("  Prise             | Namespace  | Init | Index Perpétuel NVS | Dernier 0x0400 | Dernier H[23] | Date lastCounterMade | Alerte");
    Serial.println("  ------------------+------------+------+---------------------+----------------+---------------+----------------------+-------");
    const ManagedSEM6000* list[2] = { &g_velo, &g_theoule };
    for (int i = 0; i < 2; i++) {
        const ManagedSEM6000* d = list[i];
        char epStr[20];
        formatEpochShort(d->getLastCounterEpoch(), epStr, sizeof(epStr));
        Serial.printf("  %-17s | %-10s | %-4s | %16lu Wh | %11lu Wh | %10u Wh | %-20s | %-6s\n",
                      d->getLabel(),
                      d->getNvsNamespace(),
                      d->isNvsInitialized() ? "OUI" : "NON",
                      (unsigned long)d->getPerpetualIndexWh(),
                      (unsigned long)d->getLastTotalKwh0400(),
                      (unsigned)d->getLastH23Wh(),
                      epStr,
                      d->needsUserDecision() ? "OUI!" : "non");
    }
    Serial.println("  ======================================================================================================================");
}

static void printFinalSessionReport() {
    uint32_t elapsedSec = (millis() - g_sessionStartMillis) / 1000UL;
    uint32_t hours   = elapsedSec / 3600UL;
    uint32_t minutes = (elapsedSec % 3600UL) / 60UL;
    uint32_t seconds = elapsedSec % 60UL;

    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🛑 ARRÊT MANUEL DEMANDÉ [K] — BILAN DE LA SESSION ManagedSEM6000 v%s\n", MANAGED_SEM6000_VERSION_STR);
    Serial.println("########################################################################################################################");
    Serial.printf("  • Durée totale de surveillance : %02lu h %02lu m %02lu s (%lu cycles exécutés)\n",
                  (unsigned long)hours, (unsigned long)minutes, (unsigned long)seconds, (unsigned long)g_cycleCount);
    Serial.printf("  • VÉLO (HW 3.0)    : Polls OK = %lu/%lu | Index Session %lu -> %lu Wh (+%lu Wh)\n",
                  (unsigned long)g_velo.getSuccessPollCount(), (unsigned long)g_velo.getTotalPollCount(),
                  (unsigned long)g_sessionStartIndexVelo, (unsigned long)g_velo.getPerpetualIndexWh(),
                  (unsigned long)(g_velo.getPerpetualIndexWh() >= g_sessionStartIndexVelo ? (g_velo.getPerpetualIndexWh() - g_sessionStartIndexVelo) : 0));
    Serial.printf("  • THÉOULE (HW 2.0) : Polls OK = %lu/%lu | Index Session %lu -> %lu Wh (+%lu Wh)\n",
                  (unsigned long)g_theoule.getSuccessPollCount(), (unsigned long)g_theoule.getTotalPollCount(),
                  (unsigned long)g_sessionStartIndexTheoule, (unsigned long)g_theoule.getPerpetualIndexWh(),
                  (unsigned long)(g_theoule.getPerpetualIndexWh() >= g_sessionStartIndexTheoule ? (g_theoule.getPerpetualIndexWh() - g_sessionStartIndexTheoule) : 0));
    printNvsSummaryBanner("Sauvegarde finale à la clôture de session [K]");
    Serial.println("########################################################################################################################\n");
}

static void printInteractiveHelpLine() {
    Serial.printf("  💡 Commandes : [K]=Arrêter | [P]=Poll immédiat | [I]=Basculer période (15s/30s/60s, act=%lus) | [S]=Sauver NVS | [R]=Nouvelle histoire (Reset NVS)\n",
                  (unsigned long)(g_pollIntervalMs / 1000UL));
}

static void runManagedMonitoringSession() {
    if (!connectWifiAndSyncNtp(false)) {
        return;
    }

    g_velo.begin();
    g_theoule.begin();

    printNvsSummaryBanner("Chargement initial depuis la Flash NVS");

    g_sessionStartMillis = millis();
    g_cycleCount         = 0;

    bool forceImmediatePoll       = true;
    uint32_t lastNominalPollMs    = 0;
    uint32_t lastGreyZoneCheckMs  = 0;

    Serial.println("\n========================================================================================================================");
    Serial.printf(" 🚀 DÉMARRAGE ManagedSEM6000 v%s — Période nominale = %lu s | Seuil Absence = %lu s | UTC+1 fixe monotone\n",
                  MANAGED_SEM6000_VERSION_STR,
                  (unsigned long)(g_pollIntervalMs / 1000UL),
                  (unsigned long)g_velo.getAbsenceThresholdSec());
    printInteractiveHelpLine();
    Serial.println("========================================================================================================================\n");

    while (true) {
        uint32_t nowMs = millis();
        struct tm espTime;
        bool timeValid = getLocalTime(&espTime, 200);

        // 1. File Prioritaire ZONE_GRISE : si au moins une prise est en ZONE_GRISE ET que T_ESP32 est sortie
        //    de la fenêtre d'interdiction (>= HH:00:30), on la déboucle en priorité toutes les 5 s !
        bool anyInGreyZone = g_velo.isInGreyZonePriority() || g_theoule.isInGreyZonePriority();
        bool espPastPreBascule = timeValid && !ManagedSEM6000::isEspTimeInPreBasculeWindow(espTime);

        if (anyInGreyZone && espPastPreBascule && (nowMs - lastGreyZoneCheckMs >= GREY_ZONE_RETRY_MS)) {
            lastGreyZoneCheckMs = nowMs;

            if (g_velo.isInGreyZonePriority()) {
                ManagedPollReport repV;
                getLocalTime(&espTime, 100);
                g_velo.pollCycle(espTime, repV);
                printDeviceCycleLine(espTime, g_velo, repV);
                delay(250);
            }
            if (g_theoule.isInGreyZonePriority()) {
                ManagedPollReport repT;
                getLocalTime(&espTime, 100);
                g_theoule.pollCycle(espTime, repT);
                printDeviceCycleLine(espTime, g_theoule, repT);
            }
        }

        // 2. Cycle Nominal Séquentiel (toutes les g_pollIntervalMs)
        if (forceImmediatePoll || (nowMs - lastNominalPollMs >= g_pollIntervalMs)) {
            lastNominalPollMs   = nowMs;
            lastGreyZoneCheckMs = nowMs;
            forceImmediatePoll  = false;
            g_cycleCount++;

            if (!timeValid) {
                Serial.println("  ⚠️ [HORLOGE] Impossible de lire l'heure locale ESP32.");
            } else {
                ManagedPollReport repVelo;
                ManagedPollReport repTheoule;

                // Séquencement BLE strict : 1. Vélo (HW 3.0) puis 2. Théoule (HW 2.0)
                getLocalTime(&espTime, 100);
                g_velo.pollCycle(espTime, repVelo);
                if (g_cycleCount == 1 && repVelo.pollSuccess) {
                    g_sessionStartIndexVelo = repVelo.perpetualIndexWh;
                }
                printDeviceCycleLine(espTime, g_velo, repVelo);

                delay(300);

                getLocalTime(&espTime, 100);
                g_theoule.pollCycle(espTime, repTheoule);
                if (g_cycleCount == 1 && repTheoule.pollSuccess) {
                    g_sessionStartIndexTheoule = repTheoule.perpetualIndexWh;
                }
                printDeviceCycleLine(espTime, g_theoule, repTheoule);

                if (g_cycleCount % 10 == 0) {
                    printInteractiveHelpLine();
                } else {
                    Serial.println("  ----------------------------------------------------------------------------------------------------------------------");
                }
            }
        }

        // 3. Commandes clavier non-bloquantes
        while (Serial.available() > 0) {
            char cmd = (char)Serial.read();
            if (cmd == 'k' || cmd == 'K') {
                while (Serial.available()) Serial.read();
                g_velo.saveToNvs(true);
                g_theoule.saveToNvs(true);
                printFinalSessionReport();
                return;
            } else if (cmd == 'p' || cmd == 'P') {
                Serial.println("\n  ⏩ [COMMANDE 'P'] Scrutation immédiate demandée...");
                forceImmediatePoll = true;
            } else if (cmd == 'i' || cmd == 'I') {
                if (g_pollIntervalMs == 15000UL) g_pollIntervalMs = 30000UL;
                else if (g_pollIntervalMs == 30000UL) g_pollIntervalMs = 60000UL;
                else g_pollIntervalMs = 15000UL;
                Serial.printf("\n  ⏱️ [COMMANDE 'I'] Période de scrutation nominale passée à %lu secondes !\n",
                              (unsigned long)(g_pollIntervalMs / 1000UL));
            } else if (cmd == 's' || cmd == 'S') {
                g_velo.saveToNvs(true);
                g_theoule.saveToNvs(true);
                printNvsSummaryBanner("Sauvegarde NVS forcée par l'utilisateur [S]");
            } else if (cmd == 'r' || cmd == 'R') {
                Serial.println("\n  🆕 [COMMANDE 'R' — NOUVELLE HISTOIRE] Réinitialisation des bases NVS sur le compteur actuel des prises...");
                g_velo.resetNvsBaseline(0);
                g_theoule.resetNvsBaseline(0);
                forceImmediatePoll = true;
            } else if (cmd == 'w' || cmd == 'W') {
                connectWifiAndSyncNtp(true);
            }
        }

        delay(50);
    }
}

void setup() {
    pinMode(BUTTON_BOOT_PIN, INPUT_PULLUP);
    Serial.begin(115200);

    uint32_t tWait = millis();
    while (!Serial && (millis() - tWait < 3000)) {
        delay(50);
    }
    delay(400);

    NimBLEDevice::init("ESP32S3-ManagedV020");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    waitForStartWithHeartbeat();
    runManagedMonitoringSession();
}
