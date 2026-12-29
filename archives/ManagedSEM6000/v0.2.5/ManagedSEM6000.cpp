/**
 * @file ManagedSEM6000.cpp
 * @brief Implémentation de la Couche 2 ManagedSEM6000 v0.2.4 (Hydratation complète energy_mirror inter-tours, verrou NTP & recalage d'index).
 * @version 0.2.4
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 */

#include "ManagedSEM6000.h"
#include <cstring>
#include <cstdio>

ManagedSEM6000::ManagedSEM6000(const char* label,
                               const char* macAddress,
                               uint32_t pin,
                               uint32_t absenceThresholdSec)
    : m_pin(pin),
      m_prevPin((uint32_t)0x00000000UL),
      m_pinLocked32(false),
      m_absenceThresholdSec(absenceThresholdSec >= 300UL ? absenceThresholdSec : 3600UL),
      m_device(macAddress, pin),
      m_nvsInitialized(false),
      m_forcedSeedPending(false),
      m_hasHourlySnap(false),
      m_needsDecision(false),
      m_perpetualIndexWh(0),
      m_lastSavedIndexWh(0),
      m_lastNvsSaveMillis(0),
      m_lastCounterEpoch(0),
      m_lastTotalKwh0400(0),
      m_lastH23(0),
      m_isHw3(false),
      m_settingsCached(false),
      m_sanitizePending(true),
      m_inGreyZone(false),
      m_cachedMaxPowerW(3680),
      m_totalPollCount(0),
      m_successPollCount(0) {
    memset(m_lastHourlyWh, 0, sizeof(m_lastHourlyWh));
    memset(&m_lastSanitize, 0, sizeof(m_lastSanitize));
    memset(&m_desiredHw, 0, sizeof(m_desiredHw));
    m_desiredHw.configured           = false;
    m_desiredHw.ledRingEnabled       = true;
    m_desiredHw.overloadPmaxW        = 3680;
    m_desiredHw.reducedPeriodEnabled = false;
    m_desiredHw.standardPriceCents   = 10;
    m_desiredHw.reducedPriceCents    = 10;
    m_desiredHw.reducedStartMin      = 22 * 60;
    m_desiredHw.reducedEndMin        = 6 * 60;

    strncpy(m_label, label ? label : "SEM6000", sizeof(m_label) - 1);
    m_label[sizeof(m_label) - 1] = '\0';

    strncpy(m_mac, macAddress ? macAddress : "00:00:00:00:00:00", sizeof(m_mac) - 1);
    m_mac[sizeof(m_mac) - 1] = '\0';

    buildNvsNamespaceFromMac(m_mac);
}

ManagedSEM6000::~ManagedSEM6000() {
    m_device.disconnect();
}

void ManagedSEM6000::formatNvsNamespaceForMac(const char* mac, char outNs[16]) {
    char hexOnly[13];
    size_t idx = 0;
    if (mac) {
        for (size_t i = 0; mac[i] != '\0' && idx < 12; i++) {
            char c = mac[i];
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
                hexOnly[idx++] = (c >= 'A' && c <= 'F') ? (char)(c + 32) : c;
            }
        }
    }
    hexOnly[idx] = '\0';
    const char* suffix = (idx >= 6) ? (hexOnly + idx - 6) : hexOnly;
    snprintf(outNs, 16, "sem_%.6s", suffix);
}

void ManagedSEM6000::buildNvsNamespaceFromMac(const char* mac) {
    formatNvsNamespaceForMac(mac, m_nvsNamespace);
}

bool ManagedSEM6000::begin(uint32_t domoticzFloorWh) {
    Preferences prefs;
    if (!prefs.begin(m_nvsNamespace, true)) {
        m_nvsInitialized = false;
        if (domoticzFloorWh > 0) {
            m_perpetualIndexWh = domoticzFloorWh;
        }
        return false;
    }

    m_nvsInitialized = prefs.getBool("init", false);
    if (m_nvsInitialized) {
        m_perpetualIndexWh = prefs.getULong("perp_wh", 0);
        m_lastCounterEpoch = prefs.getULong("last_ep", 0);
        m_lastTotalKwh0400 = prefs.getULong("last_0400", 0);
        m_lastH23          = prefs.getUShort("last_h23", 0);
        m_needsDecision    = prefs.getBool("anomaly", false);

        size_t snapBytes = prefs.getBytes("h_snap", m_lastHourlyWh, sizeof(m_lastHourlyWh));
        m_hasHourlySnap  = (snapBytes == sizeof(m_lastHourlyWh));

        if (domoticzFloorWh > m_perpetualIndexWh) {
            m_perpetualIndexWh = domoticzFloorWh;
        }
        m_lastSavedIndexWh  = m_perpetualIndexWh;
        m_lastNvsSaveMillis = millis();
    } else if (domoticzFloorWh > 0) {
        m_perpetualIndexWh = domoticzFloorWh;
    }

    prefs.end();
    return true;
}

bool ManagedSEM6000::saveToNvs(bool forceNow) {
    if (!m_nvsInitialized) return false;

    uint32_t nowMs = millis();
    uint32_t unsavedDelta = (m_perpetualIndexWh >= m_lastSavedIndexWh)
                                ? (m_perpetualIndexWh - m_lastSavedIndexWh)
                                : 0;
    bool intervalElapsed = (nowMs - m_lastNvsSaveMillis) >= NVS_SAVE_INTERVAL_MS;

    if (!forceNow && unsavedDelta < NVS_SAVE_DELTA_WH_THRESHOLD && !intervalElapsed) {
        return false;
    }

    Preferences prefs;
    if (!prefs.begin(m_nvsNamespace, false)) {
        return false;
    }

    prefs.putBool("init", true);
    prefs.putULong("perp_wh", m_perpetualIndexWh);
    prefs.putULong("last_ep", m_lastCounterEpoch);
    prefs.putULong("last_0400", m_lastTotalKwh0400);
    prefs.putUShort("last_h23", m_lastH23);
    prefs.putBool("anomaly", m_needsDecision);
    if (m_hasHourlySnap) {
        prefs.putBytes("h_snap", m_lastHourlyWh, sizeof(m_lastHourlyWh));
    } else if (prefs.isKey("h_snap")) {
        prefs.remove("h_snap");
    }
    prefs.end();

    m_lastSavedIndexWh  = m_perpetualIndexWh;
    m_lastNvsSaveMillis = nowMs;
    return true;
}

