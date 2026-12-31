/**
 * @file SEMTowerMqttNode.cpp
 * @brief Implémentation de SEMTowerMqttNode v0.2.8 (Sélection Broker MQTT multi-interfaces Primaire Ethernet / Secours Wi-Fi par sonde TCP, bascule à chaud & failback BKL-009).
 * @version 0.2.8
 * @requires SEM6000Device >= v0.4.1
 * @requires ManagedSEM6000 >= v0.2.5
 * @requires SEMControlTower >= v0.3.3
 */

#include "SEMTowerMqttNode.h"
#include <WiFi.h>
#include <Update.h>
#include <esp_http_client.h>
#include <esp_ota_ops.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <mdns.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <cerrno>
#include <ctime>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>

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
static uint8_t s_otaChunk[2048];
static char    s_healthJsonBuf[3072];

// Tampons de sérialisation statiques Core 1 (évitent > 5.5 Ko d'empilement sur la pile loopTask lors des rafales MQTT Retained)
static char                s_autoDiscPayloadBuf[820];
static char                s_cfgJsonBuf[1088];
static char                s_activePoolJsonBuf[1088];
static char                s_telJsonBuf[448];
static char                s_scanJsonBuf[1792];
static char                s_plugHwRepJsonBuf[580];
static char                s_plugTelJsonBuf[448];
static char                s_plugMirrorJsonBuf[320];
static TowerUnassignedPlug s_unassignedSnap[SEMControlTower::MAX_UNASSIGNED_PLUGS];

static const char* resetReasonToCode(esp_reset_reason_t r, bool& outAbnormal) {
    outAbnormal = false;
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     outAbnormal = true; return "PANIC";
        case ESP_RST_INT_WDT:   outAbnormal = true; return "INT_WDT";
        case ESP_RST_TASK_WDT:  outAbnormal = true; return "TASK_WDT";
        case ESP_RST_WDT:       outAbnormal = true; return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  outAbnormal = true; return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "OTHER";
    }
}

// Cartouche binaire déterministe scellé dans .rodata à la compilation à partir des macros SSOT
// (lu directement par la Console Web lors de l'import d'un .bin OTA : zéro heuristique, zéro ambiguïté).
static const char __attribute__((used)) kSem6000BinaryManifest[] =
    "@@SEM6000_FW_MANIFEST"
    "|fw=" SEM_TOWER_MQTT_NODE_VERSION_STR
    "|tower=" SEM_CONTROL_TOWER_VERSION_STR
    "|managed=" MANAGED_SEM6000_VERSION_STR
    "|device=" SEM6000_DEVICE_VERSION_STR
    "|END@@";

static char toLowerHexChar(char c) {
    if (c >= 'A' && c <= 'F') return (char)(c + 32);
    return c;
}

static bool isHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
} // namespace

SEMTowerMqttNode::SEMTowerMqttNode(SEMControlTower& tower)
    : m_tower(tower),
      m_mqttClient(nullptr),
      m_rxMux(portMUX_INITIALIZER_UNLOCKED),
      m_brokerPort(1883),
      m_brokerDiscoveredViaMdns(false),
      m_nvsPreloaded(false),
      m_preferSecondaryWifi(false),
      m_mqttConnected(false),
      m_onConnectBootstrapPending(false),
      m_pendingReboot(false),
      m_pendingRebootAtMs(0),
      m_pendingWifiReconnect(false),
      m_pendingWifiReconnectAtMs(0),
      m_pendingOta(false),
      m_pendingOtaAtMs(0),
      m_otaExpectedSize(0),
      m_lastTelemetryPubMs(0),
      m_lastHealthPubMs(0),
      m_lastWifiCheckMs(0),
      m_pendingBrokerSwitch(false),
      m_pendingBrokerSwitchAtMs(0),
      m_pendingBrokerTargetPort(1883),
      m_mqttDisconnectedSinceMs(0),
      m_lastBrokerFailbackCheckMs(0),
      m_brokerFailoverAttempts(0),
      m_bootProbeRecorded(false),
      m_bootCount(0),
      m_crashCount(0),
      m_wifiWasConnected(false),
      m_wifiDisconnectCount(0),
      m_hadMqttConnectedOnce(false),
      m_mqttDisconnectCount(0),
      m_towerGattOkTotal(0),
      m_towerGattFailTotal(0),
      m_learningProbesActive(false),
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
    memset(m_brokerPrimaryHost, 0, sizeof(m_brokerPrimaryHost));
    memset(m_brokerSecondaryHost, 0, sizeof(m_brokerSecondaryHost));
    memset(m_pendingBrokerTargetHost, 0, sizeof(m_pendingBrokerTargetHost));
    memset(m_topicCmdOtaSub, 0, sizeof(m_topicCmdOtaSub));
    memset(m_topicOtaStatusPub, 0, sizeof(m_topicOtaStatusPub));
    memset(m_topicHealthPub, 0, sizeof(m_topicHealthPub));
    memset(m_topicCmdDiagSub, 0, sizeof(m_topicCmdDiagSub));
    memset(m_otaUrl, 0, sizeof(m_otaUrl));
    memset(m_otaExpectedMd5, 0, sizeof(m_otaExpectedMd5));
    strncpy(m_lastResetReason, "UNKNOWN", sizeof(m_lastResetReason) - 1);
    strncpy(m_lastCrashReason, "NONE", sizeof(m_lastCrashReason) - 1);
    strncpy(m_learningScope, "all", sizeof(m_learningScope) - 1);
    memset(m_rxQueue, 0, sizeof(m_rxQueue));
    memset(m_plugCache, 0, sizeof(m_plugCache));
}

SEMTowerMqttNode::~SEMTowerMqttNode() {
    if (m_mqttClient) {
        esp_mqtt_client_stop(m_mqttClient);
        esp_mqtt_client_destroy(m_mqttClient);
        m_mqttClient = nullptr;
    }
}

const char* SEMTowerMqttNode::getBinaryManifest() {
    return kSem6000BinaryManifest;
}

bool SEMTowerMqttNode::normalizeMacLower(const char* rawMac, char outMac[18]) {
    if (!rawMac) return false;
    char hex[13] = {0};
    size_t n = 0;
    for (size_t i = 0; rawMac[i] != '\0' && n < 12; i++) {
        if (isHexChar(rawMac[i])) {
            hex[n++] = toLowerHexChar(rawMac[i]);
        }
    }
    if (n != 12) return false;
    snprintf(outMac, 18, "%c%c:%c%c:%c%c:%c%c:%c%c:%c%c",
             hex[0], hex[1], hex[2], hex[3], hex[4], hex[5],
             hex[6], hex[7], hex[8], hex[9], hex[10], hex[11]);
    return true;
}

bool SEMTowerMqttNode::macToPlugUid(const char* macStr, char outUid[28]) {
    if (!macStr) return false;
    char hex[13] = {0};
    size_t n = 0;
    for (size_t i = 0; macStr[i] != '\0' && n < 12; i++) {
        if (isHexChar(macStr[i])) {
            hex[n++] = toLowerHexChar(macStr[i]);
        }
    }
    if (n != 12) return false;
    hex[12] = '\0';
    snprintf(outUid, 28, "sem_plug_%s", hex);
    return true;
}

bool SEMTowerMqttNode::plugUidToMac(const char* plugUid, char outMac[18]) {
    if (!plugUid || strncmp(plugUid, "sem_plug_", 9) != 0) return false;
    return normalizeMacLower(plugUid + 9, outMac);
}

bool SEMTowerMqttNode::parsePinHex32(const char* hexStr, uint32_t& outPin) {
    if (!hexStr) return false;
    const char* p = hexStr;
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint32_t acc = 0;
    size_t count = 0;
    while (*p != '\0' && *p != ' ' && *p != '\t') {
        char c = *p++;
        uint8_t nib = 0xFF;
        if (c >= '0' && c <= '9') nib = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') nib = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') nib = (uint8_t)(c - 'A' + 10);
        else return false;
        acc = (acc << 4) | nib;
        count++;
        if (count > 8) return false;
    }
    if (count != 8) return false;
    outPin = acc;
    return true;
}

void SEMTowerMqttNode::computePinFingerprintTag(uint32_t pin, char outTag[16]) {
    if (pin == (uint32_t)0x00000000UL) {
        strncpy(outTag, "0000_USINE", 15);
        outTag[15] = '\0';
        return;
    }
    // Empreinte FNV-1a salée non réversible (permet de vérifier que toutes les Tours ont le même PIN sans rien dévoiler)
    uint32_t h = 2166136261UL;
    const uint8_t salt[4] = { 0x5E, 0x46, 0x32, 0xB9 };
    for (int r = 0; r < 2; r++) {
        for (int b = 3; b >= 0; b--) {
            uint8_t byteVal = (uint8_t)((pin >> (b * 8)) & 0xFF) ^ salt[b];
            h ^= byteVal;
            h *= 16777619UL;
        }
    }
    uint16_t tag16 = (uint16_t)(((h >> 16) ^ h) & 0xFFFF);
    snprintf(outTag, 16, "PIN32-#%04X", (unsigned)tag16);
}

void SEMTowerMqttNode::initHardwareUidAndDefaultName() {
    esp_read_mac(m_staMac, ESP_MAC_WIFI_STA);
    snprintf(m_towerUid, sizeof(m_towerUid), "sem_tower_%02x%02x%02x",
             (unsigned)m_staMac[3], (unsigned)m_staMac[4], (unsigned)m_staMac[5]);
    snprintf(m_friendlyName, sizeof(m_friendlyName), "SEMControlTower [%02X%02X%02X]",
             (unsigned)m_staMac[3], (unsigned)m_staMac[4], (unsigned)m_staMac[5]);
}

void SEMTowerMqttNode::buildTopicStrings() {
    snprintf(m_topicStatusLwt,           sizeof(m_topicStatusLwt),           "sem6000/towers/%s/status",              m_towerUid);
    snprintf(m_topicTelemetryJson,       sizeof(m_topicTelemetryJson),       "sem6000/towers/%s/telemetry",           m_towerUid);
    snprintf(m_topicPassiveScanJson,     sizeof(m_topicPassiveScanJson),     "sem6000/towers/%s/passive_scan",        m_towerUid);
    snprintf(m_topicConfigSub,           sizeof(m_topicConfigSub),           "sem6000/towers/%s/config",              m_towerUid);
    snprintf(m_topicConfigCurrentPub,    sizeof(m_topicConfigCurrentPub),    "sem6000/towers/%s/config/current",      m_towerUid);
    snprintf(m_topicAssignedPoolSub,     sizeof(m_topicAssignedPoolSub),     "sem6000/towers/%s/assigned_pool",       m_towerUid);
    snprintf(m_topicActivePoolPub,       sizeof(m_topicActivePoolPub),       "sem6000/towers/%s/active_pool",         m_towerUid);
    snprintf(m_topicCmdWifiSub,          sizeof(m_topicCmdWifiSub),          "sem6000/towers/%s/cmd/wifi",            m_towerUid);
    snprintf(m_topicCmdPinSub,           sizeof(m_topicCmdPinSub),           "sem6000/towers/%s/cmd/pin",             m_towerUid);
    snprintf(m_topicCmdOtaSub,           sizeof(m_topicCmdOtaSub),           "sem6000/towers/%s/cmd/ota",             m_towerUid);
    snprintf(m_topicOtaStatusPub,        sizeof(m_topicOtaStatusPub),        "sem6000/towers/%s/ota/status",          m_towerUid);
    snprintf(m_topicHealthPub,           sizeof(m_topicHealthPub),           "sem6000/towers/%s/health",              m_towerUid);
    snprintf(m_topicCmdDiagSub,          sizeof(m_topicCmdDiagSub),          "sem6000/towers/%s/cmd/diag",            m_towerUid);
    snprintf(m_topicCmdModeSub,          sizeof(m_topicCmdModeSub),          "sem6000/towers/%s/cmd/mode",            m_towerUid);
    snprintf(m_topicCmdPollSecSub,       sizeof(m_topicCmdPollSecSub),       "sem6000/towers/%s/cmd/poll_sec",        m_towerUid);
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

        prefs.getString("m_user",  m_mqttUser,            sizeof(m_mqttUser));
        prefs.getString("m_pass",  m_mqttPass,            sizeof(m_mqttPass));
        prefs.getString("m_host",  m_brokerHost,          sizeof(m_brokerHost));
        prefs.getString("m_bpri",  m_brokerPrimaryHost,   sizeof(m_brokerPrimaryHost));
        prefs.getString("m_bsec",  m_brokerSecondaryHost, sizeof(m_brokerSecondaryHost));
        m_brokerPort = prefs.getUShort("m_port", 1883);

        uint32_t savedPollSec = prefs.getULong("poll_s", 0);
        if (savedPollSec >= 5UL && savedPollSec <= 600UL) {
            m_tower.setNominalPollPeriodMs(savedPollSec * 1000UL);
        }
        uint32_t savedSilSec = prefs.getULong("sil_s", 0);
        if (savedSilSec >= 2UL && savedSilSec <= 120UL) {
            m_tower.setAdvSilenceThresholdMs(savedSilSec * 1000UL);
        }
        uint8_t savedOpMode = prefs.getUChar("op_mode", (uint8_t)TOWER_MODE_NOMINAL);
        if (savedOpMode == (uint8_t)TOWER_MODE_SLEEP_RESERVE && m_tower.getManagedCount() == 0) {
            m_tower.setOperatingMode(TOWER_MODE_SLEEP_RESERVE);
        }
        bool hasSavedPin = prefs.isKey("p_pin");
        uint32_t savedPin    = hasSavedPin ? prefs.getULong("p_pin", 0UL) : seed.initialParkPin32;
        uint32_t savedOldPin = prefs.getULong("p_old", 0UL);
        m_tower.setParkPin32(savedPin, savedOldPin);
        m_preferSecondaryWifi = (prefs.getUChar("w_pref", 0) == 1) && (m_wifiSsid2[0] != '\0');
        prefs.end();
    } else if (seed.initialParkPin32 != (uint32_t)0x00000000UL) {
        m_tower.setParkPin32(seed.initialParkPin32, (uint32_t)0x00000000UL);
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
    prefs.putString("m_bpri",  m_brokerPrimaryHost);
    prefs.putString("m_bsec",  m_brokerSecondaryHost);
    prefs.putUShort("m_port",  m_brokerPort);
    prefs.putULong("poll_s",   m_tower.getNominalPollPeriodMs() / 1000UL);
    prefs.putULong("sil_s",    m_tower.getAdvSilenceThresholdMs() / 1000UL);
    uint8_t persistedMode = (m_tower.getOperatingMode() == TOWER_MODE_SLEEP_RESERVE)
                                ? (uint8_t)TOWER_MODE_SLEEP_RESERVE
                                : (uint8_t)TOWER_MODE_NOMINAL;
    prefs.putUChar("op_mode",  persistedMode);
    prefs.putULong("p_pin",    m_tower.getParkPin32());
    prefs.putULong("p_old",    m_tower.getPreviousParkPin32());
    prefs.putUChar("w_pref",   (m_preferSecondaryWifi && m_wifiSsid2[0] != '\0') ? 1 : 0);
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
    const bool preferSec = (m_preferSecondaryWifi && m_wifiSsid2[0] != '\0');
    const Candidate candidates[2] = {
        preferSec ? Candidate{ "Secondaire", m_wifiSsid2, m_wifiPass2 }
                  : Candidate{ "Primaire",   m_wifiSsid1, m_wifiPass1 },
        preferSec ? Candidate{ "Primaire",   m_wifiSsid1, m_wifiPass1 }
                  : Candidate{ "Secondaire", m_wifiSsid2, m_wifiPass2 }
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
            m_wifiWasConnected = true;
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

bool SEMTowerMqttNode::probeBrokerTcpReachable(const char* host, uint16_t port, uint32_t timeoutMs) {
    if (!host || host[0] == '\0' || port == 0) return false;
    if (strcasecmp(host, "127.0.0.1") == 0 || strcasecmp(host, "localhost") == 0 || strcmp(host, "::1") == 0) {
        return false;
    }

    struct sockaddr_in sin = {};
    sin.sin_family = AF_INET;
    sin.sin_port   = htons(port);

    if (lwip_inet_pton(AF_INET, host, &sin.sin_addr) != 1) {
        struct addrinfo hints = {};
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        if (lwip_getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) {
            return false;
        }
        const struct sockaddr_in* resolved = reinterpret_cast<const struct sockaddr_in*>(res->ai_addr);
        sin.sin_addr = resolved->sin_addr;
        lwip_freeaddrinfo(res);
    }

    int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return false;

    int flags = lwip_fcntl(fd, F_GETFL, 0);
    lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    bool ok = false;
    int rc = lwip_connect(fd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin));
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {};
        tv.tv_sec  = (long)(timeoutMs / 1000UL);
        tv.tv_usec = (long)((timeoutMs % 1000UL) * 1000UL);
        int sel = lwip_select(fd + 1, nullptr, &wfds, nullptr, &tv);
        if (sel > 0 && FD_ISSET(fd, &wfds)) {
            int soErr = -1;
            socklen_t errLen = sizeof(soErr);
            if (lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &errLen) == 0 && soErr == 0) {
                ok = true;
            }
        }
    }

    lwip_close(fd);
    return ok;
}

