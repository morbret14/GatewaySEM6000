/**
 * @file SEMControlTower.cpp
 * @brief Implémentation de la Couche 3 SEMControlTower v0.1.1 (Radar Passif & Piste BLE Unique).
 *        - v0.1.1 : Suppression du sondage aveugle SONDE_5MIN (contre-productif sur SEM6000 mono-connexion),
 *                   neutralisation du temps d'aveuglement GATT + fenêtre de ré-écoute Radar POST_GATT_RADAR_GRACE_MS (1.8 s),
 *                   et stabilisation métrologique post-réveil portée à 1200 ms (lecture directe 230 V dès PRIO3_WAKE).
 * @version 0.1.1
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.1 (MANAGED_SEM6000_VERSION_HEX >= 0x000201)
 */

#include "SEMControlTower.h"
#include <cstring>
#include <cstdio>

namespace {
// Garde RAII sur section critique FreeRTOS ESP32-S3 (GEMINI.md Section 5.B)
class TowerSpinLockGuard {
public:
    explicit TowerSpinLockGuard(portMUX_TYPE* mux) : m_mux(mux) {
        portENTER_CRITICAL(m_mux);
    }
    ~TowerSpinLockGuard() {
        portEXIT_CRITICAL(m_mux);
    }
    TowerSpinLockGuard(const TowerSpinLockGuard&) = delete;
    TowerSpinLockGuard& operator=(const TowerSpinLockGuard&) = delete;
private:
    portMUX_TYPE* m_mux;
};

static uint8_t hexNibble(char c) {
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (uint8_t)(c - 'A' + 10);
    return 0xFF;
}
} // namespace

SEMControlTower::SEMControlTower(uint32_t nominalPollPeriodMs, uint32_t radarSilenceThresholdMs)
    : m_radarMux(portMUX_INITIALIZER_UNLOCKED),
      m_scanCallbacks(this),
      m_pScan(nullptr),
      m_begun(false),
      m_radarActive(false),
      m_pollPeriodMs(nominalPollPeriodMs >= 5000UL ? nominalPollPeriodMs : 5000UL),
      m_radarSilenceThresholdMs(radarSilenceThresholdMs >= 2000UL ? radarSilenceThresholdMs : 8000UL),
      m_lastCacheCleanupMs(0),
      m_radarResumedAtMs(0),
      m_rrCursor(0),
      m_managedCount(0),
      m_totalBleFrames(0),
      m_totalSemFrames(0),
      m_managedEchoes(0),
      m_bogeyEchoes(0),
      m_gattLandings(0),
      m_radarSkips(0) {
    memset(m_slots, 0, sizeof(m_slots));
    memset(m_bogeys, 0, sizeof(m_bogeys));
}

SEMControlTower::~SEMControlTower() {
    stopPassiveRadar();
}

bool SEMControlTower::parseMacStringToLsb(const char* macStr, uint8_t outLsb[6]) {
    if (!macStr) return false;
    uint8_t msb[6] = {0};
    size_t byteIdx = 0;
    const char* p = macStr;

    while (*p != '\0' && byteIdx < 6) {
        if (*p == ':' || *p == '-') {
            p++;
            continue;
        }
        uint8_t hi = hexNibble(p[0]);
        uint8_t lo = (p[0] != '\0') ? hexNibble(p[1]) : 0xFF;
        if (hi == 0xFF || lo == 0xFF) return false;
        msb[byteIdx++] = (uint8_t)((hi << 4) | lo);
        p += 2;
    }
    if (byteIdx != 6) return false;

    // Ordre filaire NimBLE (LSB-first) : inverse de la notation humaine "AA:BB:CC:DD:EE:FF"
    for (int i = 0; i < 6; i++) {
        outLsb[i] = msb[5 - i];
    }
    return true;
}

void SEMControlTower::formatLsbToMacString(const uint8_t lsb[6], char outStr[18]) {
    snprintf(outStr, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             (unsigned)lsb[5], (unsigned)lsb[4], (unsigned)lsb[3],
             (unsigned)lsb[2], (unsigned)lsb[1], (unsigned)lsb[0]);
}

