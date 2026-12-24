#include "wifi_manager.h"
#include "serial_console.h"
#include "config.h"
#include "board.h"
#include "net_link.h"
#include <Preferences.h>
#include <cstring>
#include <nvs.h>
#include <esp_system.h>
#include <esp_wifi.h>
#ifdef MDNS_LAN_HOSTNAME
#include <ESPmDNS.h>
#endif

// WiFi credentials stored using Preferences API (more reliable than direct NVS)
#define PREFS_NAMESPACE "openwatt"
#define PREFS_KEY_WIFI_SSID "wifi_ssid"
#define PREFS_KEY_WIFI_PASS "wifi_password"

// WiFi connection state
static bool wifiConnected = false;
static bool apEnabled = true;
static bool wifiStarted = false;  // Stays false while Ethernet carries the traffic
static int connectAttempts = 0;
static unsigned long connectStartTime = 0;
static unsigned long apEnabledStartTime = 0;

// Configure EU (Belgium) WiFi regulatory domain so 2.4 GHz channels 1-13 are
// actively scanned and connectable (fixes EU/Proximus routers on channels 12-13).
// Must be called after esp_wifi_init() (triggered by WiFi.mode(...)) and before
// softAP(), begin(), or scanNetworks().
static void configureWiFiCountry() {
  esp_err_t err = esp_wifi_set_country_code("BE", false);
  if (err != ESP_OK) {
    SerialConsole::println("WARNING: Failed to set WiFi country code to BE: err=" + String((int)err));
    return;
  }

  SerialConsole::println("WiFi country code set to BE (channels 1-13, manual policy)");

  wifi_country_t country = {};
  if (esp_wifi_get_country(&country) == ESP_OK) {
    char cc[3] = { country.cc[0], country.cc[1], '\0' };
    SerialConsole::println(
      "  WiFi regulatory domain: cc=" + String(cc) +
      " schan=" + String(country.schan) +
      " nchan=" + String(country.nchan) +
      " policy=" + String(country.policy == WIFI_COUNTRY_POLICY_MANUAL ? "manual" : "auto")
    );
  }
}

namespace {
constexpr uint32_t setupTimeoutMs = 30000;
constexpr uint32_t successApHoldMs = 10000;
constexpr uint32_t failedApHoldMs = 30000;

#ifdef MDNS_LAN_HOSTNAME
void updateLanHostname(uint32_t ip) {
  static uint32_t advertisedIp = 0;
  if (advertisedIp == ip) return;

  if (advertisedIp) {
    if (mdns_delegate_hostname_remove(MDNS_LAN_HOSTNAME) != ESP_OK) return;
    advertisedIp = 0;
  }
  if (!ip) return;

  mdns_ip_addr_t address{};
  address.addr.type = ESP_IPADDR_TYPE_V4;
  address.addr.u_addr.ip4.addr = ip;
  if (mdns_delegate_hostname_add(MDNS_LAN_HOSTNAME, &address) == ESP_OK) {
    advertisedIp = ip;
    SerialConsole::println("[mDNS] http://" MDNS_LAN_HOSTNAME ".local/ -> " +
                           IPAddress(ip).toString());
  }
}
#endif

struct SetupCredentials {
  char ssid[33];
  char password[65];
};

portMUX_TYPE setupLock = portMUX_INITIALIZER_UNLOCKED;
WiFiSetupStatus setupProgress;
SetupCredentials setupCredentials{};
uint32_t setupStartedAt = 0;

void completeSetup(WiFiSetupState state, uint32_t ip = 0) {
  const uint32_t now = millis();
  portENTER_CRITICAL(&setupLock);
  setupProgress.state = state;
  setupProgress.ip = ip;
  setupProgress.completedAt = now;
  memset(&setupCredentials, 0, sizeof(setupCredentials));
  portEXIT_CRITICAL(&setupLock);
}

bool checkSetup(Preferences& prefs, const WiFiSetupStatus& current, wl_status_t status, uint32_t now) {
  if (!current.pending()) return false;

  if (current.state == WiFiSetupState::Queued) {
    portENTER_CRITICAL(&setupLock);
    setupProgress.state = WiFiSetupState::Disconnecting;
    portEXIT_CRITICAL(&setupLock);

    if (NetLink::ethernetUp()) {
      // The page is served over Ethernet: try the credentials without opening
      // the setup access point. WiFi may be off, so bring the station up.
      if (WiFi.getMode() == WIFI_OFF) {
        WiFi.mode(WIFI_STA);
        WiFi.setAutoReconnect(false);
        configureWiFiCountry();
      }
      wifiStarted = true;
    } else if (!apEnabled) {
      WiFiManager::enableAP();
    }
    esp_wifi_scan_stop();
    WiFi.disconnect();
    wifiConnected = false;
    connectAttempts = 0;
    setupStartedAt = millis();
    return true;
  }

  if (current.state == WiFiSetupState::Disconnecting) {
    // Arduino's WiFi.begin can reuse an existing association to the same SSID.
    // Wait for the disconnect event so the submitted password is tested.
    if (status != WL_CONNECTED) {
      portENTER_CRITICAL(&setupLock);
      setupProgress.state = WiFiSetupState::Connecting;
      portEXIT_CRITICAL(&setupLock);

      setupStartedAt = millis();
      if (esp_wifi_set_storage(WIFI_STORAGE_RAM) == ESP_OK) {
        WiFi.begin(setupCredentials.ssid, setupCredentials.password);
        return true;
      }
    } else if (now - setupStartedAt < 4000) {
      return true;
    }
  } else {
    const uint32_t ip = WiFi.localIP();
    if (status == WL_CONNECTED && ip && WiFi.SSID() == setupCredentials.ssid) {
      const auto previous = WiFiManager::loadCredentials(prefs);
      WiFiManager::saveCredentials(prefs, setupCredentials.ssid, setupCredentials.password);
      if (prefs.getString(PREFS_KEY_WIFI_SSID) == setupCredentials.ssid &&
          prefs.getString(PREFS_KEY_WIFI_PASS) == setupCredentials.password) {
        completeSetup(WiFiSetupState::Success, ip);
        return true;
      }
      WiFiManager::saveCredentials(prefs, previous.ssid, previous.password);
    } else if (now - setupStartedAt < setupTimeoutMs) {
      return true;
    }
  }

  WiFi.disconnect();
  apEnabledStartTime = millis();
  completeSetup(WiFiSetupState::Failed);
  WiFiManager::reconnect(prefs);
  return true;
}
}  // namespace