const char* SEMTowerMqttNode::getActiveBrokerSlotLabel() const {
    if (m_brokerPrimaryHost[0] != '\0' && strcasecmp(m_brokerHost, m_brokerPrimaryHost) == 0) {
        return "primary";
    }
    if (m_brokerSecondaryHost[0] != '\0' && strcasecmp(m_brokerHost, m_brokerSecondaryHost) == 0) {
        return "secondary";
    }
    if (m_brokerDiscoveredViaMdns) {
        return "mdns";
    }
    return "cache";
}

bool SEMTowerMqttNode::switchActiveBrokerCleanly(const char* newHost, uint16_t newPort, bool viaMdns) {
    if (!newHost || newHost[0] == '\0') return false;
    uint16_t effPort = (newPort > 0) ? newPort : 1883;

    // Basculer m_mqttConnected à false AVANT l'arrêt volontaire du client afin de ne pas compter une coupure anormale
    m_mqttConnected             = false;
    m_onConnectBootstrapPending = false;
    if (m_mqttClient) {
        esp_mqtt_client_stop(m_mqttClient);
        esp_mqtt_client_destroy(m_mqttClient);
        m_mqttClient = nullptr;
    }

    memset(m_brokerHost, 0, sizeof(m_brokerHost));
    strncpy(m_brokerHost, newHost, sizeof(m_brokerHost) - 1);
    m_brokerPort              = effPort;
    m_brokerDiscoveredViaMdns = viaMdns;
    saveNvsConfig();

    uint32_t nowMs = millis();
    m_mqttDisconnectedSinceMs   = nowMs;
    m_lastBrokerFailbackCheckMs = nowMs;

    Serial.printf("  🔀 [MQTT BROKER] Bascule active sur %s:%u (slot=%s)\n",
                  m_brokerHost, (unsigned)m_brokerPort, getActiveBrokerSlotLabel());
    return startMqttClient();
}

bool SEMTowerMqttNode::discoverMqttBrokerMdns(char* outHost, size_t hostMaxLen, uint16_t& outPort) {
    if (mdns_init() != ESP_OK) {
        Serial.println("  ⚠️ Impossible d'initialiser le service mDNS natif ESP-IDF.");
        return false;
    }
    mdns_hostname_set(m_towerUid);

    char candidates[6][20];
    uint16_t candPorts[6];
    size_t candCount = 0;

    const char* servicesToTry[2] = { "_sem6000-mqtt", "_mqtt" };
    for (int s = 0; s < 2 && candCount == 0; s++) {
        for (int attempt = 1; attempt <= 2 && candCount == 0; attempt++) {
            Serial.printf("  [mDNS] Recherche du service %s._tcp (essai %d/2)...\n", servicesToTry[s], attempt);
            mdns_result_t* results = nullptr;
            esp_err_t err = mdns_query_ptr(servicesToTry[s], "_tcp", 3000, 10, &results);
            if (err == ESP_OK && results != nullptr) {
                for (mdns_result_t* r = results; r != nullptr; r = r->next) {
                    uint16_t port = (r->port > 0) ? r->port : 1883;
                    for (mdns_ip_addr_t* a = r->addr; a != nullptr; a = a->next) {
                        if (a->addr.type == MDNS_IP_PROTOCOL_V4 && a->addr.u_addr.ip4.addr != 0) {
                            IPAddress ip(a->addr.u_addr.ip4.addr);
                            char ipStr[20];
                            snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u",
                                     (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3]);
                            bool dup = false;
                            for (size_t c = 0; c < candCount; c++) {
                                if (strcmp(candidates[c], ipStr) == 0) {
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup && candCount < 6) {
                                strncpy(candidates[candCount], ipStr, sizeof(candidates[0]) - 1);
                                candidates[candCount][sizeof(candidates[0]) - 1] = '\0';
                                candPorts[candCount] = port;
                                candCount++;
                            }
                        }
                    }
                }
                mdns_query_results_free(results);
            }
            if (candCount == 0) {
                delay(250);
            }
        }
    }

    if (candCount == 0) return false;

    // 1. Si l'hôte primaire NVS figure parmi les IP mDNS annoncées et répond en TCP, le privilégier immédiatement
    if (m_brokerPrimaryHost[0] != '\0') {
        for (size_t c = 0; c < candCount; c++) {
            if (strcasecmp(candidates[c], m_brokerPrimaryHost) == 0 &&
                probeBrokerTcpReachable(candidates[c], candPorts[c], 750UL)) {
                strncpy(outHost, candidates[c], hostMaxLen - 1);
                outHost[hostMaxLen - 1] = '\0';
                outPort = candPorts[c];
                Serial.printf("  ✅ Broker MQTT primaire confirmé via mDNS+TCP -> %s:%u\n",
                              outHost, (unsigned)outPort);
                return true;
            }
        }
    }

    // 2. Sinon, tester séquentiellement en TCP chaque IPv4 annoncée par mDNS
    for (size_t c = 0; c < candCount; c++) {
        if (probeBrokerTcpReachable(candidates[c], candPorts[c], 750UL)) {
            strncpy(outHost, candidates[c], hostMaxLen - 1);
            outHost[hostMaxLen - 1] = '\0';
            outPort = candPorts[c];
            Serial.printf("  ✅ Broker MQTT découvert par mDNS+TCP (%u candidat(s)) -> %s:%u\n",
                          (unsigned)candCount, outHost, (unsigned)outPort);
            return true;
        }
    }

    // 3. Ultime repli sur le premier candidat mDNS même si la sonde rapide a expiré
    strncpy(outHost, candidates[0], hostMaxLen - 1);
    outHost[hostMaxLen - 1] = '\0';
    outPort = candPorts[0];
    Serial.printf("  ℹ️ Broker MQTT retenu depuis mDNS (sans confirmation sonde TCP) -> %s:%u\n",
                  outHost, (unsigned)outPort);
    return true;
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
    cfg.task.stack_size                         = 6144;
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

void SEMTowerMqttNode::recordBootProbeInNvs() {
    if (m_bootProbeRecorded) return;
    m_bootProbeRecorded = true;

    bool isAbnormal = false;
    const char* code = resetReasonToCode(esp_reset_reason(), isAbnormal);
    memset(m_lastResetReason, 0, sizeof(m_lastResetReason));
    strncpy(m_lastResetReason, code, sizeof(m_lastResetReason) - 1);

    Preferences prefs;
    if (!prefs.begin(NVS_TOWER_NS, false)) {
        m_bootCount = 1UL;
        if (isAbnormal) {
            m_crashCount = 1UL;
            memset(m_lastCrashReason, 0, sizeof(m_lastCrashReason));
            strncpy(m_lastCrashReason, code, sizeof(m_lastCrashReason) - 1);
        }
        return;
    }

    m_bootCount  = prefs.getULong("boot_cnt", 0UL) + 1UL;
    m_crashCount = prefs.getULong("crash_cnt", 0UL);
    char savedCrash[16] = {0};
    prefs.getString("last_crsh", savedCrash, sizeof(savedCrash));
    if (savedCrash[0] != '\0') {
        memset(m_lastCrashReason, 0, sizeof(m_lastCrashReason));
        strncpy(m_lastCrashReason, savedCrash, sizeof(m_lastCrashReason) - 1);
    }

    prefs.putULong("boot_cnt", m_bootCount);
    if (isAbnormal) {
        m_crashCount++;
        memset(m_lastCrashReason, 0, sizeof(m_lastCrashReason));
        strncpy(m_lastCrashReason, code, sizeof(m_lastCrashReason) - 1);
        prefs.putULong("crash_cnt", m_crashCount);
        prefs.putString("last_crsh", m_lastCrashReason);
    }
    prefs.end();
}

void SEMTowerMqttNode::preloadNvsConfig(const SEMTowerBootstrapSeed& seed) {
    if (m_nvsPreloaded) return;
    initHardwareUidAndDefaultName();
    buildTopicStrings();
    recordBootProbeInNvs();
    loadOrSeedNvsConfig(seed);
    m_nvsPreloaded = true;
}

bool SEMTowerMqttNode::begin(const SEMTowerBootstrapSeed& seed) {
    if (!m_nvsPreloaded) {
        preloadNvsConfig(seed);
    }

    Serial.printf("\n  🆔 UID Technique Matériel : %s | Nom affiché actuel : \"%s\" | Mode initial NVS : %s\n",
                  m_towerUid, m_friendlyName, operatingModeToDomoticzOption(m_tower.getOperatingMode()));
    Serial.printf("  📦 Manifeste Firmware     : %s\n", getBinaryManifest());

    if (!connectWifiResilient()) {
        return false;
    }

    syncNtpMonotonic();

    uint16_t targetPort = (m_brokerPort > 0) ? m_brokerPort : 1883;
    bool selected = false;

    // 1. Priorité absolue à l'interface Broker Primaire (ex: Ethernet Gigabit .38) si déjà provisionnée en NVS
    if (m_brokerPrimaryHost[0] != '\0' && probeBrokerTcpReachable(m_brokerPrimaryHost, targetPort, 800UL)) {
        m_brokerDiscoveredViaMdns = false;
        if (strcmp(m_brokerHost, m_brokerPrimaryHost) != 0 || m_brokerPort != targetPort) {
            memset(m_brokerHost, 0, sizeof(m_brokerHost));
            strncpy(m_brokerHost, m_brokerPrimaryHost, sizeof(m_brokerHost) - 1);
            m_brokerPort = targetPort;
            saveNvsConfig();
        }
        Serial.printf("  ✅ [BROKER] Interface Primaire joignable en TCP -> %s:%u\n",
                      m_brokerHost, (unsigned)m_brokerPort);
        selected = true;
    }
    // 2. Repli immédiat sur l'interface Broker Secondaire (ex: Wi-Fi secours .58) si Primaire injoignable
    else if (m_brokerSecondaryHost[0] != '\0' && probeBrokerTcpReachable(m_brokerSecondaryHost, targetPort, 800UL)) {
        m_brokerDiscoveredViaMdns = false;
        if (strcmp(m_brokerHost, m_brokerSecondaryHost) != 0 || m_brokerPort != targetPort) {
            memset(m_brokerHost, 0, sizeof(m_brokerHost));
            strncpy(m_brokerHost, m_brokerSecondaryHost, sizeof(m_brokerHost) - 1);
            m_brokerPort = targetPort;
            saveNvsConfig();
        }
        Serial.printf("  ⚠️ [BROKER] Primaire injoignable -> Repli TCP sur Secondaire %s:%u\n",
                      m_brokerHost, (unsigned)m_brokerPort);
        selected = true;
    }

    // 3. Découverte Zéro-Config mDNS (premier démarrage d'une Tour neuve ou changement d'adressage LAN)
    if (!selected) {
        char discoveredIp[64] = {0};
        uint16_t discoveredPort = targetPort;
        if (discoverMqttBrokerMdns(discoveredIp, sizeof(discoveredIp), discoveredPort)) {
            m_brokerDiscoveredViaMdns = true;
            if (strcmp(m_brokerHost, discoveredIp) != 0 || m_brokerPort != discoveredPort) {
                memset(m_brokerHost, 0, sizeof(m_brokerHost));
                strncpy(m_brokerHost, discoveredIp, sizeof(m_brokerHost) - 1);
                m_brokerPort = discoveredPort;
                saveNvsConfig();
            }
            selected = true;
        } else if (m_brokerHost[0] != '\0') {
            Serial.printf("  ℹ️ mDNS sans réponse -> Repli sur le cache NVS du broker : %s:%u\n",
                          m_brokerHost, (unsigned)m_brokerPort);
            selected = true;
        }
    }

    if (!selected) {
        return false;
    }

    uint32_t nowMs = millis();
    m_mqttDisconnectedSinceMs   = nowMs;
    m_lastBrokerFailbackCheckMs = nowMs;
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
            self->m_hadMqttConnectedOnce = true;
            // Abonnements Tour
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicConfigSub,       1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdWifiSub,      1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdPinSub,       1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdOtaSub,       1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdDiagSub,      1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdModeSub,      1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicCmdPollSecSub,   1);
            esp_mqtt_client_subscribe(self->m_mqttClient, "sem6000/policies/observability",   1);
            esp_mqtt_client_subscribe(self->m_mqttClient, "sem6000/policies/network",         1);
            // Abonnements Pool dynamique & Prises SEM6000
            esp_mqtt_client_subscribe(self->m_mqttClient, "sem6000/plugs/+/hardware_config",  1);
            esp_mqtt_client_subscribe(self->m_mqttClient, "sem6000/plugs/+/energy_mirror",    1);
            esp_mqtt_client_subscribe(self->m_mqttClient, "sem6000/plugs/+/cmd/relay",        1);
            esp_mqtt_client_subscribe(self->m_mqttClient, "sem6000/plugs/+/cmd/set_index_wh", 1);
            esp_mqtt_client_subscribe(self->m_mqttClient, self->m_topicAssignedPoolSub,       1);
            self->m_onConnectBootstrapPending = true;
            break;

        case MQTT_EVENT_DISCONNECTED:
            if (self->m_mqttConnected && self->m_hadMqttConnectedOnce) {
                self->m_mqttDisconnectCount = self->m_mqttDisconnectCount + 1UL;
            }
            self->m_mqttConnected = false;
            break;

        case MQTT_EVENT_DATA:
            if (ev->current_data_offset == 0 && ev->topic_len > 0 && ev->data_len >= 0 &&
                ev->data_len == ev->total_data_len) {
                self->enqueueIncomingMessageFromIsrTask(ev->topic, ev->topic_len, ev->data, ev->data_len, ev->retain != 0);
            }
            break;

        default:
            break;
    }
}

void SEMTowerMqttNode::enqueueIncomingMessageFromIsrTask(const char* topic,
                                                         int topicLen,
                                                         const char* data,
                                                         int dataLen,
                                                         bool retained) {
    MqttQueueGuard lock(&m_rxMux);
    size_t nextHead = (m_rxHead + 1) % RX_QUEUE_CAPACITY;
    if (nextHead == m_rxTail) {
        return;
    }

    RxMqttMessage& slot = m_rxQueue[m_rxHead];
    size_t tCopy = (size_t)topicLen < (RX_TOPIC_MAX_LEN - 1) ? (size_t)topicLen : (RX_TOPIC_MAX_LEN - 1);
    size_t dCopy = (dataLen > 0)
                       ? ((size_t)dataLen < (RX_PAYLOAD_MAX_LEN - 1) ? (size_t)dataLen : (RX_PAYLOAD_MAX_LEN - 1))
                       : 0;

    memcpy(slot.topic, topic, tCopy);
    slot.topic[tCopy] = '\0';
    if (dCopy > 0 && data) {
        memcpy(slot.payload, data, dCopy);
    }
    slot.payload[dCopy] = '\0';
    slot.retained = retained;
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

SEMTowerMqttNode::PlugNodeCache* SEMTowerMqttNode::findPlugCacheByUid(const char* plugUid) {
    if (!plugUid || plugUid[0] == '\0') return nullptr;
    for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES; i++) {
        if (m_plugCache[i].inUse && strcasecmp(m_plugCache[i].plugUid, plugUid) == 0) {
            return &m_plugCache[i];
        }
    }
    return nullptr;
}

