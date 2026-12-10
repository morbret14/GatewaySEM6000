/**
 * @file SEMControlTower.h
 * @brief Couche 3 (v0.1.1) : Tour de Contrôle Locale d'un secteur de prises Voltcraft SEM6000-FR.
 *
 * Responsabilités principales :
 *   1. Radar Passif Continu (0 % TX sur les canaux d'advertising 37/38/39 pendant tous les temps morts) :
 *      - Filtrage matériel sans faux positif via la signature miroir Manufacturer Data (Mfg[2..7] == reverse(MAC)).
 *      - Suivi radio temps réel (présence, RSSI instantané/moyen/min/max, cadence) de l'escadrille gérée.
 *      - Débusquage automatique des « Cibles Furtives » (prises SEM6000 hors secteur présentes dans le voisinage),
 *        avec identification passive de leur génération (HW 2.0 = 01 18 vs HW 3.0 = 00 00) sans aucune connexion GATT.
 *   2. Gestion de la Piste BLE Unique (alternance stricte Radar Passif <-> Atterrissage GATT) selon 4 priorités :
 *      - Priorité 1 : Ordre relais ON/OFF immédiat (opérateur / futur MQTT).
 *      - Priorité 2 : Débouclage prioritaire de sortie de ZONE_GRISE dès T_ESP32 >= HH:00:30.
 *      - Priorité 3 : Interception éclair (< 1 s) au retour secteur d'une prise gérée redevenue active au Radar.
 *      - Priorité 4 : Scrutation périodique nominale avec coupe-circuit Radar (0 ms de gel de piste si prise muette).
 *
 * Conformité GEMINI.md Section 5 :
 *   - Zéro usage de la classe Arduino String (buffers statiques char[] exclusivement).
 *   - Zéro allocation dynamique dans tick() ni dans le callback radio Core 0.
 *   - Synchronisation Core 0 (NimBLE Host) <-> Core 1 (Application) par section critique portMUX_TYPE RAII en SRAM interne.
 *
 * @version 0.1.1
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.1 (MANAGED_SEM6000_VERSION_HEX >= 0x000201)
 */

#ifndef SEM_CONTROL_TOWER_H
#define SEM_CONTROL_TOWER_H

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <ctime>
#include "SEM6000Device.h"
#include "ManagedSEM6000.h"

static_assert(SEM6000_DEVICE_VERSION_HEX >= 0x000401,
              "SEMControlTower v0.1.1 requiert SEM6000Device >= v0.4.1");
static_assert(MANAGED_SEM6000_VERSION_HEX >= 0x000201,
              "SEMControlTower v0.1.1 requiert ManagedSEM6000 >= v0.2.1");

#define SEM_CONTROL_TOWER_VERSION_MAJOR 0
#define SEM_CONTROL_TOWER_VERSION_MINOR 1
#define SEM_CONTROL_TOWER_VERSION_PATCH 1
#define SEM_CONTROL_TOWER_VERSION_HEX   0x000101
#define SEM_CONTROL_TOWER_VERSION_STR   "0.1.1"

enum TowerEventType : uint8_t {
    TOWER_EVENT_NONE = 0,          // Aucune action GATT ce tour-ci (le Radar Passif veille)
    TOWER_EVENT_BOGEY_DISCOVERED,  // Nouvelle cible SEM6000 hors secteur débusquée par le Radar !
    TOWER_EVENT_RADAR_WAKEUP_SEEN, // Une prise gérée qui était muette vient de réapparaître au Radar !
    TOWER_EVENT_POLL_COMPLETED,    // Atterrissage GATT terminé sur une prise gérée
    TOWER_EVENT_SKIPPED_SILENT,    // Approche annulée en 0 ms par le coupe-circuit Radar (prise muette)
    TOWER_EVENT_RELAY_EXECUTED     // Ordre relais prioritaire ON/OFF exécuté
};

enum TowerLandingReason : uint8_t {
    TOWER_REASON_NONE = 0,
    TOWER_REASON_RELAY_CMD,        // Priorité 1 : Commande relais urgente
    TOWER_REASON_GREY_ZONE,        // Priorité 2 : Sortie de ZONE_GRISE post-heure pile
    TOWER_REASON_RADAR_WAKEUP,     // Priorité 3 : Interception retour secteur / libération BLE détectée au Radar
    TOWER_REASON_SCHEDULED_POLL    // Priorité 4 : Échéance nominale (écho Radar confirmé)
};

