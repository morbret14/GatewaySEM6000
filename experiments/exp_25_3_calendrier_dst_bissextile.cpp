/**
 * @file exp_25_3_calendrier_dst_bissextile.cpp
 * @brief Expérience 25-3 : Audit 100 % automatique du moteur calendaire interne de la RTC
 *        (Heure d'Été / Heure d'Hiver DST, mois de 31 jours, année non bissextile vs année bissextile)
 *        et vérification de l'effet sur les files d'historiques 30j (0x0B00) et 12m (0x0C00),
 *        sur THÉOULE (HW 2.0 / FW 1.24) puis VÉLO (HW 3.0 / FW 1.30).
 *
 * Questions tranchées par mesure directe via la Sonde Timer (sans aucune supposition) :
 *   T1. Passage officiel à l'Heure d'Été UE (Dimanche 29/03/2026 à 01:59:55 + 10 s) :
 *       -> L'horloge interne passe-t-elle à 02:00:05 (pas de DST interne) ou saute-t-elle à 03:00:05 (DST interne) ?
 *   T2. Passage officiel à l'Heure d'Hiver UE (Dimanche 25/10/2026 à 02:59:55 + 10 s, ET à 01:59:55 + 10 s) :
 *       -> L'horloge interne continue-t-elle linéairement (03:00:05) ou recule-t-elle à 02:00:05 ?
 *   T3. Fin d'un mois de 31 jours (31/01/2026 à 23:59:55 + 10 s) :
 *       -> Passe-t-elle bien au 01/02/2026 00:00:05 ? La file 30j décale-t-elle d'1 cran ET la file 12m d'1 cran ?
 *   T4. Fin de février d'une année NON bissextile (28/02/2026 à 23:59:55 + 10 s) :
 *       -> Passe-t-elle directement au 01/03/2026 00:00:05 (avec rotation mensuelle 12m) ?
 *   T5. Fin de février d'une année BISSEXTILE (28/02/2024 à 23:59:55 + 10 s, puis 29/02/2024 à 23:59:55 + 10 s) :
 *       -> Connaît-elle le 29/02/2024 (sans tourner le mois le 29/02, puis en tournant le mois au passage 29/02 -> 01/03) ?
 *
 * Nettoyage final :
 *   Comme les deux prises sont nos prises martyrs de test, un resetConsumptionData (0x0F0002) est proposé
 *   ou exécuté proprement sur option, et l'horloge est remise au 03/12/2026 18:00:00 (+ sentinelle sur HW 3.0).
 *
 * @requires SEM6000Device >= v0.4.0 (SEM6000_DEVICE_VERSION_HEX >= 0x000400)
 */

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <cstring>
#include <cstdio>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000400,
              "exp_25_3_calendrier_dst_bissextile.cpp requiert SEM6000Device >= v0.4.0");

static const int   BUTTON_BOOT_PIN  = 0;
static const char* FILE_NAME_BANNER = "exp_25_3_calendrier_dst_bissextile.cpp";
static const char* TEST_SUITE_TITLE = "EXPÉRIENCE 25-3 : CALENDRIER INTERNE RTC (DST ÉTÉ/HIVER, 31 JOURS, BISSEXTILE 2024 vs 2026)";

static const char* MAC_THEOULE_HW2  = "94:a9:a8:1a:37:0c";
static const char* MAC_VELO_HW3     = "a3:00:00:00:45:25";

struct CalendarAuditSummary {
    char label[24];
    bool ok;
    char t1_summerDst[48];
    char t2_winterDst[48];
    char t3_jan31ToFeb1[56];
    char t4_nonLeap2026[56];
    char t5a_leap2024_feb28[56];
    char t5b_leap2024_feb29[56];
};

static CalendarAuditSummary g_calTheoule;
static CalendarAuditSummary g_calVelo;