SEMTowerMqttNode::PlugNodeCache* SEMTowerMqttNode::findPlugCacheByMac(const char* macStr) {
    char normMac[18] = {0};
    if (!normalizeMacLower(macStr, normMac)) return nullptr;
    for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES; i++) {
        if (m_plugCache[i].inUse && strcmp(m_plugCache[i].mac, normMac) == 0) {
            return &m_plugCache[i];
        }
    }
    return nullptr;
}

SEMTowerMqttNode::PlugNodeCache* SEMTowerMqttNode::ensurePlugCacheEntry(const char* plugUid, const char* macStr) {
    char normMac[18] = {0};
    char derivedUid[28] = {0};

    if (macStr && macStr[0] != '\0') {
        normalizeMacLower(macStr, normMac);
    } else if (plugUid && plugUid[0] != '\0') {
        plugUidToMac(plugUid, normMac);
    }

    if (plugUid && plugUid[0] != '\0') {
        strncpy(derivedUid, plugUid, sizeof(derivedUid) - 1);
    } else if (normMac[0] != '\0') {
        macToPlugUid(normMac, derivedUid);
    }

    PlugNodeCache* existing = (derivedUid[0] != '\0') ? findPlugCacheByUid(derivedUid) : nullptr;
    if (!existing && normMac[0] != '\0') {
        existing = findPlugCacheByMac(normMac);
    }
    if (existing) {
        if (existing->mac[0] == '\0' && normMac[0] != '\0') {
            strncpy(existing->mac, normMac, sizeof(existing->mac) - 1);
        }
        if (existing->plugUid[0] == '\0' && derivedUid[0] != '\0') {
            strncpy(existing->plugUid, derivedUid, sizeof(existing->plugUid) - 1);
        }
        return existing;
    }

    int freeIdx = -1;
    int evictIdx = -1;
    for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES; i++) {
        if (!m_plugCache[i].inUse) {
            freeIdx = (int)i;
            break;
        }
        if (!m_plugCache[i].currentlyAssigned && evictIdx < 0) {
            evictIdx = (int)i;
        }
    }

    int targetIdx = (freeIdx >= 0) ? freeIdx : evictIdx;
    if (targetIdx < 0) return nullptr;

    PlugNodeCache& slot = m_plugCache[targetIdx];
    memset(&slot, 0, sizeof(slot));
    slot.inUse = true;
    strncpy(slot.plugUid, derivedUid, sizeof(slot.plugUid) - 1);
    strncpy(slot.mac, normMac, sizeof(slot.mac) - 1);
    strncpy(slot.friendlyName, normMac[0] ? normMac : derivedUid, sizeof(slot.friendlyName) - 1);
    slot.desiredHw.ledRingEnabled       = true;
    slot.desiredHw.overloadPmaxW        = 3680;
    slot.desiredHw.reducedPeriodEnabled = false;
    slot.desiredHw.standardPriceCents   = 10;
    slot.desiredHw.reducedPriceCents    = 10;
    slot.desiredHw.reducedStartMin      = 22 * 60;
    slot.desiredHw.reducedEndMin        = 6 * 60;
    return &slot;
}

void SEMTowerMqttNode::publishAutoDiscoveryConfigs() {
    if (!m_mqttClient || !m_mqttConnected) return;

    char topic[128];
    char devBlock[220];

    snprintf(devBlock, sizeof(devBlock),
             "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\",\"model\":\"ESP32-S3 SEMControlTower\",\"manufacturer\":\"GatewaySEM6000\",\"sw_version\":\"%s\"}",
             m_towerUid, m_friendlyName, SEM_TOWER_MQTT_NODE_VERSION_STR);

    // 1. Voyant En Ligne (binary_sensor connectivity)
    snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/online/config", m_towerUid);
    snprintf(s_autoDiscPayloadBuf, sizeof(s_autoDiscPayloadBuf),
             "{\"name\":\"%s - Statut\",\"unique_id\":\"%s_online\",\"state_topic\":\"%s\","
             "\"payload_on\":\"online\",\"payload_off\":\"offline\",\"device_class\":\"connectivity\",%s}",
             m_friendlyName, m_towerUid, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, s_autoDiscPayloadBuf, 0, 1, 1);

    // Purge propre sur Mosquitto des anciennes fiches désormais déléguées à la Console Web
    snprintf(topic, sizeof(topic), "homeassistant/select/%s/mode/config", m_towerUid);
    esp_mqtt_client_publish(m_mqttClient, topic, "", 0, 1, 1);
    snprintf(topic, sizeof(topic), "homeassistant/number/%s/poll_sec/config", m_towerUid);
    esp_mqtt_client_publish(m_mqttClient, topic, "", 0, 1, 1);
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/scan_summary/config", m_towerUid);
    esp_mqtt_client_publish(m_mqttClient, topic, "", 0, 1, 1);
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/wifi_rssi/config", m_towerUid);
    esp_mqtt_client_publish(m_mqttClient, topic, "", 0, 1, 1);

    // 2. Signal Wi-Fi de la Tour ("dbm" en minuscules pour Domoticz MQTTAutoDiscover.cpp:3410)
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/wifi_signal/config", m_towerUid);
    snprintf(s_autoDiscPayloadBuf, sizeof(s_autoDiscPayloadBuf),
             "{\"name\":\"%s - Signal Wi-Fi\",\"unique_id\":\"%s_wifi_signal\",\"state_topic\":\"%s\","
             "\"availability_topic\":\"%s\",\"unit_of_measurement\":\"dbm\","
             "\"state_class\":\"measurement\",%s}",
             m_friendlyName, m_towerUid, m_topicStateWifiRssiPub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, s_autoDiscPayloadBuf, 0, 1, 1);

    // 3. Mémoire Libre SRAM Interne (Free Heap en kB)
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/free_heap/config", m_towerUid);
    snprintf(s_autoDiscPayloadBuf, sizeof(s_autoDiscPayloadBuf),
             "{\"name\":\"%s - Free Heap\",\"unique_id\":\"%s_free_heap\",\"state_topic\":\"%s\","
             "\"availability_topic\":\"%s\",\"unit_of_measurement\":\"kB\",\"state_class\":\"measurement\",%s}",
             m_friendlyName, m_towerUid, m_topicStateFreeHeapPub, m_topicStatusLwt, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, s_autoDiscPayloadBuf, 0, 1, 1);

    // Re-publier également les fiches Auto-Discovery des prises actuellement prises en charge par cette Tour
    for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES; i++) {
        if (m_plugCache[i].inUse && m_plugCache[i].currentlyAssigned) {
            publishPlugAutoDiscovery(m_plugCache[i]);
        }
    }
}

void SEMTowerMqttNode::publishPlugAutoDiscovery(PlugNodeCache& entry) {
    if (!m_mqttClient || !m_mqttConnected || entry.plugUid[0] == '\0') return;

    char topic[128];
    char devBlock[240];
    char availTopic[80];

    const char* name = (entry.friendlyName[0] != '\0') ? entry.friendlyName : entry.plugUid;
    snprintf(availTopic, sizeof(availTopic), "sem6000/plugs/%s/availability", entry.plugUid);
    snprintf(devBlock, sizeof(devBlock),
             "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\",\"model\":\"Voltcraft SEM6000\",\"manufacturer\":\"GatewaySEM6000\"}",
             entry.plugUid, name);

    // 1. Interrupteur Relais ON/OFF (avec support natif des Timers / Schedulers / Random de Domoticz)
    snprintf(topic, sizeof(topic), "homeassistant/switch/%s/relay/config", entry.plugUid);
    snprintf(s_autoDiscPayloadBuf, sizeof(s_autoDiscPayloadBuf),
             "{\"name\":\"%s - Relais\",\"unique_id\":\"%s_relay\","
             "\"state_topic\":\"sem6000/plugs/%s/state/relay\","
             "\"command_topic\":\"sem6000/plugs/%s/cmd/relay\","
             "\"payload_on\":\"ON\",\"payload_off\":\"OFF\","
             "\"availability_topic\":\"%s\",%s}",
             name, entry.plugUid, entry.plugUid, entry.plugUid, availTopic, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, s_autoDiscPayloadBuf, 0, 1, 1);

    // 2. Puissance Active Métrologique 0x0400 (W) — mariée automatiquement par Domoticz au compteur kWh
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/power/config", entry.plugUid);
    snprintf(s_autoDiscPayloadBuf, sizeof(s_autoDiscPayloadBuf),
             "{\"name\":\"%s - Puissance\",\"unique_id\":\"%s_power\","
             "\"state_topic\":\"sem6000/plugs/%s/state/power_w\","
             "\"availability_topic\":\"%s\",\"unit_of_measurement\":\"W\","
             "\"device_class\":\"power\",\"state_class\":\"measurement\",%s}",
             name, entry.plugUid, entry.plugUid, availTopic, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, s_autoDiscPayloadBuf, 0, 1, 1);

    // 3. Index Perpétuel Monotone (kWh, total_increasing -> crée le compteur combiné General / kWh dans Domoticz)
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/energy/config", entry.plugUid);
    snprintf(s_autoDiscPayloadBuf, sizeof(s_autoDiscPayloadBuf),
             "{\"name\":\"%s - Énergie\",\"unique_id\":\"%s_energy\","
             "\"state_topic\":\"sem6000/plugs/%s/state/energy_kwh\","
             "\"availability_topic\":\"%s\",\"unit_of_measurement\":\"kWh\","
             "\"device_class\":\"energy\",\"state_class\":\"total_increasing\",%s}",
             name, entry.plugUid, entry.plugUid, availTopic, devBlock);
    esp_mqtt_client_publish(m_mqttClient, topic, s_autoDiscPayloadBuf, 0, 1, 1);

    entry.discoveryPublished = true;
}

void SEMTowerMqttNode::publishEffectiveConfigSnapshot() {
    if (!m_mqttClient || !m_mqttConnected) return;

    TowerPassiveScanStats scanStats;
    m_tower.getPassiveScanStats(scanStats);
    IPAddress ip = WiFi.localIP();
    uint32_t curPin = m_tower.getParkPin32();
    char pinTag[16] = {0};
    computePinFingerprintTag(curPin, pinTag);
    bool secConfigured = hasSecondaryWifi();
    const char* prefSlot = (m_preferSecondaryWifi && secConfigured) ? "secondary" : "primary";
    const char* activeSlot =
        (secConfigured && m_activeWifiSsid[0] != '\0' && strcmp(m_activeWifiSsid, m_wifiSsid2) == 0)
            ? "secondary"
            : "primary";

    const esp_partition_t* runPart = esp_ota_get_running_partition();
    const char* partLabel = (runPart && runPart->label[0] != '\0') ? runPart->label : "app";

    snprintf(s_cfgJsonBuf, sizeof(s_cfgJsonBuf),
             "{\"tower_uid\":\"%s\",\"friendly_name\":\"%s\","
             "\"fw_version\":\"%s\",\"ota_partition\":\"%s\","
             "\"poll_period_sec\":%lu,\"adv_silence_sec\":%lu,"
             "\"operating_mode\":\"%s\",\"ble_scan_active\":%s,\"managed_count\":%u,"
             "\"park_pin_configured\":%s,\"park_pin_tag\":\"%s\","
             "\"active_wifi_ssid\":\"%s\",\"active_wifi_slot\":\"%s\","
             "\"wifi_primary_ssid\":\"%s\",\"wifi_secondary_configured\":%s,"
             "\"wifi_secondary_ssid\":\"%s\",\"wifi_preferred\":\"%s\","
             "\"ip\":\"%u.%u.%u.%u\",\"broker\":\"%s:%u\",\"broker_slot\":\"%s\","
             "\"broker_primary\":\"%s\",\"broker_secondary\":\"%s\",\"mdns_discovered\":%s}",
             m_towerUid,
             m_friendlyName,
             SEM_TOWER_MQTT_NODE_VERSION_STR,
             partLabel,
             (unsigned long)(m_tower.getNominalPollPeriodMs() / 1000UL),
             (unsigned long)(m_tower.getAdvSilenceThresholdMs() / 1000UL),
             operatingModeToDomoticzOption(m_tower.getOperatingMode()),
             scanStats.passiveScanActive ? "true" : "false",
             (unsigned)m_tower.getManagedCount(),
             (curPin != (uint32_t)0x00000000UL) ? "true" : "false",
             pinTag,
             m_activeWifiSsid,
             activeSlot,
             m_wifiSsid1,
             secConfigured ? "true" : "false",
             m_wifiSsid2,
             prefSlot,
             (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3],
             m_brokerHost, (unsigned)m_brokerPort,
             getActiveBrokerSlotLabel(),
             m_brokerPrimaryHost,
             m_brokerSecondaryHost,
             m_brokerDiscoveredViaMdns ? "true" : "false");

    esp_mqtt_client_publish(m_mqttClient, m_topicConfigCurrentPub, s_cfgJsonBuf, 0, 1, 1);
}

void SEMTowerMqttNode::publishActivePoolSnapshot() {
    if (!m_mqttClient || !m_mqttConnected) return;

    size_t pos = 0;
    size_t mCount = m_tower.getManagedCount();
    pos += (size_t)snprintf(s_activePoolJsonBuf + pos, sizeof(s_activePoolJsonBuf) - pos,
                            "{\"tower_uid\":\"%s\",\"managed_count\":%u,\"plugs\":[",
                            m_towerUid, (unsigned)mCount);

    for (size_t i = 0; i < mCount && (pos + 120 < sizeof(s_activePoolJsonBuf)); i++) {
        TowerManagedStatus st;
        if (!m_tower.getManagedSlotStatus(i, st)) continue;
        char pUid[28] = {0};
        macToPlugUid(st.mac, pUid);
        pos += (size_t)snprintf(s_activePoolJsonBuf + pos, sizeof(s_activePoolJsonBuf) - pos,
                                "%s{\"plug_uid\":\"%s\",\"mac\":\"%s\",\"friendly_name\":\"%s\",\"perpetual_wh\":%lu}",
                                (i > 0) ? "," : "",
                                pUid, st.mac, st.label, (unsigned long)st.perpetualIndexWh);
    }
    snprintf(s_activePoolJsonBuf + pos, sizeof(s_activePoolJsonBuf) - pos, "]}");
    esp_mqtt_client_publish(m_mqttClient, m_topicActivePoolPub, s_activePoolJsonBuf, 0, 1, 1);
}

