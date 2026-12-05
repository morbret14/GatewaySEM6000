/**
 * @file exp_25_2_timer_sur_prise_amnesique.cpp
 * @brief Expérience 25-2 : Que répondent une prise HW 2.0 (THÉOULE) et une prise HW 3.0 (VÉLO)
 *        lorsqu'elles sont en VRAIE AMNÉSIE D'HORLOGE post-coupure (anneau clignotant bleu / RTC perdue)
 *        et que l'on :
 *          1) Lit leurs registres passifs SANS envoyer setDateTime (0xFFF2, 0x0400, 0x0900, 0x0A00, 0x0B00, 0x0C00)
 *          2) Tente de créer un Timer (setTimerAbs 0x0800) vers 03/12/2026 12:00:15 ALORS QU'ELLES SONT ENCORE AMNÉSIQUES !
 *             -> La commande 0x0800 est-elle rejetée (Status != 0x00) ou acceptée ?
 *             -> Si acceptée, quelle valeur exacte [B11..B13] (presetSeconds 24 bits) renvoie 0x0900 ?
 *             -> Quelle est donc la date/heure exacte de boot à froid de la RTC amnésique (2000 ? 2019 ? 2020 ?) ?
 *          3) Exécute ensuite la guérison complète en 1 seul passage :
 *             setDateTime(03/12/2026 12:00:00) + sonde Timer (setTimerAbs + getTimerStatus + stopTimer)
 *             puis relit 0xFFF2, 0x0900 et les historiques pour vérifier le démasquage immédiat ET
 *             la mise en place de la sentinelle RAM sur HW 3.0 en un seul cycle !
 *
 * Note protocole physique :
 *   Dans exp_25_1, un débranchement de 10 s à vide sur THÉOULE (HW 2.0) a donné 0xFFF2 Word0 = 0x41A0 (16800 mA)
 *   au lieu de 0xFFFF. Ici, on effectue une coupure franche d'au moins 45 secondes (avec appui sur le bouton
 *   de la prise une fois débranchée pour vider les condensateurs internes) et on note visuellement l'état
 *   de l'anneau LED avant la connexion BLE !
 *
 * @requires SEM6000Device >= v0.4.0 (SEM6000_DEVICE_VERSION_HEX >= 0x000400)
 */

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <cstring>
#include <cstdio>
#include <ctime>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000400,
              "exp_25_2_timer_sur_prise_amnesique.cpp requiert SEM6000Device >= v0.4.0");

static const int   BUTTON_BOOT_PIN  = 0;
static const char* FILE_NAME_BANNER = "exp_25_2_timer_sur_prise_amnesique.cpp";
static const char* TEST_SUITE_TITLE = "EXPÉRIENCE 25-2 : CRÉATION DE TIMER & LECTURE FFF2/0900 SUR PRISE AMNÉSIQUE (HW2 & HW3)";

static const char* MAC_THEOULE_HW2  = "94:a9:a8:1a:37:0c";
static const char* MAC_VELO_HW3     = "a3:00:00:00:45:25";

static const NimBLEUUID UUID_SVC_FFF0("0000fff0-0000-1000-8000-00805f9b34fb");
static const NimBLEUUID UUID_CHR_REQ("0000fff3-0000-1000-8000-00805f9b34fb");
static const NimBLEUUID UUID_CHR_RES("0000fff4-0000-1000-8000-00805f9b34fb");
static const NimBLEUUID UUID_CHR_FFF2("0000fff2-0000-1000-8000-00805f9b34fb");

struct AmnesiaTestResult {
    char     label[24];
    bool     completed;
    bool     isHw3;
    char     ledObservation[16];

    // Phase 0 : Avant coupure (référence saine, mise à l'heure préalable)
    bool     preHasFFF2;
    uint16_t preFFF2Word0;
    uint16_t preFFF2Word1;
    uint32_t preSum24hWh;
    uint32_t preSum30dWh;
    uint32_t preSum12mWh;

    // Phase 1 : État passif en amnésie (SANS setDateTime !)
    bool     amnHasFFF2;
    uint8_t  amnFFF2BeforeAuth[4];
    uint8_t  amnFFF2AfterAuth[4];
    bool     amnRelayOn;
    uint8_t  amnVoltageV;
    uint32_t amnTotal0400Wh;
    uint8_t  amnRaw0900[24];
    size_t   amnLen0900;
    uint32_t amnSum24hWh;
    uint32_t amnSum30dWh;
    uint32_t amnSum12mWh;

    // Phase 2 : Tentative setTimerAbs (0x0800) vers 03/12/2026 12:00:15 sur prise ENCORE AMNÉSIQUE !
    bool     timerAckReceived;
    uint8_t  timerAckRaw[16];
    size_t   timerAckLen;
    uint8_t  timerAckStatus;
    uint8_t  amnArmed0900[24];
    size_t   amnArmedLen0900;
    uint8_t  amnArmedAction;
    uint32_t amnArmedPresetSec24;

    // Sondage exact de l'année de la RTC amnésique (en armant des cibles proches 2000 / 2019 / 2020 / 2025 / 2026)
    char     deducedAmnesicDate[40];

    // Phase 3 : Après guérison en 1 passe (setDateTime + setTimerAbs + getTimerStatus + stopTimer)
    uint8_t  healedFFF2[4];
    uint32_t healedPresetSec24; // Doit valoir 15 s pile !
    uint8_t  healedAfterStop0900[24];
    size_t   healedAfterStopLen0900;
    uint32_t healedSum24hWh;
    uint32_t healedSum30dWh;
    uint32_t healedSum12mWh;
};

static AmnesiaTestResult g_resTheoule;
static AmnesiaTestResult g_resVelo;

// --- Réception brute multi-fragments ---
static uint8_t           g_rxBuf[160];
static size_t            g_rxLen          = 0;
static volatile bool     g_rxComplete     = false;
static volatile uint16_t g_expectedOpcode = 0;

static uint8_t calcCS(const uint8_t* buf, size_t startIdx, size_t count) {
    uint32_t s = 1;
    for (size_t i = startIdx; i < startIdx + count; i++) s += buf[i];
    return (uint8_t)(s & 0xFF);
}

