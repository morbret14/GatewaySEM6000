/**
 * @file exp_25_5_seuil_microcoupure.cpp
 * @brief Expérience 25-5 : Détermination expérimentale exacte de la durée minimale de coupure secteur
 *        provoquant la perte d'horloge (amnésie RTC -> 01/01/2000) sur une prise Hardware 2.0 (THÉOULE),
 *        coupée en amont par le relais de VÉLO (Hardware 3.0).
 *
 * Montage physique requis :
 *   Multiprise 230 V ---> VÉLO (HW 3.0, coupeur amont) ---> THÉOULE (HW 2.0, victime) [---> Charge optionnelle]
 *
 * Protocole automatique (descente par paliers) :
 *   Paliers testés : 5000 ms, 4000 ms, 3000 ms, 2000 ms, 1000 ms,
 *                    900 ms, 800 ms, 700 ms, 600 ms, 500 ms, 400 ms, 300 ms, 200 ms, 100 ms, 50 ms, 0 ms (bascule pure).
 *   Pour chaque palier D_ms :
 *     1) S'assurer que VÉLO est à ON, puis se connecter à THÉOULE :
 *        - Lui injecter une heure témoin saine (05/12/2026 12:00:00)
 *        - Vérifier par la Sonde Timer fantôme qu'elle est bien en 2026 (et lire sa puissance / tension).
 *        - Se déconnecter de THÉOULE.
 *     2) Se connecter et s'authentifier à VÉLO AVANT de couper (zéro latence de connexion entre OFF et ON !) :
 *        - Envoyer setRelayState(false) [OFF], chronométrer t_off_ack
 *        - Attendre D_ms millisecondes
 *        - Envoyer immédiatement setRelayState(true) [ON], chronométrer t_on_ack
 *        -> On mesure ainsi la durée réelle Δt_relais = t_on_ack - t_off_ack au millième de seconde près !
 *        - Se déconnecter de VÉLO et attendre 3.5 s que THÉOULE se stabilise électriquement.
 *     3) Se reconnecter à THÉOULE SANS envoyer setDateTime :
 *        - Arbitrage par la Sonde Timer fantôme :
 *          * Si RTC retombée au 01/01/2000 -> AMNÉSIE (horloge perdue !)
 *          * Si RTC restée au 05/12/2026   -> SURVIE (horloge conservée !)
 *
 * @requires SEM6000Device >= v0.4.0 (SEM6000_DEVICE_VERSION_HEX >= 0x000400)
 */

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <cstring>
#include <cstdio>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000400,
              "exp_25_5_seuil_microcoupure.cpp requiert SEM6000Device >= v0.4.0");

static const int   BUTTON_BOOT_PIN  = 0;
static const char* FILE_NAME_BANNER = "exp_25_5_seuil_microcoupure.cpp";
static const char* TEST_SUITE_TITLE = "EXPÉRIENCE 25-5 : SEUIL CRITIQUE DE MICRO-COUPURE (5.0s -> 0.0s, VÉLO COUPE THÉOULE)";

static const char* MAC_VELO_HW3     = "a3:00:00:00:45:25";
static const char* MAC_THEOULE_HW2  = "94:a9:a8:1a:37:0c";

static const uint32_t TEST_STEPS_MS[] = {
    5000UL, 4000UL, 3000UL, 2000UL, 1000UL,
    900UL,  800UL,  700UL,  600UL,  500UL,
    400UL,  300UL,  200UL,  100UL,  50UL,  0UL
};
static const size_t NUM_STEPS = sizeof(TEST_STEPS_MS) / sizeof(TEST_STEPS_MS[0]);

struct StepResult {
    bool     executed;
    uint32_t requestedDelayMs;
    uint32_t measuredOffToOnMs; // Temps réel écoulé entre l'ACK du OFF et l'ACK du ON sur Vélo
    float    loadBeforeWatts;
    uint8_t  voltageBeforeV;
    bool     clockLostAmnesia;  // true = retombée en 2000 (AMNÉSIE), false = restée en 2026 (SURVIE)
    char     rtcReadAfter[32];
};

static StepResult g_results[NUM_STEPS];