/**
 * @brief Parcourt les structures AD brutes d'un paquet BLE sans aucune allocation mémoire :
 *        Authentifie à 100 % une Voltcraft SEM6000 si elle possède un bloc Manufacturer Specific Data (0xFF)
 *        de >= 8 octets dont Mfg[2..7] == addrLsb[0..5] (adresse MAC en ordre inversé Little-Endian).
 */
bool SEMControlTower::extractSem6000MfgSignature(const uint8_t* payload,
                                                 size_t payloadLen,
                                                 const uint8_t addrLsb[6],
                                                 uint8_t outMfgHdr[2],
                                                 bool& outIsHw3) {
    if (!payload || payloadLen < 10) return false;

    size_t pos = 0;
    while (pos < payloadLen) {
        uint8_t adLen = payload[pos];
        if (adLen == 0) break;
        if (pos + 1 + adLen > payloadLen) break;

        uint8_t adType = payload[pos + 1];
        const uint8_t* adData = &payload[pos + 2];
        size_t adDataLen = (size_t)(adLen - 1);

        // AD Type 0xFF = Manufacturer Specific Data (8 octets attendus sur SEM6000 : [H0 H1] + [MAC inversée 6 o])
        if (adType == 0xFF && adDataLen >= 8) {
            bool matchMirrorLsb = (memcmp(&adData[2], addrLsb, 6) == 0);
            if (matchMirrorLsb) {
                outMfgHdr[0] = adData[0];
                outMfgHdr[1] = adData[1];
                // 01 18 -> Hardware 2.0 (FW 1.24) | 00 00 -> Hardware 3.0 (FW 1.30)
                outIsHw3 = (adData[0] == 0x00 && adData[1] == 0x00);
                return true;
            }
        }

        pos += (size_t)adLen + 1;
    }
    return false;
}

int SEMControlTower::registerManagedPlug(ManagedSEM6000* plug, uint32_t domoticzFloorWh) {
    if (!plug || m_managedCount >= MAX_MANAGED_PLUGS) {
        return -1;
    }

    uint8_t lsb[6] = {0};
    if (!parseMacStringToLsb(plug->getMacAddress(), lsb)) {
        return -1;
    }

    plug->begin(domoticzFloorWh);

    size_t idx = m_managedCount++;
    ManagedSlot& s = m_slots[idx];
    memset(&s, 0, sizeof(s));
    s.plug        = plug;
    memcpy(s.macLsb, lsb, 6);
    formatLsbToMacString(lsb, s.macStr);
    s.minRssiDbm  = 0;
    s.maxRssiDbm  = -127;
    s.lastRssiDbm = -127;

    return (int)idx;
}

bool SEMControlTower::begin() {
    m_pScan = NimBLEDevice::getScan();
    if (!m_pScan) return false;

    // Configuration Radar Passif (0 % d'émission TX, réceptions continues avec wantDuplicates = true,
    // plafond borné m_maxResults = 48 pour mise à jour en place sans new/delete à chaque trame !)
    m_pScan->setScanCallbacks(&m_scanCallbacks, true);
    m_pScan->setActiveScan(false);
    m_pScan->setDuplicateFilter(0);
    m_pScan->setInterval(80); // Fenêtre radio coopérative 50 % avec le Wi-Fi STA sur l'antenne 2.4 GHz
    m_pScan->setWindow(40);
    m_pScan->setMaxResults(48);

    uint32_t nowMs = millis();
    m_lastCacheCleanupMs = nowMs;

    // Laisser 2.5 s de balayage Radar initial avant le 1er poll afin d'établir d'emblée la carte aérienne !
    for (size_t i = 0; i < m_managedCount; i++) {
        m_slots[i].nextPollDueMs = nowMs + 2500UL + (uint32_t)(i * 2500UL);
    }

    m_begun = true;
    return startPassiveRadar();
}

