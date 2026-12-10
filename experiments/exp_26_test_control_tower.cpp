/**
 * @file exp_26_test_control_tower.cpp
 * @brief Expérience 26 (alignée SEMControlTower v0.2.0) : Qualification locale de SEMControlTower :
 *          - Pool géré : VÉLO (HW 3.0) et THÉOULE (HW 2.0).
 *          - Scan Passif BLE Continu (0 % TX) entre les sessions GATT :
 *              * Détection passive automatique des prises SEM6000 hors pool (non assignées à cette Tour).
 *              * Abandon immédiat (0 ms) des sessions GATT sur prise silencieuse en annonce.
 *              * Reprise prioritaire (Priorité 3) dès réapparition des annonces BLE.
 *              * Commandes relais Priorité 1 ([1] = Toggle VÉLO, [2] = Toggle THÉOULE).
 *
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.1 (MANAGED_SEM6000_VERSION_HEX >= 0x000201)
 * @requires SEMControlTower >= v0.2.0 (SEM_CONTROL_TOWER_VERSION_HEX >= 0x000200)
 */

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include <ctime>
#include <cstring>
#include <cstdio>
#include "SEM6000Device.h"
#include "ManagedSEM6000.h"
#include "SEMControlTower.h"
#include "wifi_secrets.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000401,
              "exp_26_test_control_tower.cpp requiert SEM6000Device >= v0.4.1");
static_assert(MANAGED_SEM6000_VERSION_HEX >= 0x000201,
              "exp_26_test_control_tower.cpp requiert ManagedSEM6000 >= v0.2.1");
static_assert(SEM_CONTROL_TOWER_VERSION_HEX >= 0x000200,
              "exp_26_test_control_tower.cpp requiert SEMControlTower >= v0.2.0");

static const int      BUTTON_BOOT_PIN  = 0;
static const char*    FILE_NAME_BANNER = "exp_26_test_control_tower.cpp";
static const char*    TEST_SUITE_TITLE = "EXPÉRIENCE 26 : CONSOLE SEMControlTower v0.2.0 — SCAN PASSIF BLE & POOL LOCAL";

static const char*    MAC_VELO_HW3     = "a3:00:00:00:45:25";
static const char*    MAC_THEOULE_HW2  = "94:a9:a8:1a:37:0c";

static ManagedSEM6000  g_velo("VELO (HW 3.0)", MAC_VELO_HW3, (uint32_t)0x00000000UL, 3600UL);
static ManagedSEM6000  g_theoule("THEOULE (HW 2.0)", MAC_THEOULE_HW2, (uint32_t)0x00000000UL, 3600UL);
static SEMControlTower g_tower(30000UL, 8000UL);

static int             g_slotVelo      = -1;
static int             g_slotTheoule   = -1;
static bool            g_lastRelayVelo = true;
static bool            g_lastRelayTheo = true;

static void formatNowTimestamp(char* buf, size_t maxLen) {
    struct tm t;
    if (getLocalTime(&t, 10)) {
        strftime(buf, maxLen, "%Y-%m-%d %H:%M:%S", &t);
    } else {
        snprintf(buf, maxLen, "uptime+%lus", (unsigned long)(millis() / 1000UL));
    }
}

static bool connectWifiAndSyncNtp() {
    char ssid[64] = {0};
    char pass[64] = {0};
    strncpy(ssid, WIFI_SSID, sizeof(ssid) - 1);
    strncpy(pass, WIFI_PASSWORD, sizeof(pass) - 1);

    Serial.printf("\n  [Wi-Fi] Connexion à \"%s\" en cours", ssid);
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid, pass);

    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - t0 < 15000)) {
        delay(400);
        Serial.print(".");
    }
    Serial.println();
    if (WiFi.status() != WL_CONNECTED) return false;

    Serial.printf("  ✅ Wi-Fi connecté ! IP = %s | RSSI = %d dBm\n",
                  WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());

    configTime(3600, 0, "pool.ntp.org", "fr.pool.ntp.org", "time.nist.gov");
    struct tm timeinfo;
    int retry = 0;
    while (!getLocalTime(&timeinfo, 1000) || (timeinfo.tm_year + 1900) < 2025) {
        if (++retry >= 15) return false;
    }
    return true;
}