bool ManagedSEM6000::acknowledgeAnomaly() {
    m_needsDecision = false;
    if (!m_nvsInitialized) {
        return true;
    }
    return saveToNvs(true);
}

bool ManagedSEM6000::resetNvsBaseline(uint32_t initialFloorWh) {
    Preferences prefs;
    if (!prefs.begin(m_nvsNamespace, false)) {
        return false;
    }
    prefs.clear();
    prefs.end();

    m_nvsInitialized   = false;
    m_hasHourlySnap    = false;
    m_needsDecision    = false;
    m_perpetualIndexWh = initialFloorWh;
    m_lastSavedIndexWh = 0;
    m_lastCounterEpoch = 0;
    m_lastTotalKwh0400 = 0;
    m_lastH23          = 0;
    memset(m_lastHourlyWh, 0, sizeof(m_lastHourlyWh));
    return true;
}

bool ManagedSEM6000::isEspTimeInPreBasculeWindow(const struct tm& espTm) {
    int secInHour = espTm.tm_min * 60 + espTm.tm_sec;
    // Fenêtre d'interdiction côté ESP32 : de HH:58:30 (3510 s) jusqu'à (HH+1):00:29 (29 s)
    return (secInHour >= (58 * 60 + 30)) || (secInHour < 30);
}

/**
 * @brief Utilisé UNIQUEMENT en sortie de ZONE_GRISE (ou entre HH:00:30 et HH:01:30) :
 *        Vérifie via la Sonde Timer si T_prise a elle aussi franchi HH:00:00 (ou est en l'an 2000 post-coupure)
 *        afin de ne jamais recaler une prise retardataire en arrière de la bascule horaire !
 */
bool ManagedSEM6000::verifyPlugReadyPastBascule(const struct tm& espTm,
                                                bool currentRelayOn,
                                                bool& outPlugPastOrAmnesic,
                                                bool& outUserTimerActive,
                                                int32_t& outDriftSec) {
    outPlugPastOrAmnesic = false;
    outUserTimerActive   = false;
    outDriftSec          = 0;

    struct tm tmCopy = espTm;
    time_t espEpoch = mktime(&tmCopy);
    if (espEpoch <= 0) return false;

    // 1. Lecture préalable de 0x0900 : si un timer parasite avait été armé hors passerelle, on arme une purge complète
    SEMTimerStatus stInit;
    if (m_device.getTimerStatus(stInit) != SEM_OK) {
        return false;
    }
    if (stInit.active && stInit.targetDay >= 1 && stInit.targetMonth >= 1) {
        m_sanitizePending = true;
    }

    // 2. Armement furtif d'une cible à espEpoch + 86400 s (+24 h)
    time_t probeTargetEpoch = espEpoch + 86400;
    struct tm probeTargetTm;
    localtime_r(&probeTargetEpoch, &probeTargetTm);

    if (m_device.setTimerAbs(currentRelayOn,
                             (uint8_t)probeTargetTm.tm_sec,
                             (uint8_t)probeTargetTm.tm_min,
                             (uint8_t)probeTargetTm.tm_hour,
                             (uint8_t)probeTargetTm.tm_mday,
                             (uint8_t)(probeTargetTm.tm_mon + 1),
                             (uint16_t)(probeTargetTm.tm_year + 1900)) != SEM_OK) {
        m_device.stopTimer();
        return false;
    }

    SEMTimerStatus stArmed;
    SEM6000Status stGet = m_device.getTimerStatus(stArmed);
    m_device.stopTimer();

    if (stGet != SEM_OK || stArmed.presetSeconds == 0) {
        return false;
    }

    outDriftSec = 86400L - (int32_t)stArmed.presetSeconds;

    // Si |outDriftSec| > 3600 s (ex: RTC en l'an 2000 post-coupure, ou déréglage massif > 1h),
    // la remise à l'heure immédiate est sûre et indispensable !
    if (outDriftSec > 3600L || outDriftSec < -3600L) {
        outPlugPastOrAmnesic = true;
        return true;
    }

    // Sinon, calcul de l'heure exacte de la prise : T_prise = espEpoch + outDriftSec
    time_t plugEpoch = espEpoch + (time_t)outDriftSec;
    struct tm plugTm;
    localtime_r(&plugEpoch, &plugTm);

    // Début de l'heure courante de l'ESP32 (HH:00:00) :
    time_t espCurrentHourStart = espEpoch - (time_t)(espTm.tm_min * 60 + espTm.tm_sec);

    // La prise est prête à recevoir setDateTime(T_ESP32) sans revenir avant la bascule SI ET SEULEMENT SI
    // T_prise >= HH:00:05 (elle a elle-même franchi sa bascule HH:00:00 avec au moins 5 s de marge !)
    outPlugPastOrAmnesic = (plugEpoch >= (espCurrentHourStart + 5));
    (void)plugTm;
    return true;
}

/**
 * @brief Détecte par pure comparaison des données (zéro horloge !) si le vecteur 24h de HW 2.0
 *        s'est décalé de k crans vers la gauche (k = 1 lors d'une rotation d'heure pile normale).
 *        Retourne 0 si aucun décalage net n'est prouvé par les slots passés, ou k (1..23).
 */
