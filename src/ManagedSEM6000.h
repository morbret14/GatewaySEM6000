/**
 * @file ManagedSEM6000.h
 * @brief Couche 2 (v0.2.1) : Architecture simplifiée et déterministe d'Index Perpétuel Monotone
 *        pour prises Voltcraft SEM6000-FR Bi-Génération (HW 2.0 / FW 1.24 & HW 3.0 / FW 1.30).
 *
 * Principes directeurs (SSOT docs/architecture.md Section 3) :
 *   1. Exclusivité d'accès à la passerelle ESP32-S3 (aucun usage concurrent de l'app mobile).
 *   2. Cycle unifié séquentiel : Connect -> Auth -> Sync (setDateTime systématique en temps monotone)
 *      -> Collect (0x0400, 0x1000, 0x0A00 [+ 0x0B00 si rattrapage longue absence]) -> Disconnect.
 *   3. Protection des bascules d'heure pile par état ZONE_GRISE (polling prioritaire différé) :
 *      - De HH:58:30 à HH:00:29 sur T_ESP32 : mise en ZONE_GRISE sans envoi de setDateTime.
 *      - Dès HH:00:30, débouclage prioritaire : lecture ponctuelle de T_prise (via Sonde Timer) pour
 *        garantir que T_prise a elle aussi franchi HH:00:00 (ou est en l'an 2000 post-coupure) avant
 *        d'envoyer setDateTime(T_ESP32), interdisant tout retour dans le passé avant la bascule.
 *   4. Zéro usage de 0xFFF2 ; calcul d'Index Perpétuel 100 % gouverné par les données des registres
 *      (jamais par l'horloge ESP32), avec Régime Nominal (ΔT <= Seuil_Absence) et Régime Rattrapage
 *      Post-Absence (ΔT > Seuil_Absence) borné par max(NVS, Domoticz).
 *
 * Conformité GEMINI.md Section 5 :
 *   - Composition forte : encapsule en membre privé une instance SEM6000Device.
 *   - Zéro usage de la classe Arduino String (buffers fixes char[] exclusivement).
 *   - Zéro allocation dynamique dans pollCycle().
 *
 * @version 0.2.1
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 */

#ifndef MANAGED_SEM6000_H
#define MANAGED_SEM6000_H

#include <Arduino.h>
#include <Preferences.h>
#include <ctime>
#include "SEM6000Device.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000401,
              "ManagedSEM6000 v0.2.1 requiert SEM6000Device >= v0.4.1");

#define MANAGED_SEM6000_VERSION_MAJOR 0
#define MANAGED_SEM6000_VERSION_MINOR 2
#define MANAGED_SEM6000_VERSION_PATCH 1
#define MANAGED_SEM6000_VERSION_HEX   0x000201
#define MANAGED_SEM6000_VERSION_STR   "0.2.1"

enum ManagedLoadState : uint8_t {
    LOAD_NOMINAL = 0,
    LOAD_WARNING_85,
    LOAD_OVERLOAD_100
};

enum ManagedSyncStatus : uint8_t {
    SYNC_PERFORMED_NOMINAL = 0, // setDateTime exécuté normalement hors zone grise
    SYNC_PERFORMED_UNBLOCK,     // setDateTime exécuté en sortie validée de ZONE_GRISE (T_prise a franchi HH:00)
    SYNC_DEFERRED_ESP_GUARD,    // Pré-filtre T_ESP32 en zone 58:30..00:29 -> placé en ZONE_GRISE prioritaire
    SYNC_DEFERRED_PLUG_LAGGING, // T_ESP32 >= 00:30 mais T_prise encore à (HH-1):59:xx -> maintenu en ZONE_GRISE
    SYNC_SKIPPED_USER_TIMER     // Un vrai timer utilisateur futur est en cours sur la prise -> on ne touche pas 0x0800
};

