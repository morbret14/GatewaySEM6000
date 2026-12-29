/**
 * @file SEMControlTower.h
 * @brief Couche 3 (v0.3.1) : Tour de contrôle locale gérant un pool dynamique (en SRAM statique) de prises Voltcraft SEM6000-FR.
 *
 * Responsabilités principales :
 *   1. Scan Passif BLE Continu (écoute passive type sonar, 0 % TX sur les canaux 37/38/39 hors sessions GATT) :
 *      - Filtrage matériel sans faux positif via la signature Manufacturer Data (Mfg[2..7] == reverse(MAC)).
 *      - Suivi radio temps réel (présence d'annonces BLE, RSSI instantané/moyen/min/max) du pool de prises gérées.
 *      - Détection passive automatique des prises SEM6000 hors pool (prises non assignées à cette Tour),
 *        avec identification passive de leur génération (HW 2.0 = 01 18 vs HW 3.0 = 00 00) sans connexion GATT.
 *   2. Arbitrage du Canal BLE Local (alternance Scan Passif <-> Session GATT séquentielle) selon 4 priorités :
 *      - Priorité 1 : Commande relais ON/OFF immédiate (console / MQTT / Domoticz).
 *      - Priorité 2 : Sortie prioritaire de ZONE_GRISE dès T_ESP32 >= HH:00:30.
 *      - Priorité 3 : Reprise prioritaire dès le retour d'annonce BLE d'une prise précédemment silencieuse.
 *      - Priorité 4 : Scrutation périodique nominale avec abandon immédiat (0 ms) si la prise est silencieuse en annonce.
 *   3. Modes Opératoires Pilotables (Console Web / MQTT) :
 *      - TOWER_MODE_NOMINAL        : En service — scrutation périodique normale + scan passif entre les sessions.
 *      - TOWER_MODE_PAUSE_GATT_TTL : En service — suspension temporaire des sessions GATT (ex. 15 min auto-expirantes
 *                                    pour laisser l'application mobile accéder librement à une prise), scan passif maintenu.
 *      - TOWER_MODE_STANDBY_SPARE  : En sommeil (réserve dormante auto-réveillable) — radio BLE coupée (0 scan, 0 GATT),
 *        (alias TOWER_MODE_SLEEP_RESERVE) n'est autorisé que si le pool géré local est vide (0 prise).
 *
 * Conformité GEMINI.md Section 5 :
 *   - Zéro usage de la classe Arduino String (buffers statiques char[] exclusivement).
 *   - Zéro allocation dynamique dans tick() ni dans le callback NimBLE sur Core 0.
 *   - Synchronisation Core 0 (NimBLE Host) <-> Core 1 (Application) par section critique portMUX_TYPE RAII en SRAM interne.
 *
 * @version 0.3.3
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.5 (MANAGED_SEM6000_VERSION_HEX >= 0x000205)
 */

#ifndef SEM_CONTROL_TOWER_H
#define SEM_CONTROL_TOWER_H

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <ctime>
#include "SEM6000Device.h"
#include "ManagedSEM6000.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000401,
              "SEMControlTower v0.3.3 requiert SEM6000Device >= v0.4.1");
static_assert(MANAGED_SEM6000_VERSION_HEX >= 0x000205,
              "SEMControlTower v0.3.3 requiert ManagedSEM6000 >= v0.2.5");

#define SEM_CONTROL_TOWER_VERSION_MAJOR 0
#define SEM_CONTROL_TOWER_VERSION_MINOR 3
#define SEM_CONTROL_TOWER_VERSION_PATCH 3
#define SEM_CONTROL_TOWER_VERSION_HEX   0x000303
#define SEM_CONTROL_TOWER_VERSION_STR   "0.3.3"

enum TowerOperatingMode : uint8_t {
    TOWER_MODE_NOMINAL = 0,        // En service : scrutation périodique active + scan passif BLE entre les sessions
    TOWER_MODE_PAUSE_GATT_TTL = 1, // En service : sessions GATT suspendues temporairement (scan passif maintenu)
    TOWER_MODE_STANDBY_SPARE = 2,  // En sommeil / réserve dormante auto-réveillable (radio BLE coupée : 0 scan, 0 GATT)
    TOWER_MODE_SLEEP_RESERVE = 2   // Alias sémantique explicite de TOWER_MODE_STANDBY_SPARE
};

