#include "web_api.h"
#include "config.h"
#include "wifi_manager.h"
#include "serial_console.h"
#include "web_ui.h"
#include "ota_client.h"
#if ENABLE_MARSTEK_CT003
#include "marstek_ct003/service.h"
#endif
#include "generated/templates.h"
#include <ESPmDNS.h>
#include <nvs.h>

#if ENABLE_MQTT
#include "mqtt_client.h"
#endif

#if ENABLE_OTA
#include "ota_update.h"
#endif

#define DEFAULT_MQTT_PORT 1883
#define NVS_NAMESPACE "openwatt"

namespace {
constexpr char HOMEWIZARD_TYPE[] = "HWE-P1";
constexpr char HOMEWIZARD_NAME[] = "P1 Meter";
constexpr char HOMEWIZARD_API_VERSION[] = "v1";
}

static String getNvsString(const char* key) {
  nvs_handle_t h;
  if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return "";
  size_t len = 0;
  if (nvs_get_str(h, key, NULL, &len) != ESP_OK) { nvs_close(h); return ""; }
  char* buf = (char*)malloc(len);
  if (!buf) { nvs_close(h); return ""; }
  esp_err_t err = nvs_get_str(h, key, buf, &len);
  nvs_close(h);
  if (err != ESP_OK) { free(buf); return ""; }
  String s(buf);
  free(buf);
  return s;
}

String getFingerprint() {
  // First check NVS for override
  String fp = getNvsString(NVS_KEY_FINGERPRINT);
  if (fp.length() > 0) return fp;
  // Fall back to compile-time default
  return String(CUSTOMER_FINGERPRINT_DEFAULT);
}

static String getThemeColor(const char* key) {
  if (strcmp(key, "primary") == 0) return THEME_PRIMARY;
  if (strcmp(key, "background") == 0) return THEME_BACKGROUND;
  if (strcmp(key, "text") == 0) return THEME_TEXT;
  if (strcmp(key, "accent") == 0) return THEME_ACCENT;
  return "";
}

static void sendCt003Status(AsyncWebServerRequest *request) {
  JsonDocument doc;
#if ENABLE_MARSTEK_CT003
  doc["supported"] = true;
  doc["enabled"] = MarstekCT003::isEnabled();
  doc["listening"] = MarstekCT003::isListening();
  doc["identity"] = MarstekCT003::identity();
  doc["active_batteries"] = MarstekCT003::activeBatteryCount();
#else
  doc["supported"] = false;
  doc["enabled"] = false;
#endif
  String response;
  serializeJson(doc, response);
  request->send(200, "application/json", response);
}

Preferences* WebAPI::prefs = nullptr;
String WebAPI::deviceId;
String WebAPI::serialNumber;
P1Data WebAPI::latestData;