void SEMTowerMqttNode::publishTelemetryAndScanState() {
    if (!m_mqttClient || !m_mqttConnected) return;

    TowerPassiveScanStats scanStats;
    m_tower.getPassiveScanStats(scanStats);

    size_t unassignedCount = 0;
    m_tower.getUnassignedPlugsSnapshot(s_unassignedSnap, SEMControlTower::MAX_UNASSIGNED_PLUGS, unassignedCount);
    size_t managedCount = m_tower.getManagedCount();

    // 1. Trio Domoticz de la Tour (Statut LWT, Signal Wi-Fi, Free Heap)
    esp_mqtt_client_publish(m_mqttClient, m_topicStatusLwt, "online", 0, 1, 1);

    const char* modeOpt = operatingModeToDomoticzOption(scanStats.operatingMode);
    char numBuf[24];

    int32_t wifiRssi = isWifiConnected() ? WiFi.RSSI() : -100;
    snprintf(numBuf, sizeof(numBuf), "%ld", (long)wifiRssi);
    esp_mqtt_client_publish(m_mqttClient, m_topicStateWifiRssiPub, numBuf, 0, 0, 0);

    float freeHeapKb = (float)ESP.getFreeHeap() / 1024.0f;
    snprintf(numBuf, sizeof(numBuf), "%.1f", freeHeapKb);
    esp_mqtt_client_publish(m_mqttClient, m_topicStateFreeHeapPub, numBuf, 0, 0, 0);

    // 2. Rapport JSON technique de la Tour pour la Console Web (sem6000/towers/<uid>/telemetry)
    snprintf(s_telJsonBuf, sizeof(s_telJsonBuf),
             "{\"uid\":\"%s\",\"name\":\"%s\",\"uptime_s\":%lu,\"free_heap_b\":%lu,"
             "\"wifi_ssid\":\"%s\",\"wifi_rssi\":%ld,\"mode\":\"%s\",\"ble_scan_active\":%s,\"pause_rem_s\":%lu,"
             "\"managed_count\":%u,\"ble_frames\":%lu,\"sem_frames\":%lu,\"gatt_sessions\":%lu,\"skipped_silent\":%lu}",
             m_towerUid,
             m_friendlyName,
             (unsigned long)(millis() / 1000UL),
             (unsigned long)ESP.getFreeHeap(),
             m_activeWifiSsid,
             (long)wifiRssi,
             modeOpt,
             scanStats.passiveScanActive ? "true" : "false",
             (unsigned long)scanStats.remainingPauseSec,
             (unsigned)managedCount,
             (unsigned long)scanStats.totalBleFramesInspected,
             (unsigned long)scanStats.totalSem6000FramesMatched,
             (unsigned long)scanStats.gattSessionCount,
             (unsigned long)scanStats.skippedSilentTotal);
    esp_mqtt_client_publish(m_mqttClient, m_topicTelemetryJson, s_telJsonBuf, 0, 0, 0);

    // 3. Inventaire JSON complet du Scan Passif BLE (Pool géré + Prises hors pool pour la Matrice Radio Web)
    size_t pos = 0;
    pos += (size_t)snprintf(s_scanJsonBuf + pos, sizeof(s_scanJsonBuf) - pos,
                            "{\"tower_uid\":\"%s\",\"ble_scan_active\":%s,\"managed_count\":%u,\"unassigned_count\":%u,\"managed\":[",
                            m_towerUid,
                            scanStats.passiveScanActive ? "true" : "false",
                            (unsigned)managedCount,
                            (unsigned)unassignedCount);

    size_t mWritten = 0;
    for (size_t i = 0; i < managedCount && (pos + 130 < sizeof(s_scanJsonBuf)); i++) {
        TowerManagedStatus ms;
        if (!m_tower.getManagedSlotStatus(i, ms) || !ms.advSeenEver) continue;
        uint32_t ageSec = (ms.lastSeenAgeMs == UINT32_MAX) ? 9999UL : (ms.lastSeenAgeMs / 1000UL);
        pos += (size_t)snprintf(s_scanJsonBuf + pos, sizeof(s_scanJsonBuf) - pos,
                                "%s{\"mac\":\"%s\",\"hw\":\"%s\",\"rssi\":%d,\"avg_rssi\":%.1f,\"frames\":%lu,\"age_s\":%lu}",
                                (mWritten > 0) ? "," : "",
                                ms.mac,
                                ms.advIsHw3 ? "3.0" : "2.0",
                                (int)ms.lastRssiDbm,
                                ms.avgRssiDbm,
                                (unsigned long)ms.advFrameCount,
                                (unsigned long)ageSec);
        mWritten++;
    }

    pos += (size_t)snprintf(s_scanJsonBuf + pos, sizeof(s_scanJsonBuf) - pos, "],\"unassigned\":[");

    for (size_t i = 0; i < unassignedCount && (pos + 115 < sizeof(s_scanJsonBuf)); i++) {
        const TowerUnassignedPlug& u = s_unassignedSnap[i];
        pos += (size_t)snprintf(s_scanJsonBuf + pos, sizeof(s_scanJsonBuf) - pos,
                                "%s{\"mac\":\"%s\",\"hw\":\"%s\",\"rssi\":%d,\"avg_rssi\":%.1f,\"frames\":%lu,\"age_s\":%lu}",
                                (i > 0) ? "," : "",
                                u.mac,
                                u.isHw3 ? "3.0" : "2.0",
                                (int)u.lastRssiDbm,
                                u.avgRssiDbm,
                                (unsigned long)u.advFrameCount,
                                (unsigned long)(u.lastSeenAgeMs / 1000UL));
    }
    snprintf(s_scanJsonBuf + pos, sizeof(s_scanJsonBuf) - pos, "]}");
    esp_mqtt_client_publish(m_mqttClient, m_topicPassiveScanJson, s_scanJsonBuf, 0, 0, 1);
}

void SEMTowerMqttNode::publishFullStateNow() {
    publishEffectiveConfigSnapshot();
    publishActivePoolSnapshot();
    publishTelemetryAndScanState();
    publishHealthReport();
    uint32_t nowMs = millis();
    m_lastTelemetryPubMs = nowMs;
    m_lastHealthPubMs    = nowMs;
}

bool SEMTowerMqttNode::isPlugInLearningScope(const PlugNodeCache& p) const {
    if (!m_learningProbesActive) return false;
    if (m_learningScope[0] == '\0' || strcasecmp(m_learningScope, "all") == 0) return true;
    if (strcasecmp(m_learningScope, m_towerUid) == 0) return true;
    if (p.plugUid[0] != '\0' && strcasecmp(m_learningScope, p.plugUid) == 0) return true;
    if (p.mac[0] != '\0' && strcasecmp(m_learningScope, p.mac) == 0) return true;
    return false;
}

void SEMTowerMqttNode::publishHealthReport() {
    if (!m_mqttClient || !m_mqttConnected) return;

    TowerPassiveScanStats scanStats;
    m_tower.getPassiveScanStats(scanStats);

    uint32_t heapFree    = (uint32_t)ESP.getFreeHeap();
    uint32_t heapMinFree = (uint32_t)ESP.getMinFreeHeap();
    uint32_t heapTotal   = (uint32_t)heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint32_t heapLargest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    float    fragPct     = (heapFree > 0UL && heapLargest <= heapFree)
                               ? (100.0f * (1.0f - ((float)heapLargest / (float)heapFree)))
                               : 0.0f;
    uint32_t psramFree   = (uint32_t)ESP.getFreePsram();
    uint32_t psramTotal  = (uint32_t)ESP.getPsramSize();
    uint32_t stackMinFree= (uint32_t)(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t));

    time_t nowEp = time(nullptr);
    struct tm tInfo = {};
    bool ntpOk = (nowEp > 0 && localtime_r(&nowEp, &tInfo) != nullptr && (tInfo.tm_year + 1900) >= 2025);

    const esp_partition_t* runPart = esp_ota_get_running_partition();
    const char* partLabel = (runPart && runPart->label[0] != '\0') ? runPart->label : "app";
    bool secConfigured = hasSecondaryWifi();
    const char* activeSlot =
        (secConfigured && m_activeWifiSsid[0] != '\0' && strcmp(m_activeWifiSsid, m_wifiSsid2) == 0)
            ? "secondary"
            : "primary";
    int32_t wifiRssi = isWifiConnected() ? WiFi.RSSI() : -100;

    bool anyLearningForThisTower = false;
    if (m_learningProbesActive) {
        if (m_learningScope[0] == '\0' ||
            strcasecmp(m_learningScope, "all") == 0 ||
            strcasecmp(m_learningScope, m_towerUid) == 0) {
            anyLearningForThisTower = true;
        } else {
            for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES; i++) {
                if (m_plugCache[i].inUse && m_plugCache[i].currentlyAssigned && isPlugInLearningScope(m_plugCache[i])) {
                    anyLearningForThisTower = true;
                    break;
                }
            }
        }
    }

    size_t pos = 0;
    pos += (size_t)snprintf(
        s_healthJsonBuf + pos,
        sizeof(s_healthJsonBuf) - pos,
        "{\"uid\":\"%s\",\"name\":\"%s\",\"fw_version\":\"%s\",\"ota_partition\":\"%s\","
        "\"uptime_s\":%lu,\"ntp_synced\":%s,"
        "\"boot\":{\"boot_count\":%lu,\"crash_count\":%lu,\"last_reset\":\"%s\",\"last_crash\":\"%s\"},"
        "\"heap\":{\"free_b\":%lu,\"min_free_b\":%lu,\"total_b\":%lu,\"largest_block_b\":%lu,\"frag_pct\":%.1f,"
        "\"psram_free_b\":%lu,\"psram_total_b\":%lu,\"stack_min_free_b\":%lu},"
        "\"net\":{\"wifi_rssi\":%ld,\"wifi_ssid\":\"%s\",\"wifi_slot\":\"%s\","
        "\"broker\":\"%s:%u\",\"broker_slot\":\"%s\","
        "\"wifi_disconnects\":%lu,\"mqtt_disconnects\":%lu},"
        "\"gatt\":{\"sessions_total\":%lu,\"ok_total\":%lu,\"fail_total\":%lu,\"skipped_silent\":%lu},"
        "\"learning_active\":%s,\"plugs_l1\":[",
        m_towerUid,
        m_friendlyName,
        SEM_TOWER_MQTT_NODE_VERSION_STR,
        partLabel,
        (unsigned long)(millis() / 1000UL),
        ntpOk ? "true" : "false",
        (unsigned long)m_bootCount,
        (unsigned long)m_crashCount,
        m_lastResetReason,
        m_lastCrashReason,
        (unsigned long)heapFree,
        (unsigned long)heapMinFree,
        (unsigned long)heapTotal,
        (unsigned long)heapLargest,
        fragPct,
        (unsigned long)psramFree,
        (unsigned long)psramTotal,
        (unsigned long)stackMinFree,
        (long)wifiRssi,
        m_activeWifiSsid,
        activeSlot,
        m_brokerHost,
        (unsigned)m_brokerPort,
        getActiveBrokerSlotLabel(),
        (unsigned long)m_wifiDisconnectCount,
        (unsigned long)m_mqttDisconnectCount,
        (unsigned long)scanStats.gattSessionCount,
        (unsigned long)m_towerGattOkTotal,
        (unsigned long)m_towerGattFailTotal,
        (unsigned long)scanStats.skippedSilentTotal,
        anyLearningForThisTower ? "true" : "false");

    size_t l1Written = 0;
    for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES && (pos + 120 < sizeof(s_healthJsonBuf)); i++) {
        const PlugNodeCache& p = m_plugCache[i];
        if (!p.inUse || !p.currentlyAssigned) continue;
        uint32_t failSum = p.gattFailConnectCount + p.gattFailAuthCount + p.gattFailCmdCount;
        pos += (size_t)snprintf(
            s_healthJsonBuf + pos,
            sizeof(s_healthJsonBuf) - pos,
            "%s{\"uid\":\"%s\",\"ok\":%lu,\"fail\":%lu,\"consec_fail\":%u}",
            (l1Written > 0) ? "," : "",
            p.plugUid,
            (unsigned long)p.gattOkCount,
            (unsigned long)failSum,
            (unsigned)p.consecutiveFails);
        l1Written++;
    }

    if (anyLearningForThisTower && (pos + 40 < sizeof(s_healthJsonBuf))) {
        pos += (size_t)snprintf(s_healthJsonBuf + pos, sizeof(s_healthJsonBuf) - pos, "],\"plugs_l2\":[");
        size_t l2Written = 0;
        for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES && (pos + 210 < sizeof(s_healthJsonBuf)); i++) {
            const PlugNodeCache& p = m_plugCache[i];
            if (!p.inUse || !p.currentlyAssigned || !isPlugInLearningScope(p)) continue;
            uint32_t avgMs = (p.emaDurationMs > 0.5f) ? (uint32_t)(p.emaDurationMs + 0.5f) : (uint32_t)p.lastDurationMs;
            if (p.hasPlugDriftSample) {
                pos += (size_t)snprintf(
                    s_healthJsonBuf + pos,
                    sizeof(s_healthJsonBuf) - pos,
                    "%s{\"uid\":\"%s\",\"fail_conn\":%lu,\"fail_auth\":%lu,\"fail_cmd\":%lu,"
                    "\"last_ms\":%u,\"avg_ms\":%lu,\"max_ms\":%u,"
                    "\"grey_defers\":%lu,\"b2_catchups\":%lu,\"max_delta_wh\":%lu,\"drift_s\":%d}",
                    (l2Written > 0) ? "," : "",
                    p.plugUid,
                    (unsigned long)p.gattFailConnectCount,
                    (unsigned long)p.gattFailAuthCount,
                    (unsigned long)p.gattFailCmdCount,
                    (unsigned)p.lastDurationMs,
                    (unsigned long)avgMs,
                    (unsigned)p.maxDurationMs,
                    (unsigned long)p.greyZoneDeferCount,
                    (unsigned long)p.b2CatchupCount,
                    (unsigned long)p.maxSingleDeltaWh,
                    (int)p.lastPlugDriftSec);
            } else {
                pos += (size_t)snprintf(
                    s_healthJsonBuf + pos,
                    sizeof(s_healthJsonBuf) - pos,
                    "%s{\"uid\":\"%s\",\"fail_conn\":%lu,\"fail_auth\":%lu,\"fail_cmd\":%lu,"
                    "\"last_ms\":%u,\"avg_ms\":%lu,\"max_ms\":%u,"
                    "\"grey_defers\":%lu,\"b2_catchups\":%lu,\"max_delta_wh\":%lu,\"drift_s\":null}",
                    (l2Written > 0) ? "," : "",
                    p.plugUid,
                    (unsigned long)p.gattFailConnectCount,
                    (unsigned long)p.gattFailAuthCount,
                    (unsigned long)p.gattFailCmdCount,
                    (unsigned)p.lastDurationMs,
                    (unsigned long)avgMs,
                    (unsigned)p.maxDurationMs,
                    (unsigned long)p.greyZoneDeferCount,
                    (unsigned long)p.b2CatchupCount,
                    (unsigned long)p.maxSingleDeltaWh);
            }
            l2Written++;
        }
    }

    snprintf(s_healthJsonBuf + pos, sizeof(s_healthJsonBuf) - pos, "]}");
    esp_mqtt_client_publish(m_mqttClient, m_topicHealthPub, s_healthJsonBuf, 0, 0, 1);
}