enum TowerEventType : uint8_t {
    TOWER_EVENT_NONE = 0,                // Aucune session GATT ce cycle (scan passif BLE actif)
    TOWER_EVENT_UNASSIGNED_SEEN,         // Nouvelle prise SEM6000 hors pool détectée en scan passif
    TOWER_EVENT_ADV_RETURN_SEEN,         // Retour d'annonces BLE sur une prise du pool précédemment silencieuse
    TOWER_EVENT_POLL_COMPLETED,          // Session GATT de relevé terminée sur une prise du pool
    TOWER_EVENT_POLL_SKIPPED_SILENT,     // Session GATT ignorée (0 ms) car la prise n'émet aucune annonce BLE
    TOWER_EVENT_RELAY_EXECUTED,          // Commande relais ON/OFF prioritaire exécutée
    TOWER_EVENT_OP_MODE_CHANGED          // Changement de mode opératoire (ex. fin automatique de pause TTL)
};

enum TowerSessionReason : uint8_t {
    TOWER_REASON_NONE = 0,
    TOWER_REASON_RELAY_CMD,              // Priorité 1 : Commande relais ON/OFF immédiate
    TOWER_REASON_GREY_ZONE,              // Priorité 2 : Sortie prioritaire de ZONE_GRISE post-heure pile
    TOWER_REASON_ADV_RETURN,             // Priorité 3 : Reprise immédiate sur retour d'annonces BLE
    TOWER_REASON_SCHEDULED_POLL          // Priorité 4 : Scrutation périodique nominale
};

struct TowerManagedStatus {
    bool     registered;
    char     label[24];
    char     mac[18];
    bool     advSeenEver;
    bool     advIsHw3;
    bool     isAdvSilent;
    int8_t   lastRssiDbm;
    float    avgRssiDbm;
    int8_t   minRssiDbm;
    int8_t   maxRssiDbm;
    uint32_t advFrameCount;
    uint32_t lastSeenAgeMs;
    uint32_t nextPollInMs;
    uint32_t skippedSilentCount;
    uint32_t advReturnCount;
    uint32_t perpetualIndexWh;
    bool     inGreyZone;
    bool     needsDecision;
};

struct TowerUnassignedPlug {
    bool     inUse;
    char     mac[18];
    bool     isHw3;
    uint8_t  mfgHeader[2];
    int8_t   lastRssiDbm;
    float    avgRssiDbm;
    int8_t   minRssiDbm;
    int8_t   maxRssiDbm;
    uint32_t advFrameCount;
    uint32_t firstSeenMs;
    uint32_t lastSeenMs;
    uint32_t lastSeenAgeMs;
};

struct TowerPassiveScanStats {
    bool               passiveScanActive;
    TowerOperatingMode operatingMode;
    uint32_t           remainingPauseSec;
    uint32_t           totalBleFramesInspected;
    uint32_t           totalSem6000FramesMatched;
    uint32_t           managedAdvFramesTotal;
    uint32_t           unassignedAdvFramesTotal;
    uint32_t           unassignedUniqueCount;
    uint32_t           gattSessionCount;
    uint32_t           skippedSilentTotal;
    uint32_t           savedChannelTimeMs;
};

struct TowerTickEvent {
    TowerEventType     type;
    TowerSessionReason reason;
    TowerOperatingMode newMode;
    size_t             slotIndex;
    char               targetLabel[24];
    char               targetMac[18];
    bool               targetIsHw3;
    int8_t             advRssiDbm;
    uint32_t           returnSyncDelayMs;
    uint32_t           sessionDurationMs;
    bool               relayCommandSuccess;
    bool               relayTargetState;
    ManagedPollReport  pollReport;
};

class SEMControlTower {
public:
    static const size_t   MAX_MANAGED_PLUGS        = 8;
    static const size_t   MAX_UNASSIGNED_PLUGS     = 16;
    static const uint32_t DEFAULT_PAUSE_GATT_TTL_MS= 15UL * 60UL * 1000UL; // 15 minutes par défaut

    explicit SEMControlTower(uint32_t nominalPollPeriodMs = 30000UL,
                             uint32_t advSilenceThresholdMs = 8000UL);
    ~SEMControlTower();

    /**
     * @brief Enregistre une instance externe ManagedSEM6000 dans le pool géré par cette Tour.
     * @return Index du slot attribué (0..MAX_MANAGED_PLUGS-1), ou -1 si le pool est plein.
     */
    int registerManagedPlug(ManagedSEM6000* plug, uint32_t domoticzFloorWh = 0);

