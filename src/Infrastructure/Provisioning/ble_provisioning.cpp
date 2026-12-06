#include "Infrastructure/Provisioning/ble_provisioning.h"
#include "Infrastructure/Config/nvs_config.h"
#include "Infrastructure/Config/config.h"
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <cstring>
#include <sstream>

#define SERVICE_UUID          "12345678-1234-1234-1234-123456789abc"
#define CHAR_BROKER_UUID      "aaaaaaaa-bbbb-cccc-dddd-000000000004"
#define CHAR_PORT_UUID        "aaaaaaaa-bbbb-cccc-dddd-000000000005"
#define CHAR_MQTTUSER_UUID    "aaaaaaaa-bbbb-cccc-dddd-000000000006"
#define CHAR_MQTTPASS_UUID    "aaaaaaaa-bbbb-cccc-dddd-000000000007"
#define CHAR_DEVID_UUID       "aaaaaaaa-bbbb-cccc-dddd-000000000008"
#define CHAR_OTAKEY_UUID      "aaaaaaaa-bbbb-cccc-dddd-000000000011"
#define CHAR_WIFISSID_UUID    "aaaaaaaa-bbbb-cccc-dddd-000000000012"
#define CHAR_WIFIPASS_UUID    "aaaaaaaa-bbbb-cccc-dddd-000000000013"
#define CHAR_FRAME_JSON_UUID  "aaaaaaaa-bbbb-cccc-dddd-000000000014"
#define CHAR_DEVKEY_UUID      "aaaaaaaa-bbbb-cccc-dddd-000000000015"
#define CHAR_BINDTOKEN_UUID   "aaaaaaaa-bbbb-cccc-dddd-000000000016"
#define CHAR_SAVE_UUID        "aaaaaaaa-bbbb-cccc-dddd-000000000099"

static volatile bool _configSaved = false;
static volatile bool _pendingBleVerify = false;
static volatile bool _bleStopping = false;
static volatile uint8_t _bleWifiDiscReason = 0;
static volatile uint8_t _bleWifiAuthFailures = 0;
static std::string _rxFrameBuffer;
static unsigned long _lastRxChunkMs = 0;

static uint8_t computeAdvStateByte() {
    const bool wifiConn = (WiFi.status() == WL_CONNECTED);
    if (!hasValidWifiCredentials()) return 0x00; // unconfigured
    if (!hasValidBrokerCredentials()) return wifiConn ? 0x04 : 0x01; // incomplete
    if (wifiConn) return 0x04; // wifi_connected
    if (config.last_wifi_error.length() > 0) return 0x03; // connection_failed
    return 0x02; // configured_disconnected
}

static const char* computeRelayCredentialMode(bool wifiConn) {
    if (wifiConn && !isAccountBound()) {
        return "adopt_only";
    }
    return "wifi";
}

static uint8_t computeAdvProvFlags() {
    const bool wifiConn = (WiFi.status() == WL_CONNECTED);
    const uint8_t credBits = (wifiConn && !isAccountBound()) ? 0x02U : 0x00U; // 2=adopt_only, 0=wifi
    uint8_t flags = credBits;
    flags |= 0x10U; // bit 4: supports_wifi
    if (isAccountBound()) {
        flags |= 0x20U; // bit 5: account_bound
    }
    const uint8_t chBits = static_cast<uint8_t>(((RELAY_CHANNEL_COUNT > 0 ? (RELAY_CHANNEL_COUNT - 1) : 0) & 0x03) << 6);
    flags |= chBits;
    return flags;
}

static void buildBleStateJson(String& out) {
    const bool wifiConn = (WiFi.status() == WL_CONNECTED);
    const bool hasWifi = hasValidWifiCredentials();
    const bool hasBroker = hasValidBrokerCredentials();
    const char* cfgState = resolveDeviceConfigState(wifiConn, false);
    const char* credMode = computeRelayCredentialMode(wifiConn);
    const bool adoptReady = (std::strcmp(credMode, "adopt_only") == 0);

    StaticJsonDocument<768> idDoc;
    idDoc["device_family"]          = "relay_wifi";
    idDoc["device_code"]            = 1;
    idDoc["device_type"]            = "Relay-Wifi";
    idDoc["model"]                  = RELAY_MODEL_NAME;
    idDoc["channel_count"]          = RELAY_CHANNEL_COUNT;
    idDoc["device_id"]              = config.device_id;
    idDoc["chip_id"]                = config.device_id;
    idDoc["device_key"]             = isAccountBound() ? "" : config.device_key;
    idDoc["mac"]                    = WiFi.macAddress();
    idDoc["version"]                = FIRMWARE_VERSION;
    idDoc["config_state"]           = cfgState;
    idDoc["credential_mode"]        = credMode;
    idDoc["requires_wifi"]          = !adoptReady;
    idDoc["requires_apn"]           = false;
    idDoc["supports_wifi"]          = true;
    idDoc["supports_apn"]           = false;
    idDoc["apn_auto_detected"]      = false;
    idDoc["cellular_connected"]     = false;
    idDoc["adopt_ready"]            = adoptReady;
    idDoc["status"]                 = hasWifi ? "configured" : "ready_to_claim";
    idDoc["provisioning_mode"]      = true;
    idDoc["factory_mode"]           = !hasWifi;
    idDoc["has_wifi_credentials"]   = hasWifi;
    idDoc["has_broker_credentials"] = hasBroker;
    idDoc["account_bound"]          = isAccountBound();
    idDoc["wifi_connected"]         = wifiConn;
    idDoc["configured_ssid"]        = config.wifi_ssid;
    idDoc["wifi_ssid"]              = config.wifi_ssid;
    idDoc["server"]                 = config.mqtt_broker;
    idDoc["port"]                   = config.mqtt_port;
    idDoc["last_wifi_error"]        = config.last_wifi_error;
    JsonArray methods = idDoc.createNestedArray("methods");
    methods.add("ble");
    methods.add("softap");
    methods.add("smartconfig");
    methods.add("lan");

    out = "";
    serializeJson(idDoc, out);
}