static void waitUserStep(const char* banner, const char* line1, const char* line2) {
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
            Serial.println(" ⌨️  Appuyez sur le bouton BOOT (GPIO 0) ou tapez [Entrée] pour LANCER...");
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
 * @brief Arbitre l'état de la RTC de Théoule via la Sonde Timer fantôme (SANS envoyer setDateTime !).
 *        1) On teste d'abord une cible proche du 05/12/2026 (cible = 06/12/2026 00:00:00, soit +43 200 s après 12:00:00).
 *           Si 36000 <= presetSeconds <= 43200 -> la RTC est toujours le 05/12/2026 12:xx:xx (SURVIE !).
 *        2) Sinon, on teste la cible 02/01/2000 00:00:00 (+86 400 s après 01/01/2000 00:00:00) pour confirmer l'an 2000 !
 */
static bool judgeTheouleClockState(SEM6000Device& theoule, bool relayOn, bool& outClockLost, char* outRtcStr, size_t maxLen) {
    outClockLost = false;

    // Test 1 : Est-elle toujours le 05/12/2026 autour de 12:00:xx ? (Cible = 06/12/2026 00:00:00 -> dt attendu ≈ 43180..43200 s)
    if (theoule.setTimerAbs(relayOn, 0, 0, 0, 6, 12, 2026) == SEM_OK) {
        SEMTimerStatus st;
        SEM6000Status r = theoule.getTimerStatus(st);
        theoule.stopTimer();
        if (r == SEM_OK && st.presetSeconds >= 40000UL && st.presetSeconds <= 43200UL) {
            uint32_t secOfDay = 86400UL - st.presetSeconds;
            uint32_t hh = secOfDay / 3600UL;
            uint32_t mm = (secOfDay % 3600UL) / 60UL;
            uint32_t ss = secOfDay % 60UL;
            outClockLost = false;
            snprintf(outRtcStr, maxLen, "05/12/2026 %02lu:%02lu:%02lu (SURVIE)",
                     (unsigned long)hh, (unsigned long)mm, (unsigned long)ss);
            return true;
        }
    } else {
        theoule.stopTimer();
    }

    // Test 2 : Est-elle retombée au 01/01/2000 00:00:xx ? (Cible = 02/01/2000 00:00:00 -> dt attendu ≈ 86350..86400 s)
    if (theoule.setTimerAbs(relayOn, 0, 0, 0, 2, 1, 2000) == SEM_OK) {
        SEMTimerStatus st;
        SEM6000Status r = theoule.getTimerStatus(st);
        theoule.stopTimer();
        if (r == SEM_OK && st.presetSeconds > 0 && st.presetSeconds <= 86400UL) {
            uint32_t secSinceBoot = 86400UL - st.presetSeconds;
            uint32_t mm = (secSinceBoot % 3600UL) / 60UL;
            uint32_t ss = secSinceBoot % 60UL;
            outClockLost = true;
            snprintf(outRtcStr, maxLen, "01/01/2000 00:%02lu:%02lu (AMNÉSIE!)",
                     (unsigned long)mm, (unsigned long)ss);
            return true;
        }
    } else {
        theoule.stopTimer();
    }

    outClockLost = true;
    snprintf(outRtcStr, maxLen, "INDÉTERMINÉ / HORS PLAGE");
    return false;
}

static bool prepareTheouleSyncedAtNoon(float& outWatts, uint8_t& outVolts) {
    outWatts = 0.0f;
    outVolts = 0;

    SEM6000Device theoule(MAC_THEOULE_HW2);
    bool connected = false;
    for (int a = 1; a <= 4; a++) {
        if (theoule.connect(5000)) {
            connected = true;
            break;
        }
        delay(400);
    }
    if (!connected) return false;

    if (theoule.authenticate32((uint32_t)0x00000000) != SEM_OK) {
        theoule.disconnect();
        return false;
    }

    // S'assurer que le relais de Théoule est bien à ON
    SEMTelemetry tel;
    if (theoule.captureMeasurement(tel) == SEM_OK) {
        if (!tel.relayState) {
            theoule.setRelayState(true);
            delay(200);
            theoule.captureMeasurement(tel);
        }
        outWatts = tel.powerWatts;
        outVolts = tel.voltageVolts;
    }

    // Synchroniser Théoule à 05/12/2026 12:00:00
    bool ok = (theoule.setDateTime(0, 0, 12, 5, 12, 2026) == SEM_OK);
    theoule.disconnect();
    return ok;
}