    /**
     * @brief Enrôle à chaud (ou met à jour si déjà présente) une prise dans le pool statique pré-alloué
     *        en SRAM interne (placement new, zéro malloc/new sur le tas, synchronisation atomique Core 0/1).
     * @return Index du slot (0..MAX_MANAGED_PLUGS-1), ou -1 si le pool est plein / MAC invalide.
     */
    int enrollDynamicPlug(const char* label,
                          const char* macStr,
                          uint32_t domoticzFloorWh = 0,
                          const ManagedEnergyMirrorState* initialMirror = nullptr);

    /**
     * @brief Retire proprement à chaud une prise du pool géré.
     * @param resetPinToDefaultFirst Si true (exclusion volontaire hors réseau SEM6000), ouvre une dernière
     *        session BLE pour remettre le code PIN de la prise à sa valeur d'usine 0000 (app constructeur).
     */
    bool unenrollManagedPlugByMac(const char* macStr,
                                  bool resetPinToDefaultFirst = false,
                                  bool* outPinResetOk = nullptr);

    /**
     * @brief Configure le PIN 32 bits du parc (et l'ancien PIN pour rotation transparente sur tout le pool).
     */
    void setParkPin32(uint32_t parkPin, uint32_t previousParkPin = (uint32_t)0x00000000UL);
    uint32_t getParkPin32() const { return m_parkPin; }
    uint32_t getPreviousParkPin32() const { return m_prevParkPin; }

    /**
     * @brief Recherche l'index d'un slot géré à partir de son adresse MAC (insensible à la casse).
     * @return Index 0..MAX_MANAGED_PLUGS-1, ou -1 si non trouvée.
     */
    int findManagedSlotByMac(const char* macStr) const;

    /**
     * @brief Initialise le scanner BLE passif (NimBLEScan) et répartit les échéances initiales du pool.
     */
    bool begin();

    /**
     * @brief Démarre ou reprend le scan passif BLE en tâche de fond (0 % TX, non bloquant).
     */
    bool startPassiveScan();

    /**
     * @brief Arrête proprement le scan passif avant d'ouvrir une session GATT sur le canal BLE.
     */
    void stopPassiveScan();

    /**
     * @brief Automate non-bloquant appelé dans loop() (Core 1).
     */
    bool tick(const struct tm& espTime, TowerTickEvent& outEvent);

    /**
     * @brief Change le mode opératoire de la Tour.
     *        La mise en sommeil (TOWER_MODE_SLEEP_RESERVE) coupe totalement le scan BLE et est refusée (false)
     *        si m_managedCount > 0.
     */
    bool setOperatingMode(TowerOperatingMode mode, uint32_t pauseTtlMs = DEFAULT_PAUSE_GATT_TTL_MS);
    TowerOperatingMode getOperatingMode() const { return m_operatingMode; }
    uint32_t getRemainingPauseSec() const;

    /**
     * @brief Place une commande relais ON/OFF en Priorité 1 sur le canal BLE (par index ou par MAC).
     */
    bool queueRelayCommand(size_t slotIndex, bool turnOn);
    bool queueRelayCommandByMac(const char* macStr, bool turnOn);

    /**
     * @brief Demande une scrutation immédiate d'un slot précis ou de toutes les prises actives du pool.
     */
    bool requestImmediatePollSlot(size_t slotIndex);
    void requestImmediatePollAll();

    /**
     * @brief Modifie à chaud la période nominale de scrutation du pool (en millisecondes, >= 5000 ms).
     */
    void setNominalPollPeriodMs(uint32_t periodMs);
    uint32_t getNominalPollPeriodMs() const { return m_pollPeriodMs; }

    void setAdvSilenceThresholdMs(uint32_t thresholdMs) {
        m_advSilenceThresholdMs = (thresholdMs >= 2000UL) ? thresholdMs : 2000UL;
    }
    uint32_t getAdvSilenceThresholdMs() const { return m_advSilenceThresholdMs; }

    size_t getManagedCount() const { return m_managedCount; }
    ManagedSEM6000* getManagedPlug(size_t index) const {
        return (index < m_managedCount) ? m_slots[index].plug : nullptr;
    }

    size_t countPendingAnomalies() const;
    bool   acknowledgeAnomaly(size_t slotIndex);
    size_t acknowledgeAllAnomalies();

    bool getManagedSlotStatus(size_t index, TowerManagedStatus& outStatus) const;
    void getUnassignedPlugsSnapshot(TowerUnassignedPlug outList[], size_t maxItems, size_t& outCount) const;
    void getPassiveScanStats(TowerPassiveScanStats& outStats) const;

