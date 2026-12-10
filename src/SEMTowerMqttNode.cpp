/**
 * @file SEMTowerMqttNode.cpp
 * @brief Implémentation de SEMTowerMqttNode v0.1.1 (UID matériel, double Wi-Fi, mDNS Avahi & Domoticz Auto-Discovery).
 * @version 0.1.1
 * @requires SEM6000Device >= v0.4.1
 * @requires ManagedSEM6000 >= v0.2.1
 * @requires SEMControlTower >= v0.2.0
 */

#include "SEMTowerMqttNode.h"
#include <WiFi.h>
#include <mdns.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace {
class MqttQueueGuard {
public:
    explicit MqttQueueGuard(portMUX_TYPE* mux) : m_mux(mux) {
        portENTER_CRITICAL(m_mux);
    }
    ~MqttQueueGuard() {
        portEXIT_CRITICAL(m_mux);
    }
    MqttQueueGuard(const MqttQueueGuard&) = delete;
    MqttQueueGuard& operator=(const MqttQueueGuard&) = delete;
private:
    portMUX_TYPE* m_mux;
};

static const char* NVS_TOWER_NS = "tower_cfg";
} // namespace

SEMTowerMqttNode::SEMTowerMqttNode(SEMControlTower& tower)
    : m_tower(tower),
      m_mqttClient(nullptr),
      m_rxMux(portMUX_INITIALIZER_UNLOCKED),
      m_brokerPort(1883),
      m_brokerDiscoveredViaMdns(false),
      m_mqttConnected(false),
      m_onConnectBootstrapPending(false),
      m_pendingReboot(false),
      m_pendingRebootAtMs(0),
      m_lastTelemetryPubMs(0),
      m_lastWifiCheckMs(0),
      m_rxHead(0),
      m_rxTail(0) {
    memset(m_staMac, 0, sizeof(m_staMac));
    memset(m_towerUid, 0, sizeof(m_towerUid));
    memset(m_friendlyName, 0, sizeof(m_friendlyName));
    memset(m_wifiSsid1, 0, sizeof(m_wifiSsid1));
    memset(m_wifiPass1, 0, sizeof(m_wifiPass1));
    memset(m_wifiSsid2, 0, sizeof(m_wifiSsid2));
    memset(m_wifiPass2, 0, sizeof(m_wifiPass2));
    memset(m_activeWifiSsid, 0, sizeof(m_activeWifiSsid));
    memset(m_mqttUser, 0, sizeof(m_mqttUser));
    memset(m_mqttPass, 0, sizeof(m_mqttPass));
    memset(m_brokerHost, 0, sizeof(m_brokerHost));
    memset(m_rxQueue, 0, sizeof(m_rxQueue));
}

SEMTowerMqttNode::~SEMTowerMqttNode() {
    if (m_mqttClient) {
        esp_mqtt_client_stop(m_mqttClient);
        esp_mqtt_client_destroy(m_mqttClient);
        m_mqttClient = nullptr;
    }
}

void SEMTowerMqttNode::initHardwareUidAndDefaultName() {
    esp_read_mac(m_staMac, ESP_MAC_WIFI_STA);
    snprintf(m_towerUid, sizeof(m_towerUid), "sem_tower_%02x%02x%02x",
             (unsigned)m_staMac[3], (unsigned)m_staMac[4], (unsigned)m_staMac[5]);
    // Nom d'affichage initial au bootstrap (avant baptême humain via MQTT)
    snprintf(m_friendlyName, sizeof(m_friendlyName), "SEMControlTower [%02X%02X%02X]",
             (unsigned)m_staMac[3], (unsigned)m_staMac[4], (unsigned)m_staMac[5]);
}

void SEMTowerMqttNode::buildTopicStrings() {
    snprintf(m_topicStatusLwt,           sizeof(m_topicStatusLwt),           "sem6000/towers/%s/status",              m_towerUid);
    snprintf(m_topicTelemetryJson,       sizeof(m_topicTelemetryJson),       "sem6000/towers/%s/telemetry",           m_towerUid);
    snprintf(m_topicPassiveScanJson,     sizeof(m_topicPassiveScanJson),     "sem6000/towers/%s/passive_scan",        m_towerUid);
    snprintf(m_topicConfigSub,           sizeof(m_topicConfigSub),           "sem6000/towers/%s/config",              m_towerUid);
    snprintf(m_topicConfigCurrentPub,    sizeof(m_topicConfigCurrentPub),    "sem6000/towers/%s/config/current",      m_towerUid);
    snprintf(m_topicCmdWifiSub,          sizeof(m_topicCmdWifiSub),          "sem6000/towers/%s/cmd/wifi",            m_towerUid);
    snprintf(m_topicCmdModeSub,          sizeof(m_topicCmdModeSub),          "sem6000/towers/%s/cmd/mode",            m_towerUid);
    snprintf(m_topicCmdPollSecSub,       sizeof(m_topicCmdPollSecSub),       "sem6000/towers/%s/cmd/poll_sec",        m_towerUid);
    snprintf(m_topicStateModePub,        sizeof(m_topicStateModePub),        "sem6000/towers/%s/state/mode",          m_towerUid);
    snprintf(m_topicStatePollSecPub,     sizeof(m_topicStatePollSecPub),     "sem6000/towers/%s/state/poll_sec",      m_towerUid);
    snprintf(m_topicStateScanSummaryPub, sizeof(m_topicStateScanSummaryPub), "sem6000/towers/%s/state/scan_summary",  m_towerUid);
    snprintf(m_topicStateWifiRssiPub,    sizeof(m_topicStateWifiRssiPub),    "sem6000/towers/%s/state/wifi_rssi",     m_towerUid);
    snprintf(m_topicStateFreeHeapPub,    sizeof(m_topicStateFreeHeapPub),    "sem6000/towers/%s/state/free_heap_kb",  m_towerUid);
}