int ManagedSEM6000::detectHw2ShiftSteps(const uint16_t currentHourly[24]) const {
    if (!m_hasHourlySnap) return 0;

    // Vérifier d'abord s'il existait au moins un slot non nul dans l'empreinte précédente [1..22]
    bool anyNonZeroHistory = false;
    for (int i = 1; i <= 22; i++) {
        if (m_lastHourlyWh[i] > 0) {
            anyNonZeroHistory = true;
            break;
        }
    }

    if (anyNonZeroHistory) {
        // Test k = 1 (rotation d'une heure pile : current[0..21] == last[1..22] ET current[22] >= last[23])
        bool matchShift1 = (currentHourly[22] >= m_lastHourlyWh[23]);
        if (matchShift1) {
            for (int i = 0; i <= 21; i++) {
                if (currentHourly[i] != m_lastHourlyWh[i + 1]) {
                    matchShift1 = false;
                    break;
                }
            }
        }
        if (matchShift1) {
            // Pour distinguer k=0 de k=1 quand tous les slots valent la même chose, vérifier que k=0 ne matche pas !
            bool matchShift0 = (currentHourly[23] >= m_lastHourlyWh[23]);
            if (matchShift0) {
                for (int i = 0; i <= 22; i++) {
                    if (currentHourly[i] != m_lastHourlyWh[i]) {
                        matchShift0 = false;
                        break;
                    }
                }
            }
            if (!matchShift0) {
                return 1;
            }
        }
    }

    // Cas où H[0..22] étaient tous à 0 mais l'heure qui vient de se fermer avait consommé > 0 Wh :
    // H[23] a chuté (current[23] < m_lastH23) ET l'énergie fermée se retrouve dans H[22] (current[22] >= m_lastH23 > 0) !
    if (m_lastH23 > 0 && currentHourly[23] < m_lastH23 && currentHourly[22] >= m_lastH23) {
        return 1;
    }

    return 0;
}

bool ManagedSEM6000::authenticateAndEnforceTargetPin(bool& outPinChanged) {
    outPinChanged = false;

    // 1. Chemin nominal (1 seule trame 0x1700) : essai du PIN cible du parc
    if (m_device.authenticate32((uint32_t)m_pin) == SEM_OK) {
        m_pinLocked32 = (m_pin != (uint32_t)0x00000000UL);
        return true;
    }

    // 2. Repli sur l'ancien PIN du parc (rotation transparente à chaud du secret de parc)
    if (m_prevPin != m_pin) {
        if (m_device.authenticate32((uint32_t)m_prevPin) == SEM_OK) {
            if (m_pin == (uint32_t)0x00000000UL) {
                if (m_device.resetPinToDefault() == SEM_OK) {
                    m_pinLocked32 = false;
                    outPinChanged = true;
                }
            } else {
                if (m_device.changePin32((uint32_t)m_prevPin, (uint32_t)m_pin) == SEM_OK) {
                    m_pinLocked32 = true;
                    outPinChanged = true;
                }
            }
            return true;
        }
    }

    // 3. Repli sur le PIN d'usine 0000 (enrôlement initial d'une prise neuve -> verrouillage automatique PIN 32 bits)
    if (m_pin != (uint32_t)0x00000000UL && m_prevPin != (uint32_t)0x00000000UL) {
        if (m_device.authenticate32((uint32_t)0x00000000UL) == SEM_OK) {
            if (m_device.changePin32((uint32_t)0x00000000UL, (uint32_t)m_pin) == SEM_OK) {
                m_pinLocked32 = true;
                outPinChanged = true;
            }
            return true;
        }
    }

    return false;
}

void ManagedSEM6000::setTargetPins(uint32_t targetPin, uint32_t previousPin) {
    if (m_pin != targetPin || m_prevPin != previousPin) {
        m_pin             = targetPin;
        m_prevPin         = previousPin;
        m_sanitizePending = true;
    }
}

bool ManagedSEM6000::releasePinToFactoryDefault() {
    bool released = false;
    for (int attempt = 1; attempt <= 2; attempt++) {
        if (m_device.connect(4500)) {
            if (m_device.authenticate32((uint32_t)0x00000000UL) == SEM_OK) {
                // Déjà au code PIN d'usine 0000
                m_pinLocked32 = false;
                released      = true;
            } else if ((m_pin != (uint32_t)0x00000000UL && m_device.authenticate32((uint32_t)m_pin) == SEM_OK) ||
                       (m_prevPin != (uint32_t)0x00000000UL && m_prevPin != m_pin &&
                        m_device.authenticate32((uint32_t)m_prevPin) == SEM_OK)) {
                if (m_device.resetPinToDefault() == SEM_OK) {
                    m_pinLocked32 = false;
                    released      = true;
                }
            }
            m_device.disconnect();
            break;
        }
        delay(200);
    }
    return released;
}

bool ManagedSEM6000::setRelayStateImmediate(bool turnOn) {
    bool ok = false;
    for (int attempt = 1; attempt <= 2; attempt++) {
        if (m_device.connect(5000)) {
            bool dummyPinChanged = false;
            if (authenticateAndEnforceTargetPin(dummyPinChanged)) {
                if (m_device.setRelayState(turnOn) == SEM_OK) {
                    ok = true;
                }
            }
            m_device.disconnect();
            break;
        }
        delay(200);
    }
    return ok;
}

void ManagedSEM6000::setLabel(const char* newLabel) {
    if (!newLabel || newLabel[0] == '\0') return;
    strncpy(m_label, newLabel, sizeof(m_label) - 1);
    m_label[sizeof(m_label) - 1] = '\0';
}

void ManagedSEM6000::applyFloorIndexWh(uint32_t floorWh) {
    if (floorWh > m_perpetualIndexWh) {
        m_perpetualIndexWh = floorWh;
        if (m_nvsInitialized) {
            saveToNvs(true);
        }
    }
}

void ManagedSEM6000::applyEnergyMirrorState(const ManagedEnergyMirrorState& mirror) {
    if (mirror.lastCounterEpoch > 0 && (!m_nvsInitialized || mirror.lastCounterEpoch > m_lastCounterEpoch)) {
        // Une autre Tour a géré cette prise plus récemment que notre NVS locale (ou notre NVS était vierge) :
        // on adopte intégralement son point de continuité pour éviter toute fausse reconstitution post-absence !
        m_perpetualIndexWh = mirror.perpetualWh;
        m_lastTotalKwh0400 = mirror.lastTotalKwh0400;
        m_lastH23          = mirror.lastH23Wh;
        m_lastCounterEpoch = mirror.lastCounterEpoch;
        m_hasHourlySnap    = false;
        m_forcedSeedPending = false;
        memset(m_lastHourlyWh, 0, sizeof(m_lastHourlyWh));
        m_nvsInitialized   = true;
        saveToNvs(true);
    } else if (mirror.lastCounterEpoch == 0 && mirror.perpetualWh > m_perpetualIndexWh) {
        applyFloorIndexWh(mirror.perpetualWh);
    } else if (mirror.lastCounterEpoch == m_lastCounterEpoch && mirror.perpetualWh > m_perpetualIndexWh) {
        applyFloorIndexWh(mirror.perpetualWh);
    }
}