bool WiFiSetupStatus::pending() const {
  return state == WiFiSetupState::Queued || state == WiFiSetupState::Disconnecting ||
         state == WiFiSetupState::Connecting;
}

uint32_t WiFiSetupStatus::redirectDelayMs() const {
  const uint32_t elapsed = millis() - completedAt;
  return elapsed < successApHoldMs ? successApHoldMs - elapsed : 0;
}

uint32_t WiFiManager::startSetup(const char* ssid, const char* password) {
  uint32_t id = 0;
  portENTER_CRITICAL(&setupLock);
  if (!setupProgress.pending()) {
    id = setupProgress.id + 1;
    if (!id) id = 1;
    setupProgress = WiFiSetupStatus{};
    setupProgress.id = id;
    setupProgress.state = WiFiSetupState::Queued;
    strlcpy(setupCredentials.ssid, ssid, sizeof(setupCredentials.ssid));
    strlcpy(setupCredentials.password, password, sizeof(setupCredentials.password));
  }
  portEXIT_CRITICAL(&setupLock);
  return id;
}

WiFiSetupStatus WiFiManager::setupStatus() {
  portENTER_CRITICAL(&setupLock);
  const auto status = setupProgress;
  portEXIT_CRITICAL(&setupLock);
  return status;
}

void WiFiManager::begin(Preferences& prefs, const String& deviceId) {
#if BOARD_HAS_ETHERNET
  if (NetLink::waitForEthernet(4000, 12000)) {
    SerialConsole::println("Ethernet is up, WiFi stays off as fallback");
    return;
  }
  SerialConsole::println("No Ethernet connection, falling back to WiFi");
#endif
  start(prefs);
}

