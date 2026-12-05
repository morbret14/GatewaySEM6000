/**
 * @file exp_25_1_timer_lifecycle.cpp
 * @brief Expérience 25-1 : Vérification fondamentale du cycle de vie complet du Timer (0x0800 / 0x0900),
 *        des notifications spontanées d'échéance (0x0300) et de l'interaction avec setDateTime (0x0100)
 *        sur les deux générations matérielles branchées chacune sur sa propre prise murale :
 *          - Partie A : VÉLO (Hardware 3.0 / Firmware 1.30)
 *          - Partie B : THÉOULE (Hardware 2.0 / Firmware 1.24)
 *
 * Questions scientifiques tranchées sans aucune supposition :
 *   Q1. Que contient exactement 0x0900 (18 octets bruts) au boot à froid (après coupure secteur 10s) ?
 *   Q2. Un premier setDateTime (0x0100) modifie-t-il les octets de 0x0900 au boot ?
 *   Q3. Pendant qu'un timer de 15 s est actif, presetSeconds [B11..B13] décompte-t-il en direct (t+2s, t+7s, t+12s)
 *       ou reste-t-il figé à la valeur initiale ?
 *   Q4. À l'échéance exacte (t=15s), la prise bascule-t-elle toute seule son relais ET émet-elle spontanément
 *       sur 0xFFF4 la notification 0x0300 (0F 04 03 00 00 04 FF FF) sans aucune requête du client ?
 *   Q5. Que contient 0x0900 APRÈS expiration naturelle du timer (t+20s, SANS envoyer stopTimer) ?
 *       (Action [B4] repasse-t-elle à 0x00 ou reste-t-elle à 0x02 ? presetSeconds tombe-t-il à 0 ou garde-t-il 15s ?)
 *   Q6. Que contient 0x0900 APRÈS l'envoi explicite de stopTimer() (0x0800 action=0x00) ?
 *   Q7. Alors qu'une date cible est présente en RAM dans 0x0900, l'envoi d'un setDateTime (0x0100) écrase-t-il
 *       ou préserve-t-il cette date cible ?
 *
 * Note : Afin d'intercepter 100 % des notifications spontanées (notamment 0x0300 à l'expiration du timer,
 *        que SEM6000Device v0.4.0 filtre volontairement en régime nominal), ce banc utilise un client NimBLE
 *        d'instrumentation bas niveau qui journalise à la milliseconde près TOUS les paquets reçus sur 0xFFF4.
 *
 * @requires SEM6000Device >= v0.4.0 (SEM6000_DEVICE_VERSION_HEX >= 0x000400)
 */

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <cstring>
#include <cstdio>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000400,
              "exp_25_1_timer_lifecycle.cpp requiert SEM6000Device >= v0.4.0");

static const int   BUTTON_BOOT_PIN   = 0;
static const char* FILE_NAME_BANNER  = "exp_25_1_timer_lifecycle.cpp";
static const char* TEST_SUITE_TITLE  = "EXPÉRIENCE 25-1 : CYCLE DE VIE TIMER (0x0800/0x0900), NOTIF 0x0300 & EFFET 0x0100 (HW3 vs HW2)";

static const char* MAC_VELO_HW3      = "a3:00:00:00:45:25";
static const char* MAC_THEOULE_HW2   = "94:a9:a8:1a:37:0c";

static const NimBLEUUID UUID_SVC_FFF0("0000fff0-0000-1000-8000-00805f9b34fb");
static const NimBLEUUID UUID_CHR_REQ("0000fff3-0000-1000-8000-00805f9b34fb");
static const NimBLEUUID UUID_CHR_RES("0000fff4-0000-1000-8000-00805f9b34fb");
static const NimBLEUUID UUID_CHR_FFF2("0000fff2-0000-1000-8000-00805f9b34fb");

// --- Structure de capture d'un cliché 0x0900 (+ 0xFFF2 optionnel) ---
struct TimerSnapshot {
    bool     valid;
    uint8_t  raw0900[24];
    size_t   len0900;
    uint8_t  action;
    uint8_t  tSec, tMin, tHour, tDay, tMonth, tYear;
    uint32_t presetSec24;
    bool     hasFFF2;
    uint8_t  rawFFF2[4];
    bool     relayOn;
};