static bool isCompleteJsonObject(const std::string& s) {
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos || s[first] != '{') return false;
    int depth = 0;
    bool inStr = false;
    bool esc = false;
    for (size_t i = first; i < s.size(); ++i) {
        char ch = s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (ch == '\\') esc = true;
            else if (ch == '"') inStr = false;
        } else {
            if (ch == '"') inStr = true;
            else if (ch == '{') ++depth;
            else if (ch == '}') {
                --depth;
                if (depth == 0) return true;
            }
        }
    }
    return false;
}

static bool _accountBoundRebindRejected = false;

static bool isConflictingBoundCredential(const String& incomingBroker, const String& incomingUser) {
    if (!isAccountBound()) {
        return false;
    }
    if (incomingBroker.length() > 0 && !incomingBroker.equalsIgnoreCase(config.mqtt_broker)) {
        return true;
    }
    if (incomingUser.length() > 0 && incomingUser != config.mqtt_user) {
        return true;
    }
    return false;
}

static void executePhysicalFactoryResetAndReboot(uint8_t buttonPin) {
    Serial.println("[RESET] Pulsación física continua de 10s confirmada -> borrando NVS y restaurando estado de fábrica...");
    resetConfig();
    saveRelayMaskNvs(0x00U);
    digitalWrite(RelayPin1, LOW);
#if RELAY_CHANNEL_COUNT >= 2
    digitalWrite(RelayPin2, LOW);
#endif
#if RELAY_CHANNEL_COUNT >= 3
    digitalWrite(RelayPin3, LOW);
#endif
#if RELAY_CHANNEL_COUNT >= 4
    digitalWrite(RelayPin4, LOW);
#endif

    pinMode(wifiLed, OUTPUT);
    for (int i = 0; i < 8; ++i) {
        digitalWrite(wifiLed, (i % 2 == 0) ? HIGH : LOW);
        delay(80);
    }

    // BUTTON_PIN1 es GPIO 0 (strapping pin de arranque en ESP32): esperar liberación antes de reiniciar
    // para garantizar arranque normal SPI_FAST_FLASH_BOOT en vez de modo ROM UART Download.
    while (digitalRead(buttonPin) == LOW) {
        digitalWrite(wifiLed, (millis() / 100UL) % 2 == 0 ? HIGH : LOW);
        delay(25);
    }
    delay(120);

    WiFi.mode(WIFI_STA);
    WiFi.disconnect(true, true);
    delay(100);
    ESP.restart();
}