void SEMTowerMqttNode::handleNetworkPolicyUpdate(const char* jsonStr) {
    if (!jsonStr || jsonStr[0] == '\0') return;

    char pri[64] = {0};
    char sec[64] = {0};
    bool hasPri = extractJsonString(jsonStr, "broker_primary_host", pri, sizeof(pri));
    bool hasSec = extractJsonString(jsonStr, "broker_secondary_host", sec, sizeof(sec));
    uint32_t pVal = 0;
    bool hasPort = extractJsonUint32(jsonStr, "broker_port", pVal);

    if (strcasecmp(pri, "127.0.0.1") == 0 || strcasecmp(pri, "localhost") == 0 || strcmp(pri, "::1") == 0) {
        pri[0] = '\0';
    }
    if (strcasecmp(sec, "127.0.0.1") == 0 || strcasecmp(sec, "localhost") == 0 || strcmp(sec, "::1") == 0) {
        sec[0] = '\0';
    }

    bool changed = false;
    if (hasPri && strcmp(m_brokerPrimaryHost, pri) != 0) {
        memset(m_brokerPrimaryHost, 0, sizeof(m_brokerPrimaryHost));
        strncpy(m_brokerPrimaryHost, pri, sizeof(m_brokerPrimaryHost) - 1);
        changed = true;
    }
    if (hasSec && strcmp(m_brokerSecondaryHost, sec) != 0) {
        memset(m_brokerSecondaryHost, 0, sizeof(m_brokerSecondaryHost));
        strncpy(m_brokerSecondaryHost, sec, sizeof(m_brokerSecondaryHost) - 1);
        changed = true;
    }

    uint16_t targetPort = m_brokerPort;
    if (hasPort && pVal >= 1UL && pVal <= 65535UL) {
        targetPort = (uint16_t)pVal;
    }

    if (changed) {
        saveNvsConfig();
        Serial.printf("  🌐 [POLICY NETWORK] Cibles Broker LAN enregistrées en NVS : Primaire=\"%s\" | Secours=\"%s\" | Port=%u\n",
                      m_brokerPrimaryHost[0] ? m_brokerPrimaryHost : "(aucun)",
                      m_brokerSecondaryHost[0] ? m_brokerSecondaryHost : "(aucun)",
                      (unsigned)targetPort);
        publishEffectiveConfigSnapshot();
    }

    // Si une IP Primaire est définie et que la Tour est actuellement connectée sur une autre interface (ex. Wi-Fi .58),
    // programmer une sonde TCP + bascule propre vers l'Ethernet Primaire (.38) dans tick() !
    if (m_brokerPrimaryHost[0] != '\0' &&
        (strcasecmp(m_brokerHost, m_brokerPrimaryHost) != 0 || m_brokerPort != targetPort)) {
        memset(m_pendingBrokerTargetHost, 0, sizeof(m_pendingBrokerTargetHost));
        strncpy(m_pendingBrokerTargetHost, m_brokerPrimaryHost, sizeof(m_pendingBrokerTargetHost) - 1);
        m_pendingBrokerTargetPort = targetPort;
        m_pendingBrokerSwitch     = true;
        m_pendingBrokerSwitchAtMs = millis() + 400UL;
        Serial.printf("  🔀 [POLICY NETWORK] Tour sur %s:%u != Primaire %s:%u -> sonde TCP & bascule programmées...\n",
                      m_brokerHost, (unsigned)m_brokerPort,
                      m_pendingBrokerTargetHost, (unsigned)m_pendingBrokerTargetPort);
    }
}

void SEMTowerMqttNode::handleObservabilityPolicyUpdate(const char* jsonStr) {
    if (!jsonStr || jsonStr[0] == '\0') return;
    bool active = false;
    extractJsonBool(jsonStr, "learning_active", active);
    char scope[32] = {0};
    if (!extractJsonString(jsonStr, "learning_scope", scope, sizeof(scope)) || scope[0] == '\0') {
        strncpy(scope, "all", sizeof(scope) - 1);
    }
    bool changed = (m_learningProbesActive != active) || (strcasecmp(m_learningScope, scope) != 0);
    m_learningProbesActive = active;
    memset(m_learningScope, 0, sizeof(m_learningScope));
    strncpy(m_learningScope, scope, sizeof(m_learningScope) - 1);
    if (changed) {
        publishHealthReport();
        m_lastHealthPubMs = millis();
    }
}

void SEMTowerMqttNode::handleDiagCommand(const char* jsonStr) {
    char action[24] = {0};
    if (jsonStr && jsonStr[0] != '\0') {
        if (!extractJsonString(jsonStr, "action", action, sizeof(action))) {
            strncpy(action, jsonStr, sizeof(action) - 1);
        }
    }
    if (strcasecmp(action, "reset_l2") == 0) {
        for (size_t i = 0; i < MAX_PLUG_CACHE_ENTRIES; i++) {
            PlugNodeCache& p = m_plugCache[i];
            p.gattOkCount          = 0;
            p.gattFailConnectCount = 0;
            p.gattFailAuthCount    = 0;
            p.gattFailCmdCount     = 0;
            p.greyZoneDeferCount   = 0;
            p.b2CatchupCount       = 0;
            p.emaDurationMs        = 0.0f;
            p.lastDurationMs       = 0;
            p.maxDurationMs        = 0;
            p.maxSingleDeltaWh     = 0;
            p.lastPlugDriftSec     = 0;
            p.hasPlugDriftSample   = false;
        }
        m_towerGattOkTotal   = 0;
        m_towerGattFailTotal = 0;
    } else if (strcasecmp(action, "clear_crashes") == 0) {
        m_crashCount = 0;
        memset(m_lastCrashReason, 0, sizeof(m_lastCrashReason));
        strncpy(m_lastCrashReason, "NONE", sizeof(m_lastCrashReason) - 1);
        if (strcmp(m_lastResetReason, "PANIC") == 0 ||
            strcmp(m_lastResetReason, "TASK_WDT") == 0 ||
            strcmp(m_lastResetReason, "INT_WDT") == 0 ||
            strcmp(m_lastResetReason, "WDT") == 0 ||
            strcmp(m_lastResetReason, "BROWNOUT") == 0) {
            strncpy(m_lastResetReason, "SW_ACK", sizeof(m_lastResetReason) - 1);
        }
        Preferences prefs;
        if (prefs.begin(NVS_TOWER_NS, false)) {
            prefs.putULong("crash_cnt", 0UL);
            prefs.putString("last_crsh", "NONE");
            prefs.end();
        }
    }
    publishHealthReport();
    m_lastHealthPubMs = millis();
}

void SEMTowerMqttNode::publishPlugHardwareReported(const PlugNodeCache& entry, const ManagedSanitizeReport& san) {
    if (!m_mqttClient || !m_mqttConnected || !san.settingsReadOk) return;

    char topic[96];
    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/hardware_config/current", entry.plugUid);
    snprintf(s_plugHwRepJsonBuf, sizeof(s_plugHwRepJsonBuf),
             "{\"plug_uid\":\"%s\",\"tower_uid\":\"%s\","
             "\"led_ring_enabled\":%s,\"overload_pmax_w\":%u,"
             "\"reduced_period_enabled\":%s,\"standard_eur_per_kwh\":%.2f,\"reduced_eur_per_kwh\":%.2f,"
             "\"schedulers_clean\":%s,\"schedulers_purged\":%u,"
             "\"random_clean\":%s,\"random_was_disabled\":%s,"
             "\"timer_clean\":%s,\"timer_was_stopped\":%s,"
             "\"pin_locked_32\":%s,\"pin_changed_this_cycle\":%s,"
             "\"settings_modified\":%s,\"sanitized_this_cycle\":%s}",
             entry.plugUid,
             m_towerUid,
             san.reportedLedEnabled ? "true" : "false",
             (unsigned)san.reportedMaxPowerW,
             san.reportedReducedMode ? "true" : "false",
             (double)san.reportedStdPriceCents / 100.0,
             (double)san.reportedRedPriceCents / 100.0,
             san.schedulersClean ? "true" : "false",
             (unsigned)san.schedulersPurged,
             san.randomClean ? "true" : "false",
             san.randomWasDisabled ? "true" : "false",
             san.timerClean ? "true" : "false",
             san.timerWasStopped ? "true" : "false",
             san.pinLocked32 ? "true" : "false",
             san.pinChangedThisCycle ? "true" : "false",
             san.settingsModified ? "true" : "false",
             san.executedThisCycle ? "true" : "false");
    esp_mqtt_client_publish(m_mqttClient, topic, s_plugHwRepJsonBuf, 0, 1, 1);
}

void SEMTowerMqttNode::publishPlugRelayFeedback(PlugNodeCache& entry, bool relayOn) {
    if (!m_mqttClient || !m_mqttConnected) return;

    entry.lastRelayOn = relayOn;
    if (!relayOn) {
        entry.lastPowerW   = 0.0f;
        entry.lastCurrentA = 0.0f;
    }

    char topic[96];
    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/relay", entry.plugUid);
    esp_mqtt_client_publish(m_mqttClient, topic, relayOn ? "ON" : "OFF", 0, 1, 1);

    // Mise à jour immédiate de la puissance à 0.00 W dans Domoticz si coupure du relais
    if (!relayOn) {
        snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/power_w", entry.plugUid);
        esp_mqtt_client_publish(m_mqttClient, topic, "0.00", 0, 0, 0);
    }

    if (entry.hasTelemetry) {
        char json[384];
        snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/telemetry", entry.plugUid);
        snprintf(json, sizeof(json),
                 "{\"plug_uid\":\"%s\",\"mac\":\"%s\",\"tower_uid\":\"%s\","
                 "\"relay_on\":%s,\"power_w\":%.2f,\"energy_wh\":%lu,\"energy_kwh\":%.3f,"
                 "\"voltage_v\":%u,\"current_a\":%.3f,\"freq_hz\":%u}",
                 entry.plugUid,
                 entry.mac,
                 m_towerUid,
                 entry.lastRelayOn ? "true" : "false",
                 entry.lastPowerW,
                 (unsigned long)entry.lastPerpetualWh,
                 (double)entry.lastPerpetualWh / 1000.0,
                 (unsigned)entry.lastVoltageV,
                 entry.lastCurrentA,
                 (unsigned)entry.lastFreqHz);
        esp_mqtt_client_publish(m_mqttClient, topic, json, 0, 1, 1);
    }
}

void SEMTowerMqttNode::publishPlugPollTelemetry(PlugNodeCache& entry, const TowerTickEvent& ev) {
    if (!m_mqttClient || !m_mqttConnected) return;

    const ManagedPollReport& r = ev.pollReport;
    if (!entry.discoveryPublished) {
        publishPlugAutoDiscovery(entry);
    }

    int slotIdx = m_tower.findManagedSlotByMac(entry.mac);
    ManagedSEM6000* mPlug = (slotIdx >= 0) ? m_tower.getManagedPlug((size_t)slotIdx) : nullptr;

    entry.hasTelemetry            = true;
    entry.consecutiveFails        = 0;
    entry.lastRelayOn             = r.relayOn;
    entry.lastPowerW              = r.powerWatts;
    entry.lastVoltageV            = r.voltageVolts;
    entry.lastCurrentA            = r.currentAmperes;
    entry.lastFreqHz              = r.frequencyHz;
    entry.lastPerpetualWh         = r.perpetualIndexWh;
    entry.mirror.perpetualWh      = r.perpetualIndexWh;
    entry.mirror.lastTotalKwh0400 = mPlug ? mPlug->getLastTotalKwh0400() : r.rawTotalKwh0400;
    entry.mirror.lastH23Wh        = mPlug ? mPlug->getLastH23Wh() : r.rawH23Wh;
    entry.mirror.lastCounterEpoch = mPlug ? mPlug->getLastCounterEpoch() : 0UL;

    char topic[96];
    char valBuf[32];

    // 1. Availability & État Relais (Retained)
    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/availability", entry.plugUid);
    esp_mqtt_client_publish(m_mqttClient, topic, "online", 0, 1, 1);

    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/relay", entry.plugUid);
    esp_mqtt_client_publish(m_mqttClient, topic, r.relayOn ? "ON" : "OFF", 0, 1, 1);

    // 2. Capteurs Domoticz v2026.3 : publiés en retain=0 (MQTTAutoDiscover.cpp:3652 ignore les updates retain=1 !)
    //    Publier power_w PUIS energy_kwh alimente immédiatement le compteur combiné General / kWh de Domoticz !
    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/power_w", entry.plugUid);
    snprintf(valBuf, sizeof(valBuf), "%.2f", r.powerWatts);
    esp_mqtt_client_publish(m_mqttClient, topic, valBuf, 0, 0, 0);

    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/energy_kwh", entry.plugUid);
    snprintf(valBuf, sizeof(valBuf), "%.3f", (double)r.perpetualIndexWh / 1000.0);
    esp_mqtt_client_publish(m_mqttClient, topic, valBuf, 0, 0, 0);

    // 3. Télémétrie JSON consolidée (Retained) pour la Console Web & l'agrégateur de Tension Secteur
    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/telemetry", entry.plugUid);
    snprintf(s_plugTelJsonBuf, sizeof(s_plugTelJsonBuf),
             "{\"plug_uid\":\"%s\",\"mac\":\"%s\",\"tower_uid\":\"%s\",\"hw\":\"%s\","
             "\"relay_on\":%s,\"power_w\":%.2f,\"energy_wh\":%lu,\"energy_kwh\":%.3f,"
             "\"voltage_v\":%u,\"current_a\":%.3f,\"freq_hz\":%u,"
             "\"max_power_w\":%u,\"load_pct\":%.1f,\"rssi_dbm\":%d,\"needs_decision\":%s}",
             entry.plugUid,
             entry.mac,
             m_towerUid,
             r.isHw3 ? "3.0" : "2.0",
             r.relayOn ? "true" : "false",
             r.powerWatts,
             (unsigned long)r.perpetualIndexWh,
             (double)r.perpetualIndexWh / 1000.0,
             (unsigned)r.voltageVolts,
             r.currentAmperes,
             (unsigned)r.frequencyHz,
             (unsigned)r.maxPowerWatts,
             r.loadPercent,
             (int)ev.advRssiDbm,
             r.needsUserDecision ? "true" : "false");
    esp_mqtt_client_publish(m_mqttClient, topic, s_plugTelJsonBuf, 0, 1, 1);

    // 4. Miroir Énergétique Inter-Tours (Retained) pour continuité sans saut lors d'un transfert de Tour
    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/energy_mirror", entry.plugUid);
    snprintf(s_plugMirrorJsonBuf, sizeof(s_plugMirrorJsonBuf),
             "{\"plug_uid\":\"%s\",\"mac\":\"%s\",\"perpetual_wh\":%lu,"
             "\"last_0400_wh\":%lu,\"last_h23_wh\":%u,\"last_epoch\":%lu,\"updated_by_tower\":\"%s\"}",
             entry.plugUid,
             entry.mac,
             (unsigned long)entry.mirror.perpetualWh,
             (unsigned long)entry.mirror.lastTotalKwh0400,
             (unsigned)entry.mirror.lastH23Wh,
             (unsigned long)entry.mirror.lastCounterEpoch,
             m_towerUid);
    esp_mqtt_client_publish(m_mqttClient, topic, s_plugMirrorJsonBuf, 0, 1, 1);

    // 5. Confirmation matérielle hardware_config/current (LED Ring, Pmax, Tarif, Hygiène Schedulers/Random/Timer)
    if (r.sanitize.executedThisCycle || r.sanitize.settingsReadOk) {
        publishPlugHardwareReported(entry, r.sanitize);
    }
}

