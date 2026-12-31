/**
 * @file SEMTowerMqttNode.h
 * @brief Couche 3 Réseau (v0.2.8) : Nœud réseau autonome d'une SEMControlTower :
 *          1. Génération automatique de l'UID technique immuable depuis la MAC matérielle (sem_tower_XXXXXX),
 *             utilisé comme nom d'affichage au bootstrap puis comme clé interne invariante (unique_id) après
 *             personnalisation du nom humain (friendly_name) via MQTT.
 *          2. Connexion Wi-Fi résiliente à double profil NVS (Primaire + Secondaire/Secours).
 *          3. Auto-découverte du broker MQTT sur le LAN par mDNS / DNS-SD (_sem6000-mqtt._tcp / _mqtt._tcp)
 *             doublée d'un cache NVS de la dernière IP valide.
 *          4. Intégration épurée Domoticz v2026.3+ via MQTT Auto-Discovery (<mqtt_client.h> ESP-IDF, zéro String) :
 *             - Pour la Tour : trio de santé long terme (Statut LWT, Signal Wi-Fi dbm, Free Heap kB).
 *             - Pour chaque Prise enrôlée via assigned_pool : Switch Relais ON/OFF (Priorité 1) + Puissance (W)
 *               & Index Perpétuel Monotone (kWh, total_increasing) fusionnés en compteur General / kWh Domoticz.
 *          5. Synchronisation bidirectionnelle avec la Console Web SEMNetworkController :
 *             - Enrôlement / désaffectation dynamique à chaud (assigned_pool -> active_pool).
 *             - Application matérielle de hardware_config (LED Ring, Pmax, Tarif 0.10 €/kWh, HC=OFF) + confirmation
 *               de lecture réelle hardware_config/current et purge systématique Schedulers=0 / Random=OFF / Timer=STOP.
 *             - Miroir énergétique inter-tours (energy_mirror) pour continuité sans perte lors des transferts.
 *
 * Conformité GEMINI.md Section 5 :
 *   - Zéro usage de la classe Arduino String.
 *   - Zéro allocation dynamique dans tick(), notifyTowerEvent() ni dans le callback MQTT.
 *   - File circulaire protégée par portMUX_TYPE (RAII en SRAM interne) entre la tâche MQTT ESP-IDF et loop().
 *
 * @version 0.2.8
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.5 (MANAGED_SEM6000_VERSION_HEX >= 0x000205)
 * @requires SEMControlTower >= v0.3.3 (SEM_CONTROL_TOWER_VERSION_HEX >= 0x000303)
 */

#ifndef SEM_TOWER_MQTT_NODE_H
#define SEM_TOWER_MQTT_NODE_H

#include <Arduino.h>
#include <Preferences.h>
#include <mqtt_client.h>
#include <esp_idf_version.h>
#include "SEMControlTower.h"

static_assert(SEM_CONTROL_TOWER_VERSION_HEX >= 0x000303,
              "SEMTowerMqttNode v0.2.8 requiert SEMControlTower >= v0.3.3");

#define SEM_TOWER_MQTT_NODE_VERSION_STR "0.2.8"
#define SEM_TOWER_MQTT_NODE_VERSION_HEX 0x000208

struct SEMTowerBootstrapSeed {
    const char* wifiPrimarySsid;
    const char* wifiPrimaryPass;
    const char* wifiSecondarySsid;
    const char* wifiSecondaryPass;
    const char* mqttUser;
    const char* mqttPassword;
    const char* fallbackBrokerHost; // Optionnel ("" par défaut : découvert automatiquement via mDNS)
    uint16_t    fallbackBrokerPort; // 1883 par défaut
    uint32_t    initialParkPin32;   // Optionnel (0x00000000 par défaut si non défini dans wifi_secrets.h)
};

class SEMTowerMqttNode {
public:
    explicit SEMTowerMqttNode(SEMControlTower& tower);
    ~SEMTowerMqttNode();

    /**
     * @brief Pré-charge l'identité matérielle et la configuration NVS (dont op_mode = Sommeil/Réserve)
     *        AVANT l'appel à SEMControlTower::begin(), afin qu'une Tour endormie n'allume pas son
     *        scanner BLE au redémarrage.
     */
    void preloadNvsConfig(const SEMTowerBootstrapSeed& seed);