static bool parseJsonCredentials(const std::string& raw) {
    size_t first = raw.find_first_not_of(" \t\r\n");
    if (first == std::string::npos || raw[first] != '{') return false;

    StaticJsonDocument<1024> doc;
    DeserializationError error = deserializeJson(doc, raw.substr(first));
    if (error) {
        Serial.printf("[BLE] Error parseando trama JSON: %s\n", error.c_str());
        return false;
    }

    String candidateBroker = "";
    if (doc.containsKey("mqtt_broker")) candidateBroker = doc["mqtt_broker"].as<String>();
    else if (doc.containsKey("broker")) candidateBroker = doc["broker"].as<String>();
    else if (doc.containsKey("server")) candidateBroker = doc["server"].as<String>();
    candidateBroker.trim();

    String candidateUser = "";
    if (doc.containsKey("account")) candidateUser = doc["account"].as<String>();
    else if (doc.containsKey("user")) candidateUser = doc["user"].as<String>();
    else if (doc.containsKey("user_id")) candidateUser = doc["user_id"].as<String>();
    else if (doc.containsKey("account_id")) candidateUser = doc["account_id"].as<String>();
    else if (doc.containsKey("email")) candidateUser = doc["email"].as<String>();
    else if (doc.containsKey("mqtt_user")) candidateUser = doc["mqtt_user"].as<String>();
    else if (doc.containsKey("api_key")) candidateUser = doc["api_key"].as<String>();
    candidateUser.trim();

    String candidateDeviceKey = "";
    if (doc.containsKey("device_key")) candidateDeviceKey = doc["device_key"].as<String>();
    else if (doc.containsKey("devicekey")) candidateDeviceKey = doc["devicekey"].as<String>();
    else if (doc.containsKey("apikey")) candidateDeviceKey = doc["apikey"].as<String>();
    candidateDeviceKey.trim();

    String candidateBindToken = "";
    if (doc.containsKey("bind_token")) candidateBindToken = doc["bind_token"].as<String>();
    else if (doc.containsKey("token")) candidateBindToken = doc["token"].as<String>();
    else if (doc.containsKey("claim_token")) candidateBindToken = doc["claim_token"].as<String>();
    else if (doc.containsKey("account_token")) candidateBindToken = doc["account_token"].as<String>();
    candidateBindToken.trim();

    const bool ownerAuthorized = !isAccountBound() ||
                                 verifyOwnerRebindProof(candidateDeviceKey.c_str(), candidateBindToken.c_str());

    if (!ownerAuthorized && isConflictingBoundCredential(candidateBroker, candidateUser)) {
        _accountBoundRebindRejected = true;
        Serial.println("[BLE] Rechazado intento de revincular broker/API key sin prueba criptográfica de propietario (pulse 5 veces rápido o mantenga 10s para restablecer de fábrica).");
        return false;
    }

    String incomingSsid = "";
    if (doc.containsKey("wifi_ssid")) incomingSsid = doc["wifi_ssid"].as<String>();
    else if (doc.containsKey("ssid")) incomingSsid = doc["ssid"].as<String>();
    incomingSsid.trim();
    if (incomingSsid.length() > 0) {
        config.wifi_ssid = incomingSsid;
        if (doc.containsKey("wifi_pass")) config.wifi_pass = doc["wifi_pass"].as<String>();
        else if (doc.containsKey("pass")) config.wifi_pass = doc["pass"].as<String>();
        else if (doc.containsKey("password")) config.wifi_pass = doc["password"].as<String>();
    }

    if (ownerAuthorized) {
        if (doc.containsKey("mqtt_broker")) config.mqtt_broker = doc["mqtt_broker"].as<String>();
        else if (doc.containsKey("broker")) config.mqtt_broker = doc["broker"].as<String>();
        else if (doc.containsKey("server")) config.mqtt_broker = doc["server"].as<String>();

        if (doc.containsKey("mqtt_port")) config.mqtt_port = doc["mqtt_port"].as<int>();
        else if (doc.containsKey("port")) config.mqtt_port = doc["port"].as<int>();

        if (doc.containsKey("account")) config.mqtt_user = doc["account"].as<String>();
        else if (doc.containsKey("user")) config.mqtt_user = doc["user"].as<String>();
        else if (doc.containsKey("user_id")) config.mqtt_user = doc["user_id"].as<String>();
        else if (doc.containsKey("account_id")) config.mqtt_user = doc["account_id"].as<String>();
        else if (doc.containsKey("email")) config.mqtt_user = doc["email"].as<String>();
        else if (doc.containsKey("mqtt_user")) config.mqtt_user = doc["mqtt_user"].as<String>();
        else if (doc.containsKey("api_key")) config.mqtt_user = doc["api_key"].as<String>();

        if (doc.containsKey("mqtt_pass")) config.mqtt_pass = doc["mqtt_pass"].as<String>();
        else if (doc.containsKey("pass_mqtt")) config.mqtt_pass = doc["pass_mqtt"].as<String>();

        if (doc.containsKey("device_id")) config.device_id = doc["device_id"].as<String>();
        else if (doc.containsKey("id")) config.device_id = doc["id"].as<String>();
        else if (doc.containsKey("deviceid")) config.device_id = doc["deviceid"].as<String>();

        if (candidateDeviceKey.length() > 0) config.device_key = candidateDeviceKey;
        if (candidateBindToken.length() > 0) config.bind_token = candidateBindToken;

        if (doc.containsKey("ota_hmac_key")) config.ota_hmac_key = doc["ota_hmac_key"].as<String>();
        else if (doc.containsKey("ota_key")) config.ota_hmac_key = doc["ota_key"].as<String>();
    }

    if (doc.containsKey("startup")) {
        String st = doc["startup"].as<String>();
        st.toLowerCase();
        config.startup_mode = (st == "on") ? 1 : (st == "stay" ? 2 : 0);
    }
    if (doc.containsKey("pulse")) {
        String p = doc["pulse"].as<String>();
        p.toLowerCase();
        config.pulse_enabled = (p == "on" || p == "1" || p == "true");
    }
    if (doc.containsKey("pulseWidth")) {
        uint32_t pw = doc["pulseWidth"].as<uint32_t>();
        if (pw >= 500 && pw <= 36000000 && (pw % 500) == 0) {
            config.pulse_width_ms = pw;
        }
    }
    if (doc.containsKey("sledOnline")) {
        String sl = doc["sledOnline"].as<String>();
        sl.toLowerCase();
        config.sled_online = (sl != "off" && sl != "0" && sl != "false");
    }

    Serial.printf("[BLE] Trama JSON procesada (SSID: %s)\n", config.wifi_ssid.c_str());
    return true;
}

static bool parseKeyValueFrame(const std::string& raw) {
    auto trim = [](const std::string& s) -> std::string {
        size_t start = s.find_first_not_of(" \t\r\n\"'");
        if (start == std::string::npos) return "";
        size_t end = s.find_last_not_of(" \t\r\n\"'");
        return s.substr(start, end - start + 1);
    };

    bool matched = false;
    std::string cur = raw;
    for (char& c : cur) {
        if (c == '&' || c == '\n' || c == '\r') c = ';';
    }

    std::string candidateDevKey;
    std::string candidateBindTok;
    {
        std::stringstream preScan(cur);
        std::string preTok;
        while (std::getline(preScan, preTok, ';')) {
            size_t sep = preTok.find('=');
            if (sep == std::string::npos) sep = preTok.find(':');
            if (sep == std::string::npos) continue;
            std::string pk = trim(preTok.substr(0, sep));
            std::string pv = trim(preTok.substr(sep + 1));
            for (char& ch : pk) ch = tolower((unsigned char)ch);
            if (pk == "device_key" || pk == "devicekey" || pk == "apikey") candidateDevKey = pv;
            else if (pk == "bind_token" || pk == "token" || pk == "claim_token" || pk == "account_token") candidateBindTok = pv;
        }
    }
    const bool ownerAuthorized = !isAccountBound() ||
                                 verifyOwnerRebindProof(candidateDevKey.c_str(), candidateBindTok.c_str());

    std::stringstream ss(cur);
    std::string token;
    while (std::getline(ss, token, ';')) {
        if (token.empty()) continue;
        size_t sep = token.find('=');
        if (sep == std::string::npos) sep = token.find(':');
        if (sep == std::string::npos) continue;

        std::string k = trim(token.substr(0, sep));
        std::string v = trim(token.substr(sep + 1));
        for (char& ch : k) ch = tolower((unsigned char)ch);

        if (k == "wifi_ssid" || k == "ssid") { config.wifi_ssid = v.c_str(); matched = true; }
        else if (k == "wifi_pass" || k == "pass" || k == "password") { config.wifi_pass = v.c_str(); matched = true; }
        else if (!ownerAuthorized) {
            if ((k == "mqtt_broker" || k == "broker" || k == "server") && !v.empty() && !String(v.c_str()).equalsIgnoreCase(config.mqtt_broker)) {
                _accountBoundRebindRejected = true;
                return false;
            }
            if ((k == "account" || k == "user" || k == "user_id" || k == "account_id" || k == "email" || k == "mqtt_user" || k == "api_key") &&
                !v.empty() && String(v.c_str()) != config.mqtt_user) {
                _accountBoundRebindRejected = true;
                return false;
            }
        }
        else {
            if (k == "mqtt_broker" || k == "broker" || k == "server") { config.mqtt_broker = v.c_str(); matched = true; }
            else if (k == "mqtt_port" || k == "port") { config.mqtt_port = atoi(v.c_str()); matched = true; }
            else if (k == "account" || k == "user" || k == "user_id" || k == "account_id" || k == "email" || k == "mqtt_user" || k == "api_key") { config.mqtt_user = v.c_str(); matched = true; }
            else if (k == "mqtt_pass" || k == "pass_mqtt") { config.mqtt_pass = v.c_str(); matched = true; }
            else if (k == "device_id" || k == "id" || k == "deviceid") { config.device_id = v.c_str(); matched = true; }
            else if ((k == "device_key" || k == "devicekey" || k == "apikey") && !v.empty()) { config.device_key = v.c_str(); matched = true; }
            else if ((k == "bind_token" || k == "token" || k == "claim_token" || k == "account_token") && !v.empty()) { config.bind_token = v.c_str(); matched = true; }
            else if (k == "ota_hmac_key" || k == "ota_key") { config.ota_hmac_key = v.c_str(); matched = true; }
        }
    }

    if (matched) {
        Serial.printf("[BLE] Trama Clave=Valor procesada (SSID: %s)\n", config.wifi_ssid.c_str());
    }
    return matched;
}

