/**
 * @file exp_25_4_cinematique_horloge_amnesique.cpp
 * @brief Expérience 25-4 : Comment se comporte l'horloge interne (RTC) d'une prise SEM6000
 *        pendant qu'elle est en AMNÉSIE post-coupure (anneau clignotant bleu, SANS aucun setDateTime) ?
 *
 * Protocole comparatif sur THÉOULE (HW 2.0 / FW 1.24) puis VÉLO (HW 3.0 / FW 1.30) :
 *   1. Débranchement franc de 45 s (+ 2 appuis sur le bouton physique pour vider les condensateurs),
 *      puis rebranchement et vérification visuelle du clignotement bleu de l'anneau LED.
 *   2. Connexion BLE et authentification PIN 0000, SANS JAMAIS envoyer setDateTime (0x0100) !
 *   3. Lecture de l'heure interne via la Sonde Timer (cible fixe = 02/01/2000 00:00:00 -> pas de modulo 24 bits)
 *      selon la séquence temporelle suivante :
 *        - Point #1 : t =  +0.0 s (référence dès connexion)
 *        - Point #2 : t =  +5.0 s (intervalle 5 s)
 *        - Point #3 : t = +10.0 s (intervalle 5 s)
 *        - Point #4 : t = +15.0 s (intervalle 5 s)
 *        - SILENCE RADIO COMPLET DE 15 SECONDES (de t = +15.0 s à t = +30.0 s : ZÉRO commande 0x0800 envoyée,
 *          pour éliminer tout biais éventuel de reset du prédiviseur 1 Hz par la sonde elle-même !)
 *        - Point #5 : t = +30.0 s (après 15 s de silence total !)
 *        - Point #6 : t = +35.0 s (dernier contrôle à +5 s)
 *   4. Vérification que l'anneau clignote toujours bleu à la fin des 35 s (la sonde Timer ne guérit pas l'amnésie),
 *      puis remise à l'heure propre (setDateTime + sentinelle) pour éteindre le clignotement bleu.
 *
 * @requires SEM6000Device >= v0.4.0 (SEM6000_DEVICE_VERSION_HEX >= 0x000400)
 */

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <cstring>
#include <cstdio>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000400,
              "exp_25_4_cinematique_horloge_amnesique.cpp requiert SEM6000Device >= v0.4.0");

static const int   BUTTON_BOOT_PIN  = 0;
static const char* FILE_NAME_BANNER = "exp_25_4_cinematique_horloge_amnesique.cpp";
static const char* TEST_SUITE_TITLE = "EXPÉRIENCE 25-4 : CINÉMATIQUE DE L'HORLOGE EN ÉTAT AMNÉSIQUE (SONDE 5s + SILENCE 15s)";

static const char* MAC_THEOULE_HW2  = "94:a9:a8:1a:37:0c";
static const char* MAC_VELO_HW3     = "a3:00:00:00:45:25";

static const size_t NUM_PROBES = 6;
static const uint32_t PROBE_OFFSETS_MS[NUM_PROBES] = {
    0UL,      // #1 : t +  0 s
    5000UL,   // #2 : t +  5 s (+5 s)
    10000UL,  // #3 : t + 10 s (+5 s)
    15000UL,  // #4 : t + 15 s (+5 s)
    30000UL,  // #5 : t + 30 s (+15 s de SILENCE TOTAL sans aucune requête BLE !)
    35000UL   // #6 : t + 35 s (+5 s)
};

struct ProbeSample {
    bool     ok;
    uint32_t espElapsedMs;
    uint32_t rawPresetSec24;   // Cible 02/01/2000 00:00:00 -> 86400 - secSinceJan1_2000
    int32_t  plugSecSince2000; // Secondes écoulées depuis le 01/01/2000 00:00:00
    int32_t  deltaPlugSec;     // Avancement de l'horloge prise depuis l'échantillon précédent
    int32_t  deltaEspSec;      // Temps réel écoulé côté ESP32 depuis l'échantillon précédent
    char     formattedRtc[28];
};

struct PlugAmnesicClockReport {
    char        label[24];
    bool        completed;
    bool        isHw3;
    char        ledBefore[16];
    ProbeSample samples[NUM_PROBES];
    char        verdict[64];
};

static PlugAmnesicClockReport g_repTheoule;
static PlugAmnesicClockReport g_repVelo;

