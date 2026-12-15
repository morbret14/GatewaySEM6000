/**
 * @file SEMTowerMqttNode.h
 * @brief Couche 3 Réseau (v0.1.3) : Nœud réseau autonome d'une SEMControlTower :
 *          1. Génération automatique de l'UID technique immuable depuis la MAC matérielle (sem_tower_XXXXXX),
 *             utilisé comme nom d'affichage au bootstrap puis comme clé interne invariante (unique_id) après
 *             personnalisation du nom humain (friendly_name) via MQTT.
 *          2. Connexion Wi-Fi résiliente à double profil NVS (Primaire + Secondaire/Secours) avec sélection
 *             par scan rapide au démarrage et mise à jour sécurisée à distance via MQTT (sans jamais exposer
 *             les mots de passe en sortie).
 *          3. Auto-découverte du broker MQTT sur le LAN par mDNS / DNS-SD (_sem6000-mqtt._tcp / _mqtt._tcp)
 *             doublée d'un cache NVS de la dernière IP valide.
 *          4. Intégration épurée Domoticz v2026.3+ via MQTT Auto-Discovery (<mqtt_client.h> ESP-IDF, zéro String) :
 *             trio de santé long terme (Statut LWT, Signal Wi-Fi dbm, Free Heap kB), l'administration opérationnelle
 *             et la matrice Sonar étant assurées par la Console Web SEMNetworkController.
 *
 * Conformité GEMINI.md Section 5 :
 *   - Zéro usage de la classe Arduino String.
 *   - Zéro allocation dynamique dans tick() ni dans le gestionnaire d'événements MQTT.
 *   - File circulaire protégée par portMUX_TYPE (RAII en SRAM interne) entre la tâche MQTT ESP-IDF et loop().
 *
 * @version 0.1.3
 * @requires SEM6000Device >= v0.4.1 (SEM6000_DEVICE_VERSION_HEX >= 0x000401)
 * @requires ManagedSEM6000 >= v0.2.1 (MANAGED_SEM6000_VERSION_HEX >= 0x000201)
 * @requires SEMControlTower >= v0.2.1 (SEM_CONTROL_TOWER_VERSION_HEX >= 0x000201)
 */

#ifndef SEM_TOWER_MQTT_NODE_H
#define SEM_TOWER_MQTT_NODE_H

#include <Arduino.h>
#include <Preferences.h>
#include <mqtt_client.h>
#include <esp_idf_version.h>
#include "SEMControlTower.h"

static_assert(SEM_CONTROL_TOWER_VERSION_HEX >= 0x000201,
              "SEMTowerMqttNode v0.1.3 requiert SEMControlTower >= v0.2.1");

#define SEM_TOWER_MQTT_NODE_VERSION_STR "0.1.3"
#define SEM_TOWER_MQTT_NODE_VERSION_HEX 0x000103

struct SEMTowerBootstrapSeed {
    const char* wifiPrimarySsid;
    const char* wifiPrimaryPass;
    const char* wifiSecondarySsid;
    const char* wifiSecondaryPass;
    const char* mqttUser;
    const char* mqttPassword;
    const char* fallbackBrokerHost; // Optionnel ("" par défaut : découvert automatiquement via mDNS)
    uint16_t    fallbackBrokerPort; // 1883 par défaut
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

private:
    static const size_t   RX_QUEUE_CAPACITY          = 8;
    static const size_t   RX_TOPIC_MAX_LEN           = 96;
    static const size_t   RX_PAYLOAD_MAX_LEN         = 384;
    static const uint32_t TELEMETRY_PUBLISH_PERIOD_MS= 20000UL;
    static const uint32_t WIFI_RECHECK_PERIOD_MS     = 15000UL;

    struct RxMqttMessage {
        bool used;
        bool retained;
        char topic[RX_TOPIC_MAX_LEN];
        char payload[RX_PAYLOAD_MAX_LEN];
    };

    SEMControlTower&         m_tower;
    esp_mqtt_client_handle_t m_mqttClient;
    mutable portMUX_TYPE     m_rxMux;

    // Identité & Configuration persistante NVS ("tower_cfg")
    uint8_t  m_staMac[6];
    char     m_towerUid[24];      // Clé technique invariante ex: "sem_tower_a4c138"
    char     m_friendlyName[40];  // Nom humain affiché dans Domoticz (défaut bootstrap = "SEMControlTower [A4C138]")

    char     m_wifiSsid1[33];
    char     m_wifiPass1[65];
    char     m_wifiSsid2[33];
    char     m_wifiPass2[65];
    char     m_activeWifiSsid[33];

    char     m_mqttUser[33];
    char     m_mqttPass[65];
    char     m_brokerHost[64];
    uint16_t m_brokerPort;
    bool     m_brokerDiscoveredViaMdns;

    // Topics pré-formatés une seule fois (zéro allocation)
    char     m_topicStatusLwt[64];
    char     m_topicTelemetryJson[64];
    char     m_topicPassiveScanJson[64];
    char     m_topicConfigSub[64];
    char     m_topicConfigCurrentPub[72];
    char     m_topicCmdWifiSub[64];
    char     m_topicCmdModeSub[64];
    char     m_topicCmdPollSecSub[64];
    char     m_topicStateWifiRssiPub[64];
    char     m_topicStateFreeHeapPub[64];

    // État dynamique
    bool          m_nvsPreloaded;
    volatile bool m_mqttConnected;
    volatile bool m_onConnectBootstrapPending;
    bool          m_pendingReboot;
    uint32_t      m_pendingRebootAtMs;
    uint32_t      m_lastTelemetryPubMs;
    uint32_t      m_lastWifiCheckMs;

    // File circulaire de réception Core 0 / tâche MQTT -> Core 1
    RxMqttMessage m_rxQueue[RX_QUEUE_CAPACITY];
    size_t        m_rxHead;
    size_t        m_rxTail;

    void initHardwareUidAndDefaultName();
    void buildTopicStrings();
    void loadOrSeedNvsConfig(const SEMTowerBootstrapSeed& seed);
    void saveNvsConfig();

    bool connectWifiResilient();
    bool syncNtpMonotonic();
    bool discoverMqttBrokerMdns(char* outHost, size_t hostMaxLen, uint16_t& outPort);
    bool startMqttClient();

    void enqueueIncomingMessageFromIsrTask(const char* topic, int topicLen, const char* data, int dataLen, bool retained);
    bool dequeueIncomingMessage(RxMqttMessage& outMsg);
    void processIncomingMessage(const RxMqttMessage& msg);

    void handleModeCommand(const char* modeStr);
    void handlePollSecCommand(const char* secStr);
    void handleJsonConfigUpdate(const char* jsonStr, bool allowWifiSecrets, bool ignoreOperatingMode = false);

    void publishAutoDiscoveryConfigs();
    void publishEffectiveConfigSnapshot();
    void publishTelemetryAndScanState();

    static const char* operatingModeToDomoticzOption(TowerOperatingMode mode);
    static void mqttEventHandlerStatic(void* handlerArgs, esp_event_base_t base, int32_t eventId, void* eventData);

    // Mini-extracteurs JSON sans allocation mémoire
    static bool extractJsonString(const char* json, const char* key, char* outVal, size_t maxLen);
    static bool extractJsonUint32(const char* json, const char* key, uint32_t& outVal);
};

#endif // SEM_TOWER_MQTT_NODE_H