bool SEMControlTower::startPassiveRadar() {
    if (!m_begun || !m_pScan) return false;
    if (m_pScan->isScanning()) {
        m_radarActive = true;
        return true;
    }

    // Nettoyage préventif périodique du cache interne NimBLE si le voisinage BLE est très dense
    uint32_t nowMs = millis();
    if ((nowMs - m_lastCacheCleanupMs) >= 180000UL) {
        m_pScan->clearResults();
        m_lastCacheCleanupMs = nowMs;
    }

    // duration = 0 (continu en tâche de fond), isContinue = true (réutilise les slots déjà alloués)
    bool started = m_pScan->start(0, true, false);
    m_radarActive = started;
    if (started) {
        m_radarResumedAtMs = nowMs;
    }
    return started;
}

void SEMControlTower::stopPassiveRadar() {
    if (m_pScan && m_pScan->isScanning()) {
        m_pScan->stop();
        delay(25); // Laisse le contrôleur Link Layer clore proprement la fenêtre RX avant connect()
    }
    m_radarActive = false;
}

void SEMControlTower::onBleAdvertisementCore0(const NimBLEAdvertisedDevice* pDev) {
    const uint8_t* addrLsb = pDev->getAddress().getVal();
    const std::vector<uint8_t>& payload = pDev->getPayload();
    int8_t rssi = pDev->getRSSI();
    uint32_t nowMs = millis();

    uint8_t mfgHdr[2] = {0, 0};
    bool isHw3 = false;
    bool isSem6000 = extractSem6000MfgSignature(payload.data(), payload.size(), addrLsb, mfgHdr, isHw3);

    TowerSpinLockGuard lock(&m_radarMux);
    m_totalBleFrames++;
    if (!isSem6000) {
        return;
    }
    m_totalSemFrames++;

    // 1. Est-ce un membre de l'escadrille gérée par cette Tour ?
    for (size_t i = 0; i < m_managedCount; i++) {
        ManagedSlot& s = m_slots[i];
        if (memcmp(s.macLsb, addrLsb, 6) == 0) {
            m_managedEchoes++;
            if (!s.advSeenEver) {
                s.advSeenEver = true;
                s.firstSeenMs = nowMs;
                s.minRssiDbm  = rssi;
                s.maxRssiDbm  = rssi;
                s.emaRssiDbm  = (float)rssi;
            } else {
                if (rssi < s.minRssiDbm) s.minRssiDbm = rssi;
                if (rssi > s.maxRssiDbm) s.maxRssiDbm = rssi;
                s.emaRssiDbm = 0.85f * s.emaRssiDbm + 0.15f * (float)rssi;
            }
            s.advIsHw3    = isHw3;
            s.lastRssiDbm = rssi;
            s.lastSeenMs  = nowMs;
            s.advEchoCount++;

            // Si la prise était déclarée MUETTE AU RADAR, armer immédiatement l'interception Priorité 3 !
            if (s.isRadarSilent && !s.radarWakeupPending) {
                s.radarWakeupPending    = true;
                s.radarWakeupAnnounced  = false;
                s.radarWakeupDetectedMs = nowMs;
            }
            return;
        }
    }

    // 2. Sinon : c'est une CIBLE FURTIVE SEM6000 hors secteur !
    m_bogeyEchoes++;
    int freeIdx = -1;
    int oldestIdx = 0;
    uint32_t oldestMs = UINT32_MAX;

    for (size_t b = 0; b < MAX_BOGEY_TARGETS; b++) {
        if (m_bogeys[b].inUse) {
            if (memcmp(m_bogeys[b].macLsb, addrLsb, 6) == 0) {
                InternalBogey& bg = m_bogeys[b];
                if (rssi < bg.minRssiDbm) bg.minRssiDbm = rssi;
                if (rssi > bg.maxRssiDbm) bg.maxRssiDbm = rssi;
                bg.emaRssiDbm   = 0.85f * bg.emaRssiDbm + 0.15f * (float)rssi;
                bg.lastRssiDbm  = rssi;
                bg.lastSeenMs   = nowMs;
                bg.isHw3        = isHw3;
                bg.mfgHeader[0] = mfgHdr[0];
                bg.mfgHeader[1] = mfgHdr[1];
                bg.echoCount++;
                return;
            }
            if (m_bogeys[b].lastSeenMs < oldestMs) {
                oldestMs  = m_bogeys[b].lastSeenMs;
                oldestIdx = (int)b;
            }
        } else if (freeIdx < 0) {
            freeIdx = (int)b;
        }
    }

    int targetIdx = (freeIdx >= 0) ? freeIdx : oldestIdx;
    InternalBogey& nb = m_bogeys[targetIdx];
    nb.inUse           = true;
    nb.announcePending = true;
    memcpy(nb.macLsb, addrLsb, 6);
    formatLsbToMacString(addrLsb, nb.macStr);
    nb.isHw3           = isHw3;
    nb.mfgHeader[0]    = mfgHdr[0];
    nb.mfgHeader[1]    = mfgHdr[1];
    nb.lastRssiDbm     = rssi;
    nb.minRssiDbm      = rssi;
    nb.maxRssiDbm      = rssi;
    nb.emaRssiDbm      = (float)rssi;
    nb.echoCount       = 1;
    nb.firstSeenMs     = nowMs;
    nb.lastSeenMs      = nowMs;
}