static char waitUserPause(const char* banner, const char* line1, const char* line2, bool askLed = false) {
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
            if (askLed) {
                Serial.println(" 👀 Tapez [B] si l'anneau CLIGNOTE BLEU | [V] s'il est VERT FIXE (ou appuyez sur [BOOT]) :");
            } else {
                Serial.println(" ⌨️  Appuyez sur le bouton BOOT (GPIO 0) ou tapez [Entrée] pour CONTINUER...");
            }
            Serial.println("------------------------------------------------------------------------------------------------------------------------");
        }

        if (digitalRead(BUTTON_BOOT_PIN) == LOW) {
            delay(50);
            if (digitalRead(BUTTON_BOOT_PIN) == LOW) {
                while (digitalRead(BUTTON_BOOT_PIN) == LOW) delay(20);
                Serial.println("\n>>> ▶️ Validation reçue (Bouton BOOT) !");
                return 'X';
            }
        }

        if (Serial.available() > 0) {
            char c = (char)Serial.read();
            while (Serial.available()) Serial.read();
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            Serial.printf("\n>>> ▶️ Validation reçue (Touche '%c') !\n", (c >= 32) ? c : '?');
            return c;
        }
        delay(30);
    }
}

/**
 * @brief Lit l'heure interne de la prise autour du 01/01/2000 SANS envoyer setDateTime !
 *        On arme furtivement une cible au 03/01/2000 à 00:00:00 (= +172 800 s après le 01/01/2000 00:00:00),
 *        ce qui laisse 48 heures de marge sans débordement 24 bits !
 */
static bool readAmnesicClockViaTimer(SEM6000Device& dev, bool relayOn, uint32_t& outRawPreset, int32_t& outSecSince2000, char* outStr, size_t maxLen) {
    outRawPreset    = 0;
    outSecSince2000 = 0;

    // Cible = 03/01/2000 à 00:00:00 -> 2 jours complets = 172 800 secondes depuis le 01/01/2000 00:00:00
    if (dev.setTimerAbs(relayOn, 0, 0, 0, 3, 1, 2000) != SEM_OK) {
        dev.stopTimer();
        snprintf(outStr, maxLen, "ERREUR setTimerAbs");
        return false;
    }

    SEMTimerStatus st;
    SEM6000Status res = dev.getTimerStatus(st);
    dev.stopTimer();

    if (res != SEM_OK) {
        snprintf(outStr, maxLen, "ERREUR getTimerStatus");
        return false;
    }

    outRawPreset = st.presetSeconds;

    // Si l'horloge est bien en janvier 2000 (entre le 01/01/2000 00:00:00 et le 02/01/2000 23:59:59) :
    // presetSeconds est compris entre 1 et 172 800 !
    if (st.presetSeconds > 0 && st.presetSeconds <= 172800UL) {
        outSecSince2000 = (int32_t)(172800UL - st.presetSeconds);
        uint32_t dayOffset = (uint32_t)outSecSince2000 / 86400UL;
        uint32_t remSec    = (uint32_t)outSecSince2000 % 86400UL;
        uint32_t hh        = remSec / 3600UL;
        uint32_t mm        = (remSec % 3600UL) / 60UL;
        uint32_t ss        = remSec % 60UL;
        snprintf(outStr, maxLen, "%02lu/01/2000 %02lu:%02lu:%02lu",
                 (unsigned long)(1UL + dayOffset), (unsigned long)hh, (unsigned long)mm, (unsigned long)ss);
        return true;
    }

    snprintf(outStr, maxLen, "HORS 2000 (dt=%lu s)", (unsigned long)st.presetSeconds);
    return true;
}