static void formatHex(const uint8_t* data, size_t len, char* outStr, size_t outMax) {
    size_t pos = 0;
    for (size_t i = 0; i < len && (pos + 4) < outMax; i++) {
        pos += (size_t)snprintf(outStr + pos, outMax - pos, "%02X%s",
                                (unsigned)data[i], (i + 1 < len) ? " " : "");
    }
    if (pos == 0 && outMax > 0) outStr[0] = '\0';
}

static void notifyCB(NimBLERemoteCharacteristic* pChar, uint8_t* pData, size_t length, bool isNotify) {
    (void)pChar;
    (void)isNotify;
    if (length == 0 || g_rxComplete || g_expectedOpcode == 0) return;

    if (g_rxLen == 0) {
        if (pData[0] != 0x0F || length < 4) return;
        uint16_t op = ((uint16_t)pData[2] << 8) | pData[3];
        if (op != g_expectedOpcode) return;
    }

    if (g_rxLen + length <= sizeof(g_rxBuf)) {
        memcpy(g_rxBuf + g_rxLen, pData, length);
        g_rxLen += length;
    }

    if (g_rxLen < 5) return;

    uint16_t cmd = ((uint16_t)g_rxBuf[2] << 8) | g_rxBuf[3];
    if (cmd == 0x0400) {
        if (g_rxLen >= 19) {
            g_rxLen          = 19;
            g_expectedOpcode = 0;
            g_rxComplete     = true;
        }
        return;
    }

    size_t expectedLen = (size_t)g_rxBuf[1] + 4;
    if (expectedLen >= 5 && expectedLen <= sizeof(g_rxBuf) && g_rxLen >= expectedLen) {
        if (g_rxBuf[expectedLen - 2] == 0xFF && g_rxBuf[expectedLen - 1] == 0xFF) {
            g_expectedOpcode = 0;
            g_rxComplete     = true;
        }
    }
}

static bool sendRaw(NimBLERemoteCharacteristic* pReq,
                    const uint8_t* tx, size_t txLen,
                    uint16_t expectedOp,
                    uint8_t* outRx, size_t& outRxLen,
                    uint32_t timeoutMs = 2500) {
    g_rxLen          = 0;
    g_rxComplete     = false;
    g_expectedOpcode = expectedOp;

    if (!pReq->writeValue(tx, txLen, false)) {
        g_expectedOpcode = 0;
        return false;
    }

    uint32_t t0 = millis();
    while (!g_rxComplete && (millis() - t0 < timeoutMs)) {
        delay(5);
    }
    if (!g_rxComplete) {
        g_expectedOpcode = 0;
        return false;
    }
    memcpy(outRx, g_rxBuf, g_rxLen);
    outRxLen = g_rxLen;
    return true;
}

static bool doAuth(NimBLERemoteCharacteristic* pReq) {
    uint8_t tx[16] = { 0x0F, 0x0C, 0x17, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0xFF, 0xFF };
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRaw(pReq, tx, sizeof(tx), 0x1700, rx, rxLen)) return false;
    return (rxLen >= 8 && rx[4] == 0x00);
}

static bool doSetDateTime(NimBLERemoteCharacteristic* pReq,
                          uint8_t sec, uint8_t min, uint8_t hour,
                          uint8_t day, uint8_t month, uint16_t year) {
    uint8_t tx[16] = {
        0x0F, 0x0C, 0x01, 0x00,
        sec, min, hour, day, month,
        (uint8_t)((year >> 8) & 0xFF), (uint8_t)(year & 0xFF),
        0x00, 0x00,
        0x00, 0xFF, 0xFF
    };
    tx[13] = calcCS(tx, 2, 11);
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRaw(pReq, tx, sizeof(tx), 0x0100, rx, rxLen)) return false;
    return (rxLen >= 7 && rx[4] == 0x00);
}

static bool doSetTimerRaw(NimBLERemoteCharacteristic* pReq,
                          bool turnOn,
                          uint8_t sec, uint8_t min, uint8_t hour,
                          uint8_t day, uint8_t month, uint16_t year,
                          uint8_t* outAck, size_t& outAckLen) {
    uint8_t tx[16] = {
        0x0F, 0x0C, 0x08, 0x00,
        (uint8_t)(turnOn ? 0x01 : 0x02),
        sec, min, hour, day, month, (uint8_t)(year % 100),
        0x00, 0x00,
        0x00, 0xFF, 0xFF
    };
    tx[13] = calcCS(tx, 2, 11);
    return sendRaw(pReq, tx, sizeof(tx), 0x0800, outAck, outAckLen);
}

static bool doStopTimer(NimBLERemoteCharacteristic* pReq) {
    uint8_t tx[16] = {
        0x0F, 0x0C, 0x08, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x09, 0xFF, 0xFF
    };
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRaw(pReq, tx, sizeof(tx), 0x0800, rx, rxLen)) return false;
    return (rxLen >= 7 && rx[4] == 0x00);
}

static bool doGet0900(NimBLERemoteCharacteristic* pReq, uint8_t* outRx, size_t& outLen) {
    uint8_t tx[9] = { 0x0F, 0x05, 0x09, 0x00, 0x00, 0x00, 0x0A, 0xFF, 0xFF };
    return sendRaw(pReq, tx, sizeof(tx), 0x0900, outRx, outLen) && outLen >= 18;
}

static void printHexBlockIndented(const char* prefix, const uint8_t* data, size_t len, size_t bytesPerLine = 28) {
    for (size_t offset = 0; offset < len; offset += bytesPerLine) {
        Serial.printf("%s[%03u..%03u] : ",
                      prefix,
                      (unsigned)offset,
                      (unsigned)((offset + bytesPerLine - 1 < len) ? (offset + bytesPerLine - 1) : (len - 1)));
        for (size_t i = offset; i < len && i < offset + bytesPerLine; i++) {
            Serial.printf("%02X%s", (unsigned)data[i], (i + 1 < len && i + 1 < offset + bytesPerLine) ? " " : "");
        }
        Serial.println();
    }
}