static const char* sessionReasonStr(TowerSessionReason r) {
    switch (r) {
        case TOWER_REASON_RELAY_CMD:      return "PRIO1_RELAIS";
        case TOWER_REASON_GREY_ZONE:      return "PRIO2_ZGRISE";
        case TOWER_REASON_ADV_RETURN:     return "PRIO3_RETOUR";
        case TOWER_REASON_SCHEDULED_POLL: return "POLL_PERIOD ";
        default:                          return "AUCUN       ";
    }
}

static const char* indexModeShortStr(ManagedIndexMode m) {
    switch (m) {
        case INDEX_WAIT_GREY_ZONE:    return "WAIT_ZGRISE";
        case INDEX_INITIAL_SEED:      return "INIT_SEED  ";
        case INDEX_NOMINAL_SAME_HOUR: return "NOMINAL    ";
        case INDEX_NOMINAL_ROLLOVER:  return "ROT_HEURE  ";
        case INDEX_NOMINAL_RAM_RESET: return "COUPURE_RAM";
        case INDEX_ABSENCE_RECOVERY:  return "RATTRAPAGE ";
        case INDEX_NEEDS_DECISION:    return "⚠️ARBITRAGE";
        default:                      return "?          ";
    }
}

static void printPassiveScanReport() {
    TowerPassiveScanStats stats;
    g_tower.getPassiveScanStats(stats);

    char ts[24];
    formatNowTimestamp(ts, sizeof(ts));

    Serial.println("\n  ======================================================================================================================");
    Serial.printf("  📡 BILAN SCAN PASSIF BLE — SEMControlTower v%s [%s] | Écoute : %s\n",
                  SEM_CONTROL_TOWER_VERSION_STR,
                  ts,
                  stats.passiveScanActive ? "🟢 ACTIVE (0% TX)" : "⏸️ SESSION GATT EN COURS");
    Serial.printf("     Trames BLE inspectées (Core 0) : %7lu | Annonces SEM6000 : %6lu (Pool=%lu / Hors pool=%lu)\n",
                  (unsigned long)stats.totalBleFramesInspected,
                  (unsigned long)stats.totalSem6000FramesMatched,
                  (unsigned long)stats.managedAdvFramesTotal,
                  (unsigned long)stats.unassignedAdvFramesTotal);
    Serial.printf("     Sessions GATT exécutées        : %7lu | Sessions ignorées (silence) : %lu (~%lu.%lus de canal BLE économisés)\n",
                  (unsigned long)stats.gattSessionCount,
                  (unsigned long)stats.skippedSilentTotal,
                  (unsigned long)(stats.savedChannelTimeMs / 1000UL),
                  (unsigned long)((stats.savedChannelTimeMs % 1000UL) / 100UL));
    Serial.println("  ----------------------------------------------------------------------------------------------------------------------");
    Serial.println("  1. POOL DE PRISES GÉRÉES PAR CETTE TOUR");
    Serial.println("  Prise             | MAC               | Annonces   | GénAdv | RSSI (act / moy / min..max) | Trames | Âge adv | Proch. | Skips/Ret. | PERP_NVS   | Alerte");
    Serial.println("  ------------------+-------------------+------------+--------+-----------------------------+--------+---------+--------+------------+------------+-------");

    for (size_t i = 0; i < g_tower.getManagedCount(); i++) {
        TowerManagedStatus st;
        if (!g_tower.getManagedSlotStatus(i, st)) continue;

        char ageStr[12];
        if (!st.advSeenEver) {
            snprintf(ageStr, sizeof(ageStr), "jamais");
        } else if (st.lastSeenAgeMs < 1000UL) {
            snprintf(ageStr, sizeof(ageStr), "%4lums", (unsigned long)st.lastSeenAgeMs);
        } else {
            snprintf(ageStr, sizeof(ageStr), "%5lus", (unsigned long)(st.lastSeenAgeMs / 1000UL));
        }

        char rssiStr[30];
        if (st.advSeenEver) {
            snprintf(rssiStr, sizeof(rssiStr), "%4d / %5.1f (%4d..%3d)",
                     (int)st.lastRssiDbm, st.avgRssiDbm, (int)st.minRssiDbm, (int)st.maxRssiDbm);
        } else {
            snprintf(rssiStr, sizeof(rssiStr), "   -- /    -- (  --.. --)");
        }

        const char* advState = (!st.advSeenEver || st.isAdvSilent || st.lastSeenAgeMs > g_tower.getAdvSilenceThresholdMs())
                                   ? "🔇 SILENCE"
                                   : "🟢 ACTIVE ";

        Serial.printf("  %-17.17s | %-17s | %-10s | %-6s | %-27s | %6lu | %7s | %5lus | %4lu / %-3lu | %7lu Wh | %s\n",
                      st.label,
                      st.mac,
                      advState,
                      st.advSeenEver ? (st.advIsHw3 ? "HW 3.0" : "HW 2.0") : "  ?   ",
                      rssiStr,
                      (unsigned long)st.advFrameCount,
                      ageStr,
                      (unsigned long)(st.nextPollInMs / 1000UL),
                      (unsigned long)st.skippedSilentCount,
                      (unsigned long)st.advReturnCount,
                      (unsigned long)st.perpetualIndexWh,
                      st.needsDecision ? "🚩OUI" : "non");
    }

    TowerUnassignedPlug unassigned[SEMControlTower::MAX_UNASSIGNED_PLUGS];
    size_t unassignedCount = 0;
    g_tower.getUnassignedPlugsSnapshot(unassigned, SEMControlTower::MAX_UNASSIGNED_PLUGS, unassignedCount);

    for (size_t i = 0; i + 1 < unassignedCount; i++) {
        for (size_t j = i + 1; j < unassignedCount; j++) {
            if (unassigned[j].avgRssiDbm > unassigned[i].avgRssiDbm) {
                TowerUnassignedPlug tmp = unassigned[i];
                unassigned[i] = unassigned[j];
                unassigned[j] = tmp;
            }
        }
    }

    Serial.println("  ----------------------------------------------------------------------------------------------------------------------");
    Serial.printf("  2. PRISES SEM6000 HORS POOL DÉTECTÉES EN SCAN PASSIF (%u prise(s) non assignée(s) — ZÉRO CONNEXION GATT)\n",
                  (unsigned)unassignedCount);
    if (unassignedCount == 0) {
        Serial.println("     (Aucune prise SEM6000 hors pool reçue pour l'instant...)");
    } else {
        Serial.println("   #  | MAC               | Gén. Passive (MfgHdr) | RSSI (act / moy / min..max dBm) | Annonces    | Dernière adv| Statut");
        Serial.println("  ----+-------------------+-----------------------+---------------------------------+-------------+-------------+----------------");
        for (size_t u = 0; u < unassignedCount; u++) {
            const TowerUnassignedPlug& up = unassigned[u];
            char ageStr[14];
            if (up.lastSeenAgeMs < 1000UL) {
                snprintf(ageStr, sizeof(ageStr), "%4lu ms", (unsigned long)up.lastSeenAgeMs);
            } else {
                snprintf(ageStr, sizeof(ageStr), "%5lu s", (unsigned long)(up.lastSeenAgeMs / 1000UL));
            }
            const char* liveStr = (up.lastSeenAgeMs <= 5000UL)
                                      ? "🟢 EN LIGNE"
                                      : ((up.lastSeenAgeMs <= 30000UL) ? "🟡 INTERMITTENT" : "⚪ SILENCIEUSE");

            Serial.printf("  #%02u | %-17s | %-6s  [%02X %02X]       |  %4d / %5.1f  (%4d .. %3d)    |   %7lu   | %11s | %s\n",
                          (unsigned)(u + 1),
                          up.mac,
                          up.isHw3 ? "HW 3.0" : "HW 2.0",
                          (unsigned)up.mfgHeader[0],
                          (unsigned)up.mfgHeader[1],
                          (int)up.lastRssiDbm,
                          up.avgRssiDbm,
                          (int)up.minRssiDbm,
                          (int)up.maxRssiDbm,
                          (unsigned long)up.advFrameCount,
                          ageStr,
                          liveStr);
        }
    }
    Serial.println("  ======================================================================================================================\n");
}