struct DeviceAuditSummary {
    char          label[24];
    bool          completed;
    bool          isHw3;
    TimerSnapshot s0_coldBoot;
    TimerSnapshot s1_afterFirstSetDateTime;
    TimerSnapshot s2a_activePlus2s;
    TimerSnapshot s2b_activePlus7s;
    TimerSnapshot s2c_activePlus12s;
    bool          spontaneous0300Received;
    uint32_t      spontaneous0300ElapsedMs;
    uint8_t       spontaneous0300Raw[16];
    size_t        spontaneous0300Len;
    bool          relaySwitchedAtExpiry;
    TimerSnapshot s3_afterNaturalExpiry;
    TimerSnapshot s4_afterStopTimer;
    TimerSnapshot s5_afterSecondSetDateTime;
};

static DeviceAuditSummary g_sumVelo;
static DeviceAuditSummary g_sumTheoule;

// --- Buffer de réception brut & écouteur de notifications spontanées ---
static uint8_t       g_rxBuf[160];
static size_t        g_rxLen               = 0;
static volatile bool g_rxComplete          = false;
static volatile uint16_t g_expectedOpcode  = 0;

static volatile bool g_listenSpontaneous   = false;
static uint32_t      g_armStartMillis      = 0;
static volatile bool g_spontReceived       = false;
static uint32_t      g_spontElapsedMs      = 0;
static uint8_t       g_spontBuf[32];
static size_t        g_spontLen            = 0;

static uint8_t calcChecksum(const uint8_t* buf, size_t startIdx, size_t count) {
    uint32_t sum = 1;
    for (size_t i = startIdx; i < startIdx + count; i++) {
        sum += buf[i];
    }
    return (uint8_t)(sum & 0xFF);
}

static void formatHexBytes(const uint8_t* data, size_t len, char* outStr, size_t outMax) {
    size_t pos = 0;
    for (size_t i = 0; i < len && (pos + 4) < outMax; i++) {
        pos += (size_t)snprintf(outStr + pos, outMax - pos, "%02X%s",
                                (unsigned)data[i], (i + 1 < len) ? " " : "");
    }
    if (pos == 0 && outMax > 0) outStr[0] = '\0';
}