bool SEMControlTower::queueRelayCommand(size_t slotIndex, bool turnOn) {
    if (slotIndex >= m_managedCount) return false;
    m_slots[slotIndex].pendingRelayCmd      = true;
    m_slots[slotIndex].pendingRelayTargetOn = turnOn;
    return true;
}

void SEMControlTower::requestImmediatePollAll() {
    uint32_t nowMs = millis();
    for (size_t i = 0; i < m_managedCount; i++) {
        m_slots[i].nextPollDueMs    = nowMs + (uint32_t)(i * 200UL);
        m_slots[i].silentSkipLogged = false;
    }
}

void SEMControlTower::setNominalPollPeriodMs(uint32_t periodMs) {
    m_pollPeriodMs = (periodMs >= 5000UL) ? periodMs : 5000UL;
    uint32_t nowMs = millis();
    for (size_t i = 0; i < m_managedCount; i++) {
        if (m_slots[i].nextPollDueMs > nowMs + m_pollPeriodMs) {
            m_slots[i].nextPollDueMs = nowMs + (uint32_t)(i * 1500UL);
        }
    }
}

size_t SEMControlTower::countPendingAnomalies() const {
    size_t cnt = 0;
    for (size_t i = 0; i < m_managedCount; i++) {
        if (m_slots[i].plug && m_slots[i].plug->needsUserDecision()) {
            cnt++;
        }
    }
    return cnt;
}

bool SEMControlTower::acknowledgeAnomaly(size_t slotIndex) {
    if (slotIndex >= m_managedCount || !m_slots[slotIndex].plug) {
        return false;
    }
    return m_slots[slotIndex].plug->acknowledgeAnomaly();
}

size_t SEMControlTower::acknowledgeAllAnomalies() {
    size_t cleared = 0;
    for (size_t i = 0; i < m_managedCount; i++) {
        if (m_slots[i].plug && m_slots[i].plug->needsUserDecision()) {
            if (m_slots[i].plug->acknowledgeAnomaly()) {
                cleared++;
            }
        }
    }
    return cleared;
}