void SEMTowerMqttNode::loadOrSeedNvsConfig(const SEMTowerBootstrapSeed& seed) {
    Preferences prefs;
    if (prefs.begin(NVS_TOWER_NS, true)) {
        char savedName[40] = {0};
        prefs.getString("fname", savedName, sizeof(savedName));
        if (savedName[0] != '\0') {
            strncpy(m_friendlyName, savedName, sizeof(m_friendlyName) - 1);
        }

        prefs.getString("w_ssid1", m_wifiSsid1, sizeof(m_wifiSsid1));
        prefs.getString("w_pass1", m_wifiPass1, sizeof(m_wifiPass1));
        prefs.getString("w_ssid2", m_wifiSsid2, sizeof(m_wifiSsid2));
        prefs.getString("w_pass2", m_wifiPass2, sizeof(m_wifiPass2));

        prefs.getString("m_user",  m_mqttUser,   sizeof(m_mqttUser));
        prefs.getString("m_pass",  m_mqttPass,   sizeof(m_mqttPass));
        prefs.getString("m_host",  m_brokerHost, sizeof(m_brokerHost));
        m_brokerPort = prefs.getUShort("m_port", 1883);

        uint32_t savedPollSec = prefs.getULong("poll_s", 0);
        if (savedPollSec >= 5UL && savedPollSec <= 600UL) {
            m_tower.setNominalPollPeriodMs(savedPollSec * 1000UL);
        }
        uint32_t savedSilSec = prefs.getULong("sil_s", 0);
        if (savedSilSec >= 2UL && savedSilSec <= 120UL) {
            m_tower.setAdvSilenceThresholdMs(savedSilSec * 1000UL);
        }
        prefs.end();
    }

    bool dirty = false;
    if (m_wifiSsid1[0] == '\0' && seed.wifiPrimarySsid && seed.wifiPrimarySsid[0] != '\0') {
        strncpy(m_wifiSsid1, seed.wifiPrimarySsid, sizeof(m_wifiSsid1) - 1);
        if (seed.wifiPrimaryPass) strncpy(m_wifiPass1, seed.wifiPrimaryPass, sizeof(m_wifiPass1) - 1);
        dirty = true;
    }
    if (m_wifiSsid2[0] == '\0' && seed.wifiSecondarySsid && seed.wifiSecondarySsid[0] != '\0') {
        strncpy(m_wifiSsid2, seed.wifiSecondarySsid, sizeof(m_wifiSsid2) - 1);
        if (seed.wifiSecondaryPass) strncpy(m_wifiPass2, seed.wifiSecondaryPass, sizeof(m_wifiPass2) - 1);
        dirty = true;
    }
    if (m_mqttUser[0] == '\0' && seed.mqttUser && seed.mqttUser[0] != '\0') {
        strncpy(m_mqttUser, seed.mqttUser, sizeof(m_mqttUser) - 1);
        if (seed.mqttPassword) strncpy(m_mqttPass, seed.mqttPassword, sizeof(m_mqttPass) - 1);
        dirty = true;
    }
    if (m_brokerHost[0] == '\0' && seed.fallbackBrokerHost && seed.fallbackBrokerHost[0] != '\0') {
        strncpy(m_brokerHost, seed.fallbackBrokerHost, sizeof(m_brokerHost) - 1);
        m_brokerPort = (seed.fallbackBrokerPort > 0) ? seed.fallbackBrokerPort : 1883;
        dirty = true;
    }

    if (dirty) {
        saveNvsConfig();
    }
}

void SEMTowerMqttNode::saveNvsConfig() {
    Preferences prefs;
    if (!prefs.begin(NVS_TOWER_NS, false)) return;

    prefs.putString("fname",   m_friendlyName);
    prefs.putString("w_ssid1", m_wifiSsid1);
    prefs.putString("w_pass1", m_wifiPass1);
    prefs.putString("w_ssid2", m_wifiSsid2);
    prefs.putString("w_pass2", m_wifiPass2);
    prefs.putString("m_user",  m_mqttUser);
    prefs.putString("m_pass",  m_mqttPass);
    prefs.putString("m_host",  m_brokerHost);
    prefs.putUShort("m_port",  m_brokerPort);
    prefs.putULong("poll_s",   m_tower.getNominalPollPeriodMs() / 1000UL);
    prefs.putULong("sil_s",    m_tower.getAdvSilenceThresholdMs() / 1000UL);
    prefs.end();
}

bool SEMTowerMqttNode::setCachedBrokerAddress(const char* host, uint16_t port) {
    if (!host || host[0] == '\0') return false;
    strncpy(m_brokerHost, host, sizeof(m_brokerHost) - 1);
    m_brokerHost[sizeof(m_brokerHost) - 1] = '\0';
    m_brokerPort = (port > 0) ? port : 1883;
    saveNvsConfig();
    return true;
}

bool SEMTowerMqttNode::isWifiConnected() const {
    return (WiFi.status() == WL_CONNECTED);
}