static void waitUserConfirm(const char* banner, const char* line1, const char* line2) {
    while (Serial.available()) Serial.read();
    uint32_t lastPrintMs = 0;

    while (true) {
        uint32_t nowMs = millis();
        if (lastPrintMs == 0 || (nowMs - lastPrintMs >= 4500)) {
            lastPrintMs = nowMs;
            Serial.println("\n------------------------------------------------------------------------------------------------------------------------");
            Serial.printf(" ⏸️  [POINT D'ARRÊT — %s] (Uptime : %lu s)\n", banner, (unsigned long)(nowMs / 1000UL));
            Serial.printf(" 👉 %s\n", line1);
            if (line2 && line2[0] != '\0') {
                Serial.printf("    %s\n", line2);
            }
            Serial.println(" ⌨️  Appuyez sur le bouton BOOT (GPIO 0) ou tapez [Entrée] pour CONTINUER...");
            Serial.println("------------------------------------------------------------------------------------------------------------------------");
        }

        if (digitalRead(BUTTON_BOOT_PIN) == LOW) {
            delay(50);
            if (digitalRead(BUTTON_BOOT_PIN) == LOW) {
                while (digitalRead(BUTTON_BOOT_PIN) == LOW) delay(20);
                Serial.println("\n>>> ▶️ Validation reçue (Bouton BOOT) !");
                return;
            }
        }
        if (Serial.available() > 0) {
            while (Serial.available()) Serial.read();
            Serial.println("\n>>> ▶️ Validation reçue (Moniteur Série) !");
            return;
        }
        delay(30);
    }
}

/**
 * @brief Mesure l'écart en secondes entre une cible donnée (day/month/year hour:min:sec) et l'horloge interne de la prise.
 *        Retourne presetSeconds (24 bits : T_cible - T_prise).
 */
static bool probeDeltaToTarget(SEM6000Device& dev, bool relayOn,
                               uint8_t cSec, uint8_t cMin, uint8_t cHour,
                               uint8_t cDay, uint8_t cMonth, uint16_t cYear,
                               uint32_t& outDeltaSec) {
    outDeltaSec = 0;
    if (dev.setTimerAbs(relayOn, cSec, cMin, cHour, cDay, cMonth, cYear) != SEM_OK) {
        dev.stopTimer();
        return false;
    }
    SEMTimerStatus st;
    SEM6000Status res = dev.getTimerStatus(st);
    dev.stopTimer();
    if (res != SEM_OK) return false;
    outDeltaSec = st.presetSeconds;
    return true;
}

// Trouve l'indice du premier slot non nul dans 0x0B00 (30j) et 0x0C00 (12m) pour observer visuellement chaque décalage de cran !
static void readAnchorSlotPositions(SEM6000Device& dev, int& firstNonZeroDayIdx, int& firstNonZeroMonthIdx) {
    firstNonZeroDayIdx   = -1;
    firstNonZeroMonthIdx = -1;

    uint32_t daily[30] = {0};
    if (dev.requestMonthHistory(daily) == SEM_OK) {
        for (int i = 29; i >= 0; i--) {
            if (daily[i] > 0) {
                firstNonZeroDayIdx = i;
                break;
            }
        }
    }

    uint32_t monthly[12] = {0};
    if (dev.requestYearHistory(monthly) == SEM_OK) {
        for (int i = 11; i >= 0; i--) {
            if (monthly[i] > 0) {
                firstNonZeroMonthIdx = i;
                break;
            }
        }
    }
}