    /**
     * @brief Charge la configuration NVS (si non pré-chargée), connecte le Wi-Fi (Primaire ou Secondaire),
     *        synchronise NTP (UTC+1 fixe), découvre le broker MQTT par mDNS et démarre le client MQTT.
     */
    bool begin(const SEMTowerBootstrapSeed& seed);

    /**
     * @brief Automate non-bloquant à appeler dans loop() (Core 1) :
     *        traite les commandes/configurations MQTT reçues, gère la reconnexion Wi-Fi si nécessaire
     *        et publie périodiquement la télémétrie et le bilan de scan passif de la Tour.
     */
    void tick();

    /**
     * @brief Transmet à la couche MQTT un événement produit par SEMControlTower::tick()
     *        (fin de relevé GATT d'une prise, exécution d'une commande relais, détection hors pool, etc.).
     */
    void notifyTowerEvent(const TowerTickEvent& ev);

    /**
     * @brief Force une publication immédiate de l'état complet de la Tour et du scan passif BLE.
     */
    void publishFullStateNow();

    /**
     * @brief Permet de mettre à jour explicitement en NVS l'hôte du broker MQTT (ex. secours console).
     */
    bool setCachedBrokerAddress(const char* host, uint16_t port = 1883);

    bool        isWifiConnected() const;
    bool        isMqttConnected() const { return m_mqttConnected; }
    const char* getTowerUid() const { return m_towerUid; }
    const char* getFriendlyName() const { return m_friendlyName; }
    const char* getActiveWifiSsid() const { return m_activeWifiSsid; }
    const char* getBrokerHost() const { return m_brokerHost; }
    uint16_t    getBrokerPort() const { return m_brokerPort; }
    bool        hasSecondaryWifi() const { return m_wifiSsid2[0] != '\0'; }
    static const char* getBinaryManifest();

private:
    static const size_t   RX_QUEUE_CAPACITY           = 24;
    static const size_t   RX_TOPIC_MAX_LEN            = 104;
    static const size_t   RX_PAYLOAD_MAX_LEN          = 1280;
    static const size_t   MAX_PLUG_CACHE_ENTRIES      = 16;
    static const uint32_t TELEMETRY_PUBLISH_PERIOD_MS = 20000UL;
    static const uint32_t HEALTH_PUBLISH_PERIOD_MS    = 60000UL;
    static const uint32_t WIFI_RECHECK_PERIOD_MS      = 15000UL;
    static const uint32_t BROKER_FAILOVER_TIMEOUT_MS  = 25000UL;
    static const uint32_t BROKER_FAILBACK_CHECK_MS    = 300000UL;

    struct RxMqttMessage {
        bool used;
        bool retained;
        char topic[RX_TOPIC_MAX_LEN];
        char payload[RX_PAYLOAD_MAX_LEN];
    };

    struct PlugNodeCache {
        bool                     inUse;
        bool                     currentlyAssigned;
        bool                     discoveryPublished;
        char                     plugUid[28];      // ex: "sem_plug_b0b1136b43f0"
        char                     mac[18];          // ex: "b0:b1:13:6b:43:f0"
        char                     friendlyName[40]; // ex: "Bureau"
        ManagedEnergyMirrorState mirror;
        ManagedHardwareDesired   desiredHw;
        bool                     hasTelemetry;
        bool                     lastRelayOn;
        float                    lastPowerW;
        uint8_t                  lastVoltageV;
        float                    lastCurrentA;
        uint8_t                  lastFreqHz;
        uint32_t                 lastPerpetualWh;
        uint8_t                  consecutiveFails;
        // Sondes Niveau 1 (Surveillance) & Niveau 2 (Apprentissage / Débogage)
        uint32_t                 gattOkCount;
        uint32_t                 gattFailConnectCount;
        uint32_t                 gattFailAuthCount;
        uint32_t                 gattFailCmdCount;
        uint32_t                 greyZoneDeferCount;
        uint32_t                 b2CatchupCount;
        float                    emaDurationMs;
        uint16_t                 lastDurationMs;
        uint16_t                 maxDurationMs;
        uint32_t                 maxSingleDeltaWh;
        int16_t                  lastPlugDriftSec;
        bool                     hasPlugDriftSample;
    };