void WebAPI::setup(AsyncWebServer& server, Preferences& prefs, const String& devId, const String& serial) {
  WebAPI::prefs = &prefs;
  WebAPI::deviceId = devId;
  WebAPI::serialNumber = serial;

#if defined(MDNS_SERVICE_NAME) && defined(MDNS_INSTANCE_NAME)
  // Add a DNS-SD service without changing the existing hostname or services.
  // The instance name is for discovery/display, not a second .local hostname.
  if (MDNS.addService(MDNS_SERVICE_NAME, "tcp", 80)) {
    const String serviceType = String("_") + MDNS_SERVICE_NAME;
    if (mdns_service_instance_name_set(serviceType.c_str(), "_tcp", MDNS_INSTANCE_NAME) != ESP_OK) {
      SerialConsole::println("[mDNS] Could not set the discovery instance name");
    }
    MDNS.addServiceTxt(MDNS_SERVICE_NAME, "tcp", "serial", serial.c_str());
    SerialConsole::println("[mDNS] Advertising " + String(MDNS_INSTANCE_NAME) +
                           " as _" + String(MDNS_SERVICE_NAME) + "._tcp on port 80");
  } else {
    SerialConsole::println("[mDNS] Could not register the discovery service");
  }
#endif

  // HomeWizard P1 local API discovery. The existing serial hostname and other
  // mDNS services are left unchanged; the SRV record points clients to port 80.
  String homeWizardSerial = WiFi.macAddress();
  homeWizardSerial.replace(":", "");
  homeWizardSerial.toLowerCase();

  if (MDNS.addService("hwenergy", "tcp", 80)) {
    MDNS.addServiceTxt("hwenergy", "tcp", "api_enabled", "1");
    MDNS.addServiceTxt("hwenergy", "tcp", "path", "/api/v1");
    MDNS.addServiceTxt("hwenergy", "tcp", "serial", homeWizardSerial.c_str());
    MDNS.addServiceTxt("hwenergy", "tcp", "product_name", HOMEWIZARD_NAME);
    MDNS.addServiceTxt("hwenergy", "tcp", "product_type", HOMEWIZARD_TYPE);
  } else {
    SerialConsole::println("[HomeWizard] Could not register the mDNS service");
  }

  server.on("/api", HTTP_GET, [homeWizardSerial](AsyncWebServerRequest *request) {
    JsonDocument doc;
    doc["product_type"] = HOMEWIZARD_TYPE;
    doc["product_name"] = HOMEWIZARD_NAME;
    doc["serial"] = homeWizardSerial;
    doc["firmware_version"] = FIRMWARE_VERSION;
    doc["api_version"] = HOMEWIZARD_API_VERSION;
    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  }).setFilter([](AsyncWebServerRequest *request) {
    // ESPAsyncWebServer also matches subpaths; keep the other API routes.
    return request->url() == "/api";
  });

  // GET /api/config
  server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest *request){
    JsonDocument doc;

    // Read values (keys should exist from initialization, so no errors)
    doc["email"] = getNvsString("email");

    if (WiFiManager::isConnected()) {
      doc["dongle_ip"] = WiFiManager::getIP();
    } else {
      doc["dongle_ip"] = WiFiManager::getAPIP();
    }

    JsonObject wifi = doc["wifi"].to<JsonObject>();
    if (WiFiManager::isConnected()) {
      wifi["ssid"] = WiFi.SSID();
    } else {
      wifi["ssid"] = WiFiManager::getSavedSSID(*WebAPI::prefs);
    }

    JsonObject mqtt = doc["mqtt"].to<JsonObject>();
    #if ENABLE_MQTT
    MQTTConfig mqttCfg = MQTTClient::getConfig();
    mqtt["host"] = mqttCfg.host;
    mqtt["port"] = mqttCfg.port;
    mqtt["topic"] = mqttCfg.topic;
    #else
    mqtt["host"] = "";
    mqtt["port"] = 1883;
    mqtt["topic"] = "";
    #endif

    doc["creos_key"] = getNvsString(NVS_KEY_CREOS_KEY);

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  // GET /api/state
  server.on("/api/state", HTTP_GET, [](AsyncWebServerRequest *request){
    JsonDocument doc;

    doc["wifi_connected"] = WiFiManager::isConnected();
    doc["meter_connected"] = P1Reader::isConnected();
    #if ENABLE_MQTT
    doc["cloud_connected"] = MQTTClient::isConnected();
    #else
    doc["cloud_connected"] = false;
    #endif
    doc["ap_mode"] = (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA);

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  // CT003 is compiled only into the Soliseco profile and is runtime opt-in.
  server.on("/api/ct003", HTTP_GET, [](AsyncWebServerRequest *request) {
    sendCt003Status(request);
  });

  server.on("/api/ct003", HTTP_PATCH, [](AsyncWebServerRequest *request) {
#if ENABLE_MARSTEK_CT003
    if (!request->hasParam("enabled")) {
      request->send(400, "application/json", "{\"error\":\"Missing enabled parameter\"}");
      return;
    }
    const String value = request->getParam("enabled")->value();
    bool enable;
    if (value == "1" || value == "true") {
      enable = true;
    } else if (value == "0" || value == "false") {
      enable = false;
    } else {
      request->send(400, "application/json", "{\"error\":\"enabled must be 0 or 1\"}");
      return;
    }

    MarstekCT003::setEnabled(enable);
    if (enable && !MarstekCT003::isEnabled()) {
      request->send(500, "application/json", "{\"error\":\"Could not start CT003 UDP service\"}");
      return;
    }
    WebAPI::prefs->putBool(NVS_KEY_CT003_ENABLED, enable);
    sendCt003Status(request);
#else
    request->send(404, "application/json", "{\"error\":\"CT003 is not supported by this build\"}");
#endif
  });

  // GET /api/system
  server.on("/api/system", HTTP_GET, [](AsyncWebServerRequest *request){
    JsonDocument doc;

    doc["firmware_version"] = FIRMWARE_VERSION;
    doc["serial_number"] = WebAPI::serialNumber;
    doc["device_id"] = WebAPI::deviceId;

    // Customer info
    doc["customer"] = CUSTOMER_NAME;
    doc["display_name"] = CUSTOMER_DISPLAY_NAME;
    doc["fingerprint"] = getFingerprint();

    // Theme colors
    JsonObject theme = doc["theme"].to<JsonObject>();
    theme["primary"] = THEME_PRIMARY;
    theme["background"] = THEME_BACKGROUND;
    theme["text"] = THEME_TEXT;
    theme["accent"] = THEME_ACCENT;

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  // GET /api/meter - latest DSMR P1 reading (JSON, poll when WebSocket not used)
  server.on("/api/meter", HTTP_GET, [](AsyncWebServerRequest *request){
    const P1Data& d = WebAPI::latestData;
    JsonDocument doc;
    doc["meter_connected"] = P1Reader::isConnected();
    doc["valid"] = d.valid;
    doc["equipment_id"] = d.equipmentId;
    doc["timestamp"] = d.timestamp;
    doc["tariff"] = d.tariffIndicator;
    JsonObject consumption = doc["consumption"].to<JsonObject>();
    consumption["tariff1"] = d.consumptionT1;
    consumption["tariff2"] = d.consumptionT2;
    JsonObject production = doc["production"].to<JsonObject>();
    production["tariff1"] = d.productionT1;
    production["tariff2"] = d.productionT2;
    JsonObject power = doc["power"].to<JsonObject>();
    power["consumed_kw"] = d.powerConsumed;
    power["produced_kw"] = d.powerProduced;
    JsonObject demand = doc["demand"].to<JsonObject>();
    demand["current_kw"] = d.avgDemand;
    demand["max_month_kw"] = d.maxDemandMonth;
    demand["max_13m_kw"] = d.maxDemand13M;
    // OBIS-style keys (same as WebSocket) for compatibility
    doc["0-0:96.1.1"] = d.equipmentId;
    doc["0-0:1.0.0"] = d.timestamp;
    doc["1-0:1.8.1"] = d.consumptionT1;
    doc["1-0:2.8.1"] = d.productionT1;
    doc["1-0:1.8.2"] = d.consumptionT2;
    doc["1-0:2.8.2"] = d.productionT2;
    doc["1-0:1.7.0"] = d.powerConsumed;
    doc["1-0:2.7.0"] = d.powerProduced;
    doc["1-0:1.4.0"] = d.avgDemand;
    doc["1-0:1.6.0"] = d.maxDemandMonth;
    doc["0-0:98.1.0"] = d.maxDemand13M;
    // Include raw telegram for custom parsing
    doc["raw"] = P1Reader::getLastRawTelegram();
    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  // GET /api/v1/data - Home Assistant compatible energy data endpoint
  server.on("/api/v1/data", HTTP_GET, [](AsyncWebServerRequest *request){
    const P1Data& d = WebAPI::latestData;
    JsonDocument doc;

    // WiFi information
    if (WiFiManager::isConnected()) {
      doc["wifi_ssid"] = WiFi.SSID();
      // Convert RSSI to percentage (approximate)
      int rssi = WiFi.RSSI();
      int strength = 0;
      if (rssi >= -50) strength = 100;
      else if (rssi <= -100) strength = 0;
      else strength = 2 * (rssi + 100);
      doc["wifi_strength"] = strength;
    } else {
      doc["wifi_ssid"] = "";
      doc["wifi_strength"] = 0;
    }

    // SMR version - derive from meter model if available
    if (d.meterModel.indexOf("SMR") >= 0 || d.meterModel.indexOf("50") >= 0) {
      doc["smr_version"] = 50;
    } else {
      doc["smr_version"] = 40;  // Default to 4.0 if unknown
    }

    // Meter information
    doc["meter_model"] = d.meterModel;
    doc["unique_id"] = d.equipmentId;

    // Tariff
    doc["active_tariff"] = d.tariffIndicator;

    // Energy totals (kWh)
    doc["total_power_import_kwh"] = d.consumptionT1 + d.consumptionT2 + d.consumptionT3 + d.consumptionT4 + d.consumptionT5;
    doc["total_power_import_t1_kwh"] = d.consumptionT1;
    doc["total_power_import_t2_kwh"] = d.consumptionT2;
    // Optional tariff periods (only include if present)
    if (d.consumptionT3 > 0) doc["total_power_import_t3_kwh"] = d.consumptionT3;
    if (d.consumptionT4 > 0) doc["total_power_import_t4_kwh"] = d.consumptionT4;
    if (d.consumptionT5 > 0) doc["total_power_import_t5_kwh"] = d.consumptionT5;

    doc["total_power_export_kwh"] = d.productionT1 + d.productionT2 + d.productionT3 + d.productionT4 + d.productionT5;
    doc["total_power_export_t1_kwh"] = d.productionT1;
    doc["total_power_export_t2_kwh"] = d.productionT2;
    // Optional production tariff periods (only include if present)
    if (d.productionT3 > 0) doc["total_power_export_t3_kwh"] = d.productionT3;
    if (d.productionT4 > 0) doc["total_power_export_t4_kwh"] = d.productionT4;
    if (d.productionT5 > 0) doc["total_power_export_t5_kwh"] = d.productionT5;

    // Active power (convert kW to W)
    doc["active_power_w"] = (d.powerConsumed - d.powerProduced) * 1000;
    doc["active_power_l1_w"] = (d.powerImportL1 - d.powerExportL1) * 1000;
    doc["active_power_l2_w"] = (d.powerImportL2 - d.powerExportL2) * 1000;
    doc["active_power_l3_w"] = (d.powerImportL3 - d.powerExportL3) * 1000;

    // Voltage and current
    doc["active_voltage_l1_v"] = d.voltageL1;
    doc["active_voltage_l2_v"] = d.voltageL2;
    doc["active_voltage_l3_v"] = d.voltageL3;
    doc["active_current_l1_a"] = d.currentL1;
    doc["active_current_l2_a"] = d.currentL2;
    doc["active_current_l3_a"] = d.currentL3;
    doc["active_current_a"] = d.currentTotal;

    // Average and peak power (keep misspelled "montly" for compatibility)
    doc["active_power_average_w"] = d.avgDemand * 1000;
    doc["montly_power_peak_w"] = d.maxDemandMonth * 1000;
    doc["monthly_power_peak_w"] = d.maxDemandMonth * 1000;  // Correct spelling

    // Parse monthly peak timestamp from DSMR format (YYMMDDhhmmss) to timestamp
    if (d.maxDemandTimestamp.length() >= 12) {
      // Convert YYMMDDhhmmss to YYYYMMDDhhmmss format
      String ts = d.maxDemandTimestamp;
      if (ts.length() == 12) {  // YYMMDDhhmmss
        int year = ts.substring(0, 2).toInt();
        year += (year >= 50) ? 1900 : 2000;  // Assume 50+ = 1900s, <50 = 2000s
        ts = String(year) + ts.substring(2);
      }
      doc["montly_power_peak_timestamp"] = ts;  // Keep for compatibility
      doc["monthly_power_peak_timestamp"] = ts;  // Correct spelling
    } else {
      doc["montly_power_peak_timestamp"] = "";
      doc["monthly_power_peak_timestamp"] = "";
    }

    // External devices array (empty for now)
    JsonArray external = doc["external"].to<JsonArray>();

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  // GET /api/meter/raw - Raw P1 telegram as plain text
  server.on("/api/meter/raw", HTTP_GET, [](AsyncWebServerRequest *request){
    String raw = P1Reader::getLastRawTelegram();
    if (raw.length() == 0) {
      request->send(404, "text/plain", "No telegram received yet");
    } else {
      request->send(200, "text/plain", raw);
    }
  });

  server.on("/api/config/wifi", HTTP_PATCH, [](AsyncWebServerRequest *request) {
      if (!request->_tempObject) {
        request->send(400, "application/json", "{\"error\":\"Invalid Wi-Fi settings\"}");
        return;
      }
      JsonDocument doc;
      const auto error = deserializeJson(doc, static_cast<const char*>(request->_tempObject),
                                         request->contentLength());
      const auto ssid = doc["wifi"]["ssid"].as<JsonString>();
      const auto password = doc["wifi"]["password"].as<JsonString>();
      if (error || ssid.size() == 0 || ssid.size() > 32 || password.size() > 64 ||
          strlen(ssid.c_str()) != ssid.size() ||
          (!password.isNull() && strlen(password.c_str()) != password.size())) {
        request->send(400, "application/json", "{\"error\":\"Invalid Wi-Fi settings\"}");
        return;
      }
      const uint32_t id = WiFiManager::startSetup(ssid.c_str(), password.isNull() ? "" : password.c_str());
      if (!id) {
        request->send(409, "application/json", "{\"error\":\"A Wi-Fi connection attempt is already in progress\"}");
        return;
      }
      JsonDocument reply;
      reply["status"] = "ok";
      reply["attempt"] = id;
      String json;
      serializeJson(reply, json);
      request->send(200, "application/json", json);
    }, nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      if (!total || total > 640 || index > total || len > total - index) return;
      if (index == 0) request->_tempObject = malloc(total);
      if (request->_tempObject) memcpy(static_cast<char*>(request->_tempObject) + index, data, len);
    }
  );

  server.on("/api/wifi-setup-status", HTTP_GET, [](AsyncWebServerRequest *request) {
    const auto setup = WiFiManager::setupStatus();
    JsonDocument doc;
    doc["attempt"] = setup.id;
    switch (setup.state) {
      case WiFiSetupState::Idle: doc["status"] = "idle"; break;
      case WiFiSetupState::Queued:
      case WiFiSetupState::Disconnecting:
      case WiFiSetupState::Connecting: doc["status"] = "connecting"; break;
      case WiFiSetupState::Failed: doc["status"] = "failed"; break;
      case WiFiSetupState::Success:
        doc["status"] = "success";
        doc["ip"] = IPAddress(setup.ip).toString();
        doc["redirect_delay_ms"] = setup.redirectDelayMs();
        break;
    }
    String json;
    serializeJson(doc, json);
    auto* response = request->beginResponse(200, "application/json", json);
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });

  // PATCH /api/config/creos_key
  server.on("/api/config/creos_key", HTTP_PATCH, [](AsyncWebServerRequest *request){}, NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){
      JsonDocument doc;
      DeserializationError error = deserializeJson(doc, (const char*)data);

      if (!error && doc.containsKey("creos_key")) {
        String key = doc["creos_key"].as<String>();
        nvs_handle_t h;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
          nvs_set_str(h, NVS_KEY_CREOS_KEY, key.c_str());
          nvs_commit(h);
          nvs_close(h);
        }
        request->send(200, "application/json", "{\"status\":\"ok\"}");
        return;
      }

      request->send(400, "application/json", "{\"error\":\"Invalid request\"}");
    }
  );

  // PATCH /api/config/mqtt
  server.on("/api/config/mqtt", HTTP_PATCH, [](AsyncWebServerRequest *request){}, NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){
      #if ENABLE_MQTT
      JsonDocument doc;
      DeserializationError error = deserializeJson(doc, (const char*)data);

      if (!error && doc["mqtt"].is<JsonObject>()) {
        JsonObject mqtt = doc["mqtt"];

        MQTTConfig config;
        config.host = mqtt["host"] | "";
        config.port = mqtt["port"] | DEFAULT_MQTT_PORT;
        config.topic = mqtt["topic"] | "";

        MQTTClient::setConfig(config);
        MQTTClient::saveConfig(*WebAPI::prefs);

        request->send(200, "application/json", "{\"status\":\"ok\"}");
        return;
      }

      request->send(400, "application/json", "{\"error\":\"Invalid request\"}");
      #else
      request->send(503, "application/json", "{\"error\":\"MQTT is disabled\"}");
      #endif
    }
  );

  // GET /api/wifiscan - Simple and reliable WiFi scan
  server.on("/api/wifiscan", HTTP_GET, [](AsyncWebServerRequest *request){
    if (WiFiManager::setupStatus().pending()) {
      request->send(409, "application/json", "{\"error\":\"Wi-Fi setup is in progress\"}");
      return;
    }
    JsonDocument doc;
    JsonArray networks = doc["networks"].to<JsonArray>();

    SerialConsole::println("WiFi scan: Starting...");

    // Just scan - ESP32 can scan in any mode
    int n = WiFi.scanNetworks();
    SerialConsole::println("WiFi scan: Found " + String(n) + " networks");

    if (n < 0) {
      // Scan failed - try once more after a delay
      SerialConsole::println("WiFi scan: First attempt failed, retrying...");
      delay(500);
      n = WiFi.scanNetworks();
      SerialConsole::println("WiFi scan: Retry found " + String(n) + " networks");
    }

    if (n < 0) {
      doc["error"] = "WiFi scan failed";
      doc["status"] = "failed";
      doc["hint"] = "Please try again";
    } else if (n == 0) {
      doc["status"] = "complete";
      doc["count"] = 0;
      doc["message"] = "No networks found";
      doc["hint"] = "Try moving closer to your router";
    } else {
      doc["status"] = "complete";
      doc["count"] = n;
      int validCount = 0;

      for (int i = 0; i < n; i++) {
        String ssid = WiFi.SSID(i);
        int32_t rssi = WiFi.RSSI(i);

        // Skip empty SSIDs
        if (ssid.length() == 0) {
          continue;
        }

        JsonObject net = networks.add<JsonObject>();
        net["ssid"] = ssid;
        net["rssi"] = rssi;
        net["encryption"] = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "open" : "encrypted";
        net["channel"] = WiFi.channel(i);
        validCount++;

        // Log for debugging
        if (validCount <= 5) {
          SerialConsole::println("  [" + String(i) + "] " + ssid + " " + String(rssi) + " dBm");
        }
      }

      doc["returned_count"] = validCount;
      SerialConsole::println("WiFi scan: Returned " + String(validCount) + " valid networks");
    }

    // Clean up
    WiFi.scanDelete();

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  // GET /api/debug/nvs - probe WiFi NVS (namespace ow_wifi, keys ssid/pass). Use after save to see if blob is stored.
  server.on("/api/debug/nvs", HTTP_GET, [](AsyncWebServerRequest *request){
    nvs_handle_t h;
    esp_err_t err = nvs_open("ow_wifi", NVS_READONLY, &h);
    JsonDocument doc;
    doc["nvs_open_ow_wifi"] = (int)err;
    if (err != ESP_OK) {
      String r; serializeJson(doc, r);
      request->send(200, "application/json", r);
      return;
    }
    size_t len = 0;
    esp_err_t blobErr = nvs_get_blob(h, "ssid", NULL, &len);
    doc["ssid_blob_err"] = (int)blobErr;
    doc["ssid_blob_len"] = (int)len;
    len = 0;
    esp_err_t passErr = nvs_get_blob(h, "pass", NULL, &len);
    doc["pass_blob_err"] = (int)passErr;
    doc["pass_blob_len"] = (int)len;
    nvs_close(h);
    String r; serializeJson(doc, r);
    request->send(200, "application/json", r);
  });

  // PATCH /api/system/reboot
  server.on("/api/system/reboot", HTTP_PATCH, [](AsyncWebServerRequest *request){
    request->send(200, "application/json", "{\"status\":\"rebooting\"}");
    delay(1000);
    ESP.restart();
  });

  // PATCH /api/system/clear-wifi - clear WiFi credentials and stop reconnecting
  server.on("/api/system/clear-wifi", HTTP_PATCH, [](AsyncWebServerRequest *request){
    if (WiFiManager::setupStatus().pending()) {
      request->send(409, "application/json", "{\"error\":\"Wi-Fi setup is in progress\"}");
      return;
    }
    Preferences prefs;
    prefs.begin("openwatt", false);
    prefs.remove("wifi_ssid");
    prefs.remove("wifi_password");
    prefs.end();
    WiFi.disconnect();
    request->send(200, "application/json", "{\"status\":\"WiFi credentials cleared\"}");
  });

  // PATCH /api/system/bootloader - try to enter serial bootloader (GPIO0 low + reset). Run esptool right after.
  server.on("/api/system/bootloader", HTTP_PATCH, [](AsyncWebServerRequest *request){
    request->send(200, "application/json", "{\"status\":\"entering_bootloader\",\"message\":\"GPIO0 low + reset. Run esptool within a few seconds.\"}");
    delay(500);
    const int bootPin = 0;  // GPIO0 = BOOT on most ESP32 boards
    pinMode(bootPin, OUTPUT);
    digitalWrite(bootPin, LOW);
    delay(200);
    ESP.restart();
  });

  // POST /api/system/ota-pull - download and flash from URL. Query: url= (e.g. ?url=http://192.0.2.1:28214/firmware.bin)
  server.on("/api/system/ota-pull", HTTP_POST, [](AsyncWebServerRequest *request){
    String url = request->hasParam("url", true) ? request->getParam("url", true)->value() : "";
    if (url.length() == 0) {
      request->send(400, "application/json", "{\"error\":\"missing url (query: url=...)\"}");
      return;
    }
    request->send(202, "application/json", "{\"status\":\"downloading\",\"url\":\"" + url + "\"}");
    OTAClient::downloadAndApplyFromURL(url);
  });

  // PATCH /api/system/check-update
  #if ENABLE_OTA
  server.on("/api/system/check-update", HTTP_PATCH, [](AsyncWebServerRequest *request){
    JsonDocument doc;
    doc["status"] = "checking";
    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);

    // Trigger OTA check (non-blocking, will reboot if update found)
    OTAUpdate::checkUpdate();
  });
  #else
  server.on("/api/system/check-update", HTTP_PATCH, [](AsyncWebServerRequest *request){
    JsonDocument doc;
    doc["status"] = "disabled";
    doc["message"] = "OTA updates are disabled";
    String response;
    serializeJson(doc, response);
    request->send(503, "application/json", response);
  });
  #endif

  // PATCH /api/system/factory_reset
  server.on("/api/system/factory_reset", HTTP_PATCH, [](AsyncWebServerRequest *request){
    WebAPI::prefs->clear();
    request->send(200, "application/json", "{\"status\":\"reset\"}");
    delay(1000);
    ESP.restart();
  });

  // GET /api/knock
  server.on("/api/knock", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send(200, "application/json", "{\"status\":\"alive\"}");
  });

  // Serve Web UI pages
  server.on("/style.css", HTTP_GET, [](AsyncWebServerRequest *request){
    AsyncWebServerResponse *response = request->beginResponse_P(200, "text/css", (const uint8_t*)TEMPLATE_CSS, TEMPLATE_CSS_LEN);
    // Explicitly set headers that help browsers identify the payload properly
    response->addHeader("Cache-Control", "public, max-age=86400");
    response->addHeader("Content-Type", "text/css; charset=utf-8");
    request->send(response);
  });

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    if ((WiFi.getMode() & WIFI_AP) && request->client()->localIP() == WiFi.softAPIP()) {
      request->redirect("/settings");
      return;
    }
    String html = getWebPage("/");
    request->send(200, "text/html", html);
  });

  server.on("/settings", HTTP_GET, [](AsyncWebServerRequest *request){
    String html = getWebPage("/settings");
    request->send(200, "text/html", html);
  });

  server.on("/system", HTTP_GET, [](AsyncWebServerRequest *request){
    String html = getWebPage("/system");
    request->send(200, "text/html", html);
  });

  // GET /api/debug/p1 - Debug P1 serial statistics
  server.on("/api/debug/p1", HTTP_GET, [](AsyncWebServerRequest *request){
    JsonDocument doc;
    doc["serial_port"] = "Serial1";
    doc["rx_pin"] = 21;
    doc["tx_pin"] = 22;
    doc["trigger_pin"] = 25;
    doc["baud_rate"] = 115200;
    doc["bytes_received"] = P1Reader::getBytesReceived();
    doc["telegram_count"] = P1Reader::getTelegramCount();
    doc["meter_connected"] = P1Reader::isConnected();
    doc["last_telegram"] = P1Reader::getLastRawTelegram();

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  server.onNotFound([](AsyncWebServerRequest *request){
    request->send(404, "text/plain", "Not found");
  });
}

void WebAPI::setLatestData(const P1Data& data) {
  latestData = data;
}