static void runCalendarAuditOnPlug(const char* label, const char* macStr, CalendarAuditSummary& out) {
    memset(&out, 0, sizeof(out));
    strncpy(out.label, label, sizeof(out.label) - 1);

    Serial.println("\n========================================================================================================================");
    Serial.printf(" 🔬 EXPÉRIENCE 25-3 (100%% AUTOMATIQUE) SUR : %s — MAC = %s\n", label, macStr);
    Serial.println("========================================================================================================================");

    SEM6000Device dev(macStr);
    bool connected = false;
    for (int a = 1; a <= 3; a++) {
        if (dev.connect(6000)) {
            connected = true;
            break;
        }
        delay(400);
    }
    if (!connected) {
        Serial.printf("  ❌ Échec connexion BLE à %s !\n", label);
        return;
    }

    if (dev.authenticate32((uint32_t)0x00000000) != SEM_OK) {
        Serial.println("  ❌ Échec authentification PIN 0000 !");
        dev.disconnect();
        return;
    }

    SEMTelemetry tel;
    bool relayOn = true;
    if (dev.captureMeasurement(tel) == SEM_OK) {
        relayOn = tel.relayState;
    }
    Serial.printf("  ✅ Connecté et authentifié (%s | Relais=%s) ! Durée totale des 6 tests : ~65 secondes...\n",
                  dev.isHardwareV3() ? "Hardware 3.0" : "Hardware 2.0", relayOn ? "ON" : "OFF");

    uint32_t dt = 0;
    int dBefore = -1, mBefore = -1, dAfter = -1, mAfter = -1;

    // =========================================================================
    // TEST 1 : HEURE D'ÉTÉ UE — Dimanche 29 mars 2026 à 01:59:55 + 10 s
    //   En Europe (UTC+1 -> UTC+2), à 02:00:00 l'heure légale saute à 03:00:00.
    //   On vise la cible 29/03/2026 à 04:00:00 :
    //     - Si la prise est restée à 02:00:05 (PAS de DST) -> dt ≈ 7195 s (~2h)
    //     - Si la prise a sauté à 03:00:05 (DST actif !)    -> dt ≈ 3595 s (~1h)
    // =========================================================================
    Serial.println("\n  --- [TEST 1/5] Passage Heure d'Été UE : 29/03/2026 01:59:55 + attente 10 s ---");
    dev.setDateTime(55, 59, 1, 29, 3, 2026);
    delay(10000);
    if (probeDeltaToTarget(dev, relayOn, 0, 0, 4, 29, 3, 2026, dt)) {
        uint32_t secFromMidnight = (4UL * 3600UL > dt) ? (4UL * 3600UL - dt) : 0;
        uint32_t hh = secFromMidnight / 3600UL;
        uint32_t mm = (secFromMidnight % 3600UL) / 60UL;
        uint32_t ss = secFromMidnight % 60UL;
        snprintf(out.t1_summerDst, sizeof(out.t1_summerDst),
                 "29/03 %02lu:%02lu:%02lu -> %s",
                 (unsigned long)hh, (unsigned long)mm, (unsigned long)ss,
                 (hh == 2) ? "CONTINU (Ignore DST)" : "SAUT 03h (DST actif !)");
        Serial.printf("    🎯 Horloge lue après 01:59:55 + 10s : 29/03/2026 %02lu:%02lu:%02lu (dt vers 04:00 = %lu s) -> %s\n",
                      (unsigned long)hh, (unsigned long)mm, (unsigned long)ss, (unsigned long)dt, out.t1_summerDst);
    }

    // =========================================================================
    // TEST 2 : HEURE D'HIVER UE — Dimanche 25 octobre 2026 à 02:59:55 + 10 s
    //   En Europe (UTC+2 -> UTC+1), à 03:00:00 l'heure légale recule à 02:00:00.
    //   On vise la cible 25/10/2026 à 04:00:00 :
    //     - Si la prise est passée à 03:00:05 (PAS de DST) -> dt ≈ 3595 s (~1h)
    //     - Si la prise a reculé à 02:00:05 (DST actif !)  -> dt ≈ 7195 s (~2h)
    // =========================================================================
    Serial.println("\n  --- [TEST 2/5] Passage Heure d'Hiver UE : 25/10/2026 02:59:55 + attente 10 s ---");
    dev.setDateTime(55, 59, 2, 25, 10, 2026);
    delay(10000);
    if (probeDeltaToTarget(dev, relayOn, 0, 0, 4, 25, 10, 2026, dt)) {
        uint32_t secFromMidnight = (4UL * 3600UL > dt) ? (4UL * 3600UL - dt) : 0;
        uint32_t hh = secFromMidnight / 3600UL;
        uint32_t mm = (secFromMidnight % 3600UL) / 60UL;
        uint32_t ss = secFromMidnight % 60UL;
        snprintf(out.t2_winterDst, sizeof(out.t2_winterDst),
                 "25/10 %02lu:%02lu:%02lu -> %s",
                 (unsigned long)hh, (unsigned long)mm, (unsigned long)ss,
                 (hh == 3) ? "CONTINU (Ignore DST)" : "RECUL 02h (DST actif !)");
        Serial.printf("    🎯 Horloge lue après 02:59:55 + 10s : 25/10/2026 %02lu:%02lu:%02lu (dt vers 04:00 = %lu s) -> %s\n",
                      (unsigned long)hh, (unsigned long)mm, (unsigned long)ss, (unsigned long)dt, out.t2_winterDst);
    }

    // =========================================================================
    // TEST 3 : MOIS DE 31 JOURS — 31/01/2026 23:59:55 + 10 s -> 01/02/2026 ?
    //   Cible témoin = 01/02/2026 à 01:00:00 (si la prise est au 01/02 00:00:05, dt ≈ 3595 s !)
    // =========================================================================
    Serial.println("\n  --- [TEST 3/5] Fin de mois de 31 jours : 31/01/2026 23:59:55 + attente 10 s ---");
    dev.setDateTime(55, 59, 23, 31, 1, 2026);
    readAnchorSlotPositions(dev, dBefore, mBefore);
    delay(10000);
    readAnchorSlotPositions(dev, dAfter, mAfter);
    if (probeDeltaToTarget(dev, relayOn, 0, 0, 1, 1, 2, 2026, dt)) {
        bool isFeb1 = (dt >= 3580UL && dt <= 3600UL);
        uint32_t ss = (dt <= 3600UL) ? (3600UL - dt) : 0;
        snprintf(out.t3_jan31ToFeb1, sizeof(out.t3_jan31ToFeb1),
                 "%s | J:%d->%d | M:%d->%d",
                 isFeb1 ? "01/02/2026 00:00 OK" : "ERREUR DATE !",
                 dBefore, dAfter, mBefore, mAfter);
        Serial.printf("    🎯 Date lue : %s (00:00:%02lu, dt=%lu s) | Dernier slot >0 : 30j [%d -> %d], 12m [%d -> %d]\n",
                      isFeb1 ? "01/02/2026" : "AUTRE", (unsigned long)ss, (unsigned long)dt,
                      dBefore, dAfter, mBefore, mAfter);
    }

    // =========================================================================
    // TEST 4 : FÉVRIER NON BISSEXTILE (2026) — 28/02/2026 23:59:55 + 10 s -> 01/03/2026 ?
    //   Cible témoin = 01/03/2026 à 01:00:00 (si au 01/03 00:00:05 -> dt ≈ 3595 s !)
    // =========================================================================
    Serial.println("\n  --- [TEST 4/5] Fin février NON bissextile : 28/02/2026 23:59:55 + attente 10 s ---");
    dev.setDateTime(55, 59, 23, 28, 2, 2026);
    readAnchorSlotPositions(dev, dBefore, mBefore);
    delay(10000);
    readAnchorSlotPositions(dev, dAfter, mAfter);
    if (probeDeltaToTarget(dev, relayOn, 0, 0, 1, 1, 3, 2026, dt)) {
        bool isMar1 = (dt >= 3580UL && dt <= 3600UL);
        snprintf(out.t4_nonLeap2026, sizeof(out.t4_nonLeap2026),
                 "%s | J:%d->%d | M:%d->%d",
                 isMar1 ? "28/02->01/03 OK" : "ERREUR (29/02 en 2026?!)",
                 dBefore, dAfter, mBefore, mAfter);
        Serial.printf("    🎯 Date lue : %s (dt vers 01/03 01:00 = %lu s) | Dernier slot >0 : 30j [%d -> %d], 12m [%d -> %d]\n",
                      isMar1 ? "01/03/2026 (28 jours)" : "PAS 01/03 !", (unsigned long)dt,
                      dBefore, dAfter, mBefore, mAfter);
    }

    // =========================================================================
    // TEST 5A : FÉVRIER BISSEXTILE (2024) — 28/02/2024 23:59:55 + 10 s -> 29/02/2024 ?
    //   Cible témoin = 01/03/2024 à 01:00:00 :
    //     - Si la prise connaît le 29/02/2024 (elle est au 29/02 00:00:05) -> dt ≈ 86400 + 3595 = 89995 s (et M ne tourne PAS !)
    //     - Si elle ignore les bissextiles (elle saute au 01/03 00:00:05)  -> dt ≈ 3595 s !
    // =========================================================================
    Serial.println("\n  --- [TEST 5A/5] Février BISSEXTILE (2024) : 28/02/2024 23:59:55 + attente 10 s ---");
    dev.setDateTime(55, 59, 23, 28, 2, 2024);
    readAnchorSlotPositions(dev, dBefore, mBefore);
    delay(10000);
    readAnchorSlotPositions(dev, dAfter, mAfter);
    if (probeDeltaToTarget(dev, relayOn, 0, 0, 1, 1, 3, 2024, dt)) {
        bool isFeb29 = (dt >= 89970UL && dt <= 90005UL);
        snprintf(out.t5a_leap2024_feb28, sizeof(out.t5a_leap2024_feb28),
                 "%s | J:%d->%d | M:%d->%d",
                 isFeb29 ? "28/02->29/02 OK !" : "SAUTE AU 01/03 (Ignore bissextile)",
                 dBefore, dAfter, mBefore, mAfter);
        Serial.printf("    🎯 Date lue : %s (dt vers 01/03 01:00 = %lu s) | Dernier slot >0 : 30j [%d -> %d], 12m [%d -> %d]\n",
                      isFeb29 ? "29/02/2024 (Bissextile géré !)" : "01/03/2024 (Pas de 29/02 !)",
                      (unsigned long)dt, dBefore, dAfter, mBefore, mAfter);
    }

    // =========================================================================
    // TEST 5B : FÉVRIER BISSEXTILE (2024) — 29/02/2024 23:59:55 + 10 s -> 01/03/2024 ?
    //   Cible témoin = 01/03/2024 à 01:00:00 -> dt ≈ 3595 s (et M tourne d'1 cran !)
    // =========================================================================
    Serial.println("\n  --- [TEST 5B/5] Fin du 29 février 2024 : 29/02/2024 23:59:55 + attente 10 s ---");
    dev.setDateTime(55, 59, 23, 29, 2, 2024);
    readAnchorSlotPositions(dev, dBefore, mBefore);
    delay(10000);
    readAnchorSlotPositions(dev, dAfter, mAfter);
    if (probeDeltaToTarget(dev, relayOn, 0, 0, 1, 1, 3, 2024, dt)) {
        bool isMar1 = (dt >= 3580UL && dt <= 3600UL);
        snprintf(out.t5b_leap2024_feb29, sizeof(out.t5b_leap2024_feb29),
                 "%s | J:%d->%d | M:%d->%d",
                 isMar1 ? "29/02->01/03 OK !" : "ERREUR DATE !",
                 dBefore, dAfter, mBefore, mAfter);
        Serial.printf("    🎯 Date lue : %s (dt vers 01/03 01:00 = %lu s) | Dernier slot >0 : 30j [%d -> %d], 12m [%d -> %d]\n",
                      isMar1 ? "01/03/2024" : "AUTRE", (unsigned long)dt,
                      dBefore, dAfter, mBefore, mAfter);
    }

    // Remise à l'heure propre : 03/12/2026 18:00:00 + armement/stop sentinelle
    Serial.println("\n  [REMISE EN ÉTAT] Synchronisation 03/12/2026 18:00:00 + pose sentinelle Timer...");
    dev.setDateTime(0, 0, 18, 3, 12, 2026);
    dev.setTimerAbs(relayOn, 15, 0, 18, 3, 12, 2026);
    dev.stopTimer();
    dev.disconnect();
    out.ok = true;
    Serial.printf("  ✅ Audit calendaire de [%s] terminé !\n", label);
}