bool SEMTowerMqttNode::connectWifiResilient() {
    WiFi.mode(WIFI_STA);

    struct Candidate {
        const char* label;
        const char* ssid;
        const char* pass;
    };
    const Candidate candidates[2] = {
        { "Primaire",   m_wifiSsid1, m_wifiPass1 },
        { "Secondaire", m_wifiSsid2, m_wifiPass2 }
    };

    for (int i = 0; i < 2; i++) {
        if (candidates[i].ssid[0] == '\0') continue;

        Serial.printf("  [Wi-Fi %s] Connexion à \"%s\"", candidates[i].label, candidates[i].ssid);
        WiFi.disconnect(false);
        delay(100);
        WiFi.begin(candidates[i].ssid, candidates[i].pass);

        uint32_t t0 = millis();
        while (WiFi.status() != WL_CONNECTED && (millis() - t0 < 10000UL)) {
            delay(350);
            Serial.print(".");
        }
        Serial.println();

        if (WiFi.status() == WL_CONNECTED) {
            strncpy(m_activeWifiSsid, candidates[i].ssid, sizeof(m_activeWifiSsid) - 1);
            IPAddress ip = WiFi.localIP();
            Serial.printf("  ✅ Wi-Fi connecté (%s : \"%s\") | IP = %u.%u.%u.%u | RSSI = %d dBm\n",
                          candidates[i].label,
                          m_activeWifiSsid,
                          (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3],
                          (int)WiFi.RSSI());
            return true;
        }
        Serial.printf("  ⚠️ Échec sur le profil Wi-Fi %s (\"%s\").\n", candidates[i].label, candidates[i].ssid);
    }
    return false;
}

bool SEMTowerMqttNode::syncNtpMonotonic() {
    Serial.print("  [NTP] Synchronisation horaire (UTC+1 fixe monotone, DST=0)");
    configTime(3600, 0, "pool.ntp.org", "fr.pool.ntp.org", "time.nist.gov");

    struct tm timeinfo = {};
    for (int retry = 0; retry < 15; retry++) {
        if (getLocalTime(&timeinfo, 1000) && (timeinfo.tm_year + 1900) >= 2025) {
            char ts[24];
            strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &timeinfo);
            Serial.printf("\n  ✅ Horloge Tour synchronisée : %s\n", ts);
            return true;
        }
        Serial.print(".");
    }
    Serial.println("\n  ⚠️ Synchronisation NTP non obtenue dans le délai initial.");
    return false;
}

bool SEMTowerMqttNode::discoverMqttBrokerMdns(char* outHost, size_t hostMaxLen, uint16_t& outPort) {
    if (mdns_init() != ESP_OK) {
        Serial.println("  ⚠️ Impossible d'initialiser le service mDNS natif ESP-IDF.");
        return false;
    }
    mdns_hostname_set(m_towerUid);

    const char* servicesToTry[2] = { "_sem6000-mqtt", "_mqtt" };
    for (int s = 0; s < 2; s++) {
        for (int attempt = 1; attempt <= 2; attempt++) {
            Serial.printf("  [mDNS] Recherche du service %s._tcp (essai %d/2)...\n", servicesToTry[s], attempt);
            mdns_result_t* results = nullptr;
            esp_err_t err = mdns_query_ptr(servicesToTry[s], "_tcp", 3000, 10, &results);
            if (err == ESP_OK && results != nullptr) {
                for (mdns_result_t* r = results; r != nullptr; r = r->next) {
                    for (mdns_ip_addr_t* a = r->addr; a != nullptr; a = a->next) {
                        if (a->addr.type == MDNS_IP_PROTOCOL_V4 && a->addr.u_addr.ip4.addr != 0) {
                            IPAddress brokerIp(a->addr.u_addr.ip4.addr);
                            uint16_t  port = (r->port > 0) ? r->port : 1883;
                            snprintf(outHost, hostMaxLen, "%u.%u.%u.%u",
                                     (unsigned)brokerIp[0], (unsigned)brokerIp[1],
                                     (unsigned)brokerIp[2], (unsigned)brokerIp[3]);
                            outPort = port;
                            Serial.printf("  ✅ Broker MQTT découvert par mDNS (%s._tcp) -> %s:%u\n",
                                          servicesToTry[s], outHost, (unsigned)outPort);
                            mdns_query_results_free(results);
                            return true;
                        }
                    }
                }
                mdns_query_results_free(results);
            }
            delay(250);
        }
    }
    return false;
}