bool SEMControlTower::tick(const struct tm& espTime, TowerTickEvent& outEvent) {
    memset(&outEvent, 0, sizeof(outEvent));
    if (!m_begun) return false;

    uint32_t nowMs = millis();

    // -------------------------------------------------------------------------
    // A. Remontée instantanée d'une nouvelle Cible Furtive débusquée sur Core 0
    // -------------------------------------------------------------------------
    {
        TowerSpinLockGuard lock(&m_radarMux);
        for (size_t b = 0; b < MAX_BOGEY_TARGETS; b++) {
            if (m_bogeys[b].inUse && m_bogeys[b].announcePending) {
                m_bogeys[b].announcePending = false;
                outEvent.type        = TOWER_EVENT_BOGEY_DISCOVERED;
                outEvent.slotIndex   = b;
                strncpy(outEvent.targetLabel, "CIBLE HORS SECTEUR", sizeof(outEvent.targetLabel) - 1);
                strncpy(outEvent.targetMac, m_bogeys[b].macStr, sizeof(outEvent.targetMac) - 1);
                outEvent.targetIsHw3 = m_bogeys[b].isHw3;
                outEvent.radarRssiDbm= m_bogeys[b].lastRssiDbm;
                return true;
            }
        }

        // Notification immédiate dès le 1er bip de retour d'une prise gérée qui était muette
        for (size_t i = 0; i < m_managedCount; i++) {
            ManagedSlot& s = m_slots[i];
            if (s.radarWakeupPending && !s.radarWakeupAnnounced) {
                s.radarWakeupAnnounced = true;
                outEvent.type        = TOWER_EVENT_RADAR_WAKEUP_SEEN;
                outEvent.slotIndex   = i;
                strncpy(outEvent.targetLabel, s.plug->getLabel(), sizeof(outEvent.targetLabel) - 1);
                strncpy(outEvent.targetMac, s.macStr, sizeof(outEvent.targetMac) - 1);
                outEvent.targetIsHw3 = s.advIsHw3;
                outEvent.radarRssiDbm= s.lastRssiDbm;
                return true;
            }
        }
    }

    if (m_managedCount == 0) {
        startPassiveRadar();
        return false;
    }

    // -------------------------------------------------------------------------
    // B. Sélection du prochain appareil autorisé à atterrir sur la piste BLE
    // -------------------------------------------------------------------------
    int chosenSlot = -1;
    TowerLandingReason chosenReason = TOWER_REASON_NONE;

    // PRIORITÉ 1 : Commande relais ON/OFF immédiate
    for (size_t i = 0; i < m_managedCount; i++) {
        if (m_slots[i].pendingRelayCmd) {
            chosenSlot   = (int)i;
            chosenReason = TOWER_REASON_RELAY_CMD;
            break;
        }
    }

    // PRIORITÉ 2 : Débouclage prioritaire de ZONE_GRISE dès que T_ESP32 est sorti de 58:30..00:29
    if (chosenSlot < 0 && !ManagedSEM6000::isEspTimeInPreBasculeWindow(espTime)) {
        for (size_t k = 0; k < m_managedCount; k++) {
            size_t idx = (m_rrCursor + k) % m_managedCount;
            ManagedSlot& s = m_slots[idx];
            if (s.plug->isInGreyZonePriority() && (int32_t)(nowMs - s.nextPollDueMs) >= 0) {
                bool seenRecently = false;
                {
                    TowerSpinLockGuard lock(&m_radarMux);
                    seenRecently = s.advSeenEver && ((nowMs - s.lastSeenMs) <= m_radarSilenceThresholdMs);
                }
                if (seenRecently) {
                    chosenSlot   = (int)idx;
                    chosenReason = TOWER_REASON_GREY_ZONE;
                    break;
                }
            }
        }
    }

    // PRIORITÉ 3 : Interception éclair au retour secteur d'une prise qui était muette !
    if (chosenSlot < 0) {
        for (size_t k = 0; k < m_managedCount; k++) {
            size_t idx = (m_rrCursor + k) % m_managedCount;
            ManagedSlot& s = m_slots[idx];
            bool wakeupReady = false;
            {
                TowerSpinLockGuard lock(&m_radarMux);
                if (s.radarWakeupPending && (nowMs - s.radarWakeupDetectedMs) >= BOOT_SETTLE_AFTER_WAKEUP_MS) {
                    wakeupReady = true;
                }
            }
            if (wakeupReady) {
                chosenSlot   = (int)idx;
                chosenReason = TOWER_REASON_RADAR_WAKEUP;
                break;
            }
        }
    }

    // PRIORITÉ 4 : Scrutation périodique nominale (filtrée par le Coupe-Circuit Radar !)
    if (chosenSlot < 0) {
        for (size_t k = 0; k < m_managedCount; k++) {
            size_t idx = (m_rrCursor + k) % m_managedCount;
            ManagedSlot& s = m_slots[idx];
            if ((int32_t)(nowMs - s.nextPollDueMs) < 0) {
                continue;
            }

            bool seenRecently = false;
            int8_t lastRssi   = -127;
            bool advHw3       = false;
            {
                TowerSpinLockGuard lock(&m_radarMux);
                seenRecently = s.advSeenEver && ((nowMs - s.lastSeenMs) <= m_radarSilenceThresholdMs);
                lastRssi     = s.lastRssiDbm;
                advHw3       = s.advIsHw3;
            }

            if (seenRecently) {
                chosenSlot   = (int)idx;
                chosenReason = TOWER_REASON_SCHEDULED_POLL;
                break;
            }

            // Si le Radar vient tout juste de rouvrir les yeux après un atterrissage GATT sur une autre prise,
            // accorder au moins POST_GATT_RADAR_GRACE_MS (1.8 s = 15 à 30 bips d'opportunité) avant de déclarer muette !
            if (m_radarActive && (nowMs - m_radarResumedAtMs) < POST_GATT_RADAR_GRACE_MS) {
                continue;
            }

            // COUPE-CIRCUIT RADAR ACTIF : tant que la prise n'émet aucun bip d'advertising (débranchée ou occupée
            // par une connexion tierce), connect() échouerait à 100 % -> on épargne 5000 ms de blocage de piste !
            s.isRadarSilent = true;
            s.skippedByRadarCount++;
            m_radarSkips++;
            s.nextPollDueMs = nowMs + m_pollPeriodMs;

            if (!s.silentSkipLogged) {
                s.silentSkipLogged   = true;
                outEvent.type        = TOWER_EVENT_SKIPPED_SILENT;
                outEvent.reason      = TOWER_REASON_SCHEDULED_POLL;
                outEvent.slotIndex   = idx;
                strncpy(outEvent.targetLabel, s.plug->getLabel(), sizeof(outEvent.targetLabel) - 1);
                strncpy(outEvent.targetMac, s.macStr, sizeof(outEvent.targetMac) - 1);
                outEvent.targetIsHw3 = advHw3;
                outEvent.radarRssiDbm= lastRssi;
                startPassiveRadar();
                return true;
            }
        }
    }

    // Si aucun atterrissage n'est requis, s'assurer que le Radar Passif tourne et rendre la main immédiatement
    if (chosenSlot < 0) {
        startPassiveRadar();
        return false;
    }

    // -------------------------------------------------------------------------
    // C. SÉQUENCE D'ATTERRISSAGE GATT SUR LA PISTE UNIQUE :
    //    Stop Radar -> Opération GATT -> Reprise immédiate du Radar Passif
    // -------------------------------------------------------------------------
    ManagedSlot& slot = m_slots[chosenSlot];
    m_rrCursor = ((size_t)chosenSlot + 1) % m_managedCount;

    int8_t snapRssi     = -127;
    bool snapHw3        = slot.plug->isHardwareV3();
    uint32_t wakeupT0Ms = 0;
    {
        TowerSpinLockGuard lock(&m_radarMux);
        snapRssi   = slot.lastRssiDbm;
        snapHw3    = slot.advSeenEver ? slot.advIsHw3 : snapHw3;
        wakeupT0Ms = slot.radarWakeupDetectedMs;
    }

    stopPassiveRadar();
    uint32_t tLandStart = millis();
    m_gattLandings++;

    strncpy(outEvent.targetLabel, slot.plug->getLabel(), sizeof(outEvent.targetLabel) - 1);
    strncpy(outEvent.targetMac, slot.macStr, sizeof(outEvent.targetMac) - 1);
    outEvent.slotIndex   = (size_t)chosenSlot;
    outEvent.reason      = chosenReason;
    outEvent.radarRssiDbm= snapRssi;

    if (chosenReason == TOWER_REASON_RELAY_CMD) {
        bool targetOn = slot.pendingRelayTargetOn;
        slot.pendingRelayCmd = false;

        bool cmdOk = slot.plug->setRelayStateImmediate(targetOn);
        uint32_t tLandEnd = millis();

        outEvent.type                = TOWER_EVENT_RELAY_EXECUTED;
        outEvent.targetIsHw3         = snapHw3;
        outEvent.relayCommandSuccess = cmdOk;
        outEvent.relayTargetState    = targetOn;
        outEvent.landingDurationMs   = tLandEnd - tLandStart;

        // Neutraliser la durée d'aveuglement GATT sur l'âge Radar des autres prises gérées actives
        {
            TowerSpinLockGuard lock(&m_radarMux);
            for (size_t i = 0; i < m_managedCount; i++) {
                if (m_slots[i].advSeenEver && !m_slots[i].isRadarSilent && m_slots[i].lastSeenMs >= tLandStart - m_radarSilenceThresholdMs) {
                    if (m_slots[i].lastSeenMs < tLandEnd) {
                        m_slots[i].lastSeenMs += outEvent.landingDurationMs;
                        if (m_slots[i].lastSeenMs > tLandEnd) m_slots[i].lastSeenMs = tLandEnd;
                    }
                }
            }
        }

        // Programmer un poll complet juste derrière (dans 1.2 s) pour rafraîchir les Watts et l'état
        slot.nextPollDueMs = tLandEnd + 1200UL;
        startPassiveRadar();
        return true;
    }

    // Atterrissage de relevé complet (pollCycle Couche 2)
    struct tm freshEsp = espTime;
    getLocalTime(&freshEsp, 20);

    bool pollOk = slot.plug->pollCycle(freshEsp, outEvent.pollReport, 0);
    uint32_t tLandEnd = millis();

    outEvent.type              = TOWER_EVENT_POLL_COMPLETED;
    outEvent.pollReport.pollSuccess = pollOk;
    outEvent.targetIsHw3       = pollOk ? outEvent.pollReport.isHw3 : snapHw3;
    outEvent.landingDurationMs = tLandEnd - tLandStart;

    if (chosenReason == TOWER_REASON_RADAR_WAKEUP && wakeupT0Ms > 0) {
        outEvent.wakeupReactionMs = tLandEnd - wakeupT0Ms;
    }

    {
        TowerSpinLockGuard lock(&m_radarMux);
        slot.radarWakeupPending   = false;
        slot.radarWakeupAnnounced = false;
        if (pollOk) {
            // Rafraîchir lastSeenMs de la prise qui vient d'atterrir (muette pendant sa propre session GATT)
            slot.lastSeenMs  = tLandEnd;
            slot.advSeenEver = true;
        }
        // Neutraliser la durée d'aveuglement GATT (stopPassiveRadar -> startPassiveRadar) pour les autres prises actives !
        for (size_t i = 0; i < m_managedCount; i++) {
            if ((int)i == chosenSlot) continue;
            if (m_slots[i].advSeenEver && !m_slots[i].isRadarSilent) {
                uint32_t credited = m_slots[i].lastSeenMs + outEvent.landingDurationMs;
                m_slots[i].lastSeenMs = (credited > tLandEnd) ? tLandEnd : credited;
            }
        }
    }

    if (pollOk) {
        if (slot.isRadarSilent && chosenReason == TOWER_REASON_RADAR_WAKEUP) {
            slot.radarWakeupCount++;
        }
        slot.isRadarSilent    = false;
        slot.silentSkipLogged = false;

        if (outEvent.pollReport.inGreyZonePriority) {
            slot.nextPollDueMs = tLandEnd + GREY_ZONE_RETRY_INTERVAL_MS;
        } else {
            slot.nextPollDueMs = tLandEnd + m_pollPeriodMs;
        }
    } else {
        // Échec GATT (ex: prise débranchée juste avant connect ou occupée par un tiers)
        slot.isRadarSilent = true;
        slot.nextPollDueMs = tLandEnd + m_pollPeriodMs;
    }

    startPassiveRadar();
    return true;
}