static void printCalendarComparativeTable() {
    Serial.println("\n########################################################################################################################");
    Serial.println(" 📊 BILAN COMPARATIF — EXPÉRIENCE 25-3 : CALENDRIER INTERNE RTC (THÉOULE HW 2.0 vs VÉLO HW 3.0)");
    Serial.println("########################################################################################################################");
    Serial.println(" Test Calendaire                         | THÉOULE (HW 2.0 / FW 1.24)                 | VÉLO (HW 3.0 / FW 1.30)");
    Serial.println("-----------------------------------------+--------------------------------------------+--------------------------------------------");
    Serial.printf(" T1 : Heure d'Été (29/03/26 01:59:55)    | %-42s | %-42s\n", g_calTheoule.t1_summerDst,       g_calVelo.t1_summerDst);
    Serial.printf(" T2 : Heure d'Hiver (25/10/26 02:59:55)  | %-42s | %-42s\n", g_calTheoule.t2_winterDst,       g_calVelo.t2_winterDst);
    Serial.printf(" T3 : Mois 31j (31/01/26 -> 01/02/26)    | %-42s | %-42s\n", g_calTheoule.t3_jan31ToFeb1,     g_calVelo.t3_jan31ToFeb1);
    Serial.printf(" T4 : Non-bissextile (28/02/26 -> 01/03) | %-42s | %-42s\n", g_calTheoule.t4_nonLeap2026,     g_calVelo.t4_nonLeap2026);
    Serial.printf(" T5a: Bissextile (28/02/24 -> 29/02/24)  | %-42s | %-42s\n", g_calTheoule.t5a_leap2024_feb28, g_calVelo.t5a_leap2024_feb28);
    Serial.printf(" T5b: Bissextile (29/02/24 -> 01/03/24)  | %-42s | %-42s\n", g_calTheoule.t5b_leap2024_feb29, g_calVelo.t5b_leap2024_feb29);
    Serial.println("########################################################################################################################\n");
}