struct TowerManagedStatus {
    bool     registered;
    char     label[24];
    char     mac[18];
    bool     advSeenEver;
    bool     advIsHw3;
    bool     isRadarSilent;
    int8_t   lastRssiDbm;
    float    avgRssiDbm;
    int8_t   minRssiDbm;
    int8_t   maxRssiDbm;
    uint32_t advEchoCount;
    uint32_t lastSeenAgeMs;
    uint32_t nextPollInMs;
    uint32_t skippedByRadarCount;
    uint32_t radarWakeupCount;
    uint32_t perpetualIndexWh;
    bool     inGreyZone;
    bool     needsDecision;
};

struct TowerBogeyTarget {
    bool     inUse;
    char     mac[18];
    bool     isHw3;
    uint8_t  mfgHeader[2];
    int8_t   lastRssiDbm;
    float    avgRssiDbm;
    int8_t   minRssiDbm;
    int8_t   maxRssiDbm;
    uint32_t echoCount;
    uint32_t firstSeenMs;
    uint32_t lastSeenMs;
    uint32_t lastSeenAgeMs;
};

struct TowerRadarStats {
    bool     radarCurrentlyScanning;
    uint32_t totalBleFramesInspected;
    uint32_t totalSem6000FramesMatched;
    uint32_t managedEchoesTotal;
    uint32_t bogeyEchoesTotal;
    uint32_t bogeyUniqueCount;
    uint32_t gattLandingsCount;
    uint32_t radarSkipsCount;
    uint32_t savedRunwayMsEstimate;
};

struct TowerTickEvent {
    TowerEventType     type;
    TowerLandingReason reason;
    size_t             slotIndex;
    char               targetLabel[24];
    char               targetMac[18];
    bool               targetIsHw3;
    int8_t             radarRssiDbm;
    uint32_t           wakeupReactionMs;
    uint32_t           landingDurationMs;
    bool               relayCommandSuccess;
    bool               relayTargetState;
    ManagedPollReport  pollReport;
};

class SEMControlTower {
public:
    static const size_t MAX_MANAGED_PLUGS = 8;
    static const size_t MAX_BOGEY_TARGETS = 16;

    explicit SEMControlTower(uint32_t nominalPollPeriodMs = 30000UL,
                             uint32_t radarSilenceThresholdMs = 8000UL);
    ~SEMControlTower();

    /**
     * @brief Enregistre une instance statique ManagedSEM6000 dans l'escadrille de cette Tour.
     * @return Index du slot attribué (0..MAX_MANAGED_PLUGS-1), ou -1 si table pleine.
     */
    int registerManagedPlug(ManagedSEM6000* plug, uint32_t domoticzFloorWh = 0);

    /**
     * @brief Initialise la pile radio Radar (NimBLEScan passif) et décale initialement les créneaux
     *        de l'escadrille pour lisser l'occupation de la piste au démarrage.
     */
    bool begin();

    /**
     * @brief Démarre ou reprend l'écoute Radar Passive en tâche de fond (non bloquant).
     */
    bool startPassiveRadar();

    /**
     * @brief Coupe proprement l'écoute Radar avant d'engager la piste BLE pour une connexion GATT.
     */
    void stopPassiveRadar();

    /**
     * @brief Automate principal non-bloquant à appeler à chaque tour de loop() (Core 1).
     *        Retourne true lorsqu'un événement notable (découverte Bogey, réveil Radar, fin de poll,
     *        économie de piste sur prise muette ou commande relais) s'est produit ce tour-ci.
     */
    bool tick(const struct tm& espTime, TowerTickEvent& outEvent);

    /**
     * @brief Place un ordre relais ON/OFF en Priorité 1 sur la piste BLE.
     */
    bool queueRelayCommand(size_t slotIndex, bool turnOn);

    /**
     * @brief Force une revue immédiate de toutes les prises gérées présentes au Radar.
     */
    void requestImmediatePollAll();

    /**
     * @brief Modifie à chaud la période nominale des vols réguliers.
     */
    void setNominalPollPeriodMs(uint32_t periodMs);
    uint32_t getNominalPollPeriodMs() const { return m_pollPeriodMs; }

    void setRadarSilenceThresholdMs(uint32_t thresholdMs) {
        m_radarSilenceThresholdMs = (thresholdMs >= 2000UL) ? thresholdMs : 2000UL;
    }
    uint32_t getRadarSilenceThresholdMs() const { return m_radarSilenceThresholdMs; }