bool SEMControlTower::getManagedSlotStatus(size_t index, TowerManagedStatus& outStatus) const {
    memset(&outStatus, 0, sizeof(outStatus));
    if (index >= m_managedCount) return false;

    uint32_t nowMs = millis();
    const ManagedSlot& s = m_slots[index];

    outStatus.registered          = true;
    strncpy(outStatus.label, s.plug->getLabel(), sizeof(outStatus.label) - 1);
    strncpy(outStatus.mac, s.macStr, sizeof(outStatus.mac) - 1);
    outStatus.isRadarSilent       = s.isRadarSilent;
    outStatus.nextPollInMs        = (nowMs < s.nextPollDueMs) ? (s.nextPollDueMs - nowMs) : 0;
    outStatus.skippedByRadarCount = s.skippedByRadarCount;
    outStatus.radarWakeupCount    = s.radarWakeupCount;
    outStatus.perpetualIndexWh    = s.plug->getPerpetualIndexWh();
    outStatus.inGreyZone          = s.plug->isInGreyZonePriority();
    outStatus.needsDecision       = s.plug->needsUserDecision();

    {
        TowerSpinLockGuard lock(&m_radarMux);
        outStatus.advSeenEver   = s.advSeenEver;
        outStatus.advIsHw3      = s.advIsHw3;
        outStatus.lastRssiDbm   = s.lastRssiDbm;
        outStatus.avgRssiDbm    = s.emaRssiDbm;
        outStatus.minRssiDbm    = s.minRssiDbm;
        outStatus.maxRssiDbm    = s.maxRssiDbm;
        outStatus.advEchoCount  = s.advEchoCount;
        outStatus.lastSeenAgeMs = s.advSeenEver ? (nowMs - s.lastSeenMs) : UINT32_MAX;
    }
    return true;
}