void ManagedSEM6000::forceSetPerpetualIndexWh(uint32_t newIndexWh, uint32_t nowEpoch) {
    m_perpetualIndexWh = newIndexWh;
    if (m_nvsInitialized) {
        if (nowEpoch >= 1735689600UL && nowEpoch > m_lastCounterEpoch) {
            m_lastCounterEpoch = nowEpoch;
        }
        saveToNvs(true);
    } else {
        m_forcedSeedPending = true;
    }
}

bool ManagedSEM6000::rewriteSavedPerpetualWhInNvs(const char* macAddress, uint32_t newIndexWh) {
    if (!macAddress || macAddress[0] == '\0') return false;
    char ns[16] = {0};
    formatNvsNamespaceForMac(macAddress, ns);
    Preferences prefs;
    if (!prefs.begin(ns, false)) {
        return false;
    }
    bool updated = false;
    if (prefs.getBool("init", false)) {
        prefs.putULong("perp_wh", newIndexWh);
        updated = true;
    }
    prefs.end();
    return updated;
}

void ManagedSEM6000::setDesiredHardwareConfig(const ManagedHardwareDesired& desired) {
    bool diff = (!m_desiredHw.configured) ||
                (m_desiredHw.ledRingEnabled != desired.ledRingEnabled) ||
                (m_desiredHw.overloadPmaxW != desired.overloadPmaxW) ||
                (m_desiredHw.reducedPeriodEnabled != desired.reducedPeriodEnabled) ||
                (m_desiredHw.standardPriceCents != desired.standardPriceCents) ||
                (m_desiredHw.reducedPriceCents != desired.reducedPriceCents) ||
                (m_desiredHw.reducedStartMin != desired.reducedStartMin) ||
                (m_desiredHw.reducedEndMin != desired.reducedEndMin);
    m_desiredHw = desired;
    m_desiredHw.configured = true;
    if (diff) {
        m_sanitizePending = true;
    }
}

void ManagedSEM6000::executeSanitizeAndHardwareSync(const struct tm& freshEsp, ManagedSanitizeReport& outSan) {
    memset(&outSan, 0, sizeof(outSan));
    outSan.executedThisCycle = true;

    // 1. Destruction de tous les Schedulers internes (0 allocation dynamique : lecture Page 0 brute + deleteScheduler)
    uint8_t totalSched = 0;
    if (m_device.requestSchedulerPage(0, totalSched) == SEM_OK) {
        if (totalSched == 0) {
            outSan.schedulersClean = true;
        } else {
            for (int guard = 0; guard < 14 && totalSched > 0; guard++) {
                const uint8_t* rxBuf = nullptr;
                size_t rxLen = m_device.getLastRxBuffer(&rxBuf);
                if (!rxBuf || rxLen < 20) break; // En-tête (5 o) + au moins 1 bloc (12 o) + CS + FF FF = 20 o
                uint8_t victimSlotId = rxBuf[5];
                if (m_device.deleteScheduler(victimSlotId) == SEM_OK) {
                    outSan.schedulersPurged++;
                }
                delay(35);
                if (m_device.requestSchedulerPage(0, totalSched) != SEM_OK) {
                    break;
                }
            }
            outSan.schedulersClean = (totalSched == 0);
        }
    }

    // 2. Neutralisation du Mode Aléatoire interne (0 écriture Flash si déjà inactif)
    SEMRandomConfig rnd = {};
    if (m_device.getRandomMode(rnd) == SEM_OK) {
        if (rnd.active) {
            if (m_device.setRandomMode(false, 0x00, 0, 0, 0, 0) == SEM_OK) {
                outSan.randomWasDisabled = true;
                outSan.randomClean       = true;
            }
        } else {
            outSan.randomClean = true;
        }
    }

    // 3. Neutralisation du Timer interne (0 écriture si déjà inactif ; recalage RTC après 0x0800 sur HW 3.0)
    SEMTimerStatus tmr = {};
    if (m_device.getTimerStatus(tmr) == SEM_OK) {
        if (tmr.active) {
            if (m_device.stopTimer() == SEM_OK) {
                outSan.timerWasStopped = true;
                outSan.timerClean      = true;
                if (m_isHw3) {
                    struct tm nowEsp = freshEsp;
                    getLocalTime(&nowEsp, 30);
                    m_device.setDateTime((uint8_t)nowEsp.tm_sec,
                                         (uint8_t)nowEsp.tm_min,
                                         (uint8_t)nowEsp.tm_hour,
                                         (uint8_t)nowEsp.tm_mday,
                                         (uint8_t)(nowEsp.tm_mon + 1),
                                         (uint16_t)(nowEsp.tm_year + 1900));
                }
            }
        } else {
            outSan.timerClean = true;
        }
    }

    // 4. Lecture & alignement de la configuration matérielle 0x1000 (LED Ring, Pmax, HC, Tarifs)
    SEMSettings cfg = {};
    if (m_device.requestSettings(cfg) == SEM_OK) {
        outSan.settingsReadOk = true;
        bool wroteAny = false;

        if (m_desiredHw.configured) {
            bool curLed = (cfg.ledStatus != 0);
            if (curLed != m_desiredHw.ledRingEnabled) {
                if (m_device.setLedRing(m_desiredHw.ledRingEnabled) == SEM_OK) {
                    wroteAny = true;
                }
            }

            uint16_t targetPmax = (m_desiredHw.overloadPmaxW >= 100 && m_desiredHw.overloadPmaxW <= 3680)
                                      ? m_desiredHw.overloadPmaxW
                                      : 3680;
            if (cfg.maxPowerWatts != targetPmax) {
                if (m_device.setOverloadPower(targetPmax) == SEM_OK) {
                    wroteAny = true;
                }
            }

            bool curHc = (cfg.reducedModeActive != 0);
            uint16_t sMin = (m_desiredHw.reducedStartMin < 1440) ? m_desiredHw.reducedStartMin : 1320;
            uint16_t eMin = (m_desiredHw.reducedEndMin < 1440) ? m_desiredHw.reducedEndMin : 360;
            if (curHc != m_desiredHw.reducedPeriodEnabled ||
                (m_desiredHw.reducedPeriodEnabled && (cfg.reducedPeriodStart != sMin || cfg.reducedPeriodStop != eMin))) {
                // Encodage 16 bits Big-Endian en minutes depuis 00:00 (docs/architecture.md § 2.5.8)
                if (m_device.setReducedPeriod(m_desiredHw.reducedPeriodEnabled ? 1 : 0,
                                              (uint8_t)(sMin >> 8), (uint8_t)(sMin & 0xFF),
                                              (uint8_t)(eMin >> 8), (uint8_t)(eMin & 0xFF)) == SEM_OK) {
                    wroteAny = true;
                }
            }

            if (cfg.normalPriceCents != m_desiredHw.standardPriceCents ||
                cfg.reducedPriceCents != m_desiredHw.reducedPriceCents) {
                if (m_device.setPrices((float)m_desiredHw.standardPriceCents,
                                       (float)m_desiredHw.reducedPriceCents) == SEM_OK) {
                    wroteAny = true;
                }
            }
        }

        if (wroteAny) {
            outSan.settingsModified = true;
            delay(35);
            m_device.requestSettings(cfg);
        }

        outSan.reportedLedEnabled    = (cfg.ledStatus != 0);
        outSan.reportedMaxPowerW     = (cfg.maxPowerWatts > 0) ? cfg.maxPowerWatts : 3680;
        outSan.reportedReducedMode   = (cfg.reducedModeActive != 0);
        outSan.reportedStdPriceCents = cfg.normalPriceCents;
        outSan.reportedRedPriceCents = cfg.reducedPriceCents;

        m_cachedMaxPowerW = outSan.reportedMaxPowerW;
        m_settingsCached  = true;
    }

    m_lastSanitize = outSan;
    if (outSan.settingsReadOk && outSan.schedulersClean && outSan.randomClean && outSan.timerClean) {
        m_sanitizePending = false;
    }
}