void setup() {
    pinMode(BUTTON_BOOT_PIN, INPUT_PULLUP);
    Serial.begin(115200);
    uint32_t t0 = millis();
    while (!Serial && (millis() - t0 < 3000)) delay(50);
    delay(400);

    connectWifiAndSyncNtp();

    NimBLEDevice::init("SEMControlTower-01");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);

    g_slotVelo    = g_tower.registerManagedPlug(&g_velo, 0);
    g_slotTheoule = g_tower.registerManagedPlug(&g_theoule, 0);
    g_tower.begin();
}

void loop() {
    static uint32_t lastAutoPrintMs = millis();

    if (Serial.available() > 0) {
        char c = (char)Serial.read();
        if (c == 'r' || c == 'R') {
            printPassiveScanReport();
            lastAutoPrintMs = millis();
        } else if (c == 'p' || c == 'P') {
            g_tower.requestImmediatePollAll();
        } else if (c == 'a' || c == 'A') {
            g_tower.acknowledgeAllAnomalies();
        } else if (c == '1' && g_slotVelo >= 0) {
            g_tower.queueRelayCommand((size_t)g_slotVelo, !g_lastRelayVelo);
        } else if (c == '2' && g_slotTheoule >= 0) {
            g_tower.queueRelayCommand((size_t)g_slotTheoule, !g_lastRelayTheo);
        }
    }

    struct tm espTm = {};
    getLocalTime(&espTm, 10);

    TowerTickEvent ev;
    if (g_tower.tick(espTm, ev)) {
        char ts[24];
        formatNowTimestamp(ts, sizeof(ts));

        if (ev.type == TOWER_EVENT_UNASSIGNED_SEEN) {
            Serial.printf("  [%s] [SCAN PASSIF] Nouvelle prise SEM6000 hors pool détectée : MAC=%s | Gén=%s | RSSI=%d dBm\n",
                          ts, ev.targetMac, ev.targetIsHw3 ? "HW 3.0" : "HW 2.0", (int)ev.advRssiDbm);
        } else if (ev.type == TOWER_EVENT_ADV_RETURN_SEEN) {
            Serial.printf("  [%s] [SCAN PASSIF] Retour d'annonce BLE sur %-17s (%s, %d dBm) -> Session PRIO 3 programmée\n",
                          ts, ev.targetLabel, ev.targetMac, (int)ev.advRssiDbm);
        } else if (ev.type == TOWER_EVENT_POLL_SKIPPED_SILENT) {
            Serial.printf("  [%s] [SILENCE ADV] %-17s (%s) sans annonce depuis > %lus -> Session GATT ignorée (0 ms)\n",
                          ts, ev.targetLabel, ev.targetMac, (unsigned long)(g_tower.getAdvSilenceThresholdMs() / 1000UL));
        } else if (ev.type == TOWER_EVENT_POLL_COMPLETED && ev.pollReport.pollSuccess) {
            const ManagedPollReport& r = ev.pollReport;
            if ((int)ev.slotIndex == g_slotVelo)    g_lastRelayVelo = r.relayOn;
            if ((int)ev.slotIndex == g_slotTheoule) g_lastRelayTheo = r.relayOn;
            Serial.printf("  [%s] [%-12s %4lums] %-17s | %4ddBm | %-3s | %6.1f W (%3uV) | PERP=%6lu Wh (%+ld) | %s%s\n",
                          ts, sessionReasonStr(ev.reason), (unsigned long)ev.sessionDurationMs,
                          ev.targetLabel, (int)ev.advRssiDbm, r.relayOn ? "ON" : "OFF",
                          r.powerWatts, (unsigned)r.voltageVolts, (unsigned long)r.perpetualIndexWh,
                          (long)r.deltaWhThisCycle, indexModeShortStr(r.indexMode),
                          r.needsUserDecision ? " 🚩" : "");
        }
    }

    if ((millis() - lastAutoPrintMs) >= 60000UL) {
        lastAutoPrintMs = millis();
        printPassiveScanReport();
    }
    delay(15);
}