static void rawNotifyCallback(NimBLERemoteCharacteristic* pChar, uint8_t* pData, size_t length, bool isNotify) {
    (void)pChar;
    (void)isNotify;
    if (length == 0) return;

    // 1. Mode écoute passive des notifications spontanées (aucune requête en cours)
    if (g_listenSpontaneous && g_expectedOpcode == 0) {
        uint32_t dtMs = millis() - g_armStartMillis;
        char hexStr[96];
        formatHexBytes(pData, length, hexStr, sizeof(hexStr));
        Serial.printf("\n      🔔 [NOTIF SPONTANÉE SUR 0xFFF4 à t = +%lu.%03lu s] (%u octets) : %s\n",
                      (unsigned long)(dtMs / 1000UL), (unsigned long)(dtMs % 1000UL),
                      (unsigned)length, hexStr);

        if (!g_spontReceived) {
            g_spontElapsedMs = dtMs;
            g_spontLen       = (length <= sizeof(g_spontBuf)) ? length : sizeof(g_spontBuf);
            memcpy(g_spontBuf, pData, g_spontLen);
            g_spontReceived  = true;
        }
        return;
    }

    // 2. Mode requête/réponse synchrone (assemblage multi-paquets MTU 23 compatible HW 2.0 & HW 3.0)
    if (g_rxComplete || g_expectedOpcode == 0) return;

    if (g_rxLen == 0) {
        if (pData[0] != 0x0F || length < 4) return;
        uint16_t op = ((uint16_t)pData[2] << 8) | pData[3];
        if (op != g_expectedOpcode) {
            char hexStr[96];
            formatHexBytes(pData, length, hexStr, sizeof(hexStr));
            Serial.printf("\n      ℹ️ [NOTIF HORS-OPCODE 0x%04X PENDANT ATTENTE 0x%04X] : %s\n",
                          (unsigned)op, (unsigned)g_expectedOpcode, hexStr);
            return;
        }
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

static bool sendRawCmdAndWait(NimBLERemoteCharacteristic* pReq,
                              const uint8_t* txFrame,
                              size_t txLen,
                              uint16_t expectedOpcode,
                              uint8_t* outRx,
                              size_t& outRxLen,
                              uint32_t timeoutMs = 2500) {
    g_rxLen          = 0;
    g_rxComplete     = false;
    g_expectedOpcode = expectedOpcode;

    if (!pReq->writeValue(txFrame, txLen, false)) {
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

// --- Commandes unitaires ---
static bool cmdAuthPin0000(NimBLERemoteCharacteristic* pReq) {
    uint8_t tx[16] = { 0x0F, 0x0C, 0x17, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0xFF, 0xFF };
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRawCmdAndWait(pReq, tx, sizeof(tx), 0x1700, rx, rxLen)) return false;
    return (rxLen >= 8 && rx[4] == 0x00);
}

static bool cmdSetDateTime(NimBLERemoteCharacteristic* pReq,
                           uint8_t sec, uint8_t min, uint8_t hour,
                           uint8_t day, uint8_t month, uint16_t year) {
    uint8_t tx[16] = {
        0x0F, 0x0C, 0x01, 0x00,
        sec, min, hour, day, month,
        (uint8_t)((year >> 8) & 0xFF), (uint8_t)(year & 0xFF),
        0x00, 0x00,
        0x00, 0xFF, 0xFF
    };
    tx[13] = calcChecksum(tx, 2, 11);
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRawCmdAndWait(pReq, tx, sizeof(tx), 0x0100, rx, rxLen)) return false;
    return (rxLen >= 7 && rx[4] == 0x00);
}

static bool cmdSetRelay(NimBLERemoteCharacteristic* pReq, bool turnOn) {
    uint8_t tx[9] = {
        0x0F, 0x05, 0x03, 0x00,
        (uint8_t)(turnOn ? 0x01 : 0x00),
        0x00,
        0x00, 0xFF, 0xFF
    };
    tx[6] = calcChecksum(tx, 2, 4);
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRawCmdAndWait(pReq, tx, sizeof(tx), 0x0300, rx, rxLen)) return false;
    return (rxLen >= 7 && rx[4] == 0x00);
}

static bool cmdSetTimerAbs(NimBLERemoteCharacteristic* pReq,
                           bool turnOn,
                           uint8_t sec, uint8_t min, uint8_t hour,
                           uint8_t day, uint8_t month, uint16_t year) {
    uint8_t tx[16] = {
        0x0F, 0x0C, 0x08, 0x00,
        (uint8_t)(turnOn ? 0x01 : 0x02),
        sec, min, hour, day, month, (uint8_t)(year % 100),
        0x00, 0x00,
        0x00, 0xFF, 0xFF
    };
    tx[13] = calcChecksum(tx, 2, 11);
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRawCmdAndWait(pReq, tx, sizeof(tx), 0x0800, rx, rxLen)) return false;
    return (rxLen >= 7 && rx[4] == 0x00);
}

static bool cmdStopTimer(NimBLERemoteCharacteristic* pReq) {
    uint8_t tx[16] = {
        0x0F, 0x0C, 0x08, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x09, 0xFF, 0xFF
    };
    uint8_t rx[32];
    size_t rxLen = 0;
    if (!sendRawCmdAndWait(pReq, tx, sizeof(tx), 0x0800, rx, rxLen)) return false;
    return (rxLen >= 7 && rx[4] == 0x00);
}