enum ManagedIndexMode : uint8_t {
    INDEX_WAIT_GREY_ZONE = 0, // Collecte différée le temps de franchir la zone grise
    INDEX_INITIAL_SEED,       // 1er démarrage / initialisation de la référence NVS
    INDEX_NOMINAL_SAME_HOUR,  // Même heure en cours (ΔWh = H[23] - lastH23)
    INDEX_NOMINAL_ROLLOVER,   // Franchissement d'heure pile détecté par les données (0x0400 ou glissement H)
    INDEX_NOMINAL_RAM_RESET,  // Remise à zéro de H[23] en cours d'heure (coupure secteur absorbée sans recul)
    INDEX_ABSENCE_RECOVERY,   // Reconstitution post-absence (ΔT > absenceThresholdSec) via Flash prise
    INDEX_NEEDS_DECISION      // Rupture critique d'historique détectée (Point C : ex. recul de totalKwhWh)
};

struct ManagedPollReport {
    bool              pollSuccess;
    bool              isHw3;
    bool              inGreyZonePriority;
    ManagedSyncStatus syncStatus;
    ManagedIndexMode  indexMode;
    bool              nvsSavedThisCycle;
    bool              needsUserDecision;
    bool              relayOn;
    float             powerWatts;
    uint8_t           voltageVolts;
    float             currentAmperes;
    uint16_t          maxPowerWatts;
    float             loadPercent;
    ManagedLoadState  loadState;
    uint32_t          rawTotalKwh0400;
    uint16_t          rawH22Wh;
    uint16_t          rawH23Wh;
    uint32_t          rawSum24hWh;
    uint32_t          rawPlugApparentWh;
    int32_t           deltaWhThisCycle;
    uint32_t          perpetualIndexWh;
    uint32_t          elapsedSinceLastCounterSec;
    int32_t           plugDriftAtUnblockSec;
};

class ManagedSEM6000 {
public:
    ManagedSEM6000(const char* label,
                   const char* macAddress,
                   uint32_t pin = (uint32_t)0x00000000,
                   uint32_t absenceThresholdSec = 3600UL);
    ~ManagedSEM6000();

    /**
     * @brief Charge l'état persistant depuis la Flash NVS (Preferences).
     * @param domoticzFloorWh Dernier compteur connu côté Domoticz (optionnel, 0 si non disponible) :
     *                        garantit que l'index perpétuel est toujours >= max(NVS, Domoticz).
     */
    bool begin(uint32_t domoticzFloorWh = 0);

    /**
     * @brief Indique à l'ordonnanceur Couche 3 si cette prise est en état ZONE_GRISE
     *        et doit donc être interrogée en priorité dès que T_ESP32 >= HH:00:30.
     */
    bool isInGreyZonePriority() const { return m_inGreyZone; }

    /**
     * @brief Indique si T_ESP32 se situe dans la fenêtre de pré-garde où l'envoi de setDateTime
     *        doit attendre que l'ESP32 ait lui-même dépassé HH:00:30 (58:30 <= mm:ss ou mm:ss < 00:30).
     */
    static bool isEspTimeInPreBasculeWindow(const struct tm& espTm);

    /**
     * @brief Exécute un cycle séquentiel unifié :
     *        1) Pré-filtre T_ESP32 (58:30..00:29 -> ZONE_GRISE immédiate sans connexion inutile).
     *        2) Connect -> Auth PIN.
     *        3) Si sortie de ZONE_GRISE (ou fenêtre 00:30..01:30) : vérification de T_prise par Sonde Timer
     *           pour s'assurer que T_prise a bien franchi HH:00:00 (ou est en l'an 2000) avant setDateTime.
     *        4) Envoi systématique de setDateTime(T_ESP32).
     *        5) Lecture 0x0400, 0x1000 (cache), 0x0A00 (+ 0x0B00 si rattrapage d'absence > 23h sur HW 2.0).
     *        6) Mise à jour monotone de l'Index Perpétuel NVS et Disconnect.
     */
    bool pollCycle(const struct tm& espTime, ManagedPollReport& outReport, uint32_t domoticzFloorWh = 0);

