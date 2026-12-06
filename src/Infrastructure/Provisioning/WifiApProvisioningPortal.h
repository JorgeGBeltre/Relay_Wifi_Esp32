#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <cstdlib>
#include <functional>
#include "Domain/Interfaces/IButtonHandler.h"
#include "Domain/Interfaces/IIndicator.h"
#include "Infrastructure/Config/nvs_config.h"

namespace relay::infra {

class WifiApProvisioningPortal {
public:
    static bool startPortal(uint32_t timeoutSec = 180,
                            domain::IIndicator* indicator = nullptr,
                            domain::IButtonHandler* button = nullptr,
                            std::function<void(bool isPrimaryShortPress)> offlineTickCb = nullptr) {
        loadConfig();

        WiFiManager wifiManager;
        uint64_t chipID = ESP.getEfuseMac();
        char chipHex[16];
        snprintf(chipHex, sizeof(chipHex), "%04X%08X", (uint16_t)(chipID >> 32), (uint32_t)chipID);
        // Preserva el SSID VESIS-<ChipID> en formato HEX canónico de 12 caracteres y contraseña "12345678"
        String apSSID = String("VESIS-") + (config.device_id.length() > 0 ? config.device_id : String(chipHex));
        const char* apPassword = "12345678";

        Serial.printf("[PROVISION] Iniciando Compatible SoftAP: %s (Clave: %s)\n",
                      apSSID.c_str(), apPassword);

        if (indicator) {
            indicator->show(domain::IndicatorStatus::CompatibleAp);
        }

        // Campos adicionales en el portal cautivo VESIS-<ChipID> para Broker MQTTv5, Cuenta y Arranque
        char portBuf[12];
        snprintf(portBuf, sizeof(portBuf), "%d", config.mqtt_port > 0 ? config.mqtt_port : 8883);
        const char* startupDefault = (config.startup_mode == 1) ? "on" : ((config.startup_mode == 2) ? "stay" : "off");

        WiFiManagerParameter customMqttServer("server", "Servidor MQTT 5.0", config.mqtt_broker.c_str(), 64);
        WiFiManagerParameter customMqttPort("port", "Puerto MQTT (8883 TLS)", portBuf, 6);
        WiFiManagerParameter customMqttUser("apikey", "Usuario / API Key", config.mqtt_user.c_str(), 64);
        WiFiManagerParameter customMqttPass("mqtt_pass", "Clave MQTT (Opcional)", config.mqtt_pass.c_str(), 64);
        WiFiManagerParameter customBindToken("token", "Bind Token (Opcional)", config.bind_token.c_str(), 64);
        WiFiManagerParameter customStartup("startup", "Modo Arranque (off/on/stay)", startupDefault, 8);

        wifiManager.addParameter(&customMqttServer);
        wifiManager.addParameter(&customMqttPort);
        wifiManager.addParameter(&customMqttUser);
        wifiManager.addParameter(&customMqttPass);
        wifiManager.addParameter(&customBindToken);
        wifiManager.addParameter(&customStartup);

        bool portalSaved = false;
        bool jsonApSaved = false;
        wifiManager.setSaveConfigCallback([&]() {
            portalSaved = true;
        });

        // Endpoints JSON de Compatible Pairing Mode (GET /device + /api/info y POST /ap + /api/wifi)
        wifiManager.setWebServerCallback([&]() {
            if (!wifiManager.server) return;

            auto handleDeviceInfo = [&]() {
                StaticJsonDocument<640> doc;
                const char* resolvedId = config.device_id.length() > 0 ? config.device_id.c_str() : chipHex;
                const bool wifiConn = (WiFi.status() == WL_CONNECTED);
                const bool hasWifi = hasValidWifiCredentials();
                const bool hasBroker = hasValidBrokerCredentials();
                const char* cfgState = resolveDeviceConfigState(wifiConn, false);
                const bool adoptReady = hasWifi && !isAccountBound();

                const char* exposedKey        = isAccountBound() ? "" : config.device_key.c_str();
                doc["deviceid"]               = resolvedId;
                doc["device_id"]              = resolvedId;
                doc["chipid"]                 = chipHex;
                doc["chip_id"]                = chipHex;
                doc["apikey"]                 = exposedKey;
                doc["devicekey"]              = exposedKey;
                doc["device_key"]             = exposedKey;
                doc["device_family"]          = "relay_wifi";
                doc["device_code"]            = 1;
                doc["device_type"]            = "Relay-Wifi";
                doc["model"]                  = RELAY_MODEL_NAME;
                doc["channel_count"]          = RELAY_CHANNEL_COUNT;
                doc["version"]                = FIRMWARE_VERSION;
                doc["config_state"]           = cfgState;
                doc["credential_mode"]        = adoptReady ? "adopt_only" : "wifi";
                doc["requires_wifi"]          = !adoptReady;
                doc["requires_apn"]           = false;
                doc["supports_wifi"]          = true;
                doc["supports_apn"]           = false;
                doc["apn_auto_detected"]      = false;
                doc["cellular_connected"]     = false;
                doc["adopt_ready"]            = adoptReady;
                doc["provisioning_mode"]      = true;
                doc["factory_mode"]           = !hasWifi;
                doc["has_wifi_credentials"]   = hasWifi;
                doc["has_broker_credentials"] = hasBroker;
                doc["account_bound"]          = isAccountBound();
                doc["wifi_connected"]         = wifiConn;
                doc["configured_ssid"]        = config.wifi_ssid;
                doc["last_wifi_error"]        = config.last_wifi_error;
                JsonArray methods = doc.createNestedArray("methods");
                methods.add("ble");
                methods.add("softap");
                methods.add("smartconfig");
                methods.add("lan");
                doc["accept"]                 = "post";

                String out;
                serializeJson(doc, out);
                wifiManager.server->sendHeader("Connection", "close");
                wifiManager.server->send(200, "application/json", out);
            };

            auto handleApPost = [&]() {
                String body = wifiManager.server->arg("plain");
                StaticJsonDocument<1024> doc;
                if (deserializeJson(doc, body) != DeserializationError::Ok) {
                    wifiManager.server->sendHeader("Connection", "close");
                    wifiManager.server->send(400, "application/json", "{\"error\":400,\"reason\":\"invalid_payload\"}");
                    return;
                }

                String nextSsid = "";
                if (doc.containsKey("ssid")) nextSsid = doc["ssid"].as<String>();
                else if (doc.containsKey("wifi_ssid")) nextSsid = doc["wifi_ssid"].as<String>();
                nextSsid.trim();

                const bool hasAdoptBroker =
                    doc.containsKey("server") || doc.containsKey("mqtt_broker") || doc.containsKey("serverName");

                if (nextSsid.length() > 32 || (nextSsid.length() == 0 && !(hasValidWifiCredentials() && hasAdoptBroker))) {
                    wifiManager.server->sendHeader("Connection", "close");
                    wifiManager.server->send(400, "application/json", "{\"error\":400,\"reason\":\"invalid_ssid\"}");
                    return;
                }
                String candidateBroker = "";
                if (doc.containsKey("serverName")) candidateBroker = doc["serverName"].as<String>();
                else if (doc.containsKey("mqtt_broker")) candidateBroker = doc["mqtt_broker"].as<String>();
                else if (doc.containsKey("server")) candidateBroker = doc["server"].as<String>();
                candidateBroker.trim();

                String candidateUser = "";
                if (doc.containsKey("apikey")) candidateUser = doc["apikey"].as<String>();
                else if (doc.containsKey("mqtt_user")) candidateUser = doc["mqtt_user"].as<String>();
                else if (doc.containsKey("account")) candidateUser = doc["account"].as<String>();
                candidateUser.trim();

                String candidateDeviceKey = "";
                if (doc.containsKey("devicekey")) candidateDeviceKey = doc["devicekey"].as<String>();
                else if (doc.containsKey("device_key")) candidateDeviceKey = doc["device_key"].as<String>();
                candidateDeviceKey.trim();

                String candidateBindToken = "";
                if (doc.containsKey("bind_token")) candidateBindToken = doc["bind_token"].as<String>();
                else if (doc.containsKey("token")) candidateBindToken = doc["token"].as<String>();
                candidateBindToken.trim();

                const bool ownerAuthorized = !isAccountBound() ||
                                             verifyOwnerRebindProof(candidateDeviceKey.c_str(), candidateBindToken.c_str());

                if (!ownerAuthorized &&
                    ((candidateBroker.length() > 0 && !candidateBroker.equalsIgnoreCase(config.mqtt_broker)) ||
                     (candidateUser.length() > 0 && candidateUser != config.mqtt_user))) {
                    wifiManager.server->sendHeader("Connection", "close");
                    wifiManager.server->send(
                        409,
                        "application/json",
                        "{\"error\":409,\"status\":\"ERROR:ACCOUNT_BOUND\",\"reason\":\"account_bound_hold_10s_reset\"}");
                    return;
                }

                if (nextSsid.length() > 0) {
                    config.wifi_ssid = nextSsid;
                    if (doc.containsKey("password")) config.wifi_pass = doc["password"].as<String>();
                    else if (doc.containsKey("pass")) config.wifi_pass = doc["pass"].as<String>();
                    else if (doc.containsKey("wifi_pass")) config.wifi_pass = doc["wifi_pass"].as<String>();
                    else config.wifi_pass = "";
                }

                if (ownerAuthorized) {
                    if (candidateBroker.length() > 0) config.mqtt_broker = candidateBroker;

                    if (doc.containsKey("port")) config.mqtt_port = doc["port"].as<int>();
                    else if (doc.containsKey("mqtt_port")) config.mqtt_port = doc["mqtt_port"].as<int>();

                    if (candidateUser.length() > 0) config.mqtt_user = candidateUser;

                    if (doc.containsKey("mqtt_pass")) config.mqtt_pass = doc["mqtt_pass"].as<String>();
                    if (candidateDeviceKey.length() > 0) config.device_key = candidateDeviceKey;
                    if (candidateBindToken.length() > 0) config.bind_token = candidateBindToken;
                    if (doc.containsKey("ota_hmac_key")) config.ota_hmac_key = doc["ota_hmac_key"].as<String>();
                    else if (doc.containsKey("ota_key")) config.ota_hmac_key = doc["ota_key"].as<String>();
                }

                if (doc.containsKey("startup")) {
                    String st = doc["startup"].as<String>();
                    st.toLowerCase();
                    config.startup_mode = (st == "on") ? 1 : ((st == "stay") ? 2 : 0);
                }
                if (doc.containsKey("pulse")) {
                    String pl = doc["pulse"].as<String>();
                    pl.toLowerCase();
                    config.pulse_enabled = (pl == "on" || pl == "1" || pl == "true");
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

                config.last_wifi_error = "";
                wifiManager.server->sendHeader("Connection", "close");
                wifiManager.server->send(200, "application/json", "{\"error\":0,\"ack\":\"received\"}");
                delay(150);
                jsonApSaved = true;
                portalSaved = true;
            };

            wifiManager.server->on("/device", HTTP_GET, handleDeviceInfo);
            wifiManager.server->on("/api/info", HTTP_GET, handleDeviceInfo);
            wifiManager.server->on("/ap", HTTP_POST, handleApPost);
            wifiManager.server->on("/api/wifi", HTTP_POST, handleApPost);
        });

        wifiManager.setConfigPortalBlocking(false);
        wifiManager.setConfigPortalTimeout(timeoutSec);

        // Esperar a que el usuario suelte el botón de la 2ª pulsación larga antes de escuchar nuevos eventos
        if (button) {
            unsigned long releaseStart = millis();
            while (digitalRead(button->getPin()) == LOW && (millis() - releaseStart) < 3000) {
                if (indicator) indicator->update();
                if (offlineTickCb) offlineTickCb(false);
                delay(20);
            }
            button->init();
        }

        // Desactivar auto-reconexión STA temporalmente para evitar escaneos de canal 1..13
        // que desplacen el canal del SoftAP VESIS-<ChipID> durante el handshake WPA2 con el móvil.
        WiFi.setAutoReconnect(false);
        WiFi.disconnect(false, false);
        delay(100);

        wifiManager.startConfigPortal(apSSID.c_str(), apPassword);

        const unsigned long startMs = millis();
        const unsigned long timeoutMs = timeoutSec * 1000UL;
        bool cancelledByButton = false;

        uint8_t rapidClickCount = 0;
        unsigned long firstRapidClickMs = 0;
        unsigned long lastRapidClickMs = 0;

        while ((millis() - startMs) < timeoutMs) {
            if (indicator) {
                indicator->update();
            }

            if (wifiManager.process() || portalSaved) {
                break;
            }

            // En modo SoftAP:
            // - Pulsación corta: conmuta el relé localmente (Offline-First) manteniendo el portal activo;
            //   5 pulsaciones cortas rápidas restablecen credenciales de fábrica.
            // - Pulsación larga (5s): sale del portal SoftAP (retornando a BLE Quick Pairing o modo normal)
            if (button) {
                auto ev = button->update();
                if (ev == domain::ButtonEvent::ShortPress) {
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
                        Serial.println("[PROVISION] 5 pulsaciones rápidas en SoftAP -> borrando credenciales y reiniciando en Quick Pairing...");
                        wifiManager.stopConfigPortal();
                        resetConfig();
                        saveRelayMaskNvs(0x00U);
                        digitalWrite(RelayPin1, LOW);
                        pinMode(wifiLed, OUTPUT);
                        for (int i = 0; i < 8; ++i) {
                            digitalWrite(wifiLed, (i % 2 == 0) ? HIGH : LOW);
                            delay(80);
                        }
                        while (digitalRead(button->getPin()) == LOW) {
                            delay(25);
                        }
                        WiFi.mode(WIFI_STA);
                        WiFi.disconnect(true, true);
                        delay(100);
                        ESP.restart();
                    }
                    Serial.println("[PROVISION] Pulsación corta en SoftAP -> Conmutando relé localmente (SoftAP continúa activo).");
                    if (offlineTickCb) {
                        offlineTickCb(true);
                    }
                } else if (ev == domain::ButtonEvent::LongPress) {
                    Serial.println("[PROVISION] Pulsación larga (5s) detectada -> Saliendo de portal SoftAP VESIS.");
                    cancelledByButton = true;
                    wifiManager.stopConfigPortal();
                    break;
                }
            }
            if (offlineTickCb) {
                offlineTickCb(false);
            }

            delay(20);
        }

        if (!cancelledByButton && (portalSaved || jsonApSaved)) {
            if (!jsonApSaved) {
                if (WiFi.SSID().length() > 0) {
                    config.wifi_ssid = WiFi.SSID();
                }
                if (WiFi.psk().length() > 0) {
                    config.wifi_pass = WiFi.psk();
                }
                if (!isAccountBound()) {
                    if (strlen(customMqttServer.getValue()) > 0) {
                        config.mqtt_broker = customMqttServer.getValue();
                    }
                    if (strlen(customMqttPort.getValue()) > 0) {
                        int p = atoi(customMqttPort.getValue());
                        if (p > 0 && p <= 65535) config.mqtt_port = p;
                    }
                    if (strlen(customMqttUser.getValue()) > 0) {
                        config.mqtt_user = customMqttUser.getValue();
                    }
                    if (strlen(customMqttPass.getValue()) > 0) {
                        config.mqtt_pass = customMqttPass.getValue();
                    }
                    if (strlen(customBindToken.getValue()) > 0) {
                        config.bind_token = customBindToken.getValue();
                    }
                }
                if (strlen(customStartup.getValue()) > 0) {
                    String st = customStartup.getValue();
                    st.toLowerCase();
                    config.startup_mode = (st == "on") ? 1 : ((st == "stay") ? 2 : 0);
                }
            }

            // Persistir en el namespace 'relay-config' de NVS
            saveConfig();
            Serial.printf("[PROVISION] Credenciales guardadas en NVS por SoftAP (SSID: %s).\n",
                          config.wifi_ssid.c_str());
            delay(250);
            wifiManager.stopConfigPortal();
            WiFi.mode(WIFI_STA);
            WiFi.setAutoReconnect(true);
            return true;
        }

        Serial.println("[PROVISION] Portal SoftAP finalizado sin cambios.");
        wifiManager.stopConfigPortal();
        WiFi.mode(WIFI_STA);
        WiFi.setAutoReconnect(true);
        return false;
    }
};

} // namespace relay::infra