static bool captureFullTimerSnapshot(NimBLERemoteCharacteristic* pReq,
                                     NimBLERemoteCharacteristic* pFFF2,
                                     const char* stepTitle,
                                     TimerSnapshot& snap) {
    memset(&snap, 0, sizeof(snap));

    // 1. Lecture optionnelle de 0xFFF2 (si HW 2.0)
    if (pFFF2 != nullptr) {
        NimBLEAttValue val = pFFF2->readValue();
        if (val.size() >= 4) {
            snap.hasFFF2 = true;
            memcpy(snap.rawFFF2, val.data(), 4);
        }
    }

    // 2. Lecture de l'état réel du relais via 0x0400
    uint8_t tx0400[9] = { 0x0F, 0x05, 0x04, 0x00, 0x00, 0x00, 0x05, 0xFF, 0xFF };
    uint8_t rx0400[32];
    size_t len0400 = 0;
    if (sendRawCmdAndWait(pReq, tx0400, sizeof(tx0400), 0x0400, rx0400, len0400)) {
        snap.relayOn = (rx0400[4] == 0x01);
    }

    // 3. Lecture brute de 0x0900 (getTimerStatus)
    uint8_t tx0900[9] = { 0x0F, 0x05, 0x09, 0x00, 0x00, 0x00, 0x0A, 0xFF, 0xFF };
    uint8_t rx0900[32];
    size_t len0900 = 0;
    if (!sendRawCmdAndWait(pReq, tx0900, sizeof(tx0900), 0x0900, rx0900, len0900) || len0900 < 18) {
        Serial.printf("    ❌ [%s] Échec lecture 0x0900 !\n", stepTitle);
        return false;
    }

    snap.valid       = true;
    snap.len0900     = (len0900 <= sizeof(snap.raw0900)) ? len0900 : sizeof(snap.raw0900);
    memcpy(snap.raw0900, rx0900, snap.len0900);
    snap.action      = rx0900[4];
    snap.tSec        = rx0900[5];
    snap.tMin        = rx0900[6];
    snap.tHour       = rx0900[7];
    snap.tDay        = rx0900[8];
    snap.tMonth      = rx0900[9];
    snap.tYear       = rx0900[10];
    snap.presetSec24 = ((uint32_t)rx0900[11] << 16) | ((uint32_t)rx0900[12] << 8) | (uint32_t)rx0900[13];

    char hex0900[80];
    formatHexBytes(snap.raw0900, snap.len0900, hex0900, sizeof(hex0900));

    const char* actStr = (snap.action == 0x00) ? "0x00(INACTIF)"
                       : (snap.action == 0x01) ? "0x01(->ON)   "
                       : (snap.action == 0x02) ? "0x02(->OFF)  "
                                               : "0x??(INCONNU)";

    Serial.printf("    📸 %-36s | Relais=%-3s | Act=%s | Cible=%02u/%02u/20%02u %02u:%02u:%02u (hex:%02X %02X %02X %02X %02X %02X) | B11..13=0x%06lX (%lu s)\n",
                  stepTitle,
                  snap.relayOn ? "ON" : "OFF",
                  actStr,
                  (unsigned)snap.tDay, (unsigned)snap.tMonth, (unsigned)snap.tYear,
                  (unsigned)snap.tHour, (unsigned)snap.tMin, (unsigned)snap.tSec,
                  (unsigned)snap.tSec, (unsigned)snap.tMin, (unsigned)snap.tHour,
                  (unsigned)snap.tDay, (unsigned)snap.tMonth, (unsigned)snap.tYear,
                  (unsigned long)snap.presetSec24, (unsigned long)snap.presetSec24);
    Serial.printf("       └─ Trame brute 0x0900 (%2u o) : %s\n", (unsigned)snap.len0900, hex0900);

    if (snap.hasFFF2) {
        uint16_t w0 = ((uint16_t)snap.rawFFF2[0] << 8) | snap.rawFFF2[1];
        uint16_t w1 = ((uint16_t)snap.rawFFF2[2] << 8) | snap.rawFFF2[3];
        Serial.printf("       └─ Trame brute 0xFFF2 ( 4 o) : %02X %02X %02X %02X (Word0=0x%04X / %u | Word1=0x%04X / %u mA)\n",
                      (unsigned)snap.rawFFF2[0], (unsigned)snap.rawFFF2[1],
                      (unsigned)snap.rawFFF2[2], (unsigned)snap.rawFFF2[3],
                      (unsigned)w0, (unsigned)w0, (unsigned)w1, (unsigned)w1);
    }
    return true;
}