bool SEMTowerMqttNode::startMqttClient() {
    if (m_brokerHost[0] == '\0') {
        Serial.println("  ❌ Aucun hôte Broker MQTT connu (ni mDNS, ni cache NVS).");
        return false;
    }

    if (m_mqttClient) {
        esp_mqtt_client_stop(m_mqttClient);
        esp_mqtt_client_destroy(m_mqttClient);
        m_mqttClient = nullptr;
    }

    esp_mqtt_client_config_t cfg = {};
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    cfg.broker.address.hostname                 = m_brokerHost;
    cfg.broker.address.port                     = m_brokerPort;
    cfg.broker.address.transport                = MQTT_TRANSPORT_OVER_TCP;
    cfg.credentials.client_id                   = m_towerUid;
    cfg.credentials.username                    = m_mqttUser;
    cfg.credentials.authentication.password     = m_mqttPass;
    cfg.session.keepalive                       = 30;
    cfg.session.last_will.topic                 = m_topicStatusLwt;
    cfg.session.last_will.msg                   = "offline";
    cfg.session.last_will.msg_len               = 7;
    cfg.session.last_will.qos                   = 1;
    cfg.session.last_will.retain                = 1;
    cfg.network.reconnect_timeout_ms            = 5000;
#else
    cfg.host                                    = m_brokerHost;
    cfg.port                                    = m_brokerPort;
    cfg.transport                               = MQTT_TRANSPORT_OVER_TCP;
    cfg.client_id                               = m_towerUid;
    cfg.username                                = m_mqttUser;
    cfg.password                                = m_mqttPass;
    cfg.keepalive                               = 30;
    cfg.lwt_topic                               = m_topicStatusLwt;
    cfg.lwt_msg                                 = "offline";
    cfg.lwt_msg_len                             = 7;
    cfg.lwt_qos                                 = 1;
    cfg.lwt_retain                              = 1;
    cfg.reconnect_timeout_ms                    = 5000;
#endif

    m_mqttClient = esp_mqtt_client_init(&cfg);
    if (!m_mqttClient) {
        Serial.println("  ❌ Échec esp_mqtt_client_init.");
        return false;
    }

    esp_mqtt_client_register_event(m_mqttClient,
                                   static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID),
                                   &SEMTowerMqttNode::mqttEventHandlerStatic,
                                   this);

    if (esp_mqtt_client_start(m_mqttClient) != ESP_OK) {
        Serial.println("  ❌ Échec esp_mqtt_client_start.");
        return false;
    }

    Serial.printf("  [MQTT] Client asynchrone démarré vers %s:%u (UID=%s, User=%s)\n",
                  m_brokerHost, (unsigned)m_brokerPort, m_towerUid, m_mqttUser);
    return true;
}

bool SEMTowerMqttNode::begin(const SEMTowerBootstrapSeed& seed) {
    initHardwareUidAndDefaultName();
    buildTopicStrings();
    loadOrSeedNvsConfig(seed);

    Serial.printf("\n  🆔 UID Technique Matériel : %s | Nom affiché actuel : \"%s\"\n",
                  m_towerUid, m_friendlyName);

    if (!connectWifiResilient()) {
        return false;
    }

    syncNtpMonotonic();

    char discoveredIp[64] = {0};
    uint16_t discoveredPort = 1883;
    if (discoverMqttBrokerMdns(discoveredIp, sizeof(discoveredIp), discoveredPort)) {
        m_brokerDiscoveredViaMdns = true;
        if (strcmp(m_brokerHost, discoveredIp) != 0 || m_brokerPort != discoveredPort) {
            strncpy(m_brokerHost, discoveredIp, sizeof(m_brokerHost) - 1);
            m_brokerPort = discoveredPort;
            saveNvsConfig(); // Sauvegarde en cache NVS pour survie hors multicast
        }
    } else if (m_brokerHost[0] != '\0') {
        Serial.printf("  ℹ️ mDNS sans réponse -> Repli sur le cache NVS du broker : %s:%u\n",
                      m_brokerHost, (unsigned)m_brokerPort);
    } else {
        return false;
    }

    return startMqttClient();
}

void SEMTowerMqttNode::mqttEventHandlerStatic(void* handlerArgs,
                                              esp_event_base_t base,
                                              int32_t eventId,
                                              void* eventData) {
    (void)base;
    SEMTowerMqttNode* self = static_cast<SEMTowerMqttNode*>(handlerArgs);
    esp_mqtt_event_handle_t ev = static_cast<esp_mqtt_event_handle_t>(eventData);
    if (!self || !ev) return;

    switch (static_cast<esp_mqtt_event_id_t>(eventId)) {
        case MQTT_EVENT_CONNECTED:
            self->m_mqttConnected = true;
            // Publication immédiate de la disponibilité LWT "online" (Retained)
            esp_mqtt_client_publish(self->m_mqttClient, self->m_topicStatusLwt, "online", 0, 1, 1);
            // Abonnements aux commandes Domoticz et au topic de configuration JSON Retained
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicConfigSub,     1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdWifiSub,    1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdModeSub,    1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdPollSecSub, 1);
            self->m_onConnectBootstrapPending = true;
            break;

        case MQTT_EVENT_DISCONNECTED:
            self->m_mqttConnected = false;
            break;

        case MQTT_EVENT_DATA:
            // Ignorer les messages fragmentés (nos payloads de commande font < 384 o)
            if (ev->current_data_offset == 0 && ev->topic_len > 0 && ev->data_len > 0) {
                self->enqueueIncomingMessageFromIsrTask(ev->topic, ev->topic_len, ev->data, ev->data_len);
            }
            break;

        default:
            break;
    }
}

void SEMTowerMqttNode::enqueueIncomingMessageFromIsrTask(const char* topic,
                                                         int topicLen,
                                                         const char* data,
                                                         int dataLen) {
    MqttQueueGuard lock(&m_rxMux);
    size_t nextHead = (m_rxHead + 1) % RX_QUEUE_CAPACITY;
    if (nextHead == m_rxTail) {
        return; // File pleine : protection mémoire statique
    }

    RxMqttMessage& slot = m_rxQueue[m_rxHead];
    size_t tCopy = (size_t)topicLen < (RX_TOPIC_MAX_LEN - 1) ? (size_t)topicLen : (RX_TOPIC_MAX_LEN - 1);
    size_t dCopy = (size_t)dataLen  < (RX_PAYLOAD_MAX_LEN - 1) ? (size_t)dataLen  : (RX_PAYLOAD_MAX_LEN - 1);

    memcpy(slot.topic, topic, tCopy);
    slot.topic[tCopy] = '\0';
    memcpy(slot.payload, data, dCopy);
    slot.payload[dCopy] = '\0';
    slot.used = true;

    m_rxHead = nextHead;
}