    size_t getManagedCount() const { return m_managedCount; }
    ManagedSEM6000* getManagedPlug(size_t index) const {
        return (index < m_managedCount) ? m_slots[index].plug : nullptr;
    }

    size_t countPendingAnomalies() const;
    bool   acknowledgeAnomaly(size_t slotIndex);
    size_t acknowledgeAllAnomalies();

    bool getManagedSlotStatus(size_t index, TowerManagedStatus& outStatus) const;
    void getBogeyTargetsSnapshot(TowerBogeyTarget outBogeys[], size_t maxItems, size_t& outCount) const;
    void getRadarStats(TowerRadarStats& outStats) const;

    // Appelé en interne depuis le callback NimBLE (Core 0)
    void onBleAdvertisementCore0(const NimBLEAdvertisedDevice* pDev);

private:
    static const uint32_t GREY_ZONE_RETRY_INTERVAL_MS = 5000UL;
    static const uint32_t BOOT_SETTLE_AFTER_WAKEUP_MS = 1200UL; // Stabilisation rail + mesure RMS 230V après mise sous tension (v0.1.1)
    static const uint32_t POST_GATT_RADAR_GRACE_MS    = 1800UL; // Ré-écoute minimale après un atterrissage GATT avant tout verdict de silence
    static const uint32_t TIMEOUT_SAVED_PER_SKIP_MS   = 5000UL; // Économie d'un connect(5000) évité

    struct ManagedSlot {
        ManagedSEM6000* plug;
        uint8_t         macLsb[6];          // Adresse MAC en ordre filaire LSB-first (NimBLE ble_addr_t.val)
        char            macStr[18];
        // Données Radar mises à jour sous m_radarMux depuis Core 0 :
        bool            advSeenEver;
        bool            advIsHw3;
        int8_t          lastRssiDbm;
        int8_t          minRssiDbm;
        int8_t          maxRssiDbm;
        float           emaRssiDbm;
        uint32_t        advEchoCount;
        uint32_t        firstSeenMs;
        uint32_t        lastSeenMs;
        bool            radarWakeupPending;
        bool            radarWakeupAnnounced;
        uint32_t        radarWakeupDetectedMs;
        // Données d'ordonnancement Core 1 :
        bool            isRadarSilent;
        bool            silentSkipLogged;
        uint32_t        nextPollDueMs;
        uint32_t        skippedByRadarCount;
        uint32_t        radarWakeupCount;
        bool            pendingRelayCmd;
        bool            pendingRelayTargetOn;
    };

    struct InternalBogey {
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
        uint32_t echoCount;
        uint32_t firstSeenMs;
        uint32_t lastSeenMs;
    };

    class RadarScanCallbacks : public NimBLEScanCallbacks {
    public:
        explicit RadarScanCallbacks(SEMControlTower* parent) : m_parent(parent) {}
        void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override {
            if (m_parent && advertisedDevice) {
                m_parent->onBleAdvertisementCore0(advertisedDevice);
            }
        }
    private:
        SEMControlTower* m_parent;
    };

    mutable portMUX_TYPE m_radarMux;
    RadarScanCallbacks   m_scanCallbacks;
    NimBLEScan*          m_pScan;
    bool                 m_begun;
    bool                 m_radarActive;

    uint32_t             m_pollPeriodMs;
    uint32_t             m_radarSilenceThresholdMs;
    uint32_t             m_lastCacheCleanupMs;
    uint32_t             m_radarResumedAtMs;
    size_t               m_rrCursor;

    ManagedSlot          m_slots[MAX_MANAGED_PLUGS];
    size_t               m_managedCount;

    InternalBogey        m_bogeys[MAX_BOGEY_TARGETS];

    // Compteurs statistiques globaux
    uint32_t             m_totalBleFrames;
    uint32_t             m_totalSemFrames;
    uint32_t             m_managedEchoes;
    uint32_t             m_bogeyEchoes;
    uint32_t             m_gattLandings;
    uint32_t             m_radarSkips;

    static bool parseMacStringToLsb(const char* macStr, uint8_t outLsb[6]);
    static void formatLsbToMacString(const uint8_t lsb[6], char outStr[18]);
    static bool extractSem6000MfgSignature(const uint8_t* payload,
                                           size_t payloadLen,
                                           const uint8_t addrLsb[6],
                                           uint8_t outMfgHdr[2],
                                           bool& outIsHw3);
};

#endif // SEM_CONTROL_TOWER_H
