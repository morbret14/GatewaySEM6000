/**
 * @file exp_25_6_resets_sur_hw3.cpp
 * @brief Expérience 25-6 : Qualification complète des mécanismes de réinitialisation sur Hardware 3.0
 *        (VÉLO, Firmware 1.30) — impact exact sur le compteur Flash totalKwhWh (0x0400[14..17]),
 *        les historiques 24h/30j/12m, l'horloge RTC, les paramètres 0x1000 et le verrouillage PIN 32 bits :
 *
 *   - Détection automatique à l'ouverture : si VÉLO est DÉJÀ verrouillée sous PIN32 (0xA5C3F17E),
 *     reprise directe à l'ÉTAPE 2B (Appui long ~10 s sur le bouton physique de VÉLO -> retour PIN à 0000) !
 *   - Validation en direct du correctif SEM6000Device v0.4.1 (changePin32 + resetPinToDefault sur HW 3.0).
 *   - ÉTAPE 3 (S3) : Pose d'un témoin (RTC 2026 + Pmax 2100 W) puis factoryReset() logiciel (0x0F0000).
 *
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 */

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <cstring>
#include <cstdio>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000401,
              "exp_25_6_resets_sur_hw3.cpp requiert SEM6000Device >= v0.4.1");

static const int      BUTTON_BOOT_PIN  = 0;
static const char*    FILE_NAME_BANNER = "exp_25_6_resets_sur_hw3.cpp";
static const char*    TEST_SUITE_TITLE = "EXPÉRIENCE 25-6 (v0.4.1) : RESET CONSO, RESET BOUTON PHYSIQUE (PIN32->0000) & FACTORY RESET SUR VÉLO";
static const char*    MAC_VELO_HW3     = "a3:00:00:00:45:25";
static const uint32_t DEFAULT_PIN32    = (uint32_t)0x00000000UL;
static const uint32_t TEST_PIN32       = (uint32_t)0xA5C3F17EUL;

struct Hw3StateSnap {
    bool     valid;
    uint32_t authPinUsed;
    char     gattName[32];
    char     rtcState[24];
    bool     relayOn;
    uint32_t totalKwh0400;
    uint32_t sum24h;
    uint32_t sum30d;
    uint32_t sum12m;
    uint16_t maxPowerW;
    uint8_t  normalPriceCents;
    uint8_t  reducedPriceCents;
    uint8_t  reducedActive;
    uint8_t  ledStatus;
};

static Hw3StateSnap g_s0_initial;
static Hw3StateSnap g_s1_afterResetConso;
static Hw3StateSnap g_s2_afterPhysicalButtonReset;
static Hw3StateSnap g_s3_afterSoftwareFactoryReset;

static char waitUserChoice(const char* banner, const char* line1, const char* line2) {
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
                return '\n';
            }
        }
        if (Serial.available() > 0) {
            char first = (char)Serial.read();
            while (Serial.available()) Serial.read();
            Serial.printf("\n>>> ▶️ Validation reçue (Moniteur Série : '%c') !\n",
                          (first >= 32 && first < 127) ? first : ' ');
            return first;
        }
        delay(30);
    }
}

static bool connectWithRetry(SEM6000Device& dev, const char* contextLabel) {
    delay(650);
    for (int attempt = 1; attempt <= 5; attempt++) {
        if (dev.connect(6000)) {
            return true;
        }
        Serial.printf("    ⏳ [%s] Tentative BLE %d/5 échouée, nouvel essai dans 700 ms...\n", contextLabel, attempt);
        delay(700);
    }
    Serial.printf("    ❌ [%s] Échec définitif de connexion BLE à VÉLO après 5 tentatives !\n", contextLabel);
    return false;
}

static bool connectAndAuthWithRetry(SEM6000Device& dev, uint32_t pin, const char* contextLabel) {
    if (!connectWithRetry(dev, contextLabel)) {
        return false;
    }
    if (dev.authenticate32(pin) != SEM_OK) {
        Serial.printf("    ❌ [%s] Échec d'authentification avec PIN 0x%08lX !\n",
                      contextLabel, (unsigned long)pin);
        dev.disconnect();
        return false;
    }
    return true;
}