static bool pulseVeloRelayOffOn(uint32_t requestedDelayMs, uint32_t& outActualOffToOnMs) {
    outActualOffToOnMs = 0;

    SEM6000Device velo(MAC_VELO_HW3);
    bool connected = false;
    for (int a = 1; a <= 3; a++) {
        if (velo.connect(5000)) {
            connected = true;
            break;
        }
        delay(300);
    }
    if (!connected) return false;

    if (velo.authenticate32((uint32_t)0x00000000) != SEM_OK) {
        velo.disconnect();
        return false;
    }

    // Connexion déjà établie et authentifiée -> tir immédiat OFF -> attente D_ms -> ON !
    if (velo.setRelayState(false) != SEM_OK) {
        velo.disconnect();
        return false;
    }
    uint32_t tOffAckMs = millis();

    if (requestedDelayMs > 0) {
        delay(requestedDelayMs);
    }

    bool onOk = (velo.setRelayState(true) == SEM_OK);
    uint32_t tOnAckMs = millis();
    if (!onOk) {
        delay(200);
        velo.setRelayState(true);
        tOnAckMs = millis();
    }

    outActualOffToOnMs = tOnAckMs - tOffAckMs;
    velo.disconnect();
    return true;
}

static void runMicroOutageSweep() {
    memset(g_results, 0, sizeof(g_results));

    Serial.println("\n========================================================================================================================");
    Serial.println(" 🚀 DÉMARRAGE DE LA DESCENTE AUTOMATIQUE (5000 ms -> 0 ms) — VÉLO (HW3) COUPE THÉOULE (HW2)");
    Serial.println("    Astuce : vous pouvez appuyer sur [K] à tout moment pour interrompre la descente et afficher le bilan !");
    Serial.println("========================================================================================================================\n");

    // S'assurer d'abord que Vélo est bien à ON au départ
    {
        SEM6000Device veloInit(MAC_VELO_HW3);
        if (veloInit.connect(5000)) {
            if (veloInit.authenticate32((uint32_t)0x00000000) == SEM_OK) {
                veloInit.setRelayState(true);
            }
            veloInit.disconnect();
        }
        delay(2500);
    }

    int consecutiveSurvivals = 0;

    for (size_t i = 0; i < NUM_STEPS; i++) {
        if (Serial.available() > 0) {
            char c = (char)Serial.read();
            if (c == 'k' || c == 'K') {
                Serial.println("\n  🛑 Interruption manuelle [K] demandée !");
                break;
            }
        }

        StepResult& st = g_results[i];
        st.requestedDelayMs = TEST_STEPS_MS[i];

        Serial.printf("  --- [PALIER #%02u/%02u : Consigne pause OFF = %4lu ms] ---\n",
                      (unsigned)(i + 1), (unsigned)NUM_STEPS, (unsigned long)st.requestedDelayMs);

        // 1. Armer l'horloge témoin de Théoule à 05/12/2026 12:00:00
        if (!prepareTheouleSyncedAtNoon(st.loadBeforeWatts, st.voltageBeforeV)) {
            Serial.println("    ❌ Impossible de joindre THÉOULE pour la préparer ! Vérifiez qu'elle est bien branchée SUR VÉLO.");
            break;
        }
        Serial.printf("    1) THÉOULE calée à 05/12/2026 12:00:00 (Charge mesurée = %.1f W sous %u V)\n",
                      st.loadBeforeWatts, (unsigned)st.voltageBeforeV);
        delay(250);

        // 2. Exécuter l'impulsion OFF -> D_ms -> ON sur le relais de Vélo
        if (!pulseVeloRelayOffOn(st.requestedDelayMs, st.measuredOffToOnMs)) {
            Serial.println("    ❌ Échec de pilotage du relais de VÉLO !");
            break;
        }
        Serial.printf("    2) Impulsion relais VÉLO exécutée : Δt réel (ACK OFF -> ACK ON) = %lu ms\n",
                      (unsigned long)st.measuredOffToOnMs);

        // 3. Attendre 3.5 s que Théoule ait fini de rebooter (si elle a rebooté)
        delay(3500);

        // 4. Arbitrage de l'horloge de Théoule via la Sonde Timer fantôme (SANS setDateTime !)
        SEM6000Device theouleCheck(MAC_THEOULE_HW2);
        bool reconnected = false;
        for (int a = 1; a <= 4; a++) {
            if (theouleCheck.connect(5000)) {
                reconnected = true;
                break;
            }
            delay(400);
        }

        if (!reconnected || theouleCheck.authenticate32((uint32_t)0x00000000) != SEM_OK) {
            Serial.println("    ❌ Échec de reconnexion à THÉOULE après l'impulsion !");
            theouleCheck.disconnect();
            break;
        }

        SEMTelemetry telAfter;
        bool relayAfter = true;
        if (theouleCheck.captureMeasurement(telAfter) == SEM_OK) {
            relayAfter = telAfter.relayState;
        }

        judgeTheouleClockState(theouleCheck, relayAfter, st.clockLostAmnesia, st.rtcReadAfter, sizeof(st.rtcReadAfter));
        theouleCheck.disconnect();
        st.executed = true;

        Serial.printf("    3) 🎯 VERDICT THÉOULE : %-32s -> %s\n\n",
                      st.rtcReadAfter,
                      st.clockLostAmnesia ? "⚡ HORLOGE PERDUE (AMNÉSIE)" : "🛡️ HORLOGE CONSERVÉE (SURVIE !)");

        if (!st.clockLostAmnesia) {
            consecutiveSurvivals++;
            // Si la prise survit sur 3 paliers consécutifs en descendant, on a trouvé le plancher solide !
            if (consecutiveSurvivals >= 3) {
                Serial.println("  ✅ 3 survies consécutives observées : frontière basse franchie et confirmée !");
                break;
            }
        } else {
            consecutiveSurvivals = 0;
        }

        delay(400);
    }

    // Remettre Théoule proprement à l'heure à la fin du balayage
    float dummyW = 0;
    uint8_t dummyV = 0;
    prepareTheouleSyncedAtNoon(dummyW, dummyV);

    // Impression du tableau récapitulatif complet
    Serial.println("\n########################################################################################################################");
    Serial.println(" 📊 TABLEAU RÉCAPITULATIF — EXPÉRIENCE 25-5 : SEUIL DE PERTE D'HORLOGE SUR THÉOULE (HW 2.0)");
    Serial.println("########################################################################################################################");
    Serial.println(" Palier | Consigne OFF | Δt réel (ACK OFF->ON) | Charge sur Théoule | Horloge lue après coupure        | Verdict");
    Serial.println("--------+--------------+-----------------------+--------------------+----------------------------------+----------------");
    for (size_t i = 0; i < NUM_STEPS; i++) {
        if (!g_results[i].executed) continue;
        Serial.printf("  #%02u   |   %5lu ms   |       %5lu ms        |  %6.1f W (%3u V)  | %-32s | %s\n",
                      (unsigned)(i + 1),
                      (unsigned long)g_results[i].requestedDelayMs,
                      (unsigned long)g_results[i].measuredOffToOnMs,
                      g_results[i].loadBeforeWatts,
                      (unsigned)g_results[i].voltageBeforeV,
                      g_results[i].rtcReadAfter,
                      g_results[i].clockLostAmnesia ? "⚡ AMNÉSIE" : "🛡️ SURVIE");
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

    NimBLEDevice::init("ESP32S3-Exp25-5");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🟢 PRÊT — %s\n", FILE_NAME_BANNER);
    Serial.printf(" 📌 %s\n", TEST_SUITE_TITLE);
    Serial.println(" 🔌 MONTAGE REQUIS : Branchez VÉLO (HW 3.0) sur le secteur, et branchez THÉOULE (HW 2.0) SUR VÉLO !");
    Serial.println("    (Vous pouvez faire un 1er tir À VIDE sans charge sur Théoule, puis relancer un 2e tir AVEC CHARGE si désiré)");
    Serial.println("########################################################################################################################");

    waitUserStep("DÉMARRAGE EXP 25-5 (DESCENTE 5.0s -> 0.0s)",
                 "Vérifiez que THÉOULE (HW 2.0) est bien branchée EN CASCADE derrière VÉLO (HW 3.0).",
                 "Appuyez sur [BOOT] ou [Entrée] pour lancer la rampe automatique !");

    runMicroOutageSweep();

    waitUserStep("FIN DU TIR EXP 25-5",
                 "Copiez le tableau ci-dessus (ou branchez une charge sur Théoule et appuyez sur [Entrée] pour un 2e tir comparatif !).",
                 "");
}