static bool parseFrame(const std::string& raw) {
    if (raw.empty()) return false;
    if (parseJsonCredentials(raw)) return true;
    if (parseKeyValueFrame(raw)) return true;
    return false;
}

class ServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer* pServer) override {
        (void)pServer;
        Serial.println("[BLE] App móvil conectada al dispositivo.");
    }
    void onDisconnect(NimBLEServer* pServer) override {
        (void)pServer;
        if (_bleStopping) {
            return;
        }
        Serial.println("[BLE] App móvil desconectada — reanudando publicidad BLE.");
        NimBLEDevice::startAdvertising();
    }
};

class StringWriteCallback : public NimBLECharacteristicCallbacks {
public:
    String* _target;
    bool _isSecret;
    bool _allowWhenBound;
    StringWriteCallback(String* target, bool isSecret, bool allowWhenBound = false)
        : _target(target), _isSecret(isSecret), _allowWhenBound(allowWhenBound) {}
    void onRead(NimBLECharacteristic* c) override {
        c->setValue(_isSecret ? "" : _target->c_str());
    }
    void onWrite(NimBLECharacteristic* c) override {
        std::string val = c->getValue();
        if (isAccountBound() && !_allowWhenBound) {
            if (!val.empty() && ((_target == &config.mqtt_broker && !String(val.c_str()).equalsIgnoreCase(config.mqtt_broker)) ||
                                 (_target == &config.mqtt_user && String(val.c_str()) != config.mqtt_user))) {
                _accountBoundRebindRejected = true;
            }
            c->setValue("");
            return;
        }
        *_target = val.c_str();
        if (!_isSecret) {
            c->setValue(val);
            Serial.printf("[BLE] %s = %s\n", c->getUUID().toString().c_str(), _target->c_str());
        } else {
            c->setValue("");
            Serial.printf("[BLE] %s actualizado ([REDACTED])\n", c->getUUID().toString().c_str());
        }
    }
};

class PortWriteCallback : public NimBLECharacteristicCallbacks {
public:
    int* _target;
    explicit PortWriteCallback(int* target) : _target(target) {}
    void onRead(NimBLECharacteristic* c) override {
        c->setValue(String(*_target).c_str());
    }
    void onWrite(NimBLECharacteristic* c) override {
        if (isAccountBound()) {
            c->setValue(String(*_target).c_str());
            return;
        }
        std::string val = c->getValue();
        if (val.size() == 2 && (!isdigit((unsigned char)val[0]) || !isdigit((unsigned char)val[1]))) {
            uint16_t p = (uint8_t)val[0] | ((uint8_t)val[1] << 8);
            *_target = p;
        } else if (!val.empty()) {
            *_target = atoi(val.c_str());
        }
        c->setValue(String(*_target).c_str());
        Serial.printf("[BLE] Puerto MQTT/Servidor = %d\n", *_target);
    }
};

class DevIdCallback : public NimBLECharacteristicCallbacks {
public:
    void onRead(NimBLECharacteristic* c) override {
        c->setValue(config.device_id.c_str());
    }
    void onWrite(NimBLECharacteristic* c) override {
        if (isAccountBound()) {
            c->setValue(config.device_id.c_str());
            return;
        }
        std::string val = c->getValue();
        if (!val.empty()) {
            config.device_id = val.c_str();
            c->setValue(config.device_id.c_str());
        }
    }
};

class DevKeyCallback : public NimBLECharacteristicCallbacks {
public:
    void onRead(NimBLECharacteristic* c) override {
        c->setValue(isAccountBound() ? "" : config.device_key.c_str());
    }
};

class BindTokenCallback : public NimBLECharacteristicCallbacks {
public:
    void onRead(NimBLECharacteristic* c) override {
        c->setValue(isAccountBound() ? "" : config.bind_token.c_str());
    }
    void onWrite(NimBLECharacteristic* c) override {
        if (isAccountBound()) {
            c->setValue("");
            return;
        }
        std::string val = c->getValue();
        config.bind_token = val.c_str();
        c->setValue(val);
    }
};