static bool captureVeloState(uint32_t pinToTry, const char* stepTitle, Hw3StateSnap& out) {
    memset(&out, 0, sizeof(out));

    SEM6000Device dev(MAC_VELO_HW3);
    if (!connectWithRetry(dev, stepTitle)) {
        return false;
    }

    String nameStr;
    if (dev.getDeviceNameGATT(nameStr) == SEM_OK) {
        strncpy(out.gattName, nameStr.c_str(), sizeof(out.gattName) - 1);
    } else {
        strncpy(out.gattName, "(non lu)", sizeof(out.gattName) - 1);
    }

    if (dev.authenticate32(pinToTry) != SEM_OK) {
        Serial.printf("    ℹ️ [%s] Auth PIN 0x%08lX rejetée -> test du PIN alternatif...\n",
                      stepTitle, (unsigned long)pinToTry);
        uint32_t fallbackPin = (pinToTry == DEFAULT_PIN32) ? TEST_PIN32 : DEFAULT_PIN32;
        if (dev.authenticate32(fallbackPin) != SEM_OK) {
            Serial.printf("    ❌ [%s] Authentification impossible (ni 0x%08lX ni 0x%08lX) !\n",
                          stepTitle, (unsigned long)pinToTry, (unsigned long)fallbackPin);
            dev.disconnect();
            return false;
        }
        out.authPinUsed = fallbackPin;
    } else {
        out.authPinUsed = pinToTry;
    }

    SEMTelemetry tel;
    if (dev.captureMeasurement(tel) == SEM_OK) {
        out.relayOn      = tel.relayState;
        out.totalKwh0400 = tel.totalKwhWh;
    }

    // Sonde RTC non destructive (avant tout setDateTime) : est-elle en 2026 ou retombée au 01/01/2000 ?
    strncpy(out.rtcState, "inconnu", sizeof(out.rtcState) - 1);
    if (dev.setTimerAbs(out.relayOn, 0, 0, 0, 6, 12, 2026) == SEM_OK) {
        SEMTimerStatus tst;
        SEM6000Status tr = dev.getTimerStatus(tst);
        dev.stopTimer();
        if (tr == SEM_OK && tst.presetSeconds > 0 && tst.presetSeconds <= 86400UL) {
            strncpy(out.rtcState, "2026 (SYNC)", sizeof(out.rtcState) - 1);
        } else if (dev.setTimerAbs(out.relayOn, 0, 0, 0, 2, 1, 2000) == SEM_OK) {
            tr = dev.getTimerStatus(tst);
            dev.stopTimer();
            if (tr == SEM_OK && tst.presetSeconds > 0 && tst.presetSeconds <= 86400UL) {
                strncpy(out.rtcState, "2000 (AMNESIE)", sizeof(out.rtcState) - 1);
            }
        } else {
            dev.stopTimer();
        }
    } else {
        dev.stopTimer();
        if (dev.setTimerAbs(out.relayOn, 0, 0, 0, 2, 1, 2000) == SEM_OK) {
            SEMTimerStatus tst;
            SEM6000Status tr = dev.getTimerStatus(tst);
            dev.stopTimer();
            if (tr == SEM_OK && tst.presetSeconds > 0 && tst.presetSeconds <= 86400UL) {
                strncpy(out.rtcState, "2000 (AMNESIE)", sizeof(out.rtcState) - 1);
            }
        } else {
            dev.stopTimer();
        }
    }

    SEMSettings cfg;
    if (dev.requestSettings(cfg) == SEM_OK) {
        out.maxPowerW         = cfg.maxPowerWatts;
        out.normalPriceCents  = cfg.normalPriceCents;
        out.reducedPriceCents = cfg.reducedPriceCents;
        out.reducedActive     = cfg.reducedModeActive;
        out.ledStatus         = cfg.ledStatus;
    }

    uint16_t h24[24] = {0};
    if (dev.requestDayHistory(h24) == SEM_OK) {
        for (int i = 0; i < 24; i++) out.sum24h += h24[i];
    }

    uint32_t d30[30] = {0};
    if (dev.requestMonthHistory(d30) == SEM_OK) {
        for (int i = 0; i < 30; i++) out.sum30d += d30[i];
    }

    uint32_t m12[12] = {0};
    if (dev.requestYearHistory(m12) == SEM_OK) {
        for (int i = 0; i < 12; i++) out.sum12m += m12[i];
    }

    dev.disconnect();
    out.valid = true;

    Serial.printf("    📸 %-34s | PIN=0x%08lX | RTC=%-14s | Nom=\"%s\" | Rel=%-3s | 0400_total=%6lu Wh | 24h=%4lu | 30j=%5lu | 12m=%5lu | Pmax=%4uW | Tarifs=%u/%uc\n",
                  stepTitle,
                  (unsigned long)out.authPinUsed,
                  out.rtcState,
                  out.gattName,
                  out.relayOn ? "ON" : "OFF",
                  (unsigned long)out.totalKwh0400,
                  (unsigned long)out.sum24h,
                  (unsigned long)out.sum30d,
                  (unsigned long)out.sum12m,
                  (unsigned)out.maxPowerW,
                  (unsigned)out.normalPriceCents,
                  (unsigned)out.reducedPriceCents);
    return true;
}