bool SEMTowerMqttNode::dequeueIncomingMessage(RxMqttMessage& outMsg) {
    MqttQueueGuard lock(&m_rxMux);
    if (m_rxTail == m_rxHead) {
        return false;
    }
    outMsg = m_rxQueue[m_rxTail];
    m_rxQueue[m_rxTail].used = false;
    m_rxTail = (m_rxTail + 1) % RX_QUEUE_CAPACITY;
    return true;
}

const char* SEMTowerMqttNode::operatingModeToDomoticzOption(TowerOperatingMode mode) {
    switch (mode) {
        case TOWER_MODE_PAUSE_GATT_TTL: return "Pause_BLE_15m";
        case TOWER_MODE_STANDBY_SPARE:  return "Veille_Secours";
        case TOWER_MODE_NOMINAL:
        default:                        return "Nominal";
    }
}

void SEMTowerMqttNode::publishAutoDiscoveryConfigs() {
    if (!m_mqttClient || !m_mqttConnected) return;

    char topic[128];
    char payload[768];
    char devBlock[220];

    snprintf(devBlock, sizeof(devBlock),
             "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\",\"model\":\"ESP32-S3 SEMControlTower\",\"manufacturer\":\"GatewaySEM6000\",\"sw_version\":\"%s\"}",
             m_towerUid, m_friendlyName, SEM_CONTROL_TOWER_VERSION_STR);

    // 1. Voyant En Ligne (binary_sensor connectivity)
    snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/online/config", m_towerUid);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s - Statut\",\"unique_id\":\"%s_online\",\"state_topic\":\"%s\","
             "\"payload_on\":\"online\",\"payload_off\":\"offline\",\"device_class\":\"connectivity\",%s}",
             m_friendlyName, m_towerUid, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, payload, 0, 1, 1);

    // 2. Sélecteur Mode Opératoire de la Tour (select -> Selector Switch Domoticz)
    snprintf(topic, sizeof(topic), "homeassistant/select/%s/mode/config", m_towerUid);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s - Mode\",\"unique_id\":\"%s_mode\",\"state_topic\":\"%s\",\"command_topic\":\"%s\","
             "\"availability_topic\":\"%s\","
             "\"options\":[\"Nominal\",\"Pause_BLE_15m\",\"Scan_Passif\",\"Veille_Secours\",\"Reboot\"],%s}",
             m_friendlyName, m_towerUid, m_topicStateModePub, m_topicCmdModeSub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, payload, 0, 1, 1);

    // 3. Consigne Période de Scrutation BLE des Prises du Pool (number -> Réglages Matériel Domoticz)
    snprintf(topic, sizeof(topic), "homeassistant/number/%s/poll_sec/config", m_towerUid);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s - Periode poll prises\",\"unique_id\":\"%s_poll_sec\",\"state_topic\":\"%s\",\"command_topic\":\"%s\","
             "\"availability_topic\":\"%s\",\"min\":10,\"max\":300,\"step\":5,\"unit_of_measurement\":\"s\",%s}",
             m_friendlyName, m_towerUid, m_topicStatePollSecPub, m_topicCmdPollSecSub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, payload, 0, 1, 1);

    // 4. Capteur Texte : Synthèse du Scan Passif BLE
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/scan_summary/config", m_towerUid);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s - Scan Passif BLE\",\"unique_id\":\"%s_scan_summary\",\"state_topic\":\"%s\","
             "\"availability_topic\":\"%s\",%s}",
             m_friendlyName, m_towerUid, m_topicStateScanSummaryPub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, payload, 0, 1, 1);

    // 5. Signal Wi-Fi de la Tour ("dbm" en minuscules : contourne le rejet "szUnit == dBm" de Domoticz MQTTAutoDiscover.cpp:3410)
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/wifi_rssi/config", m_towerUid);
    esp_mqtt_client_publish(m_mqttClient, topic, "", 0, 1, 1); // Purge propre d'une éventuelle fiche v0.1.0 obsolète

    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/wifi_signal/config", m_towerUid);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s - Signal Wi-Fi\",\"unique_id\":\"%s_wifi_signal\",\"state_topic\":\"%s\","
             "\"availability_topic\":\"%s\",\"unit_of_measurement\":\"dbm\","
             "\"state_class\":\"measurement\",%s}",
             m_friendlyName, m_towerUid, m_topicStateWifiRssiPub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, payload, 0, 1, 1);

    // 6. Mémoire Libre SRAM Interne (Free Heap en kB)
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/free_heap/config", m_towerUid);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s - Free Heap\",\"unique_id\":\"%s_free_heap\",\"state_topic\":\"%s\","
             "\"availability_topic\":\"%s\",\"unit_of_measurement\":\"kB\",\"state_class\":\"measurement\",%s}",
             m_friendlyName, m_towerUid, m_topicStateFreeHeapPub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, payload, 0, 1, 1);
}