static void runAmnesicClockAuditOnPlug(const char* label, const char* macStr, PlugAmnesicClockReport& rep) {
    memset(&rep, 0, sizeof(rep));
    strncpy(rep.label, label, sizeof(rep.label) - 1);

    Serial.println("\n========================================================================================================================");
    Serial.printf(" 🔬 EXPÉRIENCE 25-4 SUR : %s — MAC = %s\n", label, macStr);
    Serial.println("========================================================================================================================");

    char instruction[190];
    snprintf(instruction, sizeof(instruction),
             "1) DÉBRANCHEZ [%s], appuyez 2 fois sur son bouton physique, et attendez ~45 SECONDES.",
             label);
    char key = waitUserPause(
        label,
        instruction,
        "2) REBRANCHEZ-la, vérifiez que son anneau CLIGNOTE BLEU, puis tapez [B] (Bleu clignotant) ou [BOOT] !",
        true);

    if (key == 'B') strncpy(rep.ledBefore, "BLEU CLIGN.", sizeof(rep.ledBefore) - 1);
    else if (key == 'V') strncpy(rep.ledBefore, "VERT FIXE", sizeof(rep.ledBefore) - 1);
    else strncpy(rep.ledBefore, "BOOT/VALIDÉ", sizeof(rep.ledBefore) - 1);

    SEM6000Device dev(macStr);
    Serial.printf("\n  [BLE] Connexion à [%s] en état amnésique (ZÉRO setDateTime !)...\n", label);
    bool connected = false;
    for (int a = 1; a <= 3; a++) {
        if (dev.connect(6000)) {
            connected = true;
            break;
        }
        delay(400);
    }
    if (!connected) {
        Serial.printf("  ❌ Impossible de se connecter à %s !\n", label);
        return;
    }

    rep.isHw3 = dev.isHardwareV3();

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

    Serial.printf("  ✅ Connecté (%s | Relais=%s) ! Lancement de la chronophotographie sur 35 secondes (SANS setDateTime)...\n\n",
                  rep.isHw3 ? "Hardware 3.0" : "Hardware 2.0", relayOn ? "ON" : "OFF");
    Serial.println("    Point | t_ESP32 réel | presetSec (vers 03/01/2000) | Horloge interne prise    | Δt_ESP32 | Δt_Prise");
    Serial.println("    ------+--------------+-----------------------------+--------------------------+----------+----------");

    uint32_t tZeroMs = millis();

    for (size_t i = 0; i < NUM_PROBES; i++) {
        if (i == 4) {
            Serial.println("    🤫    | [ de +15s à +30s : SILENCE RADIO COMPLET PENDANT 15 SECONDES — ZÉRO COMMANDE ENVOYÉE ! ]");
        }

        while ((millis() - tZeroMs) < PROBE_OFFSETS_MS[i]) {
            delay(10);
        }

        ProbeSample& s = rep.samples[i];
        s.espElapsedMs = millis() - tZeroMs;
        s.ok = readAmnesicClockViaTimer(dev, relayOn, s.rawPresetSec24, s.plugSecSince2000, s.formattedRtc, sizeof(s.formattedRtc));

        if (i == 0) {
            s.deltaEspSec  = 0;
            s.deltaPlugSec = 0;
        } else {
            s.deltaEspSec  = (int32_t)((s.espElapsedMs - rep.samples[i - 1].espElapsedMs + 500UL) / 1000UL);
            s.deltaPlugSec = s.plugSecSince2000 - rep.samples[i - 1].plugSecSince2000;
        }

        Serial.printf("     #%u   |   +%2lu.%03lu s  |   0x%06lX (%6lu s)       | %-24s |   +%2ld s  |  %+3ld s\n",
                      (unsigned)(i + 1),
                      (unsigned long)(s.espElapsedMs / 1000UL),
                      (unsigned long)(s.espElapsedMs % 1000UL),
                      (unsigned long)s.rawPresetSec24,
                      (unsigned long)s.rawPresetSec24,
                      s.formattedRtc,
                      (long)s.deltaEspSec,
                      (long)s.deltaPlugSec);
    }

    // Calcul automatique du verdict sur les 35 s totales (dont les 15 s de silence entre #4 et #5)
    int32_t totalAdvance35s   = rep.samples[5].plugSecSince2000 - rep.samples[0].plugSecSince2000;
    int32_t silenceAdvance15s = rep.samples[4].plugSecSince2000 - rep.samples[3].plugSecSince2000;

    if (totalAdvance35s == 0 && silenceAdvance15s == 0 && rep.samples[0].plugSecSince2000 == 0) {
        snprintf(rep.verdict, sizeof(rep.verdict), "FIGÉE À 01/01/2000 00:00:00 (+0s en 35s !)");
    } else if (silenceAdvance15s >= 13 && silenceAdvance15s <= 17) {
        snprintf(rep.verdict, sizeof(rep.verdict), "TOURNE DÈS 01/01/2000 (+%lds/35s, +%lds/15s silence)",
                 (long)totalAdvance35s, (long)silenceAdvance15s);
    } else {
        snprintf(rep.verdict, sizeof(rep.verdict), "ATYPIQUE : +%lds sur 35s (+%lds sur 15s silence)",
                 (long)totalAdvance35s, (long)silenceAdvance15s);
    }

    Serial.printf("\n  🎯 VERDICT [%s] : %s\n", label, rep.verdict);

    // Remise à l'heure propre à la fin pour éteindre le clignotement bleu
    Serial.println("  [GUÉRISON FINALE] Envoi setDateTime(03/12/2026 19:00:00) + sentinelle Timer -> extinction du clignotement bleu...");
    dev.setDateTime(0, 0, 19, 3, 12, 2026);
    dev.setTimerAbs(relayOn, 15, 0, 19, 3, 12, 2026);
    dev.stopTimer();
    dev.disconnect();
    rep.completed = true;
}