// --- Pause interactive claire avec consigne et heartbeat ---
static void waitUserStep(const char* stepBanner, const char* instructionLine1, const char* instructionLine2) {
    while (Serial.available()) Serial.read();
    uint32_t lastPrintMs = 0;

    while (true) {
        uint32_t nowMs = millis();
        if (lastPrintMs == 0 || (nowMs - lastPrintMs >= 4000)) {
            lastPrintMs = nowMs;
            Serial.println("\n------------------------------------------------------------------------------------------------------------------------");
            Serial.printf(" ⏸️  [POINT D'ARRÊT — %s] (Uptime : %lu s)\n", stepBanner, (unsigned long)(nowMs / 1000UL));
            Serial.printf(" 👉 %s\n", instructionLine1);
            if (instructionLine2 != nullptr && instructionLine2[0] != '\0') {
                Serial.printf("    %s\n", instructionLine2);
            }
            Serial.println(" ⌨️  Appuyez sur le bouton BOOT (GPIO 0) ou tapez [Entrée] dans la console pour CONTINUER...");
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

// --- Protocole complet exécuté sur UNE prise ---
static void runTimerLifecycleOnPlug(const char* label, const char* macStr, DeviceAuditSummary& sum) {
    memset(&sum, 0, sizeof(sum));
    strncpy(sum.label, label, sizeof(sum.label) - 1);

    Serial.println("\n========================================================================================================================");
    Serial.printf(" 🔬 AUDIT CYCLE DE VIE DU TIMER SUR : %s — MAC = %s\n", label, macStr);
    Serial.println("========================================================================================================================");

    char msg1[160];
    snprintf(msg1, sizeof(msg1),
             "1) Débranchez physiquement [%s] de la multiprise pendant 10 secondes (pour un vrai boot à froid).", label);
    waitUserStep(label,
                 msg1,
                 "2) Rebranchez-la, attendez 3 secondes que son anneau LED s'allume, puis validez par [Entrée] ou [BOOT].");

    // Connexion NimBLE
    NimBLEDevice::setMTU(160);
    NimBLEClient* pClient = NimBLEDevice::createClient();
    pClient->setConnectTimeout(6000);
    NimBLEAddress addr(macStr, BLE_ADDR_PUBLIC);

    Serial.printf("\n  [BLE] Connexion à %s (%s)...\n", label, macStr);
    bool connected = false;
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (pClient->connect(addr)) {
            connected = true;
            break;
        }
        Serial.printf("  [BLE] Tentative %d/3 échouée, nouvel essai...\n", attempt);
        delay(400);
    }

    if (!connected) {
        Serial.printf("  ❌ Impossible de se connecter à %s ! Vérifiez qu'elle est bien rebranchée et qu'aucun téléphone n'y est connecté.\n", label);
        NimBLEDevice::deleteClient(pClient);
        return;
    }

    NimBLERemoteService* pSvc = pClient->getService(UUID_SVC_FFF0);
    if (!pSvc) {
        Serial.println("  ❌ Service 0xFFF0 introuvable !");
        pClient->disconnect();
        NimBLEDevice::deleteClient(pClient);
        return;
    }

    NimBLERemoteCharacteristic* pReq  = pSvc->getCharacteristic(UUID_CHR_REQ);
    NimBLERemoteCharacteristic* pRes  = pSvc->getCharacteristic(UUID_CHR_RES);
    NimBLERemoteCharacteristic* pFFF2 = pSvc->getCharacteristic(UUID_CHR_FFF2);

    sum.isHw3 = (pFFF2 == nullptr);
    Serial.printf("  ✅ Connecté ! Génération matérielle détectée : %s (MTU négocié = %u)\n",
                  sum.isHw3 ? "Hardware 3.0 (sans 0xFFF2)" : "Hardware 2.0 (0xFFF2 présente)",
                  (unsigned)pClient->getMTU());

    if (!pReq || !pRes || !pRes->subscribe(true, rawNotifyCallback)) {
        Serial.println("  ❌ Échec souscription aux notifications 0xFFF4 !");
        pClient->disconnect();
        NimBLEDevice::deleteClient(pClient);
        return;
    }

    if (!cmdAuthPin0000(pReq)) {
        Serial.println("  ❌ Échec authentification PIN 0000 (0x1700) !");
        pClient->disconnect();
        NimBLEDevice::deleteClient(pClient);
        return;
    }
    Serial.println("  ✅ Authentification PIN 0000 réussie !\n");

    // -------------------------------------------------------------------------
    // ÉTAPE 0 : État brut au boot à froid (AVANT tout setDateTime ou Timer)
    // -------------------------------------------------------------------------
    Serial.println("  --- [ÉTAPE 0] Lecture à froid (après coupure secteur, AVANT tout setDateTime) ---");
    captureFullTimerSnapshot(pReq, pFFF2, "S0 : Boot à froid pur", sum.s0_coldBoot);

    // S'assurer que le relais est à ON au départ pour observer une franche coupure ON -> OFF au Timer
    if (!sum.s0_coldBoot.relayOn) {
        Serial.println("    ℹ️ Relais initialement à OFF -> mise à ON pour préparer le test Timer ON->OFF...");
        cmdSetRelay(pReq, true);
        delay(200);
    }

    // -------------------------------------------------------------------------
    // ÉTAPE 1 : Premier setDateTime (02/12/2026 12:00:00) -> impact sur 0x0900 ?
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [ÉTAPE 1] Envoi 1er setDateTime(02/12/2026 12:00:00) -> 0x0900 change-t-il ? ---");
    if (cmdSetDateTime(pReq, 0, 0, 12, 2, 12, 2026)) {
        Serial.println("    ✅ setDateTime(02/12/2026 12:00:00) acquitté !");
    } else {
        Serial.println("    ❌ Échec setDateTime !");
    }
    captureFullTimerSnapshot(pReq, pFFF2, "S1 : Après 1er setDateTime(12:00:00)", sum.s1_afterFirstSetDateTime);

    // -------------------------------------------------------------------------
    // ÉTAPE 2 : Armement Timer 15 secondes (Cible = 12:00:15, Action = OFF)
    //           Suivi à t+2s, t+7s, t+12s puis écoute passive de t+12s à t+18s
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [ÉTAPE 2] Armement Timer 15 s : Re-calage 12:00:00 puis setTimerAbs(OFF à 12:00:15) ---");
    cmdSetDateTime(pReq, 0, 0, 12, 2, 12, 2026);

    g_spontReceived = false;
    g_spontLen      = 0;
    g_armStartMillis = millis();

    if (!cmdSetTimerAbs(pReq, false /* turnOn=false -> OFF */, 15, 0, 12, 2, 12, 2026)) {
        Serial.println("    ❌ Échec armement Timer 15 s !");
    } else {
        Serial.println("    ✅ Timer armé (Action = OFF à 12:00:15, soit dans 15 s) ! Chronomètre lancé...");
    }

    // Attente jusqu'à t + 2.0 s
    g_listenSpontaneous = true;
    while (millis() - g_armStartMillis < 2000UL) delay(10);
    g_listenSpontaneous = false;
    captureFullTimerSnapshot(pReq, pFFF2, "S2a : Timer actif à t + 2 s", sum.s2a_activePlus2s);

    // Attente jusqu'à t + 7.0 s
    g_listenSpontaneous = true;
    while (millis() - g_armStartMillis < 7000UL) delay(10);
    g_listenSpontaneous = false;
    captureFullTimerSnapshot(pReq, pFFF2, "S2b : Timer actif à t + 7 s", sum.s2b_activePlus7s);

    // Attente jusqu'à t + 12.0 s
    g_listenSpontaneous = true;
    while (millis() - g_armStartMillis < 12000UL) delay(10);
    g_listenSpontaneous = false;
    captureFullTimerSnapshot(pReq, pFFF2, "S2c : Timer actif à t + 12 s", sum.s2c_activePlus12s);

    // Fenêtre critique d'échéance : silence radio total côté ESP32 de t+12s à t+19s pour écouter 0xFFF4 !
    Serial.println("    👂 [ÉCOUTE PASSIVE PURE de t+12s à t+19s] Aucune commande envoyée, attente de l'échéance à t=15s...");
    g_listenSpontaneous = true;
    while (millis() - g_armStartMillis < 19000UL) {
        delay(10);
    }
    g_listenSpontaneous = false;

    if (g_spontReceived) {
        sum.spontaneous0300Received  = true;
        sum.spontaneous0300ElapsedMs = g_spontElapsedMs;
        sum.spontaneous0300Len       = (g_spontLen <= sizeof(sum.spontaneous0300Raw)) ? g_spontLen : sizeof(sum.spontaneous0300Raw);
        memcpy(sum.spontaneous0300Raw, g_spontBuf, sum.spontaneous0300Len);
    } else {
        Serial.println("      🔕 Aucune notification spontanée reçue sur 0xFFF4 entre t+12s et t+19s.");
    }

    // -------------------------------------------------------------------------
    // ÉTAPE 3 : Lecture de 0x0900 APRÈS expiration naturelle (t + 20 s, SANS stopTimer)
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [ÉTAPE 3] Lecture 0x0900 APRÈS expiration naturelle (t + 20 s, SANS aucun stopTimer !) ---");
    captureFullTimerSnapshot(pReq, pFFF2, "S3 : Après expiration naturelle", sum.s3_afterNaturalExpiry);
    sum.relaySwitchedAtExpiry = (!sum.s3_afterNaturalExpiry.relayOn);

    // -------------------------------------------------------------------------
    // ÉTAPE 4 : Envoi explicite de stopTimer() puis lecture de 0x0900
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [ÉTAPE 4] Envoi explicite de stopTimer() (0x0800 action=0x00) puis lecture 0x0900 ---");
    if (cmdStopTimer(pReq)) {
        Serial.println("    ✅ stopTimer() acquitté !");
    } else {
        Serial.println("    ❌ Échec stopTimer() !");
    }
    captureFullTimerSnapshot(pReq, pFFF2, "S4 : Après stopTimer() explicite", sum.s4_afterStopTimer);

    // -------------------------------------------------------------------------
    // ÉTAPE 5 : Test d'impact de setDateTime (0x0100) sur une date cible en RAM
    // -------------------------------------------------------------------------
    Serial.println("\n  --- [ÉTAPE 5] Test d'impact de setDateTime(0x0100) sur la date cible stockée dans 0x0900 ---");
    Serial.println("    1) Armement furtif cible 25/12/2026 18:30:45 + stopTimer() pour placer une cible témoin en RAM...");
    cmdSetTimerAbs(pReq, false, 45, 30, 18, 25, 12, 2026);
    cmdStopTimer(pReq);
    TimerSnapshot sBefore0100;
    captureFullTimerSnapshot(pReq, pFFF2, "S5_avant : Témoin avant setDateTime", sBefore0100);

    Serial.println("    2) Envoi de setDateTime(02/12/2026 14:20:00)...");
    cmdSetDateTime(pReq, 0, 20, 14, 2, 12, 2026);
    captureFullTimerSnapshot(pReq, pFFF2, "S5_après : Après setDateTime(0x0100)", sum.s5_afterSecondSetDateTime);

    // Remise propre du relais à ON avant de quitter
    Serial.println("\n  [NETTOYAGE] Remise du relais à ON et déconnexion BLE propre...");
    cmdSetRelay(pReq, true);
    delay(150);
    pClient->disconnect();
    NimBLEDevice::deleteClient(pClient);
    sum.completed = true;
    Serial.printf("  ✅ Audit de [%s] terminé et déconnecté !\n", label);
}

static void printSnapShortCell(const TimerSnapshot& s, char* outBuf, size_t maxLen) {
    if (!s.valid) {
        snprintf(outBuf, maxLen, "N/A");
        return;
    }
    snprintf(outBuf, maxLen, "Act=%02X | %02u/%02u/%02u %02u:%02u:%02u | %5lu s (0x%06lX) | Rel=%s",
             (unsigned)s.action,
             (unsigned)s.tDay, (unsigned)s.tMonth, (unsigned)s.tYear,
             (unsigned)s.tHour, (unsigned)s.tMin, (unsigned)s.tSec,
             (unsigned long)s.presetSec24, (unsigned long)s.presetSec24,
             s.relayOn ? "ON " : "OFF");
}

static void printFinalComparativeReport() {
    Serial.println("\n########################################################################################################################");
    Serial.println(" 📊 TABLEAU COMPARATIF FINAL — EXPÉRIENCE 25-1 : VÉLO (HW 3.0) vs THÉOULE (HW 2.0)");
    Serial.println("########################################################################################################################");
    Serial.println(" Étape                               | VÉLO (HW 3.0 / FW 1.30)                                    | THÉOULE (HW 2.0 / FW 1.24)");
    Serial.println("-------------------------------------+------------------------------------------------------------+------------------------------------------------------------");

    struct RowDef {
        const char*          title;
        const TimerSnapshot* v;
        const TimerSnapshot* t;
    };

    const RowDef rows[] = {
        { "S0 : Boot à froid (avant 0x0100)", &g_sumVelo.s0_coldBoot,               &g_sumTheoule.s0_coldBoot },
        { "S1 : Après 1er setDateTime",       &g_sumVelo.s1_afterFirstSetDateTime,  &g_sumTheoule.s1_afterFirstSetDateTime },
        { "S2a: Timer 15s actif (t + 2s)",    &g_sumVelo.s2a_activePlus2s,          &g_sumTheoule.s2a_activePlus2s },
        { "S2b: Timer 15s actif (t + 7s)",    &g_sumVelo.s2b_activePlus7s,          &g_sumTheoule.s2b_activePlus7s },
        { "S2c: Timer 15s actif (t + 12s)",   &g_sumVelo.s2c_activePlus12s,         &g_sumTheoule.s2c_activePlus12s },
        { "S3 : Après expiration SANS stop",  &g_sumVelo.s3_afterNaturalExpiry,     &g_sumTheoule.s3_afterNaturalExpiry },
        { "S4 : Après stopTimer() explicite", &g_sumVelo.s4_afterStopTimer,         &g_sumTheoule.s4_afterStopTimer },
        { "S5 : Après 2e setDateTime(0x0100)",&g_sumVelo.s5_afterSecondSetDateTime, &g_sumTheoule.s5_afterSecondSetDateTime }
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        char cV[80], cT[80];
        printSnapShortCell(*rows[i].v, cV, sizeof(cV));
        printSnapShortCell(*rows[i].t, cT, sizeof(cT));
        Serial.printf(" %-35s | %-58s | %-58s\n", rows[i].title, cV, cT);
    }

    Serial.println("-------------------------------------+------------------------------------------------------------+------------------------------------------------------------");

    char nV[64], nT[64];
    if (g_sumVelo.spontaneous0300Received) {
        char hx[40];
        formatHexBytes(g_sumVelo.spontaneous0300Raw, g_sumVelo.spontaneous0300Len, hx, sizeof(hx));
        snprintf(nV, sizeof(nV), "OUI à +%lu.%03lus (%s)",
                 (unsigned long)(g_sumVelo.spontaneous0300ElapsedMs / 1000UL),
                 (unsigned long)(g_sumVelo.spontaneous0300ElapsedMs % 1000UL), hx);
    } else {
        snprintf(nV, sizeof(nV), "NON reçue");
    }

    if (g_sumTheoule.spontaneous0300Received) {
        char hx[40];
        formatHexBytes(g_sumTheoule.spontaneous0300Raw, g_sumTheoule.spontaneous0300Len, hx, sizeof(hx));
        snprintf(nT, sizeof(nT), "OUI à +%lu.%03lus (%s)",
                 (unsigned long)(g_sumTheoule.spontaneous0300ElapsedMs / 1000UL),
                 (unsigned long)(g_sumTheoule.spontaneous0300ElapsedMs % 1000UL), hx);
    } else {
        snprintf(nT, sizeof(nT), "NON reçue");
    }

    Serial.printf(" %-35s | %-58s | %-58s\n", "Notif spontanée 0xFFF4 à t=15s", nV, nT);
    Serial.printf(" %-35s | %-58s | %-58s\n",
                  "Bascule autonome relais ON -> OFF",
                  g_sumVelo.relaySwitchedAtExpiry ? "OUI (exécuté par la prise seule)" : "NON",
                  g_sumTheoule.relaySwitchedAtExpiry ? "OUI (exécuté par la prise seule)" : "NON");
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

    NimBLEDevice::init("ESP32S3-Exp25-1");
    NimBLEDevice::setMTU(160);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
}

void loop() {
    Serial.println("\n########################################################################################################################");
    Serial.printf(" 🟢 PRÊT — %s\n", FILE_NAME_BANNER);
    Serial.printf(" 📌 %s\n", TEST_SUITE_TITLE);
    Serial.println(" 🔌 Topologie requise : VÉLO (HW 3.0) et THÉOULE (HW 2.0) branchées CHACUNE sur sa propre prise de la multiprise.");
    Serial.println("    (Important : fermez l'application Voltcraft / nRF Connect sur le smartphone pour libérer le BLE des 2 prises)");
    Serial.println("########################################################################################################################");

    waitUserStep("DÉMARRAGE EXP 25-1",
                 "Branchez VÉLO et THÉOULE chacune sur une prise indépendante de votre multiprise.",
                 "Nous allons tester VÉLO (HW 3.0) en premier, puis THÉOULE (HW 2.0) en second.");

    // Partie A : Vélo (HW 3.0)
    runTimerLifecycleOnPlug("VELO (HW 3.0)", MAC_VELO_HW3, g_sumVelo);

    waitUserStep("TRANSITION VERS PARTIE B : THÉOULE (HW 2.0)",
                 "L'audit de VÉLO (HW 3.0) est terminé ! Nous passons maintenant à THÉOULE (HW 2.0).",
                 "Préparez-vous à débrancher THÉOULE 10 secondes à l'étape suivante.");

    // Partie B : Théoule (HW 2.0)
    runTimerLifecycleOnPlug("THEOULE (HW 2.0)", MAC_THEOULE_HW2, g_sumTheoule);

    // Tableau comparatif final
    printFinalComparativeReport();

    waitUserStep("FIN DE L'EXPÉRIENCE 25-1",
                 "Copiez le journal complet ci-dessus pour analyse.",
                 "Appuyez sur [Entrée] ou [BOOT] uniquement si vous souhaitez relancer toute l'expérience.");
}