    SEMControlTower&         m_tower;
    esp_mqtt_client_handle_t m_mqttClient;
    mutable portMUX_TYPE     m_rxMux;

    // Identité & Configuration persistante NVS ("tower_cfg")
    uint8_t  m_staMac[6];
    char     m_towerUid[24];      // Clé technique invariante ex: "sem_tower_a4c138"
    char     m_friendlyName[40];  // Nom humain affiché dans Domoticz

    char     m_wifiSsid1[33];
    char     m_wifiPass1[65];
    char     m_wifiSsid2[33];
    char     m_wifiPass2[65];
    char     m_activeWifiSsid[33];

    char     m_mqttUser[33];
    char     m_mqttPass[65];
    char     m_brokerHost[64];
    char     m_brokerPrimaryHost[64];
    char     m_brokerSecondaryHost[64];
    uint16_t m_brokerPort;
    bool     m_brokerDiscoveredViaMdns;

    // Topics pré-formatés une seule fois (zéro allocation)
    char     m_topicStatusLwt[64];
    char     m_topicTelemetryJson[64];
    char     m_topicPassiveScanJson[64];
    char     m_topicConfigSub[64];
    char     m_topicConfigCurrentPub[72];
    char     m_topicAssignedPoolSub[72];
    char     m_topicActivePoolPub[72];
    char     m_topicCmdWifiSub[64];
    char     m_topicCmdPinSub[64];
    char     m_topicCmdOtaSub[64];
    char     m_topicOtaStatusPub[64];
    char     m_topicHealthPub[64];
    char     m_topicCmdDiagSub[64];
    char     m_topicCmdModeSub[64];
    char     m_topicCmdPollSecSub[64];
    char     m_topicStateWifiRssiPub[64];
    char     m_topicStateFreeHeapPub[64];

    // État dynamique
    bool          m_nvsPreloaded;
    bool          m_preferSecondaryWifi;
    volatile bool m_mqttConnected;
    volatile bool m_onConnectBootstrapPending;
    bool          m_pendingReboot;
    uint32_t      m_pendingRebootAtMs;
    bool          m_pendingWifiReconnect;
    uint32_t      m_pendingWifiReconnectAtMs;
    bool          m_pendingOta;
    uint32_t      m_pendingOtaAtMs;
    char          m_otaUrl[192];
    char          m_otaExpectedMd5[33];
    uint32_t      m_otaExpectedSize;
    uint32_t      m_lastTelemetryPubMs;
    uint32_t      m_lastHealthPubMs;
    uint32_t      m_lastWifiCheckMs;
    bool          m_pendingBrokerSwitch;
    uint32_t      m_pendingBrokerSwitchAtMs;
    char          m_pendingBrokerTargetHost[64];
    uint16_t      m_pendingBrokerTargetPort;
    uint32_t      m_mqttDisconnectedSinceMs;
    uint32_t      m_lastBrokerFailbackCheckMs;
    uint8_t       m_brokerFailoverAttempts;

    // Sondes boîte noire & observabilité (BKL-013)
    bool              m_bootProbeRecorded;
    uint32_t          m_bootCount;
    uint32_t          m_crashCount;
    char              m_lastResetReason[16];
    char              m_lastCrashReason[16];
    bool              m_wifiWasConnected;
    uint32_t          m_wifiDisconnectCount;
    volatile bool     m_hadMqttConnectedOnce;
    volatile uint32_t m_mqttDisconnectCount;
    uint32_t          m_towerGattOkTotal;
    uint32_t          m_towerGattFailTotal;
    bool              m_learningProbesActive;
    char              m_learningScope[32];

    // File circulaire de réception Core 0 / tâche MQTT -> Core 1
    RxMqttMessage m_rxQueue[RX_QUEUE_CAPACITY];
    size_t        m_rxHead;
    size_t        m_rxTail;

    // Cache statique des prises connues / assignées (zéro allocation dynamique)
    PlugNodeCache m_plugCache[MAX_PLUG_CACHE_ENTRIES];