void SEMTowerMqttNode::publishEffectiveConfigSnapshot() {
    if (!m_mqttClient || !m_mqttConnected) return;

    IPAddress ip = WiFi.localIP();
    char json[512];
    snprintf(json, sizeof(json),
             "{\"tower_uid\":\"%s\",\"friendly_name\":\"%s\","
             "\"poll_period_sec\":%lu,\"adv_silence_sec\":%lu,"
             "\"operating_mode\":\"%s\","
             "\"active_wifi_ssid\":\"%s\",\"wifi_primary_ssid\":\"%s\",\"wifi_secondary_configured\":%s,"
             "\"ip\":\"%u.%u.%u.%u\",\"broker\":\"%s:%u\",\"mdns_discovered\":%s}",
             m_towerUid,
             m_friendlyName,
             (unsigned long)(m_tower.getNominalPollPeriodMs() / 1000UL),
             (unsigned long)(m_tower.getAdvSilenceThresholdMs() / 1000UL),
             operatingModeToDomoticzOption(m_tower.getOperatingMode()),
             m_activeWifiSsid,
             m_wifiSsid1,
             hasSecondaryWifi() ? "true" : "false",
             (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3],
             m_brokerHost, (unsigned)m_brokerPort,
             m_brokerDiscoveredViaMdns ? "true" : "false");

    esp_mqtt_client_publish(m_mqttClient, m_topicConfigCurrentPub, json, 0, 1, 1);
}

void SEMTowerMqttNode::publishTelemetryAndScanState() {
    if (!m_mqttClient || !m_mqttConnected) return;

    TowerPassiveScanStats scanStats;
    m_tower.getPassiveScanStats(scanStats);

    TowerUnassignedPlug unassigned[SEMControlTower::MAX_UNASSIGNED_PLUGS];
    size_t unassignedCount = 0;
    m_tower.getUnassignedPlugsSnapshot(unassigned, SEMControlTower::MAX_UNASSIGNED_PLUGS, unassignedCount);

    size_t activeUnassigned = 0;
    int8_t strongestRssi = -127;
    for (size_t i = 0; i < unassignedCount; i++) {
        if (unassigned[i].lastSeenAgeMs <= 30000UL) {
            activeUnassigned++;
        }
        if (unassigned[i].lastRssiDbm > strongestRssi) {
            strongestRssi = unassigned[i].lastRssiDbm;
        }
    }

    size_t managedTotal  = m_tower.getManagedCount();
    size_t managedOnline = 0;
    for (size_t i = 0; i < managedTotal; i++) {
        TowerManagedStatus st;
        if (m_tower.getManagedSlotStatus(i, st) && st.advSeenEver && !st.isAdvSilent &&
            st.lastSeenAgeMs <= m_tower.getAdvSilenceThresholdMs()) {
            managedOnline++;
        }
    }

    // 1. États unitaires plats pour Domoticz Auto-Discovery (rappel "online" post-discovery inclus pour 1er boot)
    esp_mqtt_client_publish(m_mqttClient, m_topicStatusLwt, "online", 0, 1, 1);

    const char* modeOpt = operatingModeToDomoticzOption(scanStats.operatingMode);
    esp_mqtt_client_publish(m_mqttClient, m_topicStateModePub, modeOpt, 0, 1, 1);

    char numBuf[24];
    snprintf(numBuf, sizeof(numBuf), "%lu", (unsigned long)(m_tower.getNominalPollPeriodMs() / 1000UL));
    esp_mqtt_client_publish(m_mqttClient, m_topicStatePollSecPub, numBuf, 0, 1, 1);

    int32_t wifiRssi = isWifiConnected() ? WiFi.RSSI() : -100;
    snprintf(numBuf, sizeof(numBuf), "%ld", (long)wifiRssi);
    esp_mqtt_client_publish(m_mqttClient, m_topicStateWifiRssiPub, numBuf, 0, 0, 1);

    float freeHeapKb = (float)ESP.getFreeHeap() / 1024.0f;
    snprintf(numBuf, sizeof(numBuf), "%.1f", freeHeapKb);
    esp_mqtt_client_publish(m_mqttClient, m_topicStateFreeHeapPub, numBuf, 0, 0, 1);

    char summary[160];
    if (scanStats.operatingMode == TOWER_MODE_PAUSE_GATT_TTL) {
        snprintf(summary, sizeof(summary),
                 "PAUSE BLE (%lus rest.) | Pool: %u/%u | Hors pool: %u SEM6000 (%u actives)",
                 (unsigned long)scanStats.remainingPauseSec,
                 (unsigned)managedOnline, (unsigned)managedTotal,
                 (unsigned)unassignedCount, (unsigned)activeUnassigned);
    } else if (unassignedCount > 0) {
        snprintf(summary, sizeof(summary),
                 "Mode: %s | Pool: %u/%u | Hors pool: %u SEM6000 (%u en ligne, max %d dBm)",
                 modeOpt,
                 (unsigned)managedOnline, (unsigned)managedTotal,
                 (unsigned)unassignedCount, (unsigned)activeUnassigned,
                 (int)strongestRssi);
    } else {
        snprintf(summary, sizeof(summary),
                 "Mode: %s | Pool: %u/%u | Hors pool: 0 SEM6000 (%lu trames BLE)",
                 modeOpt,
                 (unsigned)managedOnline, (unsigned)managedTotal,
                 (unsigned long)scanStats.totalBleFramesInspected);
    }
    esp_mqtt_client_publish(m_mqttClient, m_topicStateScanSummaryPub, summary, 0, 0, 1);

    // 2. Rapport JSON technique de la Tour (sem6000/towers/<uid>/telemetry)
    char telJson[384];
    snprintf(telJson, sizeof(telJson),
             "{\"uid\":\"%s\",\"name\":\"%s\",\"uptime_s\":%lu,\"free_heap_b\":%lu,"
             "\"wifi_ssid\":\"%s\",\"wifi_rssi\":%ld,\"mode\":\"%s\",\"pause_rem_s\":%lu,"
             "\"ble_frames\":%lu,\"sem_frames\":%lu,\"gatt_sessions\":%lu,\"skipped_silent\":%lu}",
             m_towerUid,
             m_friendlyName,
             (unsigned long)(millis() / 1000UL),
             (unsigned long)ESP.getFreeHeap(),
             m_activeWifiSsid,
             (long)wifiRssi,
             modeOpt,
             (unsigned long)scanStats.remainingPauseSec,
             (unsigned long)scanStats.totalBleFramesInspected,
             (unsigned long)scanStats.totalSem6000FramesMatched,
             (unsigned long)scanStats.gattSessionCount,
             (unsigned long)scanStats.skippedSilentTotal);
    esp_mqtt_client_publish(m_mqttClient, m_topicTelemetryJson, telJson, 0, 0, 0);

    // 3. Inventaire JSON du Scan Passif BLE (sem6000/towers/<uid>/passive_scan, Retained)
    char scanJson[1024];
    size_t pos = 0;
    pos += (size_t)snprintf(scanJson + pos, sizeof(scanJson) - pos,
                            "{\"tower_uid\":\"%s\",\"unassigned_count\":%u,\"unassigned\":[",
                            m_towerUid, (unsigned)unassignedCount);

    for (size_t i = 0; i < unassignedCount && (pos + 110 < sizeof(scanJson)); i++) {
        const TowerUnassignedPlug& u = unassigned[i];
        pos += (size_t)snprintf(scanJson + pos, sizeof(scanJson) - pos,
                                "%s{\"mac\":\"%s\",\"hw\":\"%s\",\"rssi\":%d,\"avg_rssi\":%.1f,\"frames\":%lu,\"age_s\":%lu}",
                                (i > 0) ? "," : "",
                                u.mac,
                                u.isHw3 ? "3.0" : "2.0",
                                (int)u.lastRssiDbm,
                                u.avgRssiDbm,
                                (unsigned long)u.advFrameCount,
                                (unsigned long)(u.lastSeenAgeMs / 1000UL));
    }
    snprintf(scanJson + pos, sizeof(scanJson) - pos, "]}");
    esp_mqtt_client_publish(m_mqttClient, m_topicPassiveScanJson, scanJson, 0, 0, 1);
}