void SEMTowerMqttNode::notifyTowerEvent(const TowerTickEvent& ev) {
    if (ev.type == TOWER_EVENT_UNASSIGNED_SEEN || ev.type == TOWER_EVENT_OP_MODE_CHANGED) {
        publishFullStateNow();
        return;
    }

    if (ev.type == TOWER_EVENT_RELAY_EXECUTED) {
        PlugNodeCache* entry = findPlugCacheByMac(ev.targetMac);
        if (!entry) {
            entry = ensurePlugCacheEntry(nullptr, ev.targetMac);
        }
        if (entry) {
            uint16_t durMs = (ev.sessionDurationMs > 65535UL) ? 65535U : (uint16_t)ev.sessionDurationMs;
            if (ev.relayCommandSuccess) {
                m_towerGattOkTotal++;
                entry->gattOkCount++;
                entry->lastDurationMs = durMs;
                entry->emaDurationMs  = (entry->emaDurationMs < 1.0f)
                                            ? (float)durMs
                                            : (0.85f * entry->emaDurationMs + 0.15f * (float)durMs);
                if (durMs > entry->maxDurationMs) entry->maxDurationMs = durMs;
                publishPlugRelayFeedback(*entry, ev.relayTargetState);
            } else {
                m_towerGattFailTotal++;
                entry->gattFailCmdCount++;
            }
        }
        return;
    }

    if (ev.type == TOWER_EVENT_POLL_SKIPPED_SILENT) {
        PlugNodeCache* entry = findPlugCacheByMac(ev.targetMac);
        if (entry && m_mqttClient && m_mqttConnected) {
            entry->consecutiveFails++;
            if (entry->consecutiveFails >= 2) {
                char topic[96];
                snprintf(topic, sizeof(topic), "sem6000/plugs/%s/availability", entry->plugUid);
                esp_mqtt_client_publish(m_mqttClient, topic, "offline", 0, 1, 1);
            }
        }
        return;
    }

    if (ev.type == TOWER_EVENT_POLL_COMPLETED) {
        PlugNodeCache* entry = findPlugCacheByMac(ev.targetMac);
        if (!entry) {
            entry = ensurePlugCacheEntry(nullptr, ev.targetMac);
            if (entry) {
                strncpy(entry->friendlyName, ev.targetLabel, sizeof(entry->friendlyName) - 1);
                entry->currentlyAssigned = true;
            }
        }
        if (!entry) return;

        if (ev.pollReport.pollSuccess) {
            if (ev.pollReport.indexMode == INDEX_WAIT_GREY_ZONE) {
                entry->greyZoneDeferCount++;
                if (ev.pollReport.gattSessionOpened) {
                    m_towerGattOkTotal++;
                }
            } else {
                m_towerGattOkTotal++;
                entry->gattOkCount++;
                uint16_t durMs = (ev.sessionDurationMs > 65535UL) ? 65535U : (uint16_t)ev.sessionDurationMs;
                entry->lastDurationMs = durMs;
                entry->emaDurationMs  = (entry->emaDurationMs < 1.0f)
                                            ? (float)durMs
                                            : (0.85f * entry->emaDurationMs + 0.15f * (float)durMs);
                if (durMs > entry->maxDurationMs) {
                    entry->maxDurationMs = durMs;
                }
                if (ev.pollReport.indexMode == INDEX_ABSENCE_RECOVERY) {
                    entry->b2CatchupCount++;
                }
                if (ev.pollReport.deltaWhThisCycle > 0 &&
                    (uint32_t)ev.pollReport.deltaWhThisCycle > entry->maxSingleDeltaWh) {
                    entry->maxSingleDeltaWh = (uint32_t)ev.pollReport.deltaWhThisCycle;
                }
                if (ev.pollReport.syncStatus == SYNC_PERFORMED_UNBLOCK) {
                    int32_t d = ev.pollReport.plugDriftAtUnblockSec;
                    if (d > 32767L) d = 32767L;
                    if (d < -32768L) d = -32768L;
                    entry->lastPlugDriftSec   = (int16_t)d;
                    entry->hasPlugDriftSample = true;
                }
                publishPlugPollTelemetry(*entry, ev);
            }
        } else {
            if (ev.pollReport.gattSessionOpened) {
                m_towerGattFailTotal++;
            }
            if (ev.pollReport.failStage == POLL_FAIL_BLE_CONNECT) {
                entry->gattFailConnectCount++;
            } else if (ev.pollReport.failStage == POLL_FAIL_PIN_AUTH) {
                entry->gattFailAuthCount++;
            } else if (ev.pollReport.failStage == POLL_FAIL_GATT_CMD) {
                entry->gattFailCmdCount++;
            }
            if (m_mqttClient && m_mqttConnected) {
                entry->consecutiveFails++;
                if (entry->consecutiveFails >= 2) {
                    char topic[96];
                    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/availability", entry->plugUid);
                    esp_mqtt_client_publish(m_mqttClient, topic, "offline", 0, 1, 1);
                }
            }
        }
    }
}

void SEMTowerMqttNode::handleAssignedPoolUpdate(const char* jsonStr) {
    struct DesiredPlugItem {
        char plugUid[28];
        char mac[18];
        char friendlyName[40];
    };
    static DesiredPlugItem desired[SEMControlTower::MAX_MANAGED_PLUGS];
    memset(desired, 0, sizeof(desired));
    size_t desiredCount = 0;

    if (jsonStr && jsonStr[0] != '\0') {
        const char* cursor = strstr(jsonStr, "\"plugs\"");
        cursor = cursor ? strchr(cursor, '[') : strchr(jsonStr, '[');
        const char* endArr = cursor ? strchr(cursor, ']') : nullptr;

        while (cursor && endArr && cursor < endArr && desiredCount < SEMControlTower::MAX_MANAGED_PLUGS) {
            const char* objStart = strchr(cursor, '{');
            if (!objStart || objStart >= endArr) break;
            const char* objEnd = strchr(objStart, '}');
            if (!objEnd || objEnd >= endArr) break;

            size_t len = (size_t)(objEnd - objStart + 1);
            char itemBuf[256] = {0};
            if (len >= sizeof(itemBuf)) len = sizeof(itemBuf) - 1;
            memcpy(itemBuf, objStart, len);
            itemBuf[len] = '\0';

            char rawMac[24] = {0};
            char normMac[18] = {0};
            char pUid[28] = {0};
            char fName[40] = {0};

            extractJsonString(itemBuf, "plug_uid", pUid, sizeof(pUid));
            if (extractJsonString(itemBuf, "mac", rawMac, sizeof(rawMac)) && normalizeMacLower(rawMac, normMac)) {
                if (pUid[0] == '\0') {
                    macToPlugUid(normMac, pUid);
                }
            } else if (pUid[0] != '\0') {
                plugUidToMac(pUid, normMac);
            }

            if (normMac[0] != '\0') {
                extractJsonString(itemBuf, "friendly_name", fName, sizeof(fName));
                DesiredPlugItem& d = desired[desiredCount++];
                strncpy(d.plugUid, pUid, sizeof(d.plugUid) - 1);
                strncpy(d.mac, normMac, sizeof(d.mac) - 1);
                strncpy(d.friendlyName, fName[0] ? fName : normMac, sizeof(d.friendlyName) - 1);
            }
            cursor = objEnd + 1;
        }
    }

    // Si la Tour était en Sommeil/Réserve et qu'on lui confie au moins une prise, réveil automatique immédiat !
    if (desiredCount > 0 && m_tower.getOperatingMode() == TOWER_MODE_SLEEP_RESERVE) {
        m_tower.setOperatingMode(TOWER_MODE_NOMINAL);
        saveNvsConfig();
        Serial.println("  ☀️ [POOL MQTT] Affectation reçue sur Tour en sommeil -> Réveil automatique en mode Nominal !");
    }

    // Extraction de la liste éventuelle release_pin_macs (exclusions volontaires devant revenir au PIN 0000)
    static char releaseMacs[SEMControlTower::MAX_MANAGED_PLUGS][18];
    memset(releaseMacs, 0, sizeof(releaseMacs));
    size_t releaseCount = 0;
    if (jsonStr && jsonStr[0] != '\0') {
        const char* relKey = strstr(jsonStr, "\"release_pin_macs\"");
        const char* relStart = relKey ? strchr(relKey, '[') : nullptr;
        const char* relEnd   = relStart ? strchr(relStart, ']') : nullptr;
        const char* rp = relStart;
        while (rp && relEnd && rp < relEnd && releaseCount < SEMControlTower::MAX_MANAGED_PLUGS) {
            const char* q1 = strchr(rp, '"');
            if (!q1 || q1 >= relEnd) break;
            const char* q2 = strchr(q1 + 1, '"');
            if (!q2 || q2 >= relEnd) break;
            size_t mLen = (size_t)(q2 - (q1 + 1));
            char rawM[24] = {0};
            if (mLen < sizeof(rawM)) {
                memcpy(rawM, q1 + 1, mLen);
                rawM[mLen] = '\0';
                if (normalizeMacLower(rawM, releaseMacs[releaseCount])) {
                    releaseCount++;
                }
            }
            rp = q2 + 1;
        }
    }

    // 1. Retirer du pool local toute prise qui n'est plus dans assigned_pool
    for (int i = (int)m_tower.getManagedCount() - 1; i >= 0; i--) {
        TowerManagedStatus st;
        if (!m_tower.getManagedSlotStatus((size_t)i, st)) continue;

        bool stillWanted = false;
        for (size_t d = 0; d < desiredCount; d++) {
            if (strcasecmp(st.mac, desired[d].mac) == 0) {
                stillWanted = true;
                break;
            }
        }
        if (!stillWanted) {
            bool shouldResetPin = false;
            for (size_t r = 0; r < releaseCount; r++) {
                if (strcasecmp(st.mac, releaseMacs[r]) == 0) {
                    shouldResetPin = true;
                    break;
                }
            }
            PlugNodeCache* c = findPlugCacheByMac(st.mac);
            if (c) c->currentlyAssigned = false;

            bool pinResetOk = false;
            m_tower.unenrollManagedPlugByMac(st.mac, shouldResetPin, &pinResetOk);

            if (shouldResetPin) {
                Serial.printf("  🔓 [POOL MQTT] Exclusion volontaire de \"%s\" (%s) -> Remise du PIN à 0000 : %s\n",
                              st.label, st.mac, pinResetOk ? "OK (prête app constructeur)" : "NON JOIGNABLE (utiliser bouton 10s si besoin)");
                if (c && m_mqttClient && m_mqttConnected) {
                    char topic[96];
                    char relJson[260];
                    snprintf(topic, sizeof(topic), "sem6000/plugs/%s/hardware_config/current", c->plugUid);
                    snprintf(relJson, sizeof(relJson),
                             "{\"plug_uid\":\"%s\",\"tower_uid\":\"%s\",\"pin_locked_32\":%s,"
                             "\"pin_release_attempted\":true,\"pin_released_to_default\":%s}",
                             c->plugUid, m_towerUid,
                             pinResetOk ? "false" : "true",
                             pinResetOk ? "true" : "false");
                    esp_mqtt_client_publish(m_mqttClient, topic, relJson, 0, 1, 1);
                }
            } else {
                Serial.printf("  📤 [POOL MQTT] Prise transférée hors de cette Tour (PIN 32 bits préservé) : \"%s\" (%s)\n",
                              st.label, st.mac);
            }
        }
    }

    // 2. Enrôler ou mettre à jour chaque prise présente dans assigned_pool
    for (size_t d = 0; d < desiredCount; d++) {
        PlugNodeCache* entry = ensurePlugCacheEntry(desired[d].plugUid, desired[d].mac);
        if (!entry) continue;

        bool wasAssigned = entry->currentlyAssigned;
        bool nameChanged = (strcmp(entry->friendlyName, desired[d].friendlyName) != 0);
        strncpy(entry->friendlyName, desired[d].friendlyName, sizeof(entry->friendlyName) - 1);
        entry->currentlyAssigned = true;

        int slotIdx = m_tower.enrollDynamicPlug(entry->friendlyName,
                                                entry->mac,
                                                entry->mirror.perpetualWh,
                                                &entry->mirror);
        if (slotIdx >= 0) {
            ManagedSEM6000* p = m_tower.getManagedPlug((size_t)slotIdx);
            if (p && entry->desiredHw.configured) {
                p->setDesiredHardwareConfig(entry->desiredHw);
            }
            if (!wasAssigned) {
                Serial.printf("  📥 [POOL MQTT] Prise enrôlée dans le pool local (#%d) : \"%s\" (%s) | Miroir=%lu Wh (epoch=%lu)\n",
                              slotIdx,
                              entry->friendlyName,
                              entry->mac,
                              (unsigned long)entry->mirror.perpetualWh,
                              (unsigned long)entry->mirror.lastCounterEpoch);
            }
            if (!entry->discoveryPublished || nameChanged || !wasAssigned) {
                publishPlugAutoDiscovery(*entry);
            }
        }
    }

    publishFullStateNow();
}

void SEMTowerMqttNode::handlePlugHardwareConfig(const char* plugUid, const char* jsonStr) {
    if (!plugUid || !jsonStr || jsonStr[0] == '\0') return;
    PlugNodeCache* entry = ensurePlugCacheEntry(plugUid, nullptr);
    if (!entry) return;

    ManagedHardwareDesired hw = entry->desiredHw;
    hw.configured = true;

    bool bVal = false;
    if (extractJsonBool(jsonStr, "led_ring_enabled", bVal)) {
        hw.ledRingEnabled = bVal;
    }
    uint32_t uVal = 0;
    if (extractJsonUint32(jsonStr, "overload_pmax_w", uVal) && uVal >= 100UL && uVal <= 3680UL) {
        hw.overloadPmaxW = (uint16_t)uVal;
    }
    if (extractJsonBool(jsonStr, "reduced_period_enabled", bVal)) {
        hw.reducedPeriodEnabled = bVal;
    }
    float fVal = 0.0f;
    if (extractJsonFloat(jsonStr, "standard_eur_per_kwh", fVal) && fVal >= 0.0f && fVal <= 2.55f) {
        int cents = (int)lroundf(fVal * 100.0f);
        if (cents < 0) cents = 0;
        if (cents > 255) cents = 255;
        hw.standardPriceCents = (uint8_t)cents;
    }
    if (extractJsonFloat(jsonStr, "reduced_eur_per_kwh", fVal) && fVal >= 0.0f && fVal <= 2.55f) {
        int cents = (int)lroundf(fVal * 100.0f);
        if (cents < 0) cents = 0;
        if (cents > 255) cents = 255;
        hw.reducedPriceCents = (uint8_t)cents;
    }
    char hhmm[8] = {0};
    uint16_t mins = 0;
    if (extractJsonString(jsonStr, "single_window_start", hhmm, sizeof(hhmm)) && parseHHMMToMinutes(hhmm, mins)) {
        hw.reducedStartMin = mins;
    }
    if (extractJsonString(jsonStr, "single_window_end", hhmm, sizeof(hhmm)) && parseHHMMToMinutes(hhmm, mins)) {
        hw.reducedEndMin = mins;
    }

    entry->desiredHw = hw;

    if (entry->currentlyAssigned && entry->mac[0] != '\0') {
        int slotIdx = m_tower.findManagedSlotByMac(entry->mac);
        if (slotIdx >= 0) {
            ManagedSEM6000* p = m_tower.getManagedPlug((size_t)slotIdx);
            if (p) {
                bool wasPending = p->isSanitizePending();
                p->setDesiredHardwareConfig(hw);
                if (!wasPending && p->isSanitizePending()) {
                    m_tower.requestImmediatePollSlot((size_t)slotIdx);
                    Serial.printf("  ⚙️ [HW CONFIG] Nouvelle consigne matérielle pour \"%s\" (LED=%s, Pmax=%uW, HC=%s, %uc/kWh) -> Sync GATT programmée !\n",
                                  entry->friendlyName,
                                  hw.ledRingEnabled ? "ON" : "OFF",
                                  (unsigned)hw.overloadPmaxW,
                                  hw.reducedPeriodEnabled ? "ON" : "OFF",
                                  (unsigned)hw.standardPriceCents);
                }
            }
        }
    }
}

void SEMTowerMqttNode::handlePlugEnergyMirror(const char* plugUid, const char* jsonStr) {
    if (!plugUid || !jsonStr || jsonStr[0] == '\0') return;
    uint32_t perpWh = 0;
    if (!extractJsonUint32(jsonStr, "perpetual_wh", perpWh)) return;

    uint32_t last0400  = 0;
    uint32_t lastH23   = 0;
    uint32_t lastEpoch = 0;
    extractJsonUint32(jsonStr, "last_0400_wh", last0400);
    extractJsonUint32(jsonStr, "last_h23_wh",  lastH23);
    extractJsonUint32(jsonStr, "last_epoch",   lastEpoch);

    char macBuf[24] = {0};
    extractJsonString(jsonStr, "mac", macBuf, sizeof(macBuf));

    PlugNodeCache* entry = ensurePlugCacheEntry(plugUid, macBuf[0] ? macBuf : nullptr);
    if (!entry) return;

    bool shouldAccept = false;
    if (lastEpoch > 0 && lastEpoch > entry->mirror.lastCounterEpoch) {
        shouldAccept = true;
    } else if (lastEpoch == entry->mirror.lastCounterEpoch && perpWh > entry->mirror.perpetualWh) {
        shouldAccept = true;
    } else if (entry->mirror.lastCounterEpoch == 0 && lastEpoch == 0 && perpWh > entry->mirror.perpetualWh) {
        shouldAccept = true;
    }

    if (shouldAccept) {
        entry->mirror.perpetualWh      = perpWh;
        entry->mirror.lastTotalKwh0400 = last0400;
        entry->mirror.lastH23Wh        = (uint16_t)(lastH23 <= 0xFFFFUL ? lastH23 : 0UL);
        entry->mirror.lastCounterEpoch = lastEpoch;
    }

    if (entry->currentlyAssigned && entry->mac[0] != '\0') {
        int slotIdx = m_tower.findManagedSlotByMac(entry->mac);
        if (slotIdx >= 0) {
            ManagedSEM6000* p = m_tower.getManagedPlug((size_t)slotIdx);
            if (p) {
                p->applyEnergyMirrorState(entry->mirror);
            }
        }
    }
}