bool ManagedSEM6000::pollCycle(const struct tm& espTime, ManagedPollReport& outReport, uint32_t domoticzFloorWh) {
    memset(&outReport, 0, sizeof(outReport));
    m_totalPollCount++;

    // Garde-fou critique : refuser toute session GATT si l'horloge NTP de l'ESP32 n'est pas encore valide (>= 2025),
    // afin de ne jamais envoyer setDateTime(1970) à une prise ni corrompre m_lastCounterEpoch.
    if ((espTime.tm_year + 1900) < 2025) {
        outReport.gattSessionOpened = false;
        outReport.failStage         = POLL_FAIL_NTP_UNSYNCED;
        return false;
    }

    if (domoticzFloorWh > m_perpetualIndexWh) {
        m_perpetualIndexWh = domoticzFloorWh;
    }

    // =================================================================================================================
    // ÉTAPE 1 — PRÉ-FILTRE HORAIRE DE L'ESP32 (Point A : 58:30 -> 00:29 = ZONE_GRISE immédiate)
    // =================================================================================================================
    if (isEspTimeInPreBasculeWindow(espTime)) {
        m_inGreyZone                 = true;
        outReport.pollSuccess        = true;
        outReport.gattSessionOpened  = false;
        outReport.failStage          = POLL_FAIL_NONE;
        outReport.isHw3              = m_isHw3;
        outReport.inGreyZonePriority = true;
        outReport.syncStatus         = SYNC_DEFERRED_ESP_GUARD;
        outReport.indexMode          = INDEX_WAIT_GREY_ZONE;
        outReport.perpetualIndexWh   = m_perpetualIndexWh;
        outReport.needsUserDecision  = m_needsDecision;
        return true;
    }

    // =================================================================================================================
    // ÉTAPE 2 — CONNEXION BLE SÉQUENTIELLE & AUTHENTIFICATION PIN (0x1700)
    // =================================================================================================================
    outReport.gattSessionOpened = true;
    bool connected = false;
    for (int attempt = 1; attempt <= 2; attempt++) {
        if (m_device.connect(5000)) {
            connected = true;
            break;
        }
        delay(250);
    }
    if (!connected) {
        outReport.failStage = POLL_FAIL_BLE_CONNECT;
        return false;
    }

    m_isHw3 = m_device.isHardwareV3();
    outReport.isHw3 = m_isHw3;

    bool pinChangedNow = false;
    if (!authenticateAndEnforceTargetPin(pinChangedNow)) {
        outReport.failStage = POLL_FAIL_PIN_AUTH;
        m_device.disconnect();
        return false;
    }
    if (pinChangedNow) {
        m_sanitizePending = true; // Forcer la remontée immédiate de hardware_config/current après migration PIN
    }

    // Lecture rapide 0x0400 avant Sync pour connaître l'état actuel du relais (nécessaire si Sonde Zone Grise)
    SEMTelemetry tel;
    if (m_device.captureMeasurement(tel) != SEM_OK) {
        outReport.failStage = POLL_FAIL_GATT_CMD;
        m_device.disconnect();
        return false;
    }

    outReport.relayOn         = tel.relayState;
    outReport.powerWatts      = tel.powerWatts;
    outReport.voltageVolts    = tel.voltageVolts;
    outReport.currentAmperes  = tel.currentAmperes;
    outReport.frequencyHz     = tel.frequencyHz;
    outReport.rawTotalKwh0400 = tel.totalKwhWh;

    // =================================================================================================================
    // ÉTAPE 3 — SYNCHRONISATION HORAIRE SYSTÉMATIQUE (Point A : débouclage ZONE_GRISE ou Sync directe)
    // =================================================================================================================
    struct tm freshEsp = espTime;
    getLocalTime(&freshEsp, 50);

    // Si la prise sort de ZONE_GRISE ou si on est tout près du début d'heure (00:30 <= mm:ss < 01:30),
    // on vérifie d'abord T_prise via la Sonde Timer pour s'interdire de la ramener avant HH:00:00 !
    int secInHour = freshEsp.tm_min * 60 + freshEsp.tm_sec;
    bool nearPostBascule = m_inGreyZone || (secInHour >= 30 && secInHour < 90);

    if (nearPostBascule) {
        bool pastOrAmnesic   = false;
        bool userTimerActive = false;
        int32_t driftSec     = 0;

        if (verifyPlugReadyPastBascule(freshEsp, tel.relayState, pastOrAmnesic, userTimerActive, driftSec)) {
            outReport.plugDriftAtUnblockSec = driftSec;

            if (userTimerActive) {
                // Un timer utilisateur futur est en cours : on sort de zone grise sans toucher l'heure ni le timer
                m_inGreyZone         = false;
                outReport.syncStatus = SYNC_SKIPPED_USER_TIMER;
            } else if (!pastOrAmnesic) {
                // La prise retarde de quelques secondes et est ENCORE à (HH-1):59:xx !
                // On la maintient en ZONE_GRISE prioritaire sans lui envoyer setDateTime !
                m_device.disconnect();
                m_inGreyZone                 = true;
                outReport.pollSuccess        = true;
                outReport.inGreyZonePriority = true;
                outReport.syncStatus         = SYNC_DEFERRED_PLUG_LAGGING;
                outReport.indexMode          = INDEX_WAIT_GREY_ZONE;
                outReport.perpetualIndexWh   = m_perpetualIndexWh;
                outReport.needsUserDecision  = m_needsDecision;
                return true;
            } else {
                // T_prise a elle aussi franchi HH:00:00 (ou était en l'an 2000) -> setDateTime autorisé en toute sécurité !
                getLocalTime(&freshEsp, 50);
                m_device.setDateTime((uint8_t)freshEsp.tm_sec,
                                     (uint8_t)freshEsp.tm_min,
                                     (uint8_t)freshEsp.tm_hour,
                                     (uint8_t)freshEsp.tm_mday,
                                     (uint8_t)(freshEsp.tm_mon + 1),
                                     (uint16_t)(freshEsp.tm_year + 1900));
                m_inGreyZone         = false;
                outReport.syncStatus = SYNC_PERFORMED_UNBLOCK;
            }
        } else {
            // Échec transitoire de lecture 0x0900 : par prudence autour de 00:30..01:30, maintenir en zone grise
            m_device.disconnect();
            m_inGreyZone                 = true;
            outReport.pollSuccess        = true;
            outReport.inGreyZonePriority = true;
            outReport.syncStatus         = SYNC_DEFERRED_PLUG_LAGGING;
            outReport.indexMode          = INDEX_WAIT_GREY_ZONE;
            outReport.perpetualIndexWh   = m_perpetualIndexWh;
            outReport.needsUserDecision  = m_needsDecision;
            return true;
        }
    } else {
        // Régime nominal hors abords d'heure pile (01:30 <= mm:ss < 58:30) :
        // setDateTime systématique (zéro commande 0x0800, guérit et démasque automatiquement toute coupure !)
        getLocalTime(&freshEsp, 50);
        m_device.setDateTime((uint8_t)freshEsp.tm_sec,
                             (uint8_t)freshEsp.tm_min,
                             (uint8_t)freshEsp.tm_hour,
                             (uint8_t)freshEsp.tm_mday,
                             (uint8_t)(freshEsp.tm_mon + 1),
                             (uint16_t)(freshEsp.tm_year + 1900));
        m_inGreyZone         = false;
        outReport.syncStatus = SYNC_PERFORMED_NOMINAL;
    }

    outReport.inGreyZonePriority = m_inGreyZone;

    // =================================================================================================================
    // ÉTAPE 4 — HYGIÈNE & PARAMÈTRES MATÉRIELS (0x1000 / Purge Schedulers, Random, Timer) + HISTORIQUE 24H (0x0A00)
    // =================================================================================================================
    struct tm nowCheck = freshEsp;
    time_t nowCheckEp = mktime(&nowCheck);
    uint32_t previewElapsedSec = 0;
    if (m_nvsInitialized && m_lastCounterEpoch > 0 && nowCheckEp > 0 && (uint32_t)nowCheckEp >= m_lastCounterEpoch) {
        previewElapsedSec = (uint32_t)nowCheckEp - m_lastCounterEpoch;
    }
    if (previewElapsedSec > m_absenceThresholdSec) {
        m_sanitizePending = true; // Retour après longue absence : contrôle & purge systématiques
    }

    if (m_sanitizePending || !m_settingsCached) {
        executeSanitizeAndHardwareSync(freshEsp, outReport.sanitize);
        outReport.sanitize.pinLocked32         = m_pinLocked32;
        outReport.sanitize.pinChangedThisCycle = pinChangedNow;
        m_lastSanitize.pinLocked32             = m_pinLocked32;
        m_lastSanitize.pinChangedThisCycle     = false;
    } else {
        outReport.sanitize                     = m_lastSanitize;
        outReport.sanitize.pinLocked32         = m_pinLocked32;
        outReport.sanitize.pinChangedThisCycle = pinChangedNow;
        outReport.sanitize.executedThisCycle   = false;
        outReport.sanitize.settingsModified    = false;
        outReport.sanitize.schedulersPurged    = 0;
        outReport.sanitize.randomWasDisabled   = false;
        outReport.sanitize.timerWasStopped     = false;
    }
    outReport.maxPowerWatts = m_cachedMaxPowerW;

    if (m_cachedMaxPowerW > 0) {
        outReport.loadPercent = (tel.powerWatts * 100.0f) / (float)m_cachedMaxPowerW;
    }
    if (outReport.loadPercent >= 100.0f) {
        outReport.loadState = LOAD_OVERLOAD_100;
    } else if (outReport.loadPercent >= 85.0f) {
        outReport.loadState = LOAD_WARNING_85;
    } else {
        outReport.loadState = LOAD_NOMINAL;
    }

    uint16_t hourlyWh[24] = {0};
    if (m_device.requestDayHistory(hourlyWh) != SEM_OK) {
        outReport.failStage = POLL_FAIL_GATT_CMD;
        m_device.disconnect();
        return false;
    }

    // Calcul du temps écoulé depuis le dernier index construit (Point B : détection d'Absence)
    struct tm nowCopy = freshEsp;
    time_t nowEpochTmp = mktime(&nowCopy);
    uint32_t nowEpoch = (nowEpochTmp > 0) ? (uint32_t)nowEpochTmp : 0;

    uint32_t elapsedAbsenceSec = 0;
    if (m_nvsInitialized && m_lastCounterEpoch > 0 && nowEpoch >= m_lastCounterEpoch) {
        elapsedAbsenceSec = nowEpoch - m_lastCounterEpoch;
    }
    outReport.elapsedSinceLastCounterSec = elapsedAbsenceSec;

    // Si HW 2.0 revient d'une longue absence (> 23 heures), lire aussi les 30 jours en Flash (0x0B00) avant de déconnecter
    uint32_t dailyWh[30] = {0};
    bool hasDailyForRecovery = false;
    if (!m_isHw3 && m_nvsInitialized && elapsedAbsenceSec > (23UL * 3600UL)) {
        if (m_device.requestMonthHistory(dailyWh) == SEM_OK) {
            hasDailyForRecovery = true;
        }
    }

    m_device.disconnect();

    uint32_t sum24h = 0;
    for (int i = 0; i < 24; i++) {
        sum24h += hourlyWh[i];
    }
    uint16_t h22 = hourlyWh[22];
    uint16_t h23 = hourlyWh[23];

    outReport.rawH22Wh          = h22;
    outReport.rawH23Wh          = h23;
    outReport.rawSum24hWh       = sum24h;
    outReport.rawPlugApparentWh = m_isHw3 ? (tel.totalKwhWh + h23) : sum24h;

    // =================================================================================================================
    // ÉTAPE 5 — CALCUL MONOTONE DE L'INDEX PERPÉTUEL (Point B : 100 % piloté par les données)
    // =================================================================================================================
    int32_t deltaWh = 0;
    bool forceSave  = false;

    if (!m_nvsInitialized) {
        // 1er démarrage (ou reprise après resetNvsBaseline) : si un recalage admin forcé est en attente, on respecte
        // strictement m_perpetualIndexWh ; sinon on s'ancre sur max(plancher initial, compteur apparent de la prise).
        uint32_t seedWh = m_forcedSeedPending ? m_perpetualIndexWh : outReport.rawPlugApparentWh;
        if (!m_forcedSeedPending && m_perpetualIndexWh > seedWh) {
            seedWh = m_perpetualIndexWh;
        }
        m_forcedSeedPending = false;
        m_perpetualIndexWh  = seedWh;
        m_lastTotalKwh0400 = m_isHw3 ? tel.totalKwhWh : 0;
        m_lastH23          = h23;
        m_lastCounterEpoch = nowEpoch;
        memcpy(m_lastHourlyWh, hourlyWh, sizeof(m_lastHourlyWh));
        m_hasHourlySnap    = true;
        m_nvsInitialized   = true;
        outReport.indexMode = INDEX_INITIAL_SEED;
        forceSave           = true;
    } else if (m_isHw3 && tel.totalKwhWh < m_lastTotalKwh0400) {
        // Rupture physique sur HW 3.0 : le compteur Flash totalKwhWh a reculé (resetConsumptionData ou factoryReset) !
        // On lève le drapeau Point C ("needs_decision") sans jamais reculer l'Index Perpétuel.
        m_needsDecision     = true;
        m_lastTotalKwh0400  = tel.totalKwhWh;
        m_lastH23           = h23;
        m_lastCounterEpoch  = nowEpoch;
        memcpy(m_lastHourlyWh, hourlyWh, sizeof(m_lastHourlyWh));
        outReport.indexMode = INDEX_NEEDS_DECISION;
        forceSave           = true;
    } else if (elapsedAbsenceSec > m_absenceThresholdSec) {
        // -------------------------------------------------------------------------------------------------------------
        // RÉGIME B2 : RECONSTITUTION POST-ABSENCE (ΔT > Seuil_Absence)
        // -------------------------------------------------------------------------------------------------------------
        if (m_isHw3) {
            int32_t recDelta = (int32_t)(tel.totalKwhWh - m_lastTotalKwh0400)
                             + (int32_t)h23
                             - (int32_t)m_lastH23;
            if (recDelta < 0) recDelta = 0;
            deltaWh = recDelta;
        } else {
            // HW 2.0 : nombre d'heures entières traversées entre m_lastCounterEpoch et nowEpoch
            uint32_t prevHourIdx = m_lastCounterEpoch / 3600UL;
            uint32_t currHourIdx = nowEpoch / 3600UL;
            uint32_t hoursCrossed = (currHourIdx > prevHourIdx) ? (currHourIdx - prevHourIdx) : 0;

            if (hoursCrossed == 0) {
                deltaWh = (h23 >= m_lastH23) ? (int32_t)(h23 - m_lastH23) : (int32_t)h23;
            } else if (hoursCrossed <= 23UL) {
                // Les hoursCrossed heures fermées résident en Flash dans H[23 - hoursCrossed .. 22] !
                int32_t closedSum = 0;
                int startSlot = 23 - (int)hoursCrossed;
                for (int s = startSlot; s <= 22; s++) {
                    closedSum += (int32_t)hourlyWh[s];
                }
                int32_t recDelta = closedSum - (int32_t)m_lastH23 + (int32_t)h23;
                if (recDelta < 0) recDelta = 0;
                deltaWh = recDelta;
            } else if (hasDailyForRecovery && elapsedAbsenceSec <= (29UL * 86400UL)) {
                // Absence de 1 à 29 jours : reconstitution via dailyWh[0..29] en Flash + heure en cours H[23]
                uint32_t prevDayIdx = m_lastCounterEpoch / 86400UL;
                uint32_t currDayIdx = nowEpoch / 86400UL;
                uint32_t daysCrossed = (currDayIdx > prevDayIdx) ? (currDayIdx - prevDayIdx) : 1UL;
                if (daysCrossed > 29UL) daysCrossed = 29UL;

                int32_t daysSum = 0;
                int startDaySlot = 29 - (int)daysCrossed;
                for (int d = startDaySlot; d <= 29; d++) {
                    daysSum += (int32_t)dailyWh[d];
                }
                int32_t recDelta = daysSum + (int32_t)h23 - (int32_t)m_lastH23;
                if (recDelta < 0) recDelta = 0;
                deltaWh = recDelta;
            } else {
                // Absence au-delà de 29 jours sur HW 2.0 -> lever le drapeau Point C ("Nouvelle Histoire")
                m_needsDecision = true;
            }
        }

        m_perpetualIndexWh += (uint32_t)deltaWh;
        m_lastTotalKwh0400  = m_isHw3 ? tel.totalKwhWh : 0;
        m_lastH23           = h23;
        m_lastCounterEpoch  = nowEpoch;
        memcpy(m_lastHourlyWh, hourlyWh, sizeof(m_lastHourlyWh));
        m_hasHourlySnap     = true;
        outReport.indexMode = m_needsDecision ? INDEX_NEEDS_DECISION : INDEX_ABSENCE_RECOVERY;
        forceSave           = true;
    } else if (m_isHw3) {
        // -------------------------------------------------------------------------------------------------------------
        // RÉGIME B1 NOMINAL — HARDWARE 3.0 (piloté exclusivement par totalKwhWh et H[23])
        // -------------------------------------------------------------------------------------------------------------
        if (tel.totalKwhWh > m_lastTotalKwh0400) {
            int32_t rollDelta = (int32_t)(tel.totalKwhWh - m_lastTotalKwh0400)
                              + (int32_t)h23
                              - (int32_t)m_lastH23;
            if (rollDelta < 0) rollDelta = 0;
            deltaWh             = rollDelta;
            outReport.indexMode = INDEX_NOMINAL_ROLLOVER;
            forceSave           = true;
        } else if (h23 >= m_lastH23) {
            deltaWh             = (int32_t)(h23 - m_lastH23);
            outReport.indexMode = INDEX_NOMINAL_SAME_HOUR;
        } else {
            // H[23] < m_lastH23 à totalKwhWh constant : coupure secteur ayant effacé H[23] en RAM.
            // Les Wh d'avant coupure sont déjà acquis dans m_perpetualIndexWh -> on ajoute simplement le nouveau H[23].
            deltaWh             = (int32_t)h23;
            outReport.indexMode = INDEX_NOMINAL_RAM_RESET;
            forceSave           = true;
        }

        m_perpetualIndexWh += (uint32_t)deltaWh;
        m_lastTotalKwh0400  = tel.totalKwhWh;
        m_lastH23           = h23;
        m_lastCounterEpoch  = nowEpoch;
        memcpy(m_lastHourlyWh, hourlyWh, sizeof(m_lastHourlyWh));
        m_hasHourlySnap     = true;
    } else {
        // -------------------------------------------------------------------------------------------------------------
        // RÉGIME B1 NOMINAL — HARDWARE 2.0 (piloté à 100 % par les données 0x0A00, ZÉRO horloge ESP32 !)
        // -------------------------------------------------------------------------------------------------------------
        int shiftSteps = detectHw2ShiftSteps(hourlyWh);
        if (shiftSteps == 0 && !m_hasHourlySnap && m_lastCounterEpoch > 0 && nowEpoch >= m_lastCounterEpoch) {
            // Cas d'un transfert inter-tours survenu juste à cheval sur une bascule d'heure pile (sans h_snap local)
            uint32_t prevH = m_lastCounterEpoch / 3600UL;
            uint32_t currH = nowEpoch / 3600UL;
            if (currH == (prevH + 1UL) && h22 >= m_lastH23) {
                shiftSteps = 1;
            }
        }

        if (shiftSteps == 1) {
            int32_t remainderClosedHour = (int32_t)h22 - (int32_t)m_lastH23;
            if (remainderClosedHour < 0) remainderClosedHour = 0;
            deltaWh             = remainderClosedHour + (int32_t)h23;
            outReport.indexMode = INDEX_NOMINAL_ROLLOVER;
            forceSave           = true;
        } else if (h23 >= m_lastH23) {
            deltaWh             = (int32_t)(h23 - m_lastH23);
            outReport.indexMode = INDEX_NOMINAL_SAME_HOUR;
        } else {
            // H[23] < m_lastH23 sans glissement dans H[22] : coupure secteur en cours d'heure absorbée sans recul
            deltaWh             = (int32_t)h23;
            outReport.indexMode = INDEX_NOMINAL_RAM_RESET;
            forceSave           = true;
        }

        m_perpetualIndexWh += (uint32_t)deltaWh;
        m_lastH23           = h23;
        m_lastCounterEpoch  = nowEpoch;
        memcpy(m_lastHourlyWh, hourlyWh, sizeof(m_lastHourlyWh));
        m_hasHourlySnap     = true;
    }

    // Garde-fou final de monotonie stricte par rapport au plancher Domoticz éventuel
    if (domoticzFloorWh > m_perpetualIndexWh) {
        m_perpetualIndexWh = domoticzFloorWh;
    }

    if (outReport.indexMode == INDEX_NOMINAL_RAM_RESET) {
        // Une coupure secteur vient d'être détectée (H[23] effacé en RAM) -> recontrôler la prise au prochain cycle
        m_sanitizePending = true;
    }

    outReport.nvsSavedThisCycle = saveToNvs(forceSave);
    outReport.deltaWhThisCycle  = deltaWh;
    outReport.perpetualIndexWh  = m_perpetualIndexWh;
    outReport.needsUserDecision = m_needsDecision;
    outReport.pollSuccess       = true;

    m_successPollCount++;
    return true;
}