    // Callback interne exécuté sur Core 0 (tâche NimBLE Host)
    void onBleAdvertisementCore0(const NimBLEAdvertisedDevice* pDev);

private:
    static const uint32_t GREY_ZONE_RETRY_INTERVAL_MS  = 5000UL;
    static const uint32_t BOOT_SETTLE_AFTER_RETURN_MS  = 1200UL; // Stabilisation alimentation + mesure RMS 230 V
    static const uint32_t POST_GATT_SCAN_GRACE_MS      = 1800UL; // Fenêtre de ré-écoute minimale après session GATT
    static const uint32_t TIMEOUT_SAVED_PER_SKIP_MS    = 5000UL; // Temps de canal BLE économisé par connect(5000) évité

    struct ManagedPlugSlot {
        ManagedSEM6000* plug;
        int             ownedStorageIdx; // -1 si externe, 0..MAX_MANAGED_PLUGS-1 si placement-new interne
        uint8_t         macLsb[6];
        char            macStr[18];
        // Données d'advertising mises à jour sous m_scanMux depuis Core 0 :
        bool            advSeenEver;
        bool            advIsHw3;
        int8_t          lastRssiDbm;
        int8_t          minRssiDbm;
        int8_t          maxRssiDbm;
        float           emaRssiDbm;
        uint32_t        advFrameCount;
        uint32_t        firstSeenMs;
        uint32_t        lastSeenMs;
        bool            advReturnPending;
        bool            advReturnAnnounced;
        uint32_t        advReturnDetectedMs;
        // Données d'ordonnancement Core 1 :
        bool            isAdvSilent;
        bool            silentSkipLogged;
        uint32_t        nextPollDueMs;
        uint32_t        skippedSilentCount;
        uint32_t        advReturnCount;
        bool            pendingRelayCmd;
        bool            pendingRelayTargetOn;
    };

    struct UnassignedPlugEntry {
        bool     inUse;
        bool     announcePending;
        uint8_t  macLsb[6];
        char     macStr[18];
        bool     isHw3;
        uint8_t  mfgHeader[2];
        int8_t   lastRssiDbm;
        int8_t   minRssiDbm;
        int8_t   maxRssiDbm;
        float    emaRssiDbm;
        uint32_t advFrameCount;
        uint32_t firstSeenMs;
        uint32_t lastSeenMs;
    };

    class PassiveScanCallbacks : public NimBLEScanCallbacks {
    public:
        explicit PassiveScanCallbacks(SEMControlTower* parent) : m_parent(parent) {}
        void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override {
            if (m_parent && advertisedDevice) {
                m_parent->onBleAdvertisementCore0(advertisedDevice);
            }
        }
    private:
        SEMControlTower* m_parent;
    };

    mutable portMUX_TYPE m_scanMux;
    PassiveScanCallbacks m_scanCallbacks;
    NimBLEScan*          m_pScan;
    bool                 m_begun;
    bool                 m_passiveScanActive;

    TowerOperatingMode   m_operatingMode;
    uint32_t             m_pauseStartedMs;
    uint32_t             m_pauseDurationMs;
    bool                 m_modeChangePendingEvent;

    uint32_t             m_pollPeriodMs;
    uint32_t             m_advSilenceThresholdMs;
    uint32_t             m_parkPin;
    uint32_t             m_prevParkPin;
    uint32_t             m_lastCacheCleanupMs;
    uint32_t             m_scanResumedAtMs;
    size_t               m_rrCursor;

    ManagedPlugSlot      m_slots[MAX_MANAGED_PLUGS];
    size_t               m_managedCount;
    alignas(ManagedSEM6000) uint8_t m_ownedStorage[MAX_MANAGED_PLUGS][sizeof(ManagedSEM6000)];
    bool                 m_ownedInUse[MAX_MANAGED_PLUGS];

    UnassignedPlugEntry  m_unassigned[MAX_UNASSIGNED_PLUGS];

    uint32_t             m_totalBleFrames;
    uint32_t             m_totalSemFrames;
    uint32_t             m_managedAdvFrames;
    uint32_t             m_unassignedAdvFrames;
    uint32_t             m_gattSessionCount;
    uint32_t             m_skippedSilentTotal;

    static bool parseMacStringToLsb(const char* macStr, uint8_t outLsb[6]);
    static void formatLsbToMacString(const uint8_t lsb[6], char outStr[18]);
    static bool extractSem6000MfgSignature(const uint8_t* payload,
                                           size_t payloadLen,
                                           const uint8_t addrLsb[6],
                                           uint8_t outMfgHdr[2],
                                           bool& outIsHw3);
};

#endif // SEM_CONTROL_TOWER_H