void SEMTowerMqttNode::handlePlugSetIndexCommand(const char* plugUid, const char* jsonStr) {
    if (!plugUid || !jsonStr || jsonStr[0] == '\0') return;
    uint32_t targetWh = 0;
    if (!extractJsonUint32(jsonStr, "perpetual_wh", targetWh)) return;

    PlugNodeCache* entry = ensurePlugCacheEntry(plugUid, nullptr);
    if (!entry) return;

    time_t nowSys = time(nullptr);
    uint32_t validEp = (nowSys >= 1735689600L) ? (uint32_t)nowSys : 0UL;

    entry->mirror.perpetualWh = targetWh;
    if (validEp > entry->mirror.lastCounterEpoch) {
        entry->mirror.lastCounterEpoch = validEp;
    }
    entry->lastPerpetualWh = targetWh;

    if (entry->currentlyAssigned && entry->mac[0] != '\0') {
        int slotIdx = m_tower.findManagedSlotByMac(entry->mac);
        ManagedSEM6000* p = (slotIdx >= 0) ? m_tower.getManagedPlug((size_t)slotIdx) : nullptr;
        if (p) {
            p->forceSetPerpetualIndexWh(targetWh, validEp);
            entry->mirror.lastTotalKwh0400 = p->getLastTotalKwh0400();
            entry->mirror.lastH23Wh        = p->getLastH23Wh();
            entry->mirror.lastCounterEpoch = p->getLastCounterEpoch();
        }
        Serial.printf("  🎯 [INDEX RECALÉ] \"%s\" (%s) forcé à %lu Wh (%.3f kWh) en NVS + MQTT !\n",
                      entry->friendlyName, entry->mac, (unsigned long)targetWh, (double)targetWh / 1000.0);

        if (m_mqttClient && m_mqttConnected) {
            char topic[96];
            char valBuf[32];

            snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/energy_kwh", entry->plugUid);
            snprintf(valBuf, sizeof(valBuf), "%.3f", (double)targetWh / 1000.0);
            esp_mqtt_client_publish(m_mqttClient, topic, valBuf, 0, 0, 0);

            char mirrorJson[320];
            snprintf(topic, sizeof(topic), "sem6000/plugs/%s/energy_mirror", entry->plugUid);
            snprintf(mirrorJson, sizeof(mirrorJson),
                     "{\"plug_uid\":\"%s\",\"mac\":\"%s\",\"perpetual_wh\":%lu,"
                     "\"last_0400_wh\":%lu,\"last_h23_wh\":%u,\"last_epoch\":%lu,\"updated_by_tower\":\"%s\"}",
                     entry->plugUid,
                     entry->mac,
                     (unsigned long)entry->mirror.perpetualWh,
                     (unsigned long)entry->mirror.lastTotalKwh0400,
                     (unsigned)entry->mirror.lastH23Wh,
                     (unsigned long)entry->mirror.lastCounterEpoch,
                     m_towerUid);
            esp_mqtt_client_publish(m_mqttClient, topic, mirrorJson, 0, 1, 1);

            if (entry->hasTelemetry) {
                char telJson[384];
                snprintf(topic, sizeof(topic), "sem6000/plugs/%s/state/telemetry", entry->plugUid);
                snprintf(telJson, sizeof(telJson),
                         "{\"plug_uid\":\"%s\",\"mac\":\"%s\",\"tower_uid\":\"%s\","
                         "\"relay_on\":%s,\"power_w\":%.2f,\"energy_wh\":%lu,\"energy_kwh\":%.3f,"
                         "\"voltage_v\":%u,\"current_a\":%.3f,\"freq_hz\":%u}",
                         entry->plugUid,
                         entry->mac,
                         m_towerUid,
                         entry->lastRelayOn ? "true" : "false",
                         entry->lastPowerW,
                         (unsigned long)targetWh,
                         (double)targetWh / 1000.0,
                         (unsigned)entry->lastVoltageV,
                         entry->lastCurrentA,
                         (unsigned)entry->lastFreqHz);
                esp_mqtt_client_publish(m_mqttClient, topic, telJson, 0, 1, 1);
            }
            publishActivePoolSnapshot();
        }
    } else if (entry->mac[0] != '\0') {
        // Tour non porteuse : abaisser aussi tout éventuel ancien plafond résiduel en NVS locale
        if (ManagedSEM6000::rewriteSavedPerpetualWhInNvs(entry->mac, targetWh)) {
            Serial.printf("  🧹 [NVS PURGE INDEX] Ancien plafond NVS local aligné à %lu Wh pour %s\n",
                          (unsigned long)targetWh, entry->mac);
        }
    }
}

void SEMTowerMqttNode::handlePlugRelayCommand(const char* plugUid, const char* payload) {
    if (!plugUid || !payload || payload[0] == '\0') return;
    PlugNodeCache* entry = findPlugCacheByUid(plugUid);
    if (!entry || !entry->currentlyAssigned || entry->mac[0] == '\0') {
        return; // Cette prise n'est pas gérée par cette Tour : on ignore silencieusement
    }

    bool turnOn = (strcasecmp(payload, "ON") == 0 ||
                   strcmp(payload, "1") == 0 ||
                   strcasecmp(payload, "true") == 0);
    if (m_tower.queueRelayCommandByMac(entry->mac, turnOn)) {
        Serial.printf("  ⚡ [CMD RELAIS] \"%s\" (%s) -> %s mis en file Priorité 1 BLE !\n",
                      entry->friendlyName, entry->mac, turnOn ? "ON" : "OFF");
    }
}

void SEMTowerMqttNode::handleModeCommand(const char* modeStr) {
    if (!modeStr) return;

    if (strcasecmp(modeStr, "Nominal") == 0 || strcasecmp(modeStr, "Reveiller") == 0 || strcasecmp(modeStr, "Wake") == 0) {
        m_tower.setOperatingMode(TOWER_MODE_NOMINAL);
        saveNvsConfig();
        Serial.println("  [MQTT -> TOUR] État : EN SERVICE (mode Nominal, scan passif BLE actif)");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Pause_BLE_15m") == 0) {
        m_tower.setOperatingMode(TOWER_MODE_PAUSE_GATT_TTL, 15UL * 60UL * 1000UL);
        Serial.println("  [MQTT -> TOUR] Mode BLE : Pause_BLE_15m (sessions GATT suspendues 15 min, scan maintenu)");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Veille_Secours") == 0 || strcasecmp(modeStr, "Sommeil_Reserve") == 0) {
        if (m_tower.setOperatingMode(TOWER_MODE_SLEEP_RESERVE)) {
            saveNvsConfig();
            Serial.println("  [MQTT -> TOUR] État : EN SOMMEIL (réserve auto-réveillable, radio BLE coupée)");
        } else {
            Serial.println("  ⚠️ [MQTT -> TOUR] Mise en sommeil REFUSÉE : le pool local de prises gérées n'est pas vide !");
        }
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Scan_Passif") == 0) {
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) {
            m_tower.startPassiveScan();
        }
        Serial.println("  [MQTT -> TOUR] Rafraîchissement immédiat de l'inventaire Scan Passif demandé");
        publishFullStateNow();
    } else if (strcasecmp(modeStr, "Reboot") == 0) {
        Serial.println("  [MQTT -> TOUR] Redémarrage propre à distance demandé dans 800 ms...");
        esp_mqtt_client_publish(m_mqttClient, m_topicStatusLwt, "offline", 0, 1, 1);
        m_pendingReboot     = true;
        m_pendingRebootAtMs = millis() + 800UL;
    }
}

void SEMTowerMqttNode::handlePinCommand(const char* jsonStr) {
    if (!jsonStr || jsonStr[0] == '\0') return;
    char hexPin[20] = {0};
    if (!extractJsonString(jsonStr, "new_pin_hex", hexPin, sizeof(hexPin))) {
        return;
    }
    uint32_t newPin = 0;
    if (!parsePinHex32(hexPin, newPin)) {
        Serial.println("  ⚠️ [PIN MQTT] Format new_pin_hex invalide (8 caractères hex 0..F attendus).");
        return;
    }

    uint32_t curPin = m_tower.getParkPin32();
    uint32_t oldPin = (newPin != curPin) ? curPin : m_tower.getPreviousParkPin32();
    m_tower.setParkPin32(newPin, oldPin);
    saveNvsConfig();

    char tag[16] = {0};
    computePinFingerprintTag(newPin, tag);
    Serial.printf("  🔐 [PIN MQTT] Code PIN 32 bits du parc mis à jour en NVS (empreinte=%s) -> Rotation armée sur %u prise(s).\n",
                  tag, (unsigned)m_tower.getManagedCount());
    publishFullStateNow();
}

void SEMTowerMqttNode::publishOtaStatus(const char* state, int progressPct, const char* message) {
    if (!m_mqttClient || !m_mqttConnected || m_topicOtaStatusPub[0] == '\0') return;
    char safeMsg[160];
    size_t i = 0;
    if (message) {
        while (message[i] != '\0' && i + 1 < sizeof(safeMsg)) {
            char c = message[i];
            safeMsg[i] = (c == '"' || c == '\\' || c == '\n' || c == '\r') ? ' ' : c;
            i++;
        }
    }
    safeMsg[i] = '\0';

    char json[320];
    snprintf(json, sizeof(json),
             "{\"tower_uid\":\"%s\",\"state\":\"%s\",\"progress_pct\":%d,\"fw_version\":\"%s\",\"message\":\"%s\"}",
             m_towerUid,
             state ? state : "unknown",
             progressPct,
             SEM_TOWER_MQTT_NODE_VERSION_STR,
             safeMsg);
    esp_mqtt_client_publish(m_mqttClient, m_topicOtaStatusPub, json, 0, 1, 0);
}

void SEMTowerMqttNode::handleOtaCommand(const char* jsonStr) {
    if (!jsonStr || jsonStr[0] == '\0') return;
    char urlBuf[192] = {0};
    if (!extractJsonString(jsonStr, "url", urlBuf, sizeof(urlBuf)) || strncmp(urlBuf, "http://", 7) != 0) {
        publishOtaStatus("error", 0, "URL OTA invalide (http:// attendu).");
        return;
    }

    strncpy(m_otaUrl, urlBuf, sizeof(m_otaUrl) - 1);
    m_otaUrl[sizeof(m_otaUrl) - 1] = '\0';

    memset(m_otaExpectedMd5, 0, sizeof(m_otaExpectedMd5));
    extractJsonString(jsonStr, "md5", m_otaExpectedMd5, sizeof(m_otaExpectedMd5));
    m_otaExpectedSize = 0;
    extractJsonUint32(jsonStr, "size", m_otaExpectedSize);

    m_pendingOta = true;
    m_pendingOtaAtMs = millis() + 300UL;
    Serial.printf("  🚀 [OTA MQTT] Mise à jour sans fil programmée : %s (taille=%lu o)\n",
                  m_otaUrl, (unsigned long)m_otaExpectedSize);
    publishOtaStatus("queued", 0, "Commande OTA reçue, préparation de la partition Flash...");
}