void WiFiManager::start(Preferences& prefs) {
  SerialConsole::println("Starting WiFi...");
  wifiStarted = true;
  apEnabled = true;

  // Configure WiFi for maximum performance
  WiFi.setSleep(false);  // Disable light sleep for stable connection
  WiFi.setAutoReconnect(false);  // We handle reconnect ourselves
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);  // Scan all channels before connecting
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);  // Connect to strongest signal

  // Load saved credentials
  WiFiConfig config = loadCredentials(prefs);

  // Set AP SSID with format: SolisEco-P1XXXXXX
  uint8_t mac[6];
  esp_efuse_mac_get_default(mac);
  char apName[32];
  sprintf(apName, "%s-P1%02X%02X%02X", AP_SSID_PREFIX, mac[3], mac[4], mac[5]);
  String apSSID = String(apName);

  // Check if we have credentials
  if (config.ssid.length() > 0) {
    // Start in AP+STA mode, try to connect
    SerialConsole::println("Starting AP+STA mode...");
    SerialConsole::println("  AP SSID: " + apSSID);
    WiFi.mode(WIFI_AP_STA);
    configureWiFiCountry();
    WiFi.softAP(apSSID.c_str(), NULL);  // Open AP

    // Set static IP for AP
    IPAddress localIP(192, 168, 4, 1);
    IPAddress gateway(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);
    WiFi.softAPConfig(localIP, gateway, subnet);

    SerialConsole::println("AP mode started");
    SerialConsole::println("  AP IP: " + WiFi.softAPIP().toString());

    // Try to connect
    SerialConsole::println("Connecting to: " + config.ssid);
    WiFi.begin(config.ssid.c_str(), config.password.c_str());
    connectAttempts = 1;
    connectStartTime = millis();
    SerialConsole::println("WiFi connection attempt started (non-blocking)");
  } else {
    // No credentials - AP only
    SerialConsole::println("No saved WiFi credentials, starting AP only...");
    WiFi.mode(WIFI_AP);
    configureWiFiCountry();
    WiFi.softAP(apSSID.c_str(), NULL);  // Open AP

    // Set static IP for AP
    IPAddress localIP(192, 168, 4, 1);
    IPAddress gateway(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);
    WiFi.softAPConfig(localIP, gateway, subnet);

    SerialConsole::println("AP mode started");
    SerialConsole::println("  AP IP: " + WiFi.softAPIP().toString());
    apEnabled = true;
    wifiConnected = false;
  }
}

void WiFiManager::connect(const String& ssid, const String& password) {
  WiFi.begin(ssid.c_str(), password.c_str());
  connectAttempts = 1;
  connectStartTime = millis();
}

void WiFiManager::reconnect(Preferences& prefs) {
  WiFiConfig config = loadCredentials(prefs);
  if (config.ssid.length() > 0) {
    SerialConsole::println("WiFi: Reconnecting to: " + config.ssid);
    WiFi.disconnect();
    delay(200);
    WiFi.begin(config.ssid.c_str(), config.password.c_str());
    connectAttempts = 1;
    connectStartTime = millis();
  }
}

void WiFiManager::scanNetworks() {
  WiFi.scanNetworks(true, true);  // async, show_hidden=false
}

bool WiFiManager::isConnected() {
  return WiFi.status() == WL_CONNECTED;
}

String WiFiManager::getIP() {
  if (WiFi.status() == WL_CONNECTED) {
    return WiFi.localIP().toString();
  }
  return "";
}

String WiFiManager::getAPIP() {
  return WiFi.softAPIP().toString();
}

String WiFiManager::getConnectedSSID() {
  if (WiFi.status() == WL_CONNECTED) {
    return WiFi.SSID();
  }
  return "";
}

void WiFiManager::saveCredentials(Preferences& prefs, const String& ssid, const String& password) {
  saveCredentials(prefs, ssid.c_str(), password.c_str());
}

void WiFiManager::saveCredentials(Preferences& prefs, const char* ssid, const char* password) {
  if (!ssid) ssid = "";
  if (!password) password = "";

  SerialConsole::println("Saving WiFi credentials:");
  SerialConsole::println("  SSID: " + String(ssid));
  SerialConsole::println("  Password length: " + String(strlen(password)));

  // Use Preferences directly - more reliable than raw NVS
  prefs.putString(PREFS_KEY_WIFI_SSID, ssid);
  prefs.putString(PREFS_KEY_WIFI_PASS, password);

  // Verify save worked
  String verifySSID = prefs.getString(PREFS_KEY_WIFI_SSID, "");
  if (verifySSID == String(ssid)) {
    SerialConsole::println("SUCCESS: WiFi credentials saved!");
  } else {
    SerialConsole::println("ERROR: WiFi credentials verification failed!");
  }
}