static void readAndDumpAllHistoriesFull(NimBLERemoteCharacteristic* pReq,
                                        const char* phaseBanner,
                                        uint32_t& sum24h, uint32_t& sum30d, uint32_t& sum12m) {
    sum24h = 0;
    sum30d = 0;
    sum12m = 0;

    uint8_t rx[160];
    size_t len = 0;

    Serial.printf("\n    ==================== DUMP INTÉGRAL DES TRAMES D'HISTORIQUES (%s) ====================\n", phaseBanner);

    // 1. 0x0A00 — Historique Horaire 24h (55 octets : 0F 33 0A 00 + 24 x uint16 BE + CS + FF FF)
    uint8_t txA[9] = { 0x0F, 0x05, 0x0A, 0x00, 0x00, 0x00, 0x0B, 0xFF, 0xFF };
    if (sendRaw(pReq, txA, sizeof(txA), 0x0A00, rx, len) && len >= 55) {
        bool allPayloadZero = true;
        for (size_t b = 4; b < 52; b++) {
            if (rx[b] != 0x00) allPayloadZero = false;
        }
        for (int i = 0; i < 24; i++) {
            uint16_t wh = ((uint16_t)rx[4 + i * 2] << 8) | rx[5 + i * 2];
            sum24h += wh;
        }
        Serial.printf("    🕒 [0x0A00 — 24 HEURES] (%u octets reçus | Cumul = %lu Wh | Payload 48o tout à 0x00 : %s)\n",
                      (unsigned)len, (unsigned long)sum24h, allPayloadZero ? "OUI (100% ZÉRO)" : "NON");
        printHexBlockIndented("       HEX ", rx, len, 28);
        Serial.print("       Slots [00..23] (Wh) :");
        for (int i = 0; i < 24; i++) {
            uint16_t wh = ((uint16_t)rx[4 + i * 2] << 8) | rx[5 + i * 2];
            Serial.printf(" [%02d]=%u", i, (unsigned)wh);
        }
        Serial.println();
    } else {
        Serial.println("    ❌ [0x0A00 — 24 HEURES] Échec de lecture !");
    }

    // 2. 0x0B00 — Historique Journalier 30 jours (127 octets : 0F 7B 0B 00 + 30 x [24b Wh + 8b ratio] + CS + FF FF)
    uint8_t txB[9] = { 0x0F, 0x05, 0x0B, 0x00, 0x00, 0x00, 0x0C, 0xFF, 0xFF };
    if (sendRaw(pReq, txB, sizeof(txB), 0x0B00, rx, len) && len >= 127) {
        bool allPayloadZero = true;
        for (size_t b = 4; b < 124; b++) {
            if (rx[b] != 0x00) allPayloadZero = false;
        }
        for (int i = 0; i < 30; i++) {
            size_t base = 4 + (size_t)i * 4;
            uint32_t wh = ((uint32_t)rx[base] << 16) | ((uint32_t)rx[base + 1] << 8) | rx[base + 2];
            sum30d += wh;
        }
        Serial.printf("    📅 [0x0B00 — 30 JOURS]  (%u octets reçus | Cumul = %lu Wh | Payload 120o tout à 0x00 : %s)\n",
                      (unsigned)len, (unsigned long)sum30d, allPayloadZero ? "OUI (100% ZÉRO)" : "NON");
        printHexBlockIndented("       HEX ", rx, len, 32);
        Serial.print("       Slots [00..14] (Wh/HC%) :");
        for (int i = 0; i < 15; i++) {
            size_t base = 4 + (size_t)i * 4;
            uint32_t wh = ((uint32_t)rx[base] << 16) | ((uint32_t)rx[base + 1] << 8) | rx[base + 2];
            uint8_t hc  = rx[base + 3];
            Serial.printf(" [%02d]=%lu(%u%%)", i, (unsigned long)wh, (unsigned)hc);
        }
        Serial.println();
        Serial.print("       Slots [15..29] (Wh/HC%) :");
        for (int i = 15; i < 30; i++) {
            size_t base = 4 + (size_t)i * 4;
            uint32_t wh = ((uint32_t)rx[base] << 16) | ((uint32_t)rx[base + 1] << 8) | rx[base + 2];
            uint8_t hc  = rx[base + 3];
            Serial.printf(" [%02d]=%lu(%u%%)", i, (unsigned long)wh, (unsigned)hc);
        }
        Serial.println();
    } else {
        Serial.println("    ❌ [0x0B00 — 30 JOURS] Échec de lecture !");
    }

    // 3. 0x0C00 — Historique Mensuel 12 mois (55 octets : 0F 33 0C 00 + 12 x [24b Wh + 8b ratio] + CS + FF FF)
    uint8_t txC[9] = { 0x0F, 0x05, 0x0C, 0x00, 0x00, 0x00, 0x0D, 0xFF, 0xFF };
    if (sendRaw(pReq, txC, sizeof(txC), 0x0C00, rx, len) && len >= 55) {
        bool allPayloadZero = true;
        for (size_t b = 4; b < 52; b++) {
            if (rx[b] != 0x00) allPayloadZero = false;
        }
        for (int i = 0; i < 12; i++) {
            size_t base = 4 + (size_t)i * 4;
            uint32_t wh = ((uint32_t)rx[base] << 16) | ((uint32_t)rx[base + 1] << 8) | rx[base + 2];
            sum12m += wh;
        }
        Serial.printf("    📆 [0x0C00 — 12 MOIS]   (%u octets reçus | Cumul = %lu Wh | Payload 48o tout à 0x00 : %s)\n",
                      (unsigned)len, (unsigned long)sum12m, allPayloadZero ? "OUI (100% ZÉRO)" : "NON");
        printHexBlockIndented("       HEX ", rx, len, 28);
        Serial.print("       Slots [00..11] (Wh/HC%) :");
        for (int i = 0; i < 12; i++) {
            size_t base = 4 + (size_t)i * 4;
            uint32_t wh = ((uint32_t)rx[base] << 16) | ((uint32_t)rx[base + 1] << 8) | rx[base + 2];
            uint8_t hc  = rx[base + 3];
            Serial.printf(" [%02d]=%lu(%u%%)", i, (unsigned long)wh, (unsigned)hc);
        }
        Serial.println();
    } else {
        Serial.println("    ❌ [0x0C00 — 12 MOIS] Échec de lecture !");
    }
    Serial.println("    ======================================================================================================\n");
}

