/**
 * @file SEMControlTower.cpp
 * @brief Implémentation de la Couche 3 SEMControlTower v0.2.1 :
 *        - Terminologie technique sobre et standardisée (Pool géré, Prises hors pool / non assignées,
 *          Scan passif BLE type sonar 0 % TX, Canal BLE et Sessions GATT).
 *        - Modes opératoires pilotables : Nominal, Pause GATT temporisée (TTL auto-expirant),
 *          Sommeil / Réserve dormante auto-réveillable (extinction BLE totale, autorisée uniquement si pool vide).
 * @version 0.2.1
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.1 (MANAGED_SEM6000_VERSION_HEX >= 0x000201)
 */

#include "SEMControlTower.h"
#include <cstring>
#include <cstdio>

namespace {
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

SEMControlTower::SEMControlTower(uint32_t nominalPollPeriodMs, uint32_t advSilenceThresholdMs)
    : m_scanMux(portMUX_INITIALIZER_UNLOCKED),
      m_scanCallbacks(this),
      m_pScan(nullptr),
      m_begun(false),
      m_passiveScanActive(false),
      m_operatingMode(TOWER_MODE_NOMINAL),
      m_pauseStartedMs(0),
      m_pauseDurationMs(DEFAULT_PAUSE_GATT_TTL_MS),
      m_modeChangePendingEvent(false),
      m_pollPeriodMs(nominalPollPeriodMs >= 5000UL ? nominalPollPeriodMs : 5000UL),
      m_advSilenceThresholdMs(advSilenceThresholdMs >= 2000UL ? advSilenceThresholdMs : 8000UL),
      m_lastCacheCleanupMs(0),
      m_scanResumedAtMs(0),
      m_rrCursor(0),
      m_managedCount(0),
      m_totalBleFrames(0),
      m_totalSemFrames(0),
      m_managedAdvFrames(0),
      m_unassignedAdvFrames(0),
      m_gattSessionCount(0),
      m_skippedSilentTotal(0) {
    memset(m_slots, 0, sizeof(m_slots));
    memset(m_unassigned, 0, sizeof(m_unassigned));
}

SEMControlTower::~SEMControlTower() {
    stopPassiveScan();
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

        if (adType == 0xFF && adDataLen >= 8) {
            if (memcmp(&adData[2], addrLsb, 6) == 0) {
                outMfgHdr[0] = adData[0];
                outMfgHdr[1] = adData[1];
                outIsHw3     = (adData[0] == 0x00 && adData[1] == 0x00);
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
    ManagedPlugSlot& s = m_slots[idx];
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

    m_pScan->setScanCallbacks(&m_scanCallbacks, true);
    m_pScan->setActiveScan(false);
    m_pScan->setDuplicateFilter(0);
    m_pScan->setInterval(80);
    m_pScan->setWindow(40);
    m_pScan->setMaxResults(48);

    uint32_t nowMs = millis();
    m_lastCacheCleanupMs = nowMs;

    for (size_t i = 0; i < m_managedCount; i++) {
        m_slots[i].nextPollDueMs = nowMs + 2500UL + (uint32_t)(i * 2500UL);
    }

    m_begun = true;
    if (m_operatingMode == TOWER_MODE_STANDBY_SPARE) {
        stopPassiveScan();
        return true;
    }
    return startPassiveScan();
}

bool SEMControlTower::startPassiveScan() {
    if (!m_begun || !m_pScan) return false;
    if (m_pScan->isScanning()) {
        m_passiveScanActive = true;
        return true;
    }

    uint32_t nowMs = millis();
    if ((nowMs - m_lastCacheCleanupMs) >= 180000UL) {
        m_pScan->clearResults();
        m_lastCacheCleanupMs = nowMs;
    }

    bool started = m_pScan->start(0, true, false);
    m_passiveScanActive = started;
    if (started) {
        m_scanResumedAtMs = nowMs;
    }
    return started;
}

void SEMControlTower::stopPassiveScan() {
    if (m_pScan && m_pScan->isScanning()) {
        m_pScan->stop();
        delay(25);
    }
    m_passiveScanActive = false;
}

bool SEMControlTower::setOperatingMode(TowerOperatingMode mode, uint32_t pauseTtlMs) {
    if (mode == TOWER_MODE_STANDBY_SPARE && m_managedCount > 0) {
        return false; // Sécurité matérielle : mise en sommeil refusée tant que le pool géré n'est pas vide
    }

    TowerOperatingMode prevMode = m_operatingMode;
    m_operatingMode = mode;

    if (mode == TOWER_MODE_STANDBY_SPARE) {
        m_pauseStartedMs = 0;
        stopPassiveScan(); // Sommeil / réserve dormante : extinction complète du scan BLE
        return true;
    }

    if (mode == TOWER_MODE_PAUSE_GATT_TTL) {
        m_pauseStartedMs  = millis();
        m_pauseDurationMs = (pauseTtlMs >= 10000UL) ? pauseTtlMs : DEFAULT_PAUSE_GATT_TTL_MS;
    } else {
        m_pauseStartedMs  = 0;
        if (mode == TOWER_MODE_NOMINAL) {
            requestImmediatePollAll();
        }
    }

    if (m_begun && prevMode == TOWER_MODE_STANDBY_SPARE) {
        startPassiveScan(); // Réveil radio immédiat en sortie de sommeil
    }
    return true;
}

uint32_t SEMControlTower::getRemainingPauseSec() const {
    if (m_operatingMode != TOWER_MODE_PAUSE_GATT_TTL) return 0;
    uint32_t elapsedMs = millis() - m_pauseStartedMs;
    if (elapsedMs >= m_pauseDurationMs) return 0;
    return (m_pauseDurationMs - elapsedMs + 999UL) / 1000UL;
}

void SEMControlTower::onBleAdvertisementCore0(const NimBLEAdvertisedDevice* pDev) {
    const uint8_t* addrLsb = pDev->getAddress().getVal();
    const std::vector<uint8_t>& payload = pDev->getPayload();
    int8_t rssi = pDev->getRSSI();
    uint32_t nowMs = millis();

    uint8_t mfgHdr[2] = {0, 0};
    bool isHw3 = false;
    bool isSem6000 = extractSem6000MfgSignature(payload.data(), payload.size(), addrLsb, mfgHdr, isHw3);

    TowerSpinLockGuard lock(&m_scanMux);
    m_totalBleFrames++;
    if (!isSem6000) {
        return;
    }
    m_totalSemFrames++;

    // 1. Prise appartenant au pool géré par cette Tour
    for (size_t i = 0; i < m_managedCount; i++) {
        ManagedPlugSlot& s = m_slots[i];
        if (memcmp(s.macLsb, addrLsb, 6) == 0) {
            m_managedAdvFrames++;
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
            s.advFrameCount++;

            if (s.isAdvSilent && !s.advReturnPending) {
                s.advReturnPending    = true;
                s.advReturnAnnounced  = false;
                s.advReturnDetectedMs = nowMs;
            }
            return;
        }
    }

    // 2. Prise SEM6000 hors pool (non assignée à cette Tour)
    m_unassignedAdvFrames++;
    int freeIdx = -1;
    int oldestIdx = 0;
    uint32_t oldestMs = UINT32_MAX;

    for (size_t u = 0; u < MAX_UNASSIGNED_PLUGS; u++) {
        if (m_unassigned[u].inUse) {
            if (memcmp(m_unassigned[u].macLsb, addrLsb, 6) == 0) {
                UnassignedPlugEntry& up = m_unassigned[u];
                if (rssi < up.minRssiDbm) up.minRssiDbm = rssi;
                if (rssi > up.maxRssiDbm) up.maxRssiDbm = rssi;
                up.emaRssiDbm   = 0.85f * up.emaRssiDbm + 0.15f * (float)rssi;
                up.lastRssiDbm  = rssi;
                up.lastSeenMs   = nowMs;
                up.isHw3        = isHw3;
                up.mfgHeader[0] = mfgHdr[0];
                up.mfgHeader[1] = mfgHdr[1];
                up.advFrameCount++;
                return;
            }
            if (m_unassigned[u].lastSeenMs < oldestMs) {
                oldestMs  = m_unassigned[u].lastSeenMs;
                oldestIdx = (int)u;
            }
        } else if (freeIdx < 0) {
            freeIdx = (int)u;
        }
    }

    int targetIdx = (freeIdx >= 0) ? freeIdx : oldestIdx;
    UnassignedPlugEntry& nu = m_unassigned[targetIdx];
    nu.inUse           = true;
    nu.announcePending = true;
    memcpy(nu.macLsb, addrLsb, 6);
    formatLsbToMacString(addrLsb, nu.macStr);
    nu.isHw3           = isHw3;
    nu.mfgHeader[0]    = mfgHdr[0];
    nu.mfgHeader[1]    = mfgHdr[1];
    nu.lastRssiDbm     = rssi;
    nu.minRssiDbm      = rssi;
    nu.maxRssiDbm      = rssi;
    nu.emaRssiDbm      = (float)rssi;
    nu.advFrameCount   = 1;
    nu.firstSeenMs     = nowMs;
    nu.lastSeenMs      = nowMs;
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

    // En sommeil (réserve dormante auto-réveillable) : radio BLE maintenue totalement au repos
    if (m_operatingMode == TOWER_MODE_STANDBY_SPARE) {
        if (m_passiveScanActive || (m_pScan && m_pScan->isScanning())) {
            stopPassiveScan();
        }
        return false;
    }

    uint32_t nowMs = millis();

    // -------------------------------------------------------------------------
    // A. Gestion de l'expiration automatique du mode Pause GATT (TTL)
    // -------------------------------------------------------------------------
    if (m_operatingMode == TOWER_MODE_PAUSE_GATT_TTL && (nowMs - m_pauseStartedMs) >= m_pauseDurationMs) {
        m_operatingMode = TOWER_MODE_NOMINAL;
        m_pauseStartedMs = 0;
        requestImmediatePollAll();
        outEvent.type    = TOWER_EVENT_OP_MODE_CHANGED;
        outEvent.newMode = TOWER_MODE_NOMINAL;
        startPassiveScan();
        return true;
    }

    // -------------------------------------------------------------------------
    // B. Remontée des détections passives enregistrées sur Core 0
    // -------------------------------------------------------------------------
    {
        TowerSpinLockGuard lock(&m_scanMux);
        for (size_t u = 0; u < MAX_UNASSIGNED_PLUGS; u++) {
            if (m_unassigned[u].inUse && m_unassigned[u].announcePending) {
                m_unassigned[u].announcePending = false;
                outEvent.type        = TOWER_EVENT_UNASSIGNED_SEEN;
                outEvent.slotIndex   = u;
                strncpy(outEvent.targetLabel, "PRISE HORS POOL", sizeof(outEvent.targetLabel) - 1);
                strncpy(outEvent.targetMac, m_unassigned[u].macStr, sizeof(outEvent.targetMac) - 1);
                outEvent.targetIsHw3 = m_unassigned[u].isHw3;
                outEvent.advRssiDbm  = m_unassigned[u].lastRssiDbm;
                return true;
            }
        }

        if (m_operatingMode == TOWER_MODE_NOMINAL) {
            for (size_t i = 0; i < m_managedCount; i++) {
                ManagedPlugSlot& s = m_slots[i];
                if (s.advReturnPending && !s.advReturnAnnounced) {
                    s.advReturnAnnounced = true;
                    outEvent.type        = TOWER_EVENT_ADV_RETURN_SEEN;
                    outEvent.slotIndex   = i;
                    strncpy(outEvent.targetLabel, s.plug->getLabel(), sizeof(outEvent.targetLabel) - 1);
                    strncpy(outEvent.targetMac, s.macStr, sizeof(outEvent.targetMac) - 1);
                    outEvent.targetIsHw3 = s.advIsHw3;
                    outEvent.advRssiDbm  = s.lastRssiDbm;
                    return true;
                }
            }
        }
    }

    // Si le pool est vide OU si les sessions GATT sont suspendues (Pause Maintenance / Veille Secours) :
    // le scan passif BLE reste actif en continu et aucune connexion GATT n'est initiée.
    if (m_managedCount == 0 || m_operatingMode != TOWER_MODE_NOMINAL) {
        startPassiveScan();
        return false;
    }

    // -------------------------------------------------------------------------
    // C. Arbitrage de la prochaine session GATT sur le canal BLE local
    // -------------------------------------------------------------------------
    int chosenSlot = -1;
    TowerSessionReason chosenReason = TOWER_REASON_NONE;

    // PRIORITÉ 1 : Commande relais ON/OFF immédiate
    for (size_t i = 0; i < m_managedCount; i++) {
        if (m_slots[i].pendingRelayCmd) {
            chosenSlot   = (int)i;
            chosenReason = TOWER_REASON_RELAY_CMD;
            break;
        }
    }

    // PRIORITÉ 2 : Débouclage prioritaire de ZONE_GRISE dès T_ESP32 >= HH:00:30
    if (chosenSlot < 0 && !ManagedSEM6000::isEspTimeInPreBasculeWindow(espTime)) {
        for (size_t k = 0; k < m_managedCount; k++) {
            size_t idx = (m_rrCursor + k) % m_managedCount;
            ManagedPlugSlot& s = m_slots[idx];
            if (s.plug->isInGreyZonePriority() && (int32_t)(nowMs - s.nextPollDueMs) >= 0) {
                bool seenRecently = false;
                {
                    TowerSpinLockGuard lock(&m_scanMux);
                    seenRecently = s.advSeenEver && ((nowMs - s.lastSeenMs) <= m_advSilenceThresholdMs);
                }
                if (seenRecently) {
                    chosenSlot   = (int)idx;
                    chosenReason = TOWER_REASON_GREY_ZONE;
                    break;
                }
            }
        }
    }

    // PRIORITÉ 3 : Reprise prioritaire sur retour d'annonces BLE d'une prise précédemment silencieuse
    if (chosenSlot < 0) {
        for (size_t k = 0; k < m_managedCount; k++) {
            size_t idx = (m_rrCursor + k) % m_managedCount;
            ManagedPlugSlot& s = m_slots[idx];
            bool returnReady = false;
            {
                TowerSpinLockGuard lock(&m_scanMux);
                if (s.advReturnPending && (nowMs - s.advReturnDetectedMs) >= BOOT_SETTLE_AFTER_RETURN_MS) {
                    returnReady = true;
                }
            }
            if (returnReady) {
                chosenSlot   = (int)idx;
                chosenReason = TOWER_REASON_ADV_RETURN;
                break;
            }
        }
    }

    // PRIORITÉ 4 : Scrutation périodique nominale (conditionnée à la présence d'annonces BLE récentes)
    if (chosenSlot < 0) {
        for (size_t k = 0; k < m_managedCount; k++) {
            size_t idx = (m_rrCursor + k) % m_managedCount;
            ManagedPlugSlot& s = m_slots[idx];
            if ((int32_t)(nowMs - s.nextPollDueMs) < 0) {
                continue;
            }

            bool seenRecently = false;
            int8_t lastRssi   = -127;
            bool advHw3       = false;
            {
                TowerSpinLockGuard lock(&m_scanMux);
                seenRecently = s.advSeenEver && ((nowMs - s.lastSeenMs) <= m_advSilenceThresholdMs);
                lastRssi     = s.lastRssiDbm;
                advHw3       = s.advIsHw3;
            }

            if (seenRecently) {
                chosenSlot   = (int)idx;
                chosenReason = TOWER_REASON_SCHEDULED_POLL;
                break;
            }

            // Grâce de ré-écoute minimale après la fermeture d'une session GATT sur une autre prise
            if (m_passiveScanActive && (nowMs - m_scanResumedAtMs) < POST_GATT_SCAN_GRACE_MS) {
                continue;
            }

            // Absence d'annonce BLE : session GATT ignorée en 0 ms (évite 5000 ms de timeout inutile)
            s.isAdvSilent = true;
            s.skippedSilentCount++;
            m_skippedSilentTotal++;
            s.nextPollDueMs = nowMs + m_pollPeriodMs;

            if (!s.silentSkipLogged) {
                s.silentSkipLogged   = true;
                outEvent.type        = TOWER_EVENT_POLL_SKIPPED_SILENT;
                outEvent.reason      = TOWER_REASON_SCHEDULED_POLL;
                outEvent.slotIndex   = idx;
                strncpy(outEvent.targetLabel, s.plug->getLabel(), sizeof(outEvent.targetLabel) - 1);
                strncpy(outEvent.targetMac, s.macStr, sizeof(outEvent.targetMac) - 1);
                outEvent.targetIsHw3 = advHw3;
                outEvent.advRssiDbm  = lastRssi;
                startPassiveScan();
                return true;
            }
        }
    }

    if (chosenSlot < 0) {
        startPassiveScan();
        return false;
    }

    // -------------------------------------------------------------------------
    // D. Exécution de la session GATT sur le canal BLE :
    //    Stop Scan Passif -> Session GATT -> Reprise immédiate du Scan Passif
    // -------------------------------------------------------------------------
    ManagedPlugSlot& slot = m_slots[chosenSlot];
    m_rrCursor = ((size_t)chosenSlot + 1) % m_managedCount;

    int8_t snapRssi     = -127;
    bool snapHw3        = slot.plug->isHardwareV3();
    uint32_t returnT0Ms = 0;
    {
        TowerSpinLockGuard lock(&m_scanMux);
        snapRssi   = slot.lastRssiDbm;
        snapHw3    = slot.advSeenEver ? slot.advIsHw3 : snapHw3;
        returnT0Ms = slot.advReturnDetectedMs;
    }

    stopPassiveScan();
    uint32_t tSessionStart = millis();
    m_gattSessionCount++;

    strncpy(outEvent.targetLabel, slot.plug->getLabel(), sizeof(outEvent.targetLabel) - 1);
    strncpy(outEvent.targetMac, slot.macStr, sizeof(outEvent.targetMac) - 1);
    outEvent.slotIndex  = (size_t)chosenSlot;
    outEvent.reason     = chosenReason;
    outEvent.advRssiDbm = snapRssi;

    if (chosenReason == TOWER_REASON_RELAY_CMD) {
        bool targetOn = slot.pendingRelayTargetOn;
        slot.pendingRelayCmd = false;

        bool cmdOk = slot.plug->setRelayStateImmediate(targetOn);
        uint32_t tSessionEnd = millis();

        outEvent.type                = TOWER_EVENT_RELAY_EXECUTED;
        outEvent.targetIsHw3         = snapHw3;
        outEvent.relayCommandSuccess = cmdOk;
        outEvent.relayTargetState    = targetOn;
        outEvent.sessionDurationMs   = tSessionEnd - tSessionStart;

        {
            TowerSpinLockGuard lock(&m_scanMux);
            for (size_t i = 0; i < m_managedCount; i++) {
                if (m_slots[i].advSeenEver && !m_slots[i].isAdvSilent) {
                    uint32_t credited = m_slots[i].lastSeenMs + outEvent.sessionDurationMs;
                    m_slots[i].lastSeenMs = (credited > tSessionEnd) ? tSessionEnd : credited;
                }
            }
        }

        slot.nextPollDueMs = tSessionEnd + 1200UL;
        startPassiveScan();
        return true;
    }

    struct tm freshEsp = espTime;
    getLocalTime(&freshEsp, 20);

    bool pollOk = slot.plug->pollCycle(freshEsp, outEvent.pollReport, 0);
    uint32_t tSessionEnd = millis();

    outEvent.type                   = TOWER_EVENT_POLL_COMPLETED;
    outEvent.pollReport.pollSuccess = pollOk;
    outEvent.targetIsHw3            = pollOk ? outEvent.pollReport.isHw3 : snapHw3;
    outEvent.sessionDurationMs      = tSessionEnd - tSessionStart;

    if (chosenReason == TOWER_REASON_ADV_RETURN && returnT0Ms > 0) {
        outEvent.returnSyncDelayMs = tSessionEnd - returnT0Ms;
    }

    {
        TowerSpinLockGuard lock(&m_scanMux);
        slot.advReturnPending   = false;
        slot.advReturnAnnounced = false;
        if (pollOk) {
            slot.lastSeenMs  = tSessionEnd;
            slot.advSeenEver = true;
        }
        for (size_t i = 0; i < m_managedCount; i++) {
            if ((int)i == chosenSlot) continue;
            if (m_slots[i].advSeenEver && !m_slots[i].isAdvSilent) {
                uint32_t credited = m_slots[i].lastSeenMs + outEvent.sessionDurationMs;
                m_slots[i].lastSeenMs = (credited > tSessionEnd) ? tSessionEnd : credited;
            }
        }
    }

    if (pollOk) {
        if (slot.isAdvSilent && chosenReason == TOWER_REASON_ADV_RETURN) {
            slot.advReturnCount++;
        }
        slot.isAdvSilent      = false;
        slot.silentSkipLogged = false;

        if (outEvent.pollReport.inGreyZonePriority) {
            slot.nextPollDueMs = tSessionEnd + GREY_ZONE_RETRY_INTERVAL_MS;
        } else {
            slot.nextPollDueMs = tSessionEnd + m_pollPeriodMs;
        }
    } else {
        slot.isAdvSilent   = true;
        slot.nextPollDueMs = tSessionEnd + m_pollPeriodMs;
    }

    startPassiveScan();
    return true;
}

bool SEMControlTower::getManagedSlotStatus(size_t index, TowerManagedStatus& outStatus) const {
    memset(&outStatus, 0, sizeof(outStatus));
    if (index >= m_managedCount) return false;

    uint32_t nowMs = millis();
    const ManagedPlugSlot& s = m_slots[index];

    outStatus.registered         = true;
    strncpy(outStatus.label, s.plug->getLabel(), sizeof(outStatus.label) - 1);
    strncpy(outStatus.mac, s.macStr, sizeof(outStatus.mac) - 1);
    outStatus.isAdvSilent        = s.isAdvSilent;
    outStatus.nextPollInMs       = (nowMs < s.nextPollDueMs) ? (s.nextPollDueMs - nowMs) : 0;
    outStatus.skippedSilentCount = s.skippedSilentCount;
    outStatus.advReturnCount     = s.advReturnCount;
    outStatus.perpetualIndexWh   = s.plug->getPerpetualIndexWh();
    outStatus.inGreyZone         = s.plug->isInGreyZonePriority();
    outStatus.needsDecision      = s.plug->needsUserDecision();

    {
        TowerSpinLockGuard lock(&m_scanMux);
        outStatus.advSeenEver   = s.advSeenEver;
        outStatus.advIsHw3      = s.advIsHw3;
        outStatus.lastRssiDbm   = s.lastRssiDbm;
        outStatus.avgRssiDbm    = s.emaRssiDbm;
        outStatus.minRssiDbm    = s.minRssiDbm;
        outStatus.maxRssiDbm    = s.maxRssiDbm;
        outStatus.advFrameCount = s.advFrameCount;
        outStatus.lastSeenAgeMs = s.advSeenEver ? (nowMs - s.lastSeenMs) : UINT32_MAX;
    }
    return true;
}

void SEMControlTower::getUnassignedPlugsSnapshot(TowerUnassignedPlug outList[], size_t maxItems, size_t& outCount) const {
    outCount = 0;
    if (!outList || maxItems == 0) return;

    uint32_t nowMs = millis();
    TowerSpinLockGuard lock(&m_scanMux);

    for (size_t u = 0; u < MAX_UNASSIGNED_PLUGS && outCount < maxItems; u++) {
        if (!m_unassigned[u].inUse) continue;
        const UnassignedPlugEntry& src = m_unassigned[u];
        TowerUnassignedPlug& dst       = outList[outCount++];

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
        dst.advFrameCount = src.advFrameCount;
        dst.firstSeenMs   = src.firstSeenMs;
        dst.lastSeenMs    = src.lastSeenMs;
        dst.lastSeenAgeMs = nowMs - src.lastSeenMs;
    }
}

void SEMControlTower::getPassiveScanStats(TowerPassiveScanStats& outStats) const {
    memset(&outStats, 0, sizeof(outStats));
    outStats.passiveScanActive  = m_passiveScanActive && (m_pScan != nullptr) && m_pScan->isScanning();
    outStats.operatingMode      = m_operatingMode;
    outStats.remainingPauseSec  = getRemainingPauseSec();
    outStats.gattSessionCount   = m_gattSessionCount;
    outStats.skippedSilentTotal = m_skippedSilentTotal;
    outStats.savedChannelTimeMs = m_skippedSilentTotal * TIMEOUT_SAVED_PER_SKIP_MS;

    TowerSpinLockGuard lock(&m_scanMux);
    outStats.totalBleFramesInspected   = m_totalBleFrames;
    outStats.totalSem6000FramesMatched = m_totalSemFrames;
    outStats.managedAdvFramesTotal     = m_managedAdvFrames;
    outStats.unassignedAdvFramesTotal  = m_unassignedAdvFrames;

    uint32_t uniqueCnt = 0;
    for (size_t u = 0; u < MAX_UNASSIGNED_PLUGS; u++) {
        if (m_unassigned[u].inUse) uniqueCnt++;
    }
    outStats.unassignedUniqueCount = uniqueCnt;
}