class SaveCallback : public NimBLECharacteristicCallbacks {
public:
    void onRead(NimBLECharacteristic* c) override {
        c->setValue(_configSaved ? "OK" : "READY");
    }
    void onWrite(NimBLECharacteristic* c) override {
        std::string val = c->getValue();
        if (!val.empty() && val != "1" && val != "SAVE") {
            _accountBoundRebindRejected = false;
            parseFrame(val);
        }
        if (_accountBoundRebindRejected) {
            _accountBoundRebindRejected = false;
            c->setValue("ERROR:ACCOUNT_BOUND");
            c->notify();
            return;
        }
        if (config.wifi_ssid.length() == 0 || config.wifi_ssid.length() > 32) {
            c->setValue("ERROR:INVALID_SSID");
            c->notify();
            return;
        }
        Serial.println("[BLE] Solicitud de guardado recibida -> probando conexión Wi-Fi...");
        c->setValue("{\"ack\":\"received\",\"stage\":\"connecting_wifi\"}");
        c->notify();
        _pendingBleVerify = true;
    }
};

class FrameCallback : public NimBLECharacteristicCallbacks {
public:
    void onRead(NimBLECharacteristic* c) override {
        String json;
        buildBleStateJson(json);
        c->setValue(json.c_str());
        Serial.printf("[BLE] Estado e identidad entregados (%u bytes): %s\n", json.length(), json.c_str());
    }

    void onWrite(NimBLECharacteristic* c) override {
        std::string val = c->getValue();
        if (val.empty()) return;

        unsigned long now = millis();
        if (!_rxFrameBuffer.empty() && (now - _lastRxChunkMs > 4000 || _rxFrameBuffer.size() + val.size() > 2048)) {
            _rxFrameBuffer.clear();
        }
        _lastRxChunkMs = now;

        size_t firstNonWs = val.find_first_not_of(" \t\r\n");
        bool startsJson = (firstNonWs != std::string::npos && val[firstNonWs] == '{');

        if (_rxFrameBuffer.empty() && startsJson && !isCompleteJsonObject(val)) {
            _rxFrameBuffer = val;
            Serial.printf("[BLE] Fragmento JSON inicial recibido (%u bytes), esperando continuación...\n", (unsigned)val.size());
            return;
        }

        if (!_rxFrameBuffer.empty()) {
            _rxFrameBuffer += val;
            if (!isCompleteJsonObject(_rxFrameBuffer)) {
                Serial.printf("[BLE] Fragmento JSON acumulado (%u bytes totales)...\n", (unsigned)_rxFrameBuffer.size());
                return;
            }
            val = _rxFrameBuffer;
            _rxFrameBuffer.clear();
        }

        _accountBoundRebindRejected = false;
        if (parseFrame(val)) {
            if (config.wifi_ssid.length() == 0 || config.wifi_ssid.length() > 32) {
                c->setValue("{\"ack\":\"error\",\"status\":\"ERROR:INVALID_SSID\",\"reason\":\"invalid_ssid\"}");
                c->notify();
                return;
            }
            Serial.printf("[BLE] Credenciales recibidas para '%s'. Verificando Wi-Fi en vivo...\n", config.wifi_ssid.c_str());
            c->setValue("{\"ack\":\"received\",\"stage\":\"connecting_wifi\"}");
            c->notify();
            _pendingBleVerify = true;
        } else if (_accountBoundRebindRejected) {
            _accountBoundRebindRejected = false;
            c->setValue("{\"ack\":\"error\",\"status\":\"ERROR:ACCOUNT_BOUND\",\"reason\":\"account_bound_hold_10s_reset\"}");
            c->notify();
        } else {
            Serial.println("[BLE] Error: Trama de aprovisionamiento inválida.");
            c->setValue("{\"ack\":\"error\",\"status\":\"ERROR:INVALID_FRAME\",\"reason\":\"invalid_frame\"}");
            c->notify();
        }
    }
};

void initBLEProvisioning() {
}

static void broadcastSmartConfigIdentityAck(const String& deviceId) {
    WiFiUDP udp;
    if (!udp.begin(0)) return;

    IPAddress localIp = WiFi.localIP();
    IPAddress mask = WiFi.subnetMask();
    IPAddress subnetBroadcast(
        localIp[0] | (~mask[0]),
        localIp[1] | (~mask[1]),
        localIp[2] | (~mask[2]),
        localIp[3] | (~mask[3])
    );
    IPAddress globalBroadcast(255, 255, 255, 255);

    StaticJsonDocument<384> doc;
    doc["ack"]              = "smartconfig_connected";
    doc["device_family"]    = "relay_wifi";
    doc["device_code"]      = 1;
    doc["device_id"]        = deviceId;
    doc["chip_id"]          = deviceId;
    doc["device_type"]      = "Relay-Wifi";
    doc["model"]            = RELAY_MODEL_NAME;
    doc["channel_count"]    = RELAY_CHANNEL_COUNT;
    doc["credential_mode"]  = computeRelayCredentialMode(true);
    doc["adopt_ready"]      = !isAccountBound();
    doc["ip"]               = localIp.toString();
    doc["port"]             = 8081;
    doc["config_state"]     = resolveDeviceConfigState(true, false);

    char payload[384] = {0};
    size_t len = serializeJson(doc, payload, sizeof(payload));

    for (int i = 0; i < 6; ++i) {
        udp.beginPacket(subnetBroadcast, 18266);
        udp.write(reinterpret_cast<const uint8_t*>(payload), len);
        udp.endPacket();

        udp.beginPacket(globalBroadcast, 18266);
        udp.write(reinterpret_cast<const uint8_t*>(payload), len);
        udp.endPacket();
        delay(180);
    }
    udp.stop();
}