// Déduit la date/heure exacte de la RTC amnésique sans la modifier, en testant des cibles < 194 jours (non soumises au modulo 2^24) !
static void probeExactAmnesicRtcDate(NimBLERemoteCharacteristic* pReq, bool currentRelayOn, char* outDateBuf, size_t maxLen) {
    // Candidats classiques d'époque de boot RTC : 2000, 2019, 2020, 2025, 2026 (on vise le 02 janvier à 00:00:00 de chaque année candidate :
    // si la RTC est le 01/01/YYYY 00:xx:xx, l'écart sera compris entre ~80 000 s et 86 400 s, sans aucun débordement 24 bits !)
    const uint16_t candidateYears[] = { 2000, 2019, 2020, 2021, 2024, 2025, 2026 };

    for (size_t i = 0; i < sizeof(candidateYears) / sizeof(candidateYears[0]); i++) {
        uint16_t y = candidateYears[i];
        uint8_t ack[16];
        size_t ackLen = 0;
        // Cible = 02/01/y à 00:00:00 (soit +86400 s après le 01/01/y 00:00:00)
        if (doSetTimerRaw(pReq, currentRelayOn, 0, 0, 0, 2, 1, y, ack, ackLen) && ackLen >= 7 && ack[4] == 0x00) {
            uint8_t rx09[24];
            size_t len09 = 0;
            if (doGet0900(pReq, rx09, len09)) {
                uint32_t dt = ((uint32_t)rx09[11] << 16) | ((uint32_t)rx09[12] << 8) | rx09[13];
                doStopTimer(pReq);
                // Si la RTC est le 01/01/y entre 00:00:00 et 23:59:59, dt est compris entre 1 et 86400 secondes !
                if (dt > 0 && dt <= 86400UL) {
                    uint32_t elapsedSinceJan1 = 86400UL - dt;
                    uint32_t hh = elapsedSinceJan1 / 3600UL;
                    uint32_t mm = (elapsedSinceJan1 % 3600UL) / 60UL;
                    uint32_t ss = elapsedSinceJan1 % 60UL;
                    snprintf(outDateBuf, maxLen, "01/01/%04u %02lu:%02lu:%02lu (dt=%lus)",
                             (unsigned)y, (unsigned long)hh, (unsigned long)mm, (unsigned long)ss, (unsigned long)dt);
                    return;
                }
            } else {
                doStopTimer(pReq);
            }
        }
    }

    // Si aucun 1er janvier n'a matché (ex: la RTC n'avait PAS perdu son horloge et était restée au 03/12/2026 !)
    uint8_t ack[16];
    size_t ackLen = 0;
    if (doSetTimerRaw(pReq, currentRelayOn, 0, 0, 0, 4, 12, 2026, ack, ackLen) && ackLen >= 7 && ack[4] == 0x00) {
        uint8_t rx09[24];
        size_t len09 = 0;
        if (doGet0900(pReq, rx09, len09)) {
            uint32_t dt = ((uint32_t)rx09[11] << 16) | ((uint32_t)rx09[12] << 8) | rx09[13];
            doStopTimer(pReq);
            if (dt > 0 && dt <= 86400UL) {
                uint32_t secOfDay = 86400UL - dt;
                snprintf(outDateBuf, maxLen, "03/12/2026 %02lu:%02lu:%02lu (NON AMNÉSIQUE !)",
                         (unsigned long)(secOfDay / 3600UL),
                         (unsigned long)((secOfDay % 3600UL) / 60UL),
                         (unsigned long)(secOfDay % 60UL));
                return;
            }
        } else {
            doStopTimer(pReq);
        }
    }

    snprintf(outDateBuf, maxLen, "Époque hors 01/01/{2000,19,20,25,26}");
}