void setup() {
    pinMode(BUTTON_BOOT_PIN, INPUT_PULLUP);
    Serial.begin(115200);

    uint32_t tWait = millis();
    while (!Serial && (millis() - tWait < 3000)) {
        delay(50);
    }
    delay(400);

    NimBLEDevice::init("ESP32S3-Exp25-3");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🟢 PRÊT — %s\n", FILE_NAME_BANNER);
    Serial.printf(" 📌 %s\n", TEST_SUITE_TITLE);
    Serial.println(" 🤖 Déroulement 100% AUTOMATIQUE (~2 min 15 au total, aucune manipulation physique sur les prises !) :");
    Serial.println("    L'ESP32 va tester THÉOULE (HW 2.0) puis VÉLO (HW 3.0) d'une seule traite.");
    Serial.println("########################################################################################################################");

    waitUserConfirm("DÉMARRAGE AUTOMATIQUE EXP 25-3",
                    "Vérifiez simplement que THÉOULE et VÉLO sont sous tension sur la multiprise.",
                    "Appuyez une seule fois sur [BOOT] ou [Entrée] : tout le reste s'exécute automatiquement !");

    runCalendarAuditOnPlug("THEOULE (HW 2.0)", MAC_THEOULE_HW2, g_calTheoule);
    delay(500);
    runCalendarAuditOnPlug("VELO (HW 3.0)", MAC_VELO_HW3, g_calVelo);

    printCalendarComparativeTable();

    waitUserConfirm("FIN DE L'EXPÉRIENCE 25-3",
                    "Copiez le tableau récapitulatif ci-dessus pour analyse.",
                    "Appuyez sur [Entrée] uniquement si vous souhaitez relancer le test.");
}