QuickPairingResult runQuickPairing(unsigned long timeoutMs,
                                   relay::domain::IIndicator* indicator,
                                   relay::domain::IButtonHandler* button,
                                   OfflinePairingTickCallback offlineTickCb) {
    loadConfig();
    const AppConfig previousConfig = config;
    const bool hadPriorWifi = hasValidWifiCredentials();

    Serial.println("\n[PAIRING] =========================================================");
    Serial.println("[PAIRING] Iniciando QUICK PAIRING (BLE GATT + SmartConfig ESP-Touch)");
    Serial.printf("[PAIRING] Estado actual NVS: %s (SSID previo: %s)\n",
                  resolveDeviceConfigState(WiFi.status() == WL_CONNECTED, false),
                  hadPriorWifi ? config.wifi_ssid.c_str() : "(ninguno)");
    Serial.println("[PAIRING] - Pulsación corta:      Conmutar relé localmente (Offline-First, BLE sigue activo)");
    Serial.println("[PAIRING] - Pulsación larga (5s): Cambiar a SoftAP VESIS-<ChipID>");
    Serial.println("[PAIRING] =========================================================");

    _configSaved = false;
    _pendingBleVerify = false;
    _accountBoundRebindRejected = false;
    _bleStopping = false;
    _bleWifiDiscReason = 0;
    _bleWifiAuthFailures = 0;
    _rxFrameBuffer.clear();

    if (indicator) {
        indicator->show(relay::domain::IndicatorStatus::QuickPairing);
    }

    if (config.device_id.length() == 0 || config.device_key.length() == 0) {
        initConfig();
    }

    wifi_event_id_t evId = WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            uint8_t r = info.wifi_sta_disconnected.reason;
            _bleWifiDiscReason = r;
            if (r == 2 || r == 15 || r == 202 || r == 203 || r == 204) {
                _bleWifiAuthFailures++;
            }
        }
    });

    // 1. Activar SmartConfig (ESP-Touch / AirKiss) sólo cuando el equipo NO está vinculado a una cuenta
    WiFi.mode(WIFI_STA);
    if (!isAccountBound()) {
        WiFi.beginSmartConfig();
    }

    // 2. Activar servidor BLE GATT 'RELAY-<DeviceID>'
    String advName = "RELAY-" + config.device_id;
    NimBLEDevice::init(advName.c_str());
    NimBLEDevice::setMTU(512);

    NimBLEServer* server = NimBLEDevice::createServer();
    server->advertiseOnDisconnect(false);
    server->setCallbacks(new ServerCallbacks());

    NimBLEService* dis = server->createService(NimBLEUUID((uint16_t)0x180A));
    if (dis) {
        NimBLECharacteristic* mChar = dis->createCharacteristic(
            NimBLEUUID((uint16_t)0x2A24), NIMBLE_PROPERTY::READ);
        mChar->setValue("Relay-Wifi ESP32");

        NimBLECharacteristic* sChar = dis->createCharacteristic(
            NimBLEUUID((uint16_t)0x2A25), NIMBLE_PROPERTY::READ);
        sChar->setValue(config.device_id.c_str());

        NimBLECharacteristic* fwChar = dis->createCharacteristic(
            NimBLEUUID((uint16_t)0x2A26), NIMBLE_PROPERTY::READ);
        fwChar->setValue(FIRMWARE_VERSION);

        NimBLECharacteristic* hwChar = dis->createCharacteristic(
            NimBLEUUID((uint16_t)0x2A27), NIMBLE_PROPERTY::READ);
        hwChar->setValue("ESP32");

        NimBLECharacteristic* mfChar = dis->createCharacteristic(
            NimBLEUUID((uint16_t)0x2A29), NIMBLE_PROPERTY::READ);
        mfChar->setValue("VESIS");

        dis->start();
    }

    NimBLEService* service = server->createService(SERVICE_UUID);

    auto mkChar = [&](const char* uuid, String* field, bool isSecret, bool allowWhenBound = false) {
        uint32_t props = isSecret ? NIMBLE_PROPERTY::WRITE : (NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ);
        NimBLECharacteristic* ch = service->createCharacteristic(uuid, props);
        ch->setCallbacks(new StringWriteCallback(field, isSecret, allowWhenBound));
        if (!isSecret) {
            ch->setValue(field->c_str());
        }
        return ch;
    };

    mkChar(CHAR_WIFISSID_UUID,  &config.wifi_ssid,   false, true);
    mkChar(CHAR_WIFIPASS_UUID,  &config.wifi_pass,   true,  true);
    mkChar(CHAR_BROKER_UUID,    &config.mqtt_broker, false, false);
    mkChar(CHAR_MQTTUSER_UUID,  &config.mqtt_user,   true,  false);
    mkChar(CHAR_MQTTPASS_UUID,  &config.mqtt_pass,   true,  false);
    mkChar(CHAR_OTAKEY_UUID,    &config.ota_hmac_key, true, false);

    NimBLECharacteristic* devIdChar = service->createCharacteristic(
        CHAR_DEVID_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ);
    devIdChar->setCallbacks(new DevIdCallback());
    devIdChar->setValue(config.device_id.c_str());

    NimBLECharacteristic* devKeyChar = service->createCharacteristic(
        CHAR_DEVKEY_UUID, NIMBLE_PROPERTY::READ);
    devKeyChar->setCallbacks(new DevKeyCallback());
    devKeyChar->setValue(isAccountBound() ? "" : config.device_key.c_str());

    NimBLECharacteristic* bindTokenChar = service->createCharacteristic(
        CHAR_BINDTOKEN_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ);
    bindTokenChar->setCallbacks(new BindTokenCallback());
    bindTokenChar->setValue(isAccountBound() ? "" : config.bind_token.c_str());

    NimBLECharacteristic* portChar = service->createCharacteristic(
        CHAR_PORT_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ);
    portChar->setCallbacks(new PortWriteCallback(&config.mqtt_port));
    portChar->setValue(String(config.mqtt_port).c_str());

    NimBLECharacteristic* frameChar = service->createCharacteristic(
        CHAR_FRAME_JSON_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    frameChar->setCallbacks(new FrameCallback());

    String initJson;
    buildBleStateJson(initJson);
    frameChar->setValue(initJson.c_str());

    NimBLECharacteristic* saveChar = service->createCharacteristic(
        CHAR_SAVE_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    saveChar->setCallbacks(new SaveCallback());
    saveChar->setValue("READY");

    service->start();

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->addServiceUUID(SERVICE_UUID);
    adv->setScanResponse(true);
    adv->setName(advName.c_str());
    const uint8_t advState = computeAdvStateByte();
    const uint8_t advFlags = computeAdvProvFlags();
    std::string mfgData;
    mfgData.push_back((char)0xFF);
    mfgData.push_back((char)0xFF);
    mfgData.push_back('V');
    mfgData.push_back('S');
    mfgData.push_back((char)advState);
    mfgData.push_back((char)0x01); // deviceCode: 0x01 = relay_wifi
    mfgData.push_back((char)advFlags);
    adv->setManufacturerData(mfgData);
    adv->start();

    Serial.printf("[BLE] Publicitando como '%s' (stateByte=0x%02X, devCode=0x01, flags=0x%02X) + SmartConfig activo durante %lu ms\n",
                  advName.c_str(), (unsigned)advState, (unsigned)advFlags, timeoutMs);

    // Esperar a que el usuario suelte el botón de la 1ª pulsación larga (5s);
    // si continúa presionándolo 5s adicionales (10s continuos en total), ejecutar Factory Reset físico.
    if (button) {
        unsigned long releaseWaitStart = millis();
        while (digitalRead(button->getPin()) == LOW) {
            if ((millis() - releaseWaitStart) >= BUTTON_FACTORY_RESET_EXTRA_MS) {
                _bleStopping = true;
                WiFi.removeEvent(evId);
                WiFi.stopSmartConfig();
                adv->stop();
                NimBLEDevice::deinit(true);
                executePhysicalFactoryResetAndReboot(button->getPin());
            }
            if (indicator) indicator->update();
            if (offlineTickCb) offlineTickCb(false);
            delay(20);
        }
        button->init();
    }

    auto cleanupBleOnly = [&]() {
        _bleStopping = true;
        WiFi.removeEvent(evId);
        WiFi.stopSmartConfig();
        server->advertiseOnDisconnect(false);
        adv->stop();
        auto peers = server->getPeerDevices();
        for (uint16_t connId : peers) {
            server->disconnect(connId);
        }
        unsigned long discWait = millis();
        while (server->getConnectedCount() > 0 && (millis() - discWait) < 400UL) {
            delay(20);
        }
        delay(80);
        NimBLEDevice::deinit(true);
    };

    uint8_t rapidClickCount = 0;
    unsigned long firstRapidClickMs = 0;
    unsigned long lastRapidClickMs = 0;

    auto recordShortClickAndCheckReset = [&](uint8_t pin) {
        const unsigned long clickNow = millis();
        if (rapidClickCount > 0 &&
            (clickNow - lastRapidClickMs) <= BUTTON_RAPID_RESET_GAP_MS &&
            (clickNow - firstRapidClickMs) <= BUTTON_RAPID_RESET_WINDOW_MS) {
            ++rapidClickCount;
        } else {
            rapidClickCount = 1;
            firstRapidClickMs = clickNow;
        }
        lastRapidClickMs = clickNow;
        if (rapidClickCount >= BUTTON_RAPID_RESET_CLICKS) {
            cleanupBleOnly();
            executePhysicalFactoryResetAndReboot(pin);
        }
    };

    auto pollButtonDuringVerify = [&]() {
        if (button) {
            auto ev = button->update();
            if (ev == relay::domain::ButtonEvent::ShortPress) {
                recordShortClickAndCheckReset(button->getPin());
                if (offlineTickCb) {
                    offlineTickCb(true);
                }
            }
        }
        if (offlineTickCb) {
            offlineTickCb(false);
        }
    };

    unsigned long start = millis();
    for (;;) {
        if ((millis() - start) >= timeoutMs) {
            if (!hadPriorWifi && !isAccountBound()) {
                // Equipo no emparejado: mantener BLE y el botón físico activos de forma continua sin reiniciar NimBLE
                start = millis();
            } else {
                break;
            }
        }

        if (indicator) {
            indicator->update();
        }

        // A. ¿Se recibieron credenciales por BLE GATT listas para verificar en vivo?
        if (_pendingBleVerify) {
            _pendingBleVerify = false;
            _bleWifiDiscReason = 0;
            _bleWifiAuthFailures = 0;

            WiFi.stopSmartConfig();
            WiFi.disconnect(false, false);
            delay(80);
            WiFi.mode(WIFI_STA);
            Serial.printf("[BLE] Probando asociación Wi-Fi a '%s'...\n", config.wifi_ssid.c_str());
            WiFi.begin(config.wifi_ssid.c_str(), config.wifi_pass.c_str());

            unsigned long verifyStart = millis();
            while (WiFi.status() != WL_CONNECTED && (millis() - verifyStart) < 13000UL) {
                if (indicator) indicator->update();
                pollButtonDuringVerify();
                if (_bleWifiAuthFailures >= 2 && (millis() - verifyStart) > 4500UL) {
                    break;
                }
                delay(25);
            }

            if (WiFi.status() == WL_CONNECTED) {
                config.last_wifi_error = "";
                saveConfig();
                _configSaved = true;

                String ipStr = WiFi.localIP().toString();
                int rssiVal = (int)WiFi.RSSI();
                Serial.printf("[BLE] ¡Wi-Fi verificado con éxito! IP=%s RSSI=%d dBm\n", ipStr.c_str(), rssiVal);

                StaticJsonDocument<256> ackDoc;
                ackDoc["ack"]          = "wifi_connected";
                ackDoc["status"]       = "OK";
                ackDoc["device_id"]    = config.device_id;
                ackDoc["ip"]           = ipStr;
                ackDoc["rssi"]         = rssiVal;
                ackDoc["config_state"] = "wifi_connected";
                String ackJson;
                serializeJson(ackDoc, ackJson);

                frameChar->setValue(ackJson.c_str());
                frameChar->notify();
                saveChar->setValue("OK");
                saveChar->notify();

                delay(500);
                cleanupBleOnly();
                return QuickPairingResult::Provisioned;
            } else {
                const char* errReason = "connect_timeout";
                uint8_t r = _bleWifiDiscReason;
                if (r == 201) {
                    errReason = "ap_not_found";
                } else if (r == 2 || r == 15 || r == 202 || r == 203 || r == 204 || _bleWifiAuthFailures > 0) {
                    errReason = "auth_failed";
                }

                Serial.printf("[BLE] Fallo al asociar Wi-Fi '%s': reason=%s (code=%u). Manteniendo BLE activo para reintento.\n",
                              config.wifi_ssid.c_str(), errReason, (unsigned)r);

                WiFi.disconnect(false, false);
                if (hadPriorWifi) {
                    config = previousConfig;
                } else {
                    config.wifi_ssid = "";
                    config.wifi_pass = "";
                }
                saveLastWifiErrorNvs(errReason);

                StaticJsonDocument<256> errDoc;
                errDoc["ack"]          = "error";
                errDoc["status"]       = "ERROR:WIFI_FAILED";
                errDoc["reason"]       = errReason;
                errDoc["code"]         = (int)r;
                errDoc["config_state"] = resolveDeviceConfigState(false, false);
                String errJson;
                serializeJson(errDoc, errJson);

                frameChar->setValue(errJson.c_str());
                frameChar->notify();
                saveChar->setValue("ERROR:WIFI_FAILED");
                saveChar->notify();

                // Reanudar escucha y extender ventana para permitir al usuario corregir la clave
                WiFi.mode(WIFI_STA);
                if (!isAccountBound()) {
                    WiFi.beginSmartConfig();
                }
                start = millis();
            }
        }

        // B. ¿Se recibieron credenciales por SmartConfig (ESP-Touch / AirKiss)?
        if (WiFi.smartConfigDone()) {
            String scSsid = WiFi.SSID();
            String scPass = WiFi.psk();
            if (scSsid.length() > 0) {
                Serial.printf("[PAIRING] Trama SmartConfig decodificada para '%s'. Esperando IP...\n", scSsid.c_str());
                unsigned long ipWaitStart = millis();
                while (WiFi.status() != WL_CONNECTED && (millis() - ipWaitStart) < 12000UL) {
                    if (indicator) indicator->update();
                    pollButtonDuringVerify();
                    delay(25);
                }

                if (WiFi.status() == WL_CONNECTED) {
                    // Permitir que el SDK de ESP-Touch envíe su confirmación interna antes de emitir nuestro ACK enriquecido
                    for (int w = 0; w < 40; ++w) {
                        if (indicator) indicator->update();
                        pollButtonDuringVerify();
                        delay(25);
                    }
                    config.wifi_ssid = scSsid;
                    config.wifi_pass = scPass;
                    config.last_wifi_error = "";
                    saveConfig();

                    Serial.printf("[PAIRING] ¡SmartConfig conectado! IP: %s. Emitiendo ACK de identidad en UDP :18266...\n",
                                  WiFi.localIP().toString().c_str());
                    broadcastSmartConfigIdentityAck(config.device_id);
                    cleanupBleOnly();
                    return QuickPairingResult::Provisioned;
                } else {
                    Serial.println("[PAIRING] SmartConfig no logró obtener IP; reanudando escucha.");
                    saveLastWifiErrorNvs("auth_failed");
                    WiFi.stopSmartConfig();
                    WiFi.mode(WIFI_STA);
                    WiFi.beginSmartConfig();
                    start = millis();
                }
            }
        }

        // C. Evaluar el botón físico durante Quick Pairing:
        //    - Pulsación corta: conmuta el relé localmente (Offline-First) manteniendo BLE activo
        //    - Pulsación larga (5s): conmuta a Etapa 2 SoftAP Compatible (VESIS-<ChipID>)
        if (button) {
            auto ev = button->update();
            if (ev == relay::domain::ButtonEvent::LongPress) {
                unsigned long extraHoldStart = millis();
                while (digitalRead(button->getPin()) == LOW) {
                    if ((millis() - extraHoldStart) >= BUTTON_FACTORY_RESET_EXTRA_MS) {
                        cleanupBleOnly();
                        executePhysicalFactoryResetAndReboot(button->getPin());
                    }
                    if (indicator) indicator->update();
                    if (offlineTickCb) offlineTickCb(false);
                    delay(20);
                }
                Serial.println("[PAIRING] 2ª pulsación larga (5s) -> Conmutando a SoftAP Compatible (VESIS-<ChipID>)...");
                cleanupBleOnly();
                return QuickPairingResult::SwitchToSoftAp;
            } else if (ev == relay::domain::ButtonEvent::ShortPress) {
                recordShortClickAndCheckReset(button->getPin());
                Serial.println("[PAIRING] Pulsación corta en Quick Pairing -> Conmutando relé localmente (BLE continúa activo).");
                if (offlineTickCb) {
                    offlineTickCb(true);
                }
            }
        }
        if (offlineTickCb) {
            offlineTickCb(false);
        }

        delay(20);
    }

    Serial.println("[PAIRING] Ventana de Quick Pairing finalizada.");
    cleanupBleOnly();
    return QuickPairingResult::Timeout;
}

bool runBLEProvisioning(unsigned long timeoutMs) {
    return runQuickPairing(timeoutMs, nullptr, nullptr, nullptr) == QuickPairingResult::Provisioned;
}