void SEMControlTower::getBogeyTargetsSnapshot(TowerBogeyTarget outBogeys[], size_t maxItems, size_t& outCount) const {
    outCount = 0;
    if (!outBogeys || maxItems == 0) return;

    uint32_t nowMs = millis();
    TowerSpinLockGuard lock(&m_radarMux);

    for (size_t b = 0; b < MAX_BOGEY_TARGETS && outCount < maxItems; b++) {
        if (!m_bogeys[b].inUse) continue;
        const InternalBogey& src = m_bogeys[b];
        TowerBogeyTarget& dst    = outBogeys[outCount++];

        dst.inUse         = true;
        strncpy(dst.mac, src.macStr, sizeof(dst.mac) - 1);
        dst.mac[sizeof(dst.mac) - 1] = '\0';
        dst.isHw3         = src.isHw3;
        dst.mfgHeader[0]  = src.mfgHeader[0];
        dst.mfgHeader[1]  = src.mfgHeader[1];
        dst.lastRssiDbm   = src.lastRssiDbm;
        dst.avgRssiDbm    = src.emaRssiDbm;
        dst.minRssiDbm    = src.minRssiDbm;
        dst.maxRssiDbm    = src.maxRssiDbm;
        dst.echoCount     = src.echoCount;
        dst.firstSeenMs   = src.firstSeenMs;
        dst.lastSeenMs    = src.lastSeenMs;
        dst.lastSeenAgeMs = nowMs - src.lastSeenMs;
    }
}

void SEMControlTower::getRadarStats(TowerRadarStats& outStats) const {
    memset(&outStats, 0, sizeof(outStats));
    outStats.radarCurrentlyScanning = m_radarActive && (m_pScan != nullptr) && m_pScan->isScanning();
    outStats.gattLandingsCount      = m_gattLandings;
    outStats.radarSkipsCount        = m_radarSkips;
    outStats.savedRunwayMsEstimate  = m_radarSkips * TIMEOUT_SAVED_PER_SKIP_MS;

    TowerSpinLockGuard lock(&m_radarMux);
    outStats.totalBleFramesInspected  = m_totalBleFrames;
    outStats.totalSem6000FramesMatched= m_totalSemFrames;
    outStats.managedEchoesTotal       = m_managedEchoes;
    outStats.bogeyEchoesTotal         = m_bogeyEchoes;

    uint32_t uniqueBogeys = 0;
    for (size_t b = 0; b < MAX_BOGEY_TARGETS; b++) {
        if (m_bogeys[b].inUse) uniqueBogeys++;
    }
    outStats.bogeyUniqueCount = uniqueBogeys;
}