    void initHardwareUidAndDefaultName();
    void buildTopicStrings();
    void recordBootProbeInNvs();
    void loadOrSeedNvsConfig(const SEMTowerBootstrapSeed& seed);
    void saveNvsConfig();

    bool connectWifiResilient();
    bool syncNtpMonotonic();
    bool discoverMqttBrokerMdns(char* outHost, size_t hostMaxLen, uint16_t& outPort);
    static bool probeBrokerTcpReachable(const char* host, uint16_t port, uint32_t timeoutMs = 750UL);
    bool switchActiveBrokerCleanly(const char* newHost, uint16_t newPort, bool viaMdns);
    const char* getActiveBrokerSlotLabel() const;
    void handleNetworkPolicyUpdate(const char* jsonStr);
    bool startMqttClient();

    void enqueueIncomingMessageFromIsrTask(const char* topic, int topicLen, const char* data, int dataLen, bool retained);
    bool dequeueIncomingMessage(RxMqttMessage& outMsg);
    void processIncomingMessage(const RxMqttMessage& msg);

    void handleModeCommand(const char* modeStr);
    void handlePollSecCommand(const char* secStr);
    void handlePinCommand(const char* jsonStr);
    void handleOtaCommand(const char* jsonStr);
    void publishOtaStatus(const char* state, int progressPct, const char* message);
    void executeHttpOtaUpdate();
    void handleJsonConfigUpdate(const char* jsonStr, bool allowWifiSecrets, bool ignoreOperatingMode = false);

    // Gestion dynamique du pool de prises gérées & Domoticz Auto-Discovery des prises
    PlugNodeCache* findPlugCacheByUid(const char* plugUid);
    PlugNodeCache* findPlugCacheByMac(const char* macStr);
    PlugNodeCache* ensurePlugCacheEntry(const char* plugUid, const char* macStr);

    void handleAssignedPoolUpdate(const char* jsonStr);
    void handlePlugHardwareConfig(const char* plugUid, const char* jsonStr);
    void handlePlugEnergyMirror(const char* plugUid, const char* jsonStr);
    void handlePlugRelayCommand(const char* plugUid, const char* payload);
    void handlePlugSetIndexCommand(const char* plugUid, const char* jsonStr);

    void publishAutoDiscoveryConfigs();
    void publishEffectiveConfigSnapshot();
    void publishActivePoolSnapshot();
    void publishTelemetryAndScanState();
    void publishHealthReport();
    void handleObservabilityPolicyUpdate(const char* jsonStr);
    void handleDiagCommand(const char* jsonStr);
    bool isPlugInLearningScope(const PlugNodeCache& p) const;

    void publishPlugAutoDiscovery(PlugNodeCache& entry);
    void publishPlugPollTelemetry(PlugNodeCache& entry, const TowerTickEvent& ev);
    void publishPlugHardwareReported(const PlugNodeCache& entry, const ManagedSanitizeReport& san);
    void publishPlugRelayFeedback(PlugNodeCache& entry, bool relayOn);

    static bool normalizeMacLower(const char* rawMac, char outMac[18]);
    static bool macToPlugUid(const char* macStr, char outUid[28]);
    static bool plugUidToMac(const char* plugUid, char outMac[18]);
    static bool parsePinHex32(const char* hexStr, uint32_t& outPin);
    static void computePinFingerprintTag(uint32_t pin, char outTag[16]);

    static const char* operatingModeToDomoticzOption(TowerOperatingMode mode);
    static void mqttEventHandlerStatic(void* handlerArgs, esp_event_base_t base, int32_t eventId, void* eventData);

    // Mini-extracteurs JSON sans allocation mémoire
    static bool extractJsonString(const char* json, const char* key, char* outVal, size_t maxLen);
    static bool extractJsonUint32(const char* json, const char* key, uint32_t& outVal);
    static bool extractJsonBool(const char* json, const char* key, bool& outVal);
    static bool extractJsonFloat(const char* json, const char* key, float& outVal);
    static bool parseHHMMToMinutes(const char* hhmm, uint16_t& outMin);
};

#endif // SEM_TOWER_MQTT_NODE_H