    /**
     * @brief Force la sauvegarde immédiate en mémoire Flash NVS.
     */
    bool saveToNvs(bool forceNow = true);

    /**
     * @brief Acquitte le drapeau persistant d'anomalie ("anomaly" -> false en NVS)
     *        tout en conservant intégralement l'Index Perpétuel et l'historique acquis.
     */
    bool acknowledgeAnomaly();

    /**
     * @brief Réinitialise la base NVS (« Nouvelle Histoire » explicite décidée par l'utilisateur).
     * @param initialFloorWh Compteur de départ souhaité (0 pour repartir du compteur apparent de la prise).
     */
    bool resetNvsBaseline(uint32_t initialFloorWh = 0);

    /**
     * @brief Configure le seuil temporel au-delà duquel le moteur bascule en reconstitution post-absence.
     */
    void setAbsenceThresholdSec(uint32_t thresholdSec) {
        m_absenceThresholdSec = (thresholdSec >= 300UL) ? thresholdSec : 300UL;
    }

    /**
     * @brief Commande ponctuelle du relais (ON / OFF).
     */
    bool setRelayStateImmediate(bool turnOn);

    // --- Accesseurs constants (zéro String) ---
    const char* getLabel() const { return m_label; }
    const char* getMacAddress() const { return m_mac; }
    const char* getNvsNamespace() const { return m_nvsNamespace; }
    bool        isNvsInitialized() const { return m_nvsInitialized; }
    bool        isHardwareV3() const { return m_isHw3; }
    bool        needsUserDecision() const { return m_needsDecision; }
    uint32_t    getPerpetualIndexWh() const { return m_perpetualIndexWh; }
    uint32_t    getLastCounterEpoch() const { return m_lastCounterEpoch; }
    uint32_t    getLastTotalKwh0400() const { return m_lastTotalKwh0400; }
    uint16_t    getLastH23Wh() const { return m_lastH23; }
    uint32_t    getAbsenceThresholdSec() const { return m_absenceThresholdSec; }
    uint32_t    getTotalPollCount() const { return m_totalPollCount; }
    uint32_t    getSuccessPollCount() const { return m_successPollCount; }

private:
    static const uint32_t NVS_SAVE_DELTA_WH_THRESHOLD = 10UL;
    static const uint32_t NVS_SAVE_INTERVAL_MS        = 30UL * 60UL * 1000UL; // 30 minutes

    char          m_label[24];
    char          m_mac[18];
    char          m_nvsNamespace[16];
    uint32_t      m_pin;
    uint32_t      m_absenceThresholdSec;

    // Composition forte Couche 1
    SEM6000Device m_device;

    // État persistant NVS
    bool          m_nvsInitialized;
    bool          m_hasHourlySnap;
    bool          m_needsDecision;
    uint32_t      m_perpetualIndexWh;
    uint32_t      m_lastSavedIndexWh;
    uint32_t      m_lastNvsSaveMillis;
    uint32_t      m_lastCounterEpoch; // Timestamp (time_t) exact du dernier calcul d'index validé
    uint32_t      m_lastTotalKwh0400;
    uint16_t      m_lastH23;
    uint16_t      m_lastHourlyWh[24]; // Empreinte des 24 slots pour détecter sans horloge tout glissement HW 2.0

    // État volatile d'ordonnancement
    bool          m_isHw3;
    bool          m_settingsCached;
    bool          m_inGreyZone;
    uint16_t      m_cachedMaxPowerW;
    uint32_t      m_totalPollCount;
    uint32_t      m_successPollCount;

    void buildNvsNamespaceFromMac(const char* mac);
    bool verifyPlugReadyPastBascule(const struct tm& espTm,
                                    bool currentRelayOn,
                                    bool& outPlugPastOrAmnesic,
                                    bool& outUserTimerActive,
                                    int32_t& outDriftSec);
    int  detectHw2ShiftSteps(const uint16_t currentHourly[24]) const;
};

#endif // MANAGED_SEM6000_H