void SEMTowerMqttNode::publishFullStateNow() {
    publishEffectiveConfigSnapshot();
    publishTelemetryAndScanState();
    m_lastTelemetryPubMs = millis();
}

void SEMTowerMqttNode::handleModeCommand(const char* modeStr) {
    if (!modeStr) return;

    if (strcasecmp(modeStr, "Nominal") == 0) {
        m_tower.setOperatingMode(TOWER_MODE_NOMINAL);
        Serial.println("  [MQTT -> TOUR] Mode changé : Nominal");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Pause_BLE_15m") == 0) {
        m_tower.setOperatingMode(TOWER_MODE_PAUSE_GATT_TTL, 15UL * 60UL * 1000UL);
        Serial.println("  [MQTT -> TOUR] Mode changé : Pause_BLE_15m (sessions GATT suspendues 15 min)");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Veille_Secours") == 0) {
        m_tower.setOperatingMode(TOWER_MODE_STANDBY_SPARE);
        Serial.println("  [MQTT -> TOUR] Mode changé : Veille_Secours (scan passif seul)");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Scan_Passif") == 0) {
        Serial.println("  [MQTT -> TOUR] Rafraîchissement immédiat de l'inventaire Scan Passif demandé");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Reboot") == 0) {
        Serial.println("  [MQTT -> TOUR] Redémarrage propre à distance demandé dans 800 ms...");
        esp_mqtt_client_publish(m_mqttClient, m_topicStatusLwt, "offline", 0, 1, 1);
        m_pendingReboot     = true;
        m_pendingRebootAtMs = millis() + 800UL;
    }
}

void SEMTowerMqttNode::handlePollSecCommand(const char* secStr) {
    if (!secStr) return;
    long val = strtol(secStr, nullptr, 10);
    if (val >= 5L && val <= 600L) {
        m_tower.setNominalPollPeriodMs((uint32_t)val * 1000UL);
        saveNvsConfig();
        Serial.printf("  [MQTT -> TOUR] Période de scrutation réglée à %ld s (sauvegardée en NVS)\n", val);
        publishFullStateNow();
    }
}

bool SEMTowerMqttNode::extractJsonString(const char* json, const char* key, char* outVal, size_t maxLen) {
    if (!json || !key || !outVal || maxLen == 0) return false;
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return false;
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (*p != '"') return false;
    p++;
    size_t idx = 0;
    while (*p != '\0' && *p != '"' && idx + 1 < maxLen) {
        if (*p == '\\' && *(p + 1) != '\0') p++;
        outVal[idx++] = *p++;
    }
    outVal[idx] = '\0';
    return true;
}

bool SEMTowerMqttNode::extractJsonUint32(const char* json, const char* key, uint32_t& outVal) {
    if (!json || !key) return false;
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return false;
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (*p < '0' || *p > '9') return false;
    outVal = (uint32_t)strtoul(p, nullptr, 10);
    return true;
}