WiFiConfig WiFiManager::loadCredentials(Preferences& prefs) {
  WiFiConfig config;

  // Try new format first (openwatt namespace)
  config.ssid = prefs.getString(PREFS_KEY_WIFI_SSID, "");
  config.password = prefs.getString(PREFS_KEY_WIFI_PASS, "");

  // If not found, try Xenn format (xenn namespace with string keys)
  if (config.ssid.length() == 0) {
    SerialConsole::println("WiFi: Trying to load from Xenn format (xenn namespace)...");
    nvs_handle_t h;
    esp_err_t err = nvs_open("xenn", NVS_READONLY, &h);
    if (err == ESP_OK) {
      SerialConsole::println("WiFi: Opened xenn namespace successfully");
      size_t len = 0;

      // Try "wifi_ssid" key first (prefixed format)
      if (nvs_get_str(h, "wifi_ssid", NULL, &len) == ESP_OK && len > 0) {
        char* buf = (char*)malloc(len);
        if (buf && nvs_get_str(h, "wifi_ssid", buf, &len) == ESP_OK) {
          config.ssid = String(buf);
          SerialConsole::println("WiFi: Recovered SSID from Xenn format (wifi_ssid)");
        }
        if (buf) free(buf);
      }

      // Fallback to "ssid" key (simple format)
      if (config.ssid.length() == 0) {
        len = 0;
        if (nvs_get_str(h, "ssid", NULL, &len) == ESP_OK && len > 0) {
          char* buf = (char*)malloc(len);
          if (buf && nvs_get_str(h, "ssid", buf, &len) == ESP_OK) {
            config.ssid = String(buf);
            SerialConsole::println("WiFi: Recovered SSID from Xenn format (ssid)");
          }
          if (buf) free(buf);
        }
      }

      // Try "wifi_password" key first (prefixed format)
      len = 0;
      if (nvs_get_str(h, "wifi_password", NULL, &len) == ESP_OK && len > 0) {
        char* buf = (char*)malloc(len);
        if (buf && nvs_get_str(h, "wifi_password", buf, &len) == ESP_OK) {
          config.password = String(buf);
          SerialConsole::println("WiFi: Recovered password from Xenn format (wifi_password)");
        }
        if (buf) free(buf);
      }

      // Fallback to "wifi_pass" key
      if (config.password.length() == 0) {
        len = 0;
        if (nvs_get_str(h, "wifi_pass", NULL, &len) == ESP_OK && len > 0) {
          char* buf = (char*)malloc(len);
          if (buf && nvs_get_str(h, "wifi_pass", buf, &len) == ESP_OK) {
            config.password = String(buf);
            SerialConsole::println("WiFi: Recovered password from Xenn format (wifi_pass)");
          }
          if (buf) free(buf);
        }
      }

      // Save to new format if we recovered anything
      if (config.ssid.length() > 0) {
        saveCredentials(prefs, config.ssid, config.password);
        SerialConsole::println("WiFi: Migrated Xenn credentials to new format");
      } else {
        SerialConsole::println("WiFi: No SSID found in Xenn format");
      }
    } else {
      SerialConsole::println("WiFi: Failed to open wifi-settings namespace, err=" + String(err));
    }
  }

  return config;
}

String WiFiManager::getSavedSSID(Preferences& prefs) {
  return prefs.getString(PREFS_KEY_WIFI_SSID, "");
}

#if BOARD_HAS_ETHERNET
// Turns WiFi off while Ethernet is healthy and back on when it is lost.
// Returns true when the WiFi state machine has nothing to do.
bool WiFiManager::superviseFallback(Preferences& prefs) {
  constexpr unsigned long ETH_LOST_GRACE_MS = 5000;   // Ignore short link flaps
  constexpr unsigned long WIFI_IDLE_OFF_MS = 30000;   // Also leaves time for a scan
  static bool ethWasUp = false;
  static unsigned long ethLostAt = 0;
  static unsigned long wifiIdleSince = 0;
  const unsigned long now = millis();

  if (NetLink::ethernetUp()) {
    const bool settingUp = setupStatus().pending();
    if (!ethWasUp || settingUp || WiFi.getMode() == WIFI_OFF) wifiIdleSince = now;
    ethWasUp = true;
    if (settingUp) return false;  // New credentials are being tried
    if (now - wifiIdleSince >= WIFI_IDLE_OFF_MS && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
      SerialConsole::println("Ethernet is stable, turning WiFi off");
      WiFi.mode(WIFI_OFF);
      wifiStarted = false;
      wifiConnected = false;
      apEnabled = false;
      connectAttempts = 0;
    }
    return true;
  }

  if (ethWasUp) {
    ethWasUp = false;
    ethLostAt = now;
  }
  if (!wifiStarted) {
    if (now - ethLostAt >= ETH_LOST_GRACE_MS) {
      SerialConsole::println("Ethernet lost, starting WiFi fallback");
      start(prefs);
    }
    return true;
  }
  return false;
}
#endif