static char waitUserPauseOrLedChoice(const char* banner, const char* line1, const char* line2, bool askLedColor = false) {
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
            if (askLedColor) {
                Serial.println(" 👀 OBSERVATION VISUELLE DE L'ANNEAU LED APRÈS REBRANCHEMENT :");
                Serial.println("    Tapez [B] si l'anneau CLIGNOTE BLEU | [V] s'il est VERT FIXE | [E] s'il est ÉTEINT (ou bouton [BOOT])");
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

static void runAmnesiaAuditOnPlug(const char* label, const char* macStr, AmnesiaTestResult& res) {
    memset(&res, 0, sizeof(res));
    strncpy(res.label, label, sizeof(res.label) - 1);

    Serial.println("\n========================================================================================================================");
    Serial.printf(" 🔬 EXPÉRIENCE 25-2 SUR : %s — MAC = %s\n", label, macStr);
    Serial.println("========================================================================================================================");

    // -------------------------------------------------------------------------
    // PHASE 0 : Mise en état sain connu AVANT la coupure (03/12/2026 11:30:00)
    // -------------------------------------------------------------------------
    Serial.printf("\n  [PHASE 0] Connexion préalable à %s pour garantir une horloge synchronisée AVANT la coupure...\n", label);
    NimBLEDevice::setMTU(160);
    NimBLEClient* pClient0 = NimBLEDevice::createClient();
    pClient0->setConnectTimeout(6000);
    NimBLEAddress addr(macStr, BLE_ADDR_PUBLIC);

    if (pClient0->connect(addr)) {
        NimBLERemoteService* pSvc0 = pClient0->getService(UUID_SVC_FFF0);
        if (pSvc0) {
            NimBLERemoteCharacteristic* pReq0  = pSvc0->getCharacteristic(UUID_CHR_REQ);
            NimBLERemoteCharacteristic* pRes0  = pSvc0->getCharacteristic(UUID_CHR_RES);
            NimBLERemoteCharacteristic* pFFF20 = pSvc0->getCharacteristic(UUID_CHR_FFF2);
            res.isHw3 = (pFFF20 == nullptr);

            if (pReq0 && pRes0 && pRes0->subscribe(true, notifyCB) && doAuth(pReq0)) {
                doSetDateTime(pReq0, 0, 30, 11, 3, 12, 2026);
                // Sur HW 3.0, on arme/stoppe le timer pour placer la sentinelle témoin 03/12/26 en RAM !
                uint8_t ackTmp[16];
                size_t ackTmpLen = 0;
                doSetTimerRaw(pReq0, true, 15, 30, 11, 3, 12, 2026, ackTmp, ackTmpLen);
                doStopTimer(pReq0);

                if (pFFF20) {
                    NimBLEAttValue v = pFFF20->readValue();
                    if (v.size() >= 4) {
                        res.preHasFFF2   = true;
                        res.preFFF2Word0 = ((uint16_t)v.data()[0] << 8) | v.data()[1];
                        res.preFFF2Word1 = ((uint16_t)v.data()[2] << 8) | v.data()[3];
                    }
                }
                readAndDumpAllHistoriesFull(pReq0, "PHASE 0 — AVANT COUPURE (RÉFÉRENCE SAINE)",
                                            res.preSum24hWh, res.preSum30dWh, res.preSum12mWh);
                Serial.printf("  ✅ État sain AVANT coupure : Horloge=03/12/2026 11:30:00 | Cumuls Flash : 24h=%lu Wh | 30j=%lu Wh | 12m=%lu Wh",
                              (unsigned long)res.preSum24hWh, (unsigned long)res.preSum30dWh, (unsigned long)res.preSum12mWh);
                if (res.preHasFFF2) {
                    Serial.printf(" | FFF2 Word0=0x%04X (%u mA)", (unsigned)res.preFFF2Word0, (unsigned)res.preFFF2Word0);
                }
                Serial.println();
            }
        }
        pClient0->disconnect();
    } else {
        Serial.printf("  ⚠️ Connexion préalable impossible sur %s (vérifiez qu'elle est branchée).\n", label);
    }
    NimBLEDevice::deleteClient(pClient0);

    // -------------------------------------------------------------------------
    // PAUSE DE DÉBRANCHEMENT LONG (45 SECONDES + VIDAGE CONDENSATEURS)
    // -------------------------------------------------------------------------
    char l1[180];
    snprintf(l1, sizeof(l1),
             "1) DÉBRANCHEZ [%s] de la multiprise, appuyez 2 fois sur son bouton physique (pour vider ses condensateurs), et attendez ~45 SECONDES !",
             label);
    char key = waitUserPauseOrLedChoice(
        label,
        l1,
        "2) REBRANCHEZ-la, regardez la couleur/clignotement de son anneau LED, puis tapez [B] (Bleu clignotant), [V] (Vert fixe) ou [BOOT] !",
        true);

    if (key == 'B') strncpy(res.ledObservation, "BLEU CLIGN.", sizeof(res.ledObservation) - 1);
    else if (key == 'V') strncpy(res.ledObservation, "VERT FIXE", sizeof(res.ledObservation) - 1);
    else if (key == 'E') strncpy(res.ledObservation, "ETEINT", sizeof(res.ledObservation) - 1);
    else strncpy(res.ledObservation, "NON PRECISE", sizeof(res.ledObservation) - 1);

    // -------------------------------------------------------------------------
    // CONNEXION EN ÉTAT AMNÉSIQUE (ZÉRO setDateTime !)
    // -------------------------------------------------------------------------
    NimBLEClient* pClient = NimBLEDevice::createClient();
    pClient->setConnectTimeout(6000);

    Serial.printf("\n  [BLE] Connexion à [%s] en état post-coupure (SANS envoyer setDateTime !)...\n", label);
    bool connected = false;
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (pClient->connect(addr)) {
            connected = true;
            break;
        }
        delay(400);
    }
    if (!connected) {
        Serial.printf("  ❌ Échec de connexion BLE à %s !\n", label);
        NimBLEDevice::deleteClient(pClient);
        return;
    }

    NimBLERemoteService* pSvc = pClient->getService(UUID_SVC_FFF0);
    NimBLERemoteCharacteristic* pReq  = pSvc ? pSvc->getCharacteristic(UUID_CHR_REQ)  : nullptr;
    NimBLERemoteCharacteristic* pRes  = pSvc ? pSvc->getCharacteristic(UUID_CHR_RES)  : nullptr;
    NimBLERemoteCharacteristic* pFFF2 = pSvc ? pSvc->getCharacteristic(UUID_CHR_FFF2) : nullptr;
    res.isHw3 = (pFFF2 == nullptr);

    // -------------------------------------------------------------------------
    // PHASE 1A : Lecture 0xFFF2 AVANT MÊME L'AUTHENTIFICATION PIN !
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [PHASE 1 : INSPECTION PASSIVE DE LA PRISE AMNÉSIQUE (ZÉRO setDateTime)] ---");
    if (pFFF2 != nullptr) {
        NimBLEAttValue v = pFFF2->readValue();
        if (v.size() >= 4) {
            res.amnHasFFF2 = true;
            memcpy(res.amnFFF2BeforeAuth, v.data(), 4);
            uint16_t w0 = ((uint16_t)v.data()[0] << 8) | v.data()[1];
            uint16_t w1 = ((uint16_t)v.data()[2] << 8) | v.data()[3];
            Serial.printf("    🔎 0xFFF2 (AVANT Auth PIN) : %02X %02X %02X %02X -> Word0 = 0x%04X (%u) %s | Word1 = %u mA\n",
                          (unsigned)v.data()[0], (unsigned)v.data()[1], (unsigned)v.data()[2], (unsigned)v.data()[3],
                          (unsigned)w0, (unsigned)w0,
                          (w0 == 0xFFFF) ? "⚡ [SENTINELLE 0xFFFF PRÉSENTE !]" : "⚠️ [PAS 0xFFFF !]",
                          (unsigned)w1);
        }
    }

    if (!pReq || !pRes || !pRes->subscribe(true, notifyCB) || !doAuth(pReq)) {
        Serial.println("    ❌ Échec souscription / authentification PIN !");
        pClient->disconnect();
        NimBLEDevice::deleteClient(pClient);
        return;
    }

    if (pFFF2 != nullptr) {
        NimBLEAttValue v = pFFF2->readValue();
        if (v.size() >= 4) {
            memcpy(res.amnFFF2AfterAuth, v.data(), 4);
            uint16_t w0 = ((uint16_t)v.data()[0] << 8) | v.data()[1];
            Serial.printf("    🔎 0xFFF2 (APRÈS Auth PIN) : %02X %02X %02X %02X -> Word0 = 0x%04X (%u)\n",
                          (unsigned)v.data()[0], (unsigned)v.data()[1], (unsigned)v.data()[2], (unsigned)v.data()[3],
                          (unsigned)w0, (unsigned)w0);
        }
    }

    // Télémétrie 0x0400
    uint8_t tx04[9] = { 0x0F, 0x05, 0x04, 0x00, 0x00, 0x00, 0x05, 0xFF, 0xFF };
    uint8_t rx04[32];
    size_t len04 = 0;
    if (sendRaw(pReq, tx04, sizeof(tx04), 0x0400, rx04, len04)) {
        res.amnRelayOn     = (rx04[4] == 0x01);
        res.amnVoltageV    = rx04[8];
        res.amnTotal0400Wh = ((uint32_t)rx04[14] << 24) | ((uint32_t)rx04[15] << 16) |
                             ((uint32_t)rx04[16] << 8)  | (uint32_t)rx04[17];
        Serial.printf("    🔎 0x0400 (Télémétrie)     : Relais=%s | U=%u V | totalKwhWh=%lu Wh\n",
                      res.amnRelayOn ? "ON" : "OFF", (unsigned)res.amnVoltageV, (unsigned long)res.amnTotal0400Wh);
    }

    // 0x0900 passif
    if (doGet0900(pReq, res.amnRaw0900, res.amnLen0900)) {
        char hx[80];
        formatHex(res.amnRaw0900, res.amnLen0900, hx, sizeof(hx));
        Serial.printf("    🔎 0x0900 (Passif à froid) : %s (Cible=%02u/%02u/20%02u)\n",
                      hx, (unsigned)res.amnRaw0900[8], (unsigned)res.amnRaw0900[9], (unsigned)res.amnRaw0900[10]);
    }

    // Dump intégral des trames d'historiques juste après [B]/[V]/[E] (SANS setDateTime !)
    readAndDumpAllHistoriesFull(pReq, "PHASE 1 — JUSTE APRÈS REBRANCHEMENT [B/V/E] (EN AMNÉSIE, SANS setDateTime)",
                                res.amnSum24hWh, res.amnSum30dWh, res.amnSum12mWh);
    Serial.printf("    🔎 Synthèse Historiques en amnésie : 24h=%lu Wh | 30j=%lu Wh (avant=%lu) | 12m=%lu Wh (avant=%lu) -> %s\n",
                  (unsigned long)res.amnSum24hWh,
                  (unsigned long)res.amnSum30dWh, (unsigned long)res.preSum30dWh,
                  (unsigned long)res.amnSum12mWh, (unsigned long)res.preSum12mWh,
                  (res.preSum12mWh > 0 && res.amnSum12mWh == 0) ? "⚡ TOUT EST À ZÉRO (MASQUAGE AMNÉSIQUE CONFIRMÉ !)"
                                                                 : "⚠️ ATTENTION : AU MOINS UN SLOT N'EST PAS À ZÉRO !");

    // -------------------------------------------------------------------------
    // PHASE 2 : TA QUESTION CLÉ — CRÉER UN TIMER SUR LA PRISE ENCORE AMNÉSIQUE !
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [PHASE 2 : TENTATIVE DE CRÉATION DE TIMER (0x0800) SUR LA PRISE ENCORE AMNÉSIQUE !] ---");
    Serial.println("    👉 Envoi setTimerAbs(cible = 03/12/2026 12:00:15, même état relais) SANS avoir fait setDateTime...");

    res.timerAckReceived = doSetTimerRaw(pReq, res.amnRelayOn, 15, 0, 12, 3, 12, 2026, res.timerAckRaw, res.timerAckLen);
    if (!res.timerAckReceived) {
        Serial.println("    ❗ RÉSULTAT 0x0800 : AUCUNE RÉPONSE (TIMEOUT) !");
    } else {
        res.timerAckStatus = res.timerAckRaw[4];
        char hxAck[64];
        formatHex(res.timerAckRaw, res.timerAckLen, hxAck, sizeof(hxAck));
        Serial.printf("    📩 ACK 0x0800 reçu (%u o)  : %s -> Status = 0x%02X (%s)\n",
                      (unsigned)res.timerAckLen, hxAck, (unsigned)res.timerAckStatus,
                      (res.timerAckStatus == 0x00) ? "ACCEPTÉ PAR LA PRISE AMNÉSIQUE !" : "REJETÉ PAR LA PRISE AMNÉSIQUE !");
    }

    if (doGet0900(pReq, res.amnArmed0900, res.amnArmedLen0900)) {
        res.amnArmedAction      = res.amnArmed0900[4];
        res.amnArmedPresetSec24 = ((uint32_t)res.amnArmed0900[11] << 16) |
                                  ((uint32_t)res.amnArmed0900[12] << 8)  |
                                  (uint32_t)res.amnArmed0900[13];
        char hx09[80];
        formatHex(res.amnArmed0900, res.amnArmedLen0900, hx09, sizeof(hx09));
        Serial.printf("    📩 0x0900 après armement   : %s\n", hx09);
        Serial.printf("       └─ Action = 0x%02X | Cible = %02u/%02u/20%02u %02u:%02u:%02u | presetSeconds [B11..B13] = 0x%06lX (%lu secondes !)\n",
                      (unsigned)res.amnArmedAction,
                      (unsigned)res.amnArmed0900[8], (unsigned)res.amnArmed0900[9], (unsigned)res.amnArmed0900[10],
                      (unsigned)res.amnArmed0900[7], (unsigned)res.amnArmed0900[6], (unsigned)res.amnArmed0900[5],
                      (unsigned long)res.amnArmedPresetSec24, (unsigned long)res.amnArmedPresetSec24);
    }

    doStopTimer(pReq);

    // Déduction exacte de l'année/heure interne de la RTC amnésique (sans modulo 2^24)
    Serial.println("    🕵️ Sondage dichotomique de la date/heure exacte de la RTC amnésique (sans envoyer setDateTime)...");
    probeExactAmnesicRtcDate(pReq, res.amnRelayOn, res.deducedAmnesicDate, sizeof(res.deducedAmnesicDate));
    Serial.printf("    🎯 HORLOGE INTERNE EXACTE EN AMNÉSIE : %s\n", res.deducedAmnesicDate);

    // -------------------------------------------------------------------------
    // PHASE 3 : GUÉRISON EN 1 SEUL PASSAGE (1x setDateTime + Sonde Timer)
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [PHASE 3 : GUÉRISON EN 1 SEUL PASSAGE (1x setDateTime + setTimerAbs/stopTimer)] ---");
    if (doSetDateTime(pReq, 0, 0, 12, 3, 12, 2026)) {
        Serial.println("    ✅ 1) Unique setDateTime(03/12/2026 12:00:00) acquitté !");
    }

    uint8_t ackHeal[16];
    size_t ackHealLen = 0;
    if (doSetTimerRaw(pReq, res.amnRelayOn, 15, 0, 12, 3, 12, 2026, ackHeal, ackHealLen)) {
        uint8_t rxHeal09[24];
        size_t lenHeal09 = 0;
        if (doGet0900(pReq, rxHeal09, lenHeal09)) {
            res.healedPresetSec24 = ((uint32_t)rxHeal09[11] << 16) |
                                    ((uint32_t)rxHeal09[12] << 8)  |
                                    (uint32_t)rxHeal09[13];
            Serial.printf("    ✅ 2) Sonde Timer post-guérison : presetSeconds = %lu s (attendu : ~15 s !)\n",
                          (unsigned long)res.healedPresetSec24);
        }
        doStopTimer(pReq);
    }

    // Vérification de la sentinelle 0x0900 après cet UNIQUE passage !
    if (doGet0900(pReq, res.healedAfterStop0900, res.healedAfterStopLen0900)) {
        char hxStop[80];
        formatHex(res.healedAfterStop0900, res.healedAfterStopLen0900, hxStop, sizeof(hxStop));
        Serial.printf("    ✅ 3) État final 0x0900 après stopTimer() : %s (Cible=%02u/%02u/20%02u)\n",
                      hxStop,
                      (unsigned)res.healedAfterStop0900[8],
                      (unsigned)res.healedAfterStop0900[9],
                      (unsigned)res.healedAfterStop0900[10]);
    }

    if (pFFF2 != nullptr) {
        NimBLEAttValue v = pFFF2->readValue();
        if (v.size() >= 4) {
            memcpy(res.healedFFF2, v.data(), 4);
            uint16_t w0 = ((uint16_t)v.data()[0] << 8) | v.data()[1];
            Serial.printf("    ✅ 4) 0xFFF2 après guérison : %02X %02X %02X %02X (Word0 = 0x%04X / %u mA)\n",
                          (unsigned)v.data()[0], (unsigned)v.data()[1], (unsigned)v.data()[2], (unsigned)v.data()[3],
                          (unsigned)w0, (unsigned)w0);
        }
    }

    readAndDumpAllHistoriesFull(pReq, "PHASE 3 — APRÈS setDateTime (DÉMASQUAGE DES HISTORIQUES)",
                                res.healedSum24hWh, res.healedSum30dWh, res.healedSum12mWh);
    Serial.printf("    ✅ 5) Historiques après setDateTime : 24h=%lu Wh | 30j=%lu Wh | 12m=%lu Wh\n",
                  (unsigned long)res.healedSum24hWh,
                  (unsigned long)res.healedSum30dWh,
                  (unsigned long)res.healedSum12mWh);

    pClient->disconnect();
    NimBLEDevice::deleteClient(pClient);
    res.completed = true;
}

static void printSummaryTable() {
    Serial.println("\n########################################################################################################################");
    Serial.println(" 📊 BILAN COMPARATIF — EXPÉRIENCE 25-2 : PRISE EN AMNÉSIE POST-COUPURE (THÉOULE HW 2.0 vs VÉLO HW 3.0)");
    Serial.println("########################################################################################################################");
    Serial.println(" Critère observé                         | THÉOULE (HW 2.0 / FW 1.24)                 | VÉLO (HW 3.0 / FW 1.30)");
    Serial.println("-----------------------------------------+--------------------------------------------+--------------------------------------------");

    Serial.printf(" Anneau LED observé au rebranchement     | %-42s | %-42s\n",
                  g_resTheoule.ledObservation, g_resVelo.ledObservation);

    char fff2Pre[44], fff2Amn[44], fff2Heal[44];
    snprintf(fff2Pre, sizeof(fff2Pre), "Word0 = 0x%04X (%u mA)",
             (unsigned)g_resTheoule.preFFF2Word0, (unsigned)g_resTheoule.preFFF2Word0);
    uint16_t w0Amn = ((uint16_t)g_resTheoule.amnFFF2BeforeAuth[0] << 8) | g_resTheoule.amnFFF2BeforeAuth[1];
    snprintf(fff2Amn, sizeof(fff2Amn), "Word0 = 0x%04X (%u) %s",
             (unsigned)w0Amn, (unsigned)w0Amn, (w0Amn == 0xFFFF) ? "[0xFFFF!]" : "[!=FFFF]");
    uint16_t w0Heal = ((uint16_t)g_resTheoule.healedFFF2[0] << 8) | g_resTheoule.healedFFF2[1];
    snprintf(fff2Heal, sizeof(fff2Heal), "Word0 = 0x%04X (%u mA)", (unsigned)w0Heal, (unsigned)w0Heal);

    Serial.printf(" 0xFFF2 AVANT coupure                    | %-42s | (Caractéristique absente sur HW 3.0)\n", fff2Pre);
    Serial.printf(" 0xFFF2 EN AMNÉSIE (avant Auth/0x0100)   | %-42s | (Caractéristique absente sur HW 3.0)\n", fff2Amn);
    Serial.printf(" 0xFFF2 APRÈS setDateTime                | %-42s | (Caractéristique absente sur HW 3.0)\n", fff2Heal);

    char h30T[44], h30V[44];
    snprintf(h30T, sizeof(h30T), "%lu Wh -> %lu Wh -> %lu Wh",
             (unsigned long)g_resTheoule.preSum12mWh, (unsigned long)g_resTheoule.amnSum12mWh, (unsigned long)g_resTheoule.healedSum12mWh);
    snprintf(h30V, sizeof(h30V), "%lu Wh -> %lu Wh -> %lu Wh",
             (unsigned long)g_resVelo.preSum12mWh, (unsigned long)g_resVelo.amnSum12mWh, (unsigned long)g_resVelo.healedSum12mWh);
    Serial.printf(" Cumul 12m (Avant -> Amnésie -> Guéri)   | %-42s | %-42s\n", h30T, h30V);

    char s09T[44], s09V[44];
    snprintf(s09T, sizeof(s09T), "Act=%02X Cible=%02u/%02u/%02u",
             (unsigned)g_resTheoule.amnRaw0900[4], (unsigned)g_resTheoule.amnRaw0900[8],
             (unsigned)g_resTheoule.amnRaw0900[9], (unsigned)g_resTheoule.amnRaw0900[10]);
    snprintf(s09V, sizeof(s09V), "Act=%02X Cible=%02u/%02u/%02u",
             (unsigned)g_resVelo.amnRaw0900[4], (unsigned)g_resVelo.amnRaw0900[8],
             (unsigned)g_resVelo.amnRaw0900[9], (unsigned)g_resVelo.amnRaw0900[10]);
    Serial.printf(" 0x0900 passif à froid                   | %-42s | %-42s\n", s09T, s09V);

    char ackT[44], ackV[44];
    snprintf(ackT, sizeof(ackT), "%s (Status=0x%02X)",
             g_resTheoule.timerAckReceived ? (g_resTheoule.timerAckStatus == 0 ? "ACCEPTÉ" : "REJETÉ") : "TIMEOUT",
             (unsigned)g_resTheoule.timerAckStatus);
    snprintf(ackV, sizeof(ackV), "%s (Status=0x%02X)",
             g_resVelo.timerAckReceived ? (g_resVelo.timerAckStatus == 0 ? "ACCEPTÉ" : "REJETÉ") : "TIMEOUT",
             (unsigned)g_resVelo.timerAckStatus);
    Serial.printf(" Création Timer 0x0800 en amnésie        | %-42s | %-42s\n", ackT, ackV);

    char preT[44], preV[44];
    snprintf(preT, sizeof(preT), "0x%06lX (%lu s) [Act=0x%02X]",
             (unsigned long)g_resTheoule.amnArmedPresetSec24, (unsigned long)g_resTheoule.amnArmedPresetSec24,
             (unsigned)g_resTheoule.amnArmedAction);
    snprintf(preV, sizeof(preV), "0x%06lX (%lu s) [Act=0x%02X]",
             (unsigned long)g_resVelo.amnArmedPresetSec24, (unsigned long)g_resVelo.amnArmedPresetSec24,
             (unsigned)g_resVelo.amnArmedAction);
    Serial.printf(" presetSeconds renvoyé en amnésie        | %-42s | %-42s\n", preT, preV);

    Serial.printf(" Date RTC exacte au boot à froid         | %-42s | %-42s\n",
                  g_resTheoule.deducedAmnesicDate, g_resVelo.deducedAmnesicDate);

    char finT[44], finV[44];
    snprintf(finT, sizeof(finT), "dt=%lus | Sentinelle=%02u/%02u/%02u",
             (unsigned long)g_resTheoule.healedPresetSec24,
             (unsigned)g_resTheoule.healedAfterStop0900[8],
             (unsigned)g_resTheoule.healedAfterStop0900[9],
             (unsigned)g_resTheoule.healedAfterStop0900[10]);
    snprintf(finV, sizeof(finV), "dt=%lus | Sentinelle=%02u/%02u/%02u",
             (unsigned long)g_resVelo.healedPresetSec24,
             (unsigned)g_resVelo.healedAfterStop0900[8],
             (unsigned)g_resVelo.healedAfterStop0900[9],
             (unsigned)g_resVelo.healedAfterStop0900[10]);
    Serial.printf(" Après 1 passe (setDateTime+Sonde+Stop)  | %-42s | %-42s\n", finT, finV);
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

    NimBLEDevice::init("ESP32S3-Exp25-2");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🟢 PRÊT — %s\n", FILE_NAME_BANNER);
    Serial.printf(" 📌 %s\n", TEST_SUITE_TITLE);
    Serial.println(" 🎯 Objectif : Voir exactement ce que répondent THÉOULE (HW 2.0) et VÉLO (HW 3.0) quand elles ont VRAIMENT");
    Serial.println("    perdu leur horloge (anneau clignotant bleu) et qu'on tente de créer un Timer SANS envoyer setDateTime !");
    Serial.println("########################################################################################################################");

    waitUserPauseOrLedChoice(
        "DÉMARRAGE EXP 25-2 (THÉOULE HW 2.0 EN PREMIER)",
        "Vérifiez que THÉOULE (HW 2.0) et VÉLO (HW 3.0) sont toutes les deux branchées et alimentées.",
        "L'ESP32 va d'abord synchroniser THÉOULE proprement avant de vous demander de la débrancher 45 s.",
        false);

    // 1. THÉOULE (HW 2.0) en premier — la question centrale !
    runAmnesiaAuditOnPlug("THEOULE (HW 2.0)", MAC_THEOULE_HW2, g_resTheoule);

    waitUserPauseOrLedChoice(
        "TRANSITION VERS VÉLO (HW 3.0)",
        "THÉOULE (HW 2.0) est testée ! Appuyez sur [Entrée] ou [BOOT] pour lancer le même test sur VÉLO (HW 3.0).",
        "L'ESP32 va d'abord synchroniser VÉLO proprement avant de vous demander de la débrancher 45 s.",
        false);

    // 2. VÉLO (HW 3.0) en second — vérification de la guérison en 1 seule passe !
    runAmnesiaAuditOnPlug("VELO (HW 3.0)", MAC_VELO_HW3, g_resVelo);

    // 3. Tableau comparatif final
    printSummaryTable();

    waitUserPauseOrLedChoice(
        "FIN DE L'EXPÉRIENCE 25-2",
        "Copiez le rapport complet ci-dessus pour analyse.",
        "Appuyez sur [Entrée] uniquement si vous souhaitez recommencer.",
        false);
}