void SEMTowerMqttNode::handleJsonConfigUpdate(const char* jsonStr, bool allowWifiSecrets) {
    if (!jsonStr || jsonStr[0] == '\0') return;

    bool changed         = false;
    bool discoveryUpdate = false;

    char newName[40] = {0};
    if (extractJsonString(jsonStr, "friendly_name", newName, sizeof(newName)) && newName[0] != '\0') {
        if (strcmp(m_friendlyName, newName) != 0) {
            strncpy(m_friendlyName, newName, sizeof(m_friendlyName) - 1);
            changed         = true;
            discoveryUpdate = true;
            Serial.printf("  [CONFIG MQTT] Nouveau nom d'affichage appliqué : \"%s\" (UID interne inchangé : %s)\n",
                          m_friendlyName, m_towerUid);
        }
    }

    uint32_t pollSec = 0;
    if (extractJsonUint32(jsonStr, "poll_period_sec", pollSec) && pollSec >= 5UL && pollSec <= 600UL) {
        if ((m_tower.getNominalPollPeriodMs() / 1000UL) != pollSec) {
            m_tower.setNominalPollPeriodMs(pollSec * 1000UL);
            changed = true;
            Serial.printf("  [CONFIG MQTT] poll_period_sec = %lu s\n", (unsigned long)pollSec);
        }
    }

    uint32_t silSec = 0;
    if (extractJsonUint32(jsonStr, "adv_silence_sec", silSec) && silSec >= 2UL && silSec <= 120UL) {
        if ((m_tower.getAdvSilenceThresholdMs() / 1000UL) != silSec) {
            m_tower.setAdvSilenceThresholdMs(silSec * 1000UL);
            changed = true;
            Serial.printf("  [CONFIG MQTT] adv_silence_sec = %lu s\n", (unsigned long)silSec);
        }
    }

    char modeBuf[24] = {0};
    if (extractJsonString(jsonStr, "operating_mode", modeBuf, sizeof(modeBuf)) && modeBuf[0] != '\0') {
        handleModeCommand(modeBuf);
    }

    if (allowWifiSecrets) {
        char s1[33] = {0}, p1[65] = {0}, s2[33] = {0}, p2[65] = {0};
        if (extractJsonString(jsonStr, "wifi1_ssid", s1, sizeof(s1)) && s1[0] != '\0') {
            strncpy(m_wifiSsid1, s1, sizeof(m_wifiSsid1) - 1);
            if (extractJsonString(jsonStr, "wifi1_pass", p1, sizeof(p1))) {
                strncpy(m_wifiPass1, p1, sizeof(m_wifiPass1) - 1);
            }
            changed = true;
            Serial.printf("  [CONFIG WIFI] Profil Wi-Fi Primaire mis à jour en NVS (SSID=\"%s\")\n", m_wifiSsid1);
        }
        if (extractJsonString(jsonStr, "wifi2_ssid", s2, sizeof(s2))) {
            strncpy(m_wifiSsid2, s2, sizeof(m_wifiSsid2) - 1);
            if (extractJsonString(jsonStr, "wifi2_pass", p2, sizeof(p2))) {
                strncpy(m_wifiPass2, p2, sizeof(m_wifiPass2) - 1);
            }
            changed = true;
            Serial.printf("  [CONFIG WIFI] Profil Wi-Fi Secondaire mis à jour en NVS (SSID=\"%s\")\n",
                          m_wifiSsid2[0] ? m_wifiSsid2 : "(désactivé)");
        }
    }

    if (changed) {
        saveNvsConfig();
        if (discoveryUpdate) {
            publishAutoDiscoveryConfigs();
        }
        publishFullStateNow();
    }
}

void SEMTowerMqttNode::processIncomingMessage(const RxMqttMessage& msg) {
    if (strcmp(msg.topic, m_topicCmdModeSub) == 0) {
        handleModeCommand(msg.payload);
    } else if (strcmp(msg.topic, m_topicCmdPollSecSub) == 0) {
        handlePollSecCommand(msg.payload);
    } else if (strcmp(msg.topic, m_topicConfigSub) == 0) {
        handleJsonConfigUpdate(msg.payload, true);
    } else if (strcmp(msg.topic, m_topicCmdWifiSub) == 0) {
        handleJsonConfigUpdate(msg.payload, true);
    }
}

void SEMTowerMqttNode::tick() {
    uint32_t nowMs = millis();

    if (m_pendingReboot && (int32_t)(nowMs - m_pendingRebootAtMs) >= 0) {
        ESP.restart();
    }

    // 1. Surveillance périodique de la liaison Wi-Fi (bascule Primaire <-> Secondaire en cas de perte)
    if ((nowMs - m_lastWifiCheckMs) >= WIFI_RECHECK_PERIOD_MS) {
        m_lastWifiCheckMs = nowMs;
        if (!isWifiConnected()) {
            Serial.println("  ⚠️ Liaison Wi-Fi perdue -> tentative de reconnexion résiliente (Primaire / Secondaire)...");
            connectWifiResilient();
        }
    }

    // 2. À chaque connexion/reconnexion au broker MQTT : publier Auto-Discovery + snapshot initial
    if (m_mqttConnected && m_onConnectBootstrapPending) {
        m_onConnectBootstrapPending = false;
        Serial.printf("  ✅ [MQTT] Connecté au broker %s:%u ! Publication Auto-Discovery Domoticz pour \"%s\" (%s)...\n",
                      m_brokerHost, (unsigned)m_brokerPort, m_friendlyName, m_towerUid);
        publishAutoDiscoveryConfigs();
        publishFullStateNow();
    }

    // 3. Dépilement non-bloquant des messages MQTT entrants
    RxMqttMessage rx;
    while (dequeueIncomingMessage(rx)) {
        processIncomingMessage(rx);
    }

    // 4. Publication périodique de télémétrie & scan passif BLE
    if (m_mqttConnected && (nowMs - m_lastTelemetryPubMs) >= TELEMETRY_PUBLISH_PERIOD_MS) {
        m_lastTelemetryPubMs = nowMs;
        publishTelemetryAndScanState();
    }
}