// Check WiFi status and handle connection state machine
// Call this periodically from main loop
void WiFiManager::checkStatus(Preferences& prefs) {
#ifdef MDNS_LAN_HOSTNAME
  updateLanHostname(static_cast<uint32_t>(NetLink::localIP()));
#endif
#if BOARD_HAS_ETHERNET
  if (superviseFallback(prefs)) return;
#endif
  wl_status_t status = WiFi.status();
  unsigned long now = millis();
  const auto provisioning = setupStatus();
  if (checkSetup(prefs, provisioning, status, now)) return;

  if (status == WL_CONNECTED) {
    if (!wifiConnected) {
      // Just connected!
      wifiConnected = true;
      connectAttempts = 0;
      SerialConsole::println("WiFi connected: " + WiFi.localIP().toString());
      SerialConsole::println("WiFi RSSI: " + String(WiFi.RSSI()) + " dBm");
    }
    // Keep the configuration page reachable long enough to show the result.
    const auto sinceSetup = now - provisioning.completedAt;
    const bool holdAp = (provisioning.state == WiFiSetupState::Success && sinceSetup < successApHoldMs) ||
                        (provisioning.state == WiFiSetupState::Failed && sinceSetup < failedApHoldMs);
    if (apEnabled && !holdAp) {
      SerialConsole::println("WiFi connected, disabling AP...");
      WiFi.softAPdisconnect(true);
      WiFi.mode(WIFI_STA);
      apEnabled = false;
    }
    // Connected - all good
    return;
  }

  // Not connected
  if (wifiConnected) {
    // Was connected, now disconnected
    wifiConnected = false;
    SerialConsole::println("WiFi disconnected, will retry...");
    // Try to reconnect once
    WiFi.disconnect();
    delay(100);
    WiFiConfig config = loadCredentials(prefs);
    if (config.ssid.length() > 0) {
      WiFi.begin(config.ssid.c_str(), config.password.c_str());
      connectAttempts = 1;
      connectStartTime = now;
    }
    return;
  }

  // Was never connected - check if we should retry
  if (connectAttempts > 0 && connectAttempts <= 3) {
    unsigned long elapsed = now - connectStartTime;
    unsigned long timeout = 15000;  // 15 second timeout per attempt

    if (elapsed > timeout) {
      // Timeout - retry with backoff
      SerialConsole::println("WiFi connection timeout, attempt " + String(connectAttempts) + "/3 failed");

      WiFiConfig config = loadCredentials(prefs);
      if (config.ssid.length() > 0 && connectAttempts < 3) {
        connectAttempts++;
        connectStartTime = now;
        unsigned long backoff = 1000 * connectAttempts;  // 1s, 2s, 3s
        SerialConsole::println("WiFi: Retrying in " + String(backoff) + "ms...");
        delay(backoff);
        WiFi.disconnect();
        delay(100);
        WiFi.begin(config.ssid.c_str(), config.password.c_str());
      } else if (connectAttempts >= 3) {
        // All attempts failed - enable AP fallback
        SerialConsole::println("WiFi: All 3 attempts failed, enabling AP fallback");
        WiFi.disconnect();
        delay(100);
        WiFi.mode(WIFI_AP_STA);

        // Get AP SSID
        uint8_t mac[6];
        esp_efuse_mac_get_default(mac);
        char apName[32];
        sprintf(apName, "%s-P1%02X%02X%02X", AP_SSID_PREFIX, mac[3], mac[4], mac[5]);
        WiFi.softAP(apName, NULL);

        IPAddress localIP(192, 168, 4, 1);
        IPAddress gateway(192, 168, 4, 1);
        IPAddress subnet(255, 255, 255, 0);
        WiFi.softAPConfig(localIP, gateway, subnet);

        SerialConsole::println("AP fallback enabled: " + WiFi.softAPIP().toString());
        apEnabled = true;
        apEnabledStartTime = now;
        connectAttempts = 0;  // Stop retrying until 5 mins later
      }
    }
  } else if (apEnabled) {
    // AP Mode - Check if 4 minutes passed (240,000 ms)
    if (now - apEnabledStartTime > 240000) {
      WiFiConfig config = loadCredentials(prefs);
      if (config.ssid.length() > 0) {
        SerialConsole::println("WiFi: AP mode timeout (4 mins). Rebooting to attempt fresh WiFi connection...");
        delay(1000);
        ESP.restart();
      } else {
        // No saved credentials, keep AP mode but reset timer to avoid overflow
        apEnabledStartTime = now;
      }
    }
  }
}

// Enable AP mode (for when user needs to reconfigure)
void WiFiManager::enableAP() {
  uint8_t mac[6];
  esp_efuse_mac_get_default(mac);
  char apName[32];
  sprintf(apName, "%s-P1%02X%02X%02X", AP_SSID_PREFIX, mac[3], mac[4], mac[5]);

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apName, NULL);

  IPAddress localIP(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(localIP, gateway, subnet);

  SerialConsole::println("AP mode enabled: " + WiFi.softAPIP().toString());
  apEnabled = true;
  wifiConnected = false;
  connectAttempts = 0;
}