static void printFinalReport() {
    Serial.println("\n########################################################################################################################");
    Serial.println(" 📊 BILAN COMPARATIF — EXPÉRIENCE 25-4 : COMPORTEMENT DE L'HORLOGE EN AMNÉSIE (THÉOULE HW 2.0 vs VÉLO HW 3.0)");
    Serial.println("########################################################################################################################");
    Serial.println(" Échantillon                     | THÉOULE (HW 2.0 / FW 1.24)                 | VÉLO (HW 3.0 / FW 1.30)");
    Serial.println("---------------------------------+--------------------------------------------+--------------------------------------------");

    const char* rowNames[NUM_PROBES] = {
        "#1 : t +  0 s (Connexion)",
        "#2 : t +  5 s (+5s)",
        "#3 : t + 10 s (+5s)",
        "#4 : t + 15 s (+5s)",
        "#5 : t + 30 s (après 15s SILENCE)",
        "#6 : t + 35 s (+5s)"
    };

    for (size_t i = 0; i < NUM_PROBES; i++) {
        char cT[44], cV[44];
        snprintf(cT, sizeof(cT), "%s (Δ=%+lds)", g_repTheoule.samples[i].formattedRtc, (long)g_repTheoule.samples[i].deltaPlugSec);
        snprintf(cV, sizeof(cV), "%s (Δ=%+lds)", g_repVelo.samples[i].formattedRtc,    (long)g_repVelo.samples[i].deltaPlugSec);
        Serial.printf(" %-31s | %-42s | %-42s\n", rowNames[i], cT, cV);
    }

    Serial.println("---------------------------------+--------------------------------------------+--------------------------------------------");
    Serial.printf(" VERDICT HORLOGE EN AMNÉSIE      | %-42s | %-42s\n", g_repTheoule.verdict, g_repVelo.verdict);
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

    NimBLEDevice::init("ESP32S3-Exp25-4");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🟢 PRÊT — %s\n", FILE_NAME_BANNER);
    Serial.printf(" 📌 %s\n", TEST_SUITE_TITLE);
    Serial.println(" 🎯 Objectif : Observer toutes les 5 s (+ une fenêtre de 15 s de silence total) si l'horloge d'une prise");
    Serial.println("    qui clignote bleu TOURNE à partir du 01/01/2000 ou reste FIGÉE à 00:00:00 en attendant setDateTime !");
    Serial.println("########################################################################################################################");

    waitUserPause("DÉMARRAGE EXP 25-4",
                  "Nous allons tester THÉOULE (HW 2.0) en premier, puis VÉLO (HW 3.0) en second.",
                  "Appuyez sur [BOOT] ou [Entrée] pour afficher la consigne de THÉOULE.",
                  false);

    runAmnesicClockAuditOnPlug("THEOULE (HW 2.0)", MAC_THEOULE_HW2, g_repTheoule);

    waitUserPause("TRANSITION VERS VÉLO (HW 3.0)",
                  "THÉOULE (HW 2.0) est terminée ! Passons maintenant à VÉLO (HW 3.0).",
                  "Appuyez sur [BOOT] ou [Entrée] pour afficher la consigne de VÉLO.",
                  false);

    runAmnesicClockAuditOnPlug("VELO (HW 3.0)", MAC_VELO_HW3, g_repVelo);

    printFinalReport();

    waitUserPause("FIN DE L'EXPÉRIENCE 25-4",
                  "Copiez le tableau comparatif ci-dessus pour analyse.",
                  "Appuyez sur [Entrée] uniquement si vous souhaitez recommencer.",
                  false);
}