static void printSummaryTable() {
    Serial.println("\n########################################################################################################################");
    Serial.println(" 📊 BILAN COMPARATIF — EXPÉRIENCE 25-6 : EFFET DES RESETS SUR VÉLO (HARDWARE 3.0 / FIRMWARE 1.30)");
    Serial.println("########################################################################################################################");
    Serial.println(" Étape                                | PIN actif  | RTC après coup | Nom GATT     | totalKwhWh | 24h/30j/12m (Wh)  | Pmax  | Tarifs HP/HC");
    Serial.println("--------------------------------------+------------+----------------+--------------+------------+-------------------+-------+-------------");

    struct Row {
        const char*         name;
        const Hw3StateSnap* s;
    };
    const Row rows[] = {
        { "S0 : État avant resetConso",          &g_s0_initial },
        { "S1 : État verrouillé avant Bouton",   &g_s1_afterResetConso },
        { "S2 : Après Reset Bouton physique",    &g_s2_afterPhysicalButtonReset },
        { "S3 : Après factoryReset() logiciel",  &g_s3_afterSoftwareFactoryReset }
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const Hw3StateSnap* s = rows[i].s;
        if (!s->valid) {
            Serial.printf(" %-36s | (déjà validé au tir précédent)\n", rows[i].name);
            continue;
        }
        char histStr[24];
        snprintf(histStr, sizeof(histStr), "%lu/%lu/%lu",
                 (unsigned long)s->sum24h, (unsigned long)s->sum30d, (unsigned long)s->sum12m);
        Serial.printf(" %-36s | 0x%08lX | %-14s | %-12.12s | %7lu Wh | %-17s | %4uW | %3u/%3u c\n",
                      rows[i].name,
                      (unsigned long)s->authPinUsed,
                      s->rtcState,
                      s->gattName,
                      (unsigned long)s->totalKwh0400,
                      histStr,
                      (unsigned)s->maxPowerW,
                      (unsigned)s->normalPriceCents,
                      (unsigned)s->reducedPriceCents);
    }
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

    NimBLEDevice::init("ESP32S3-Exp25-6");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    memset(&g_s0_initial, 0, sizeof(g_s0_initial));
    memset(&g_s1_afterResetConso, 0, sizeof(g_s1_afterResetConso));
    memset(&g_s2_afterPhysicalButtonReset, 0, sizeof(g_s2_afterPhysicalButtonReset));
    memset(&g_s3_afterSoftwareFactoryReset, 0, sizeof(g_s3_afterSoftwareFactoryReset));

    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🟢 PRÊT — %s (SEM6000Device v%s)\n", FILE_NAME_BANNER, SEM6000_DEVICE_VERSION_STR);
    Serial.printf(" 📌 %s\n", TEST_SUITE_TITLE);
    Serial.println(" 🎯 Cible unique : VÉLO (HW 3.0, MAC a3:00:00:00:45:25).");
    Serial.println("########################################################################################################################");

    waitUserChoice("SONDAGE INITIAL DE VÉLO (DÉTECTION PIN ACTUEL)",
                   "Appuyez sur [BOOT] ou [Entrée] : si VÉLO est déjà sous PIN 0xA5C3F17E, on saute directement au test Bouton 10 s !",
                   "");

    Serial.println("\n  --- [SONDAGE INITIAL] Lecture de l'état courant de VÉLO ---");
    Hw3StateSnap probe;
    if (!captureVeloState(TEST_PIN32, "État courant détecté", probe)) {
        return;
    }

    bool pin32Set = false;

    if (probe.authPinUsed == TEST_PIN32) {
        Serial.println("    🔒 VÉLO est DÉJÀ verrouillée avec le PIN 32 bits 0xA5C3F17E -> Reprise directe à l'Étape 2B (Bouton physique) !");
        // Recaler l'heure témoin à 05/12/2026 12:00:00 sous TEST_PIN32 au cas où
        {
            SEM6000Device devSync(MAC_VELO_HW3);
            if (connectAndAuthWithRetry(devSync, TEST_PIN32, "SyncUnderPin32")) {
                devSync.setDateTime(0, 0, 12, 5, 12, 2026);
                devSync.disconnect();
            }
        }
        captureVeloState(TEST_PIN32, "S1 : Verrouillé avant Bouton", g_s1_afterResetConso);
        pin32Set = true;
    } else {
        // Cas standard (prise à 0000) : S0 -> S1 -> S2A
        g_s0_initial = probe;

        Serial.println("\n  --- [ÉTAPE 1] Envoi de resetConsumptionData() (0x0F0002) sur VÉLO ---");
        {
            SEM6000Device dev(MAC_VELO_HW3);
            if (connectAndAuthWithRetry(dev, DEFAULT_PIN32, "S1-ResetConso")) {
                SEM6000Status st = dev.resetConsumptionData();
                Serial.printf("    👉 resetConsumptionData() (0x0F0002) retourné : %s\n", (st == SEM_OK) ? "SEM_OK ✅" : "ERREUR ❌");
                dev.disconnect();
            }
        }
        delay(1200);
        captureVeloState(DEFAULT_PIN32, "S1 : Après resetConsumptionData", g_s1_afterResetConso);

        Serial.println("\n  --- [ÉTAPE 2A] Verrouillage de VÉLO avec PIN32 = 0xA5C3F17E (SEM6000Device v0.4.1) ---");
        {
            SEM6000Device dev(MAC_VELO_HW3);
            if (connectAndAuthWithRetry(dev, DEFAULT_PIN32, "S2A-SetPin32")) {
                if (dev.changePin32(DEFAULT_PIN32, TEST_PIN32) == SEM_OK) {
                    pin32Set = true;
                    Serial.println("    🔒 changePin32() v0.4.1 -> SEM_OK ✅ (PIN 0xA5C3F17E activé) !");
                } else {
                    Serial.println("    ❌ Échec de changePin32 !");
                }
                dev.disconnect();
            }
        }
    }

    // =========================================================================
    // ÉTAPE 2B : RESET PHYSIQUE AU BOUTON RELAI (~10s)
    // =========================================================================
    if (pin32Set) {
        while (true) {
            char choice = waitUserChoice(
                "ÉTAPE 2B : ACTION MANUELLE — APPUI LONG SUR LE BOUTON RELAI DE VÉLO (~10 SECONDES)",
                "Maintenez appuyé le bouton physique de VÉLO (~5 à 10 s) pour forcer un Factory Reset matériel (PIN -> 0000).",
                "Relâchez, attendez 3 s, puis appuyez sur [Entrée] pour vérifier ! (Ou tapez [S] pour passer par reset logiciel du PIN)");

            if (choice == 's' || choice == 'S') {
                Serial.println("    ℹ️ Option [S] : restauration logicielle du PIN usine 0000 via resetPinToDefault() v0.4.1...");
                SEM6000Device devRestore(MAC_VELO_HW3);
                if (connectAndAuthWithRetry(devRestore, TEST_PIN32, "S2B-SoftRestorePin")) {
                    SEM6000Status rst = devRestore.resetPinToDefault();
                    Serial.printf("    👉 resetPinToDefault() v0.4.1 retourné : %s\n", (rst == SEM_OK) ? "SEM_OK ✅" : "ERREUR ❌");
                    devRestore.disconnect();
                }
                captureVeloState(DEFAULT_PIN32, "S2 : Après restauration PIN 0000", g_s2_afterPhysicalButtonReset);
                break;
            }

            Serial.println("\n  --- [ÉTAPE 2B] Lecture de VÉLO après appui long sur le bouton physique ---");
            if (captureVeloState(DEFAULT_PIN32, "S2 : Après Reset Bouton physique", g_s2_afterPhysicalButtonReset)) {
                if (g_s2_afterPhysicalButtonReset.authPinUsed == DEFAULT_PIN32) {
                    Serial.println("    🎉 SUCCÈS : Le bouton physique a bien réinitialisé VÉLO et remis le PIN à 0000 (0x00000000) !");
                    break;
                }
                Serial.println("    ⚠️ ATTENTION : Le PIN 0000 est encore rejeté (0xA5C3F17E toujours actif) -> l'appui bouton n'a pas déclenché le Factory Reset !");
                Serial.println("       Vous pouvez retenter un appui plus long (ou maintien bouton en rebranchant), ou taper [S] au prochain arrêt.");
            }
        }
    }

    // =========================================================================
    // ÉTAPE 2C : VALIDATION ALLER-RETOUR DE SEM6000Device v0.4.1 SUR HW 3.0
    // =========================================================================
    Serial.println("\n  --- [ÉTAPE 2C] Validation unitaire SEM6000Device v0.4.1 : changePin32() + resetPinToDefault() sur HW 3.0 ---");
    {
        SEM6000Device devV(MAC_VELO_HW3);
        if (connectAndAuthWithRetry(devV, DEFAULT_PIN32, "S2C-TestV041")) {
            SEM6000Status st1 = devV.changePin32(DEFAULT_PIN32, TEST_PIN32);
            Serial.printf("    1) changePin32(0000 -> 0xA5C3F17E) : %s\n", (st1 == SEM_OK) ? "SEM_OK ✅" : "ERREUR ❌");
            devV.disconnect();
        }
        SEM6000Device devV2(MAC_VELO_HW3);
        if (connectAndAuthWithRetry(devV2, TEST_PIN32, "S2C-ResetPinV041")) {
            SEM6000Status st2 = devV2.resetPinToDefault();
            Serial.printf("    2) resetPinToDefault(-> 0000)      : %s\n", (st2 == SEM_OK) ? "SEM_OK ✅" : "ERREUR ❌");
            devV2.disconnect();
        }
    }

    // =========================================================================
    // ÉTAPE 3 : TEST DU factoryReset() LOGICIEL (0x0F0000)
    // =========================================================================
    waitUserChoice("ÉTAPE 3 : POSE D'UN TÉMOIN + TEST factoryReset() LOGICIEL (0x0F0000)",
                   "L'ESP32 va poser une heure 2026 + Pmax=2100W témoins, puis envoyer factoryReset() logiciel (0x0F0000).",
                   "Appuyez sur [BOOT] ou [Entrée] pour lancer l'Étape 3.");

    Serial.println("\n  --- [ÉTAPE 3A] Pose du témoin (RTC = 05/12/2026 12:30:00, Pmax = 2100 W) ---");
    {
        SEM6000Device devPrep(MAC_VELO_HW3);
        if (connectAndAuthWithRetry(devPrep, DEFAULT_PIN32, "S3A-PrepWitness")) {
            devPrep.setDateTime(0, 30, 12, 5, 12, 2026);
            devPrep.setOverloadPower(2100);
            devPrep.disconnect();
        }
    }

    Serial.println("\n  --- [ÉTAPE 3B] Envoi de factoryReset() logiciel (0x0F0000) sur VÉLO ---");
    {
        SEM6000Device dev(MAC_VELO_HW3);
        if (connectAndAuthWithRetry(dev, DEFAULT_PIN32, "S3B-FactoryReset")) {
            SEM6000Status st = dev.factoryReset();
            Serial.printf("    👉 factoryReset() (0x0F0000) retourné : %s\n", (st == SEM_OK) ? "SEM_OK ✅" : "ERREUR ❌");
            dev.disconnect();
        }
    }
    Serial.println("    ⏳ Attente 3.5 secondes que VÉLO termine sa restauration d'usine...");
    delay(3500);
    captureVeloState(DEFAULT_PIN32, "S3 : Après factoryReset logiciel", g_s3_afterSoftwareFactoryReset);

    // Remise à l'heure propre en fin de test
    {
        SEM6000Device devEnd(MAC_VELO_HW3);
        if (connectAndAuthWithRetry(devEnd, DEFAULT_PIN32, "End-Sync")) {
            devEnd.setDateTime(0, 45, 12, 5, 12, 2026);
            devEnd.disconnect();
        }
    }

    printSummaryTable();

    waitUserChoice("FIN DE L'EXPÉRIENCE 25-6",
                   "Copiez le bilan comparatif ci-dessus pour analyse.",
                   "Appuyez sur [Entrée] uniquement si vous souhaitez relancer.");
}