void SEMTowerMqttNode::executeHttpOtaUpdate() {
    if (m_otaUrl[0] == '\0') return;

    Serial.printf("  🚀 [OTA HTTP] Démarrage téléchargement firmware depuis %s\n", m_otaUrl);
    m_tower.stopPassiveScan();
    publishOtaStatus("starting", 0, "Scan BLE suspendu, connexion HTTP au serveur OTA...");

    esp_http_client_config_t httpCfg = {};
    httpCfg.url         = m_otaUrl;
    httpCfg.timeout_ms  = 15000;
    httpCfg.buffer_size = (int)sizeof(s_otaChunk);

    esp_http_client_handle_t client = esp_http_client_init(&httpCfg);
    if (!client) {
        publishOtaStatus("error", 0, "Impossible d'initialiser esp_http_client.");
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) m_tower.startPassiveScan();
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        char errBuf[96];
        snprintf(errBuf, sizeof(errBuf), "Connexion HTTP impossible (%s).", esp_err_to_name(err));
        Serial.printf("  ❌ [OTA HTTP] %s\n", errBuf);
        esp_http_client_cleanup(client);
        publishOtaStatus("error", 0, errBuf);
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) m_tower.startPassiveScan();
        return;
    }

    int64_t contentLen = esp_http_client_fetch_headers(client);
    int statusCode     = esp_http_client_get_status_code(client);
    if (statusCode != 200 || contentLen < 200000 || contentLen > 3145728 ||
        (m_otaExpectedSize > 0 && (uint32_t)contentLen != m_otaExpectedSize)) {
        char errBuf[120];
        snprintf(errBuf, sizeof(errBuf),
                 "Réponse HTTP invalide (code=%d, taille=%lld o).",
                 statusCode, (long long)contentLen);
        Serial.printf("  ❌ [OTA HTTP] %s\n", errBuf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        publishOtaStatus("error", 0, errBuf);
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) m_tower.startPassiveScan();
        return;
    }

    size_t totalBytes = (size_t)contentLen;
    if (!Update.begin(totalBytes, U_FLASH)) {
        char errBuf[120];
        snprintf(errBuf, sizeof(errBuf), "Update.begin refusé (%s).", Update.errorString());
        Serial.printf("  ❌ [OTA HTTP] %s\n", errBuf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        publishOtaStatus("error", 0, errBuf);
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) m_tower.startPassiveScan();
        return;
    }

    if (strlen(m_otaExpectedMd5) == 32) {
        Update.setMD5(m_otaExpectedMd5);
    }

    publishOtaStatus("downloading", 0, "Téléchargement et écriture en partition Flash OTA...");

    size_t writtenTotal  = 0;
    int    lastNotifPct  = 0;
    int    zeroRetries   = 0;
    bool   transferOk    = true;
    char   failReason[120] = {0};

    while (writtenTotal < totalBytes) {
        int r = esp_http_client_read(client, reinterpret_cast<char*>(s_otaChunk), (int)sizeof(s_otaChunk));
        if (r < 0) {
            snprintf(failReason, sizeof(failReason), "Erreur lecture HTTP à %u/%u octets.",
                     (unsigned)writtenTotal, (unsigned)totalBytes);
            transferOk = false;
            break;
        }
        if (r == 0) {
            if (++zeroRetries > 20 || esp_http_client_is_complete_data_received(client)) {
                snprintf(failReason, sizeof(failReason), "Flux HTTP interrompu prématurément (%u/%u o).",
                         (unsigned)writtenTotal, (unsigned)totalBytes);
                transferOk = false;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }
        zeroRetries = 0;

        if (writtenTotal == 0 && s_otaChunk[0] != 0xE9) {
            snprintf(failReason, sizeof(failReason), "Image invalide (magic byte 0x%02X != 0xE9).", (unsigned)s_otaChunk[0]);
            transferOk = false;
            break;
        }

        size_t w = Update.write(s_otaChunk, (size_t)r);
        if (w != (size_t)r) {
            snprintf(failReason, sizeof(failReason), "Erreur écriture Flash (%s).", Update.errorString());
            transferOk = false;
            break;
        }
        writtenTotal += w;

        int pct = (int)((writtenTotal * 100ULL) / totalBytes);
        if ((pct >= lastNotifPct + 20 && pct < 100) || (pct >= 95 && lastNotifPct < 95)) {
            lastNotifPct = pct;
            char progMsg[96];
            snprintf(progMsg, sizeof(progMsg), "Écriture partition OTA : %u / %u Ko",
                     (unsigned)(writtenTotal / 1024U), (unsigned)(totalBytes / 1024U));
            publishOtaStatus("downloading", pct, progMsg);
        }
        if ((writtenTotal & 0x7FFFU) < (size_t)r) {
            vTaskDelay(1);
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!transferOk) {
        Update.abort();
        int pct = totalBytes > 0 ? (int)((writtenTotal * 100ULL) / totalBytes) : 0;
        Serial.printf("  ❌ [OTA HTTP] %s\n", failReason);
        publishOtaStatus("error", pct, failReason);
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) m_tower.startPassiveScan();
        return;
    }

    if (!Update.end(false)) {
        char errBuf[120];
        snprintf(errBuf, sizeof(errBuf), "Validation MD5/OTA échouée (%s).", Update.errorString());
        Update.abort();
        Serial.printf("  ❌ [OTA HTTP] %s\n", errBuf);
        publishOtaStatus("error", 99, errBuf);
        if (m_tower.getOperatingMode() != TOWER_MODE_SLEEP_RESERVE) m_tower.startPassiveScan();
        return;
    }

    Serial.printf("  ✅ [OTA HTTP] Firmware flashé (%u octets) et vérifié ! Redémarrage dans 700 ms...\n",
                  (unsigned)writtenTotal);
    publishOtaStatus("rebooting", 100, "Image et MD5 vérifiés ! Redémarrage sur la nouvelle partition...");
    esp_mqtt_client_publish(m_mqttClient, m_topicStatusLwt, "offline", 0, 1, 1);
    m_pendingReboot     = true;
    m_pendingRebootAtMs = millis() + 700UL;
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

bool SEMTowerMqttNode::extractJsonBool(const char* json, const char* key, bool& outVal) {
    if (!json || !key) return false;
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return false;
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (strncmp(p, "true", 4) == 0) {
        outVal = true;
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        outVal = false;
        return true;
    }
    return false;
}

bool SEMTowerMqttNode::extractJsonFloat(const char* json, const char* key, float& outVal) {
    if (!json || !key) return false;
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return false;
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if ((*p < '0' || *p > '9') && *p != '-' && *p != '.') return false;
    outVal = strtof(p, nullptr);
    return true;
}

bool SEMTowerMqttNode::parseHHMMToMinutes(const char* hhmm, uint16_t& outMin) {
    if (!hhmm || strlen(hhmm) < 4) return false;
    const char* colon = strchr(hhmm, ':');
    if (!colon) return false;
    int h = atoi(hhmm);
    int m = atoi(colon + 1);
    if (h < 0 || h > 23 || m < 0 || m > 59) return false;
    outMin = (uint16_t)(h * 60 + m);
    return true;
}

void SEMTowerMqttNode::handleJsonConfigUpdate(const char* jsonStr, bool allowWifiSecrets, bool ignoreOperatingMode) {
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
        if (ignoreOperatingMode) {
            Serial.printf("  ℹ️ [CONFIG MQTT] Message Retained sur /config : operating_mode=\"%s\" ignoré (priorité à l'état NVS).\n",
                          modeBuf);
        } else {
            handleModeCommand(modeBuf);
        }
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
            m_wifiSsid2[sizeof(m_wifiSsid2) - 1] = '\0';
            if (m_wifiSsid2[0] == '\0') {
                memset(m_wifiPass2, 0, sizeof(m_wifiPass2));
                m_preferSecondaryWifi = false;
            } else if (extractJsonString(jsonStr, "wifi2_pass", p2, sizeof(p2))) {
                strncpy(m_wifiPass2, p2, sizeof(p2) - 1);
                m_wifiPass2[sizeof(m_wifiPass2) - 1] = '\0';
            }
            changed = true;
            Serial.printf("  [CONFIG WIFI] Profil Wi-Fi Secondaire mis à jour en NVS (SSID=\"%s\")\n",
                          m_wifiSsid2[0] ? m_wifiSsid2 : "(désactivé)");
        }
        char prefBuf[16] = {0};
        if (extractJsonString(jsonStr, "wifi_prefer", prefBuf, sizeof(prefBuf)) && prefBuf[0] != '\0') {
            if (strcasecmp(prefBuf, "secondary") == 0) {
                if (hasSecondaryWifi()) {
                    m_preferSecondaryWifi = true;
                    changed = true;
                    Serial.printf("  [CONFIG WIFI] Préférence NVS : Wi-Fi Secondaire (\"%s\")\n", m_wifiSsid2);
                } else {
                    Serial.println("  ⚠️ [CONFIG WIFI] Préférence Secondaire ignorée : aucun SSID secondaire configuré.");
                }
            } else if (strcasecmp(prefBuf, "primary") == 0) {
                m_preferSecondaryWifi = false;
                changed = true;
                Serial.printf("  [CONFIG WIFI] Préférence NVS : Wi-Fi Primaire (\"%s\")\n", m_wifiSsid1);
            }
        }
        bool reconnNow = false;
        if (extractJsonBool(jsonStr, "reconnect_now", reconnNow) && reconnNow) {
            m_pendingWifiReconnect = true;
            m_pendingWifiReconnectAtMs = millis() + 350UL;
            Serial.println("  📶 [CONFIG WIFI] Reconnexion Wi-Fi immédiate programmée dans 350 ms.");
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
        return;
    }
    if (strcmp(msg.topic, m_topicCmdPollSecSub) == 0) {
        handlePollSecCommand(msg.payload);
        return;
    }
    if (strcmp(msg.topic, m_topicConfigSub) == 0) {
        handleJsonConfigUpdate(msg.payload, true, msg.retained);
        return;
    }
    if (strcmp(msg.topic, m_topicCmdWifiSub) == 0) {
        handleJsonConfigUpdate(msg.payload, true, false);
        return;
    }
    if (strcmp(msg.topic, m_topicCmdPinSub) == 0) {
        handlePinCommand(msg.payload);
        return;
    }
    if (strcmp(msg.topic, m_topicCmdOtaSub) == 0) {
        if (!msg.retained) {
            handleOtaCommand(msg.payload);
        }
        return;
    }
    if (strcmp(msg.topic, m_topicCmdDiagSub) == 0) {
        if (!msg.retained) {
            handleDiagCommand(msg.payload);
        }
        return;
    }
    if (strcmp(msg.topic, "sem6000/policies/observability") == 0) {
        handleObservabilityPolicyUpdate(msg.payload);
        return;
    }
    if (strcmp(msg.topic, "sem6000/policies/network") == 0) {
        handleNetworkPolicyUpdate(msg.payload);
        return;
    }
    if (strcmp(msg.topic, m_topicAssignedPoolSub) == 0) {
        handleAssignedPoolUpdate(msg.payload);
        return;
    }

    // Routage des topics prises : sem6000/plugs/<plug_uid>/<suffix>
    if (strncmp(msg.topic, "sem6000/plugs/", 14) == 0) {
        const char* uidStart = msg.topic + 14;
        const char* slash    = strchr(uidStart, '/');
        if (!slash) return;

        size_t uidLen = (size_t)(slash - uidStart);
        if (uidLen == 0 || uidLen >= 28) return;

        char plugUid[28] = {0};
        memcpy(plugUid, uidStart, uidLen);
        plugUid[uidLen] = '\0';
        const char* suffix = slash + 1;

        if (strcmp(suffix, "hardware_config") == 0) {
            handlePlugHardwareConfig(plugUid, msg.payload);
        } else if (strcmp(suffix, "energy_mirror") == 0) {
            handlePlugEnergyMirror(plugUid, msg.payload);
        } else if (strcmp(suffix, "cmd/relay") == 0) {
            handlePlugRelayCommand(plugUid, msg.payload);
        } else if (strcmp(suffix, "cmd/set_index_wh") == 0) {
            if (!msg.retained) {
                handlePlugSetIndexCommand(plugUid, msg.payload);
            }
        }
    }
}

void SEMTowerMqttNode::tick() {
    uint32_t nowMs = millis();

    if (m_pendingReboot && (int32_t)(nowMs - m_pendingRebootAtMs) >= 0) {
        ESP.restart();
    }

    if (m_pendingOta && (int32_t)(nowMs - m_pendingOtaAtMs) >= 0) {
        m_pendingOta = false;
        executeHttpOtaUpdate();
    }

    if (m_pendingWifiReconnect && (int32_t)(nowMs - m_pendingWifiReconnectAtMs) >= 0) {
        m_pendingWifiReconnect = false;
        Serial.printf("  📶 [WIFI MQTT] Bascule Wi-Fi demandée (préférence : %s)...\n",
                      (m_preferSecondaryWifi && hasSecondaryWifi()) ? "Secondaire" : "Primaire");
        WiFi.disconnect(false);
        if (connectWifiResilient()) {
            m_lastWifiCheckMs = millis();
            if (m_mqttClient) {
                esp_mqtt_client_reconnect(m_mqttClient);
            }
        }
    }

    if (m_pendingBrokerSwitch && (int32_t)(nowMs - m_pendingBrokerSwitchAtMs) >= 0) {
        m_pendingBrokerSwitch = false;
        if (isWifiConnected() && m_pendingBrokerTargetHost[0] != '\0') {
            if (probeBrokerTcpReachable(m_pendingBrokerTargetHost, m_pendingBrokerTargetPort, 800UL)) {
                switchActiveBrokerCleanly(m_pendingBrokerTargetHost, m_pendingBrokerTargetPort, false);
                return;
            } else {
                Serial.printf("  ⚠️ [POLICY NETWORK] Cible primaire %s:%u non joignable en TCP -> maintien sur %s:%u (nouvel essai dans 5 min).\n",
                              m_pendingBrokerTargetHost, (unsigned)m_pendingBrokerTargetPort,
                              m_brokerHost, (unsigned)m_brokerPort);
                m_lastBrokerFailbackCheckMs = millis();
            }
        }
    }

    // 1. Surveillance périodique de la liaison Wi-Fi (bascule Primaire <-> Secondaire en cas de perte)
    if ((nowMs - m_lastWifiCheckMs) >= WIFI_RECHECK_PERIOD_MS) {
        m_lastWifiCheckMs = nowMs;
        if (!isWifiConnected()) {
            if (m_wifiWasConnected) {
                m_wifiDisconnectCount++;
                m_wifiWasConnected = false;
            }
            Serial.println("  ⚠️ Liaison Wi-Fi perdue -> tentative de reconnexion résiliente (Primaire / Secondaire)...");
            connectWifiResilient();
        } else {
            m_wifiWasConnected = true;
        }
    }

    // 1-bis. Failover & Failback automatiques multi-interfaces du Broker MQTT (BKL-009 : Ethernet Primaire <-> Wi-Fi Secours)
    if (m_mqttConnected) {
        m_mqttDisconnectedSinceMs = nowMs;
        m_brokerFailoverAttempts  = 0;

        // Failback périodique (5 min) : si la Tour tourne sur Secours/mDNS (.58), vérifier si Primaire (.38) est revenu
        if (isWifiConnected() &&
            m_brokerPrimaryHost[0] != '\0' &&
            strcasecmp(m_brokerHost, m_brokerPrimaryHost) != 0 &&
            (nowMs - m_lastBrokerFailbackCheckMs) >= BROKER_FAILBACK_CHECK_MS) {
            m_lastBrokerFailbackCheckMs = nowMs;
            if (probeBrokerTcpReachable(m_brokerPrimaryHost, m_brokerPort, 750UL)) {
                Serial.printf("  🔄 [MQTT FAILBACK] Interface Primaire %s:%u de nouveau joignable -> retour sur Ethernet !\n",
                              m_brokerPrimaryHost, (unsigned)m_brokerPort);
                switchActiveBrokerCleanly(m_brokerPrimaryHost, m_brokerPort, false);
                return;
            }
        }
    } else if (isWifiConnected() && (nowMs - m_mqttDisconnectedSinceMs) >= BROKER_FAILOVER_TIMEOUT_MS) {
        m_mqttDisconnectedSinceMs = nowMs;
        m_brokerFailoverAttempts++;

        const char* alt1 = nullptr;
        const char* alt2 = nullptr;
        if (m_brokerPrimaryHost[0] != '\0' && strcasecmp(m_brokerHost, m_brokerPrimaryHost) != 0) {
            alt1 = m_brokerPrimaryHost;
            if (m_brokerSecondaryHost[0] != '\0' && strcasecmp(m_brokerSecondaryHost, m_brokerPrimaryHost) != 0) {
                alt2 = m_brokerSecondaryHost;
            }
        } else if (m_brokerSecondaryHost[0] != '\0' && strcasecmp(m_brokerHost, m_brokerSecondaryHost) != 0) {
            alt1 = m_brokerSecondaryHost;
            if (m_brokerPrimaryHost[0] != '\0') {
                alt2 = m_brokerPrimaryHost;
            }
        }

        if (alt1 && probeBrokerTcpReachable(alt1, m_brokerPort, 800UL)) {
            Serial.printf("  ⚠️ [MQTT FAILOVER] Broker %s muet depuis 25s -> bascule automatique sur %s:%u !\n",
                          m_brokerHost, alt1, (unsigned)m_brokerPort);
            switchActiveBrokerCleanly(alt1, m_brokerPort, false);
            return;
        } else if (alt2 && probeBrokerTcpReachable(alt2, m_brokerPort, 800UL)) {
            Serial.printf("  ⚠️ [MQTT FAILOVER] Bascule sur %s:%u !\n", alt2, (unsigned)m_brokerPort);
            switchActiveBrokerCleanly(alt2, m_brokerPort, false);
            return;
        } else if (m_brokerFailoverAttempts >= 2) {
            char mdnsIp[64] = {0};
            uint16_t mdnsPort = m_brokerPort;
            if (discoverMqttBrokerMdns(mdnsIp, sizeof(mdnsIp), mdnsPort) &&
                (strcasecmp(mdnsIp, m_brokerHost) != 0 || mdnsPort != m_brokerPort)) {
                switchActiveBrokerCleanly(mdnsIp, mdnsPort, true);
                return;
            }
        }
    }

    // 2. À chaque connexion/reconnexion au broker MQTT : publier Auto-Discovery + snapshot initial
    if (m_mqttConnected && m_onConnectBootstrapPending) {
        m_onConnectBootstrapPending = false;
        esp_ota_mark_app_valid_cancel_rollback();
        Serial.printf("  ✅ [MQTT] Connecté au broker %s:%u ! Publication Auto-Discovery Domoticz pour \"%s\" (%s)...\n",
                      m_brokerHost, (unsigned)m_brokerPort, m_friendlyName, m_towerUid);
        publishAutoDiscoveryConfigs();
        publishFullStateNow();
    }

    // 3. Dépilement non-bloquant des messages MQTT entrants (tampon statique Core 1 pour préserver la pile loopTask)
    static RxMqttMessage s_rxScratch;
    while (dequeueIncomingMessage(s_rxScratch)) {
        processIncomingMessage(s_rxScratch);
    }

    // 4. Publication périodique de télémétrie (20 s) & rapport de santé boîte noire (60 s)
    if (m_mqttConnected && (nowMs - m_lastTelemetryPubMs) >= TELEMETRY_PUBLISH_PERIOD_MS) {
        m_lastTelemetryPubMs = nowMs;
        publishTelemetryAndScanState();
    }
    if (m_mqttConnected && (nowMs - m_lastHealthPubMs) >= HEALTH_PUBLISH_PERIOD_MS) {
        m_lastHealthPubMs = nowMs;
        publishHealthReport();
    }
}
