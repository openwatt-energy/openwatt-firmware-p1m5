#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <WiFi.h>
#include <Preferences.h>
#include <Arduino.h>

struct WiFiConfig {
  String ssid;
  String password;
  bool apMode;
  String apSSID;
};

enum class WiFiSetupState { Idle, Queued, Disconnecting, Connecting, Success, Failed };

struct WiFiSetupStatus {
  uint32_t id = 0;
  WiFiSetupState state = WiFiSetupState::Idle;
  uint32_t ip = 0;
  uint32_t completedAt = 0;
  bool pending() const;
  uint32_t redirectDelayMs() const;
};

class WiFiManager {
public:
  static void begin(Preferences& prefs, const String& deviceId);
  static void connect(const String& ssid, const String& password);
  static void reconnect(Preferences& prefs);
  static void scanNetworks();
  static bool isConnected();
  static String getIP();
  static String getAPIP();
  static String getConnectedSSID();
  static void saveCredentials(Preferences& prefs, const String& ssid, const String& password);
  /** Prefer this when you have raw buffers (avoids String lifetime issues). */
  static void saveCredentials(Preferences& prefs, const char* ssid, const char* password);
  static WiFiConfig loadCredentials(Preferences& prefs);
  /** Saved SSID from NVS (for API display when not connected). */
  static String getSavedSSID(Preferences& prefs);
  static uint32_t startSetup(const char* ssid, const char* password);
  static WiFiSetupStatus setupStatus();
  /** Check WiFi status and handle connection state machine */
  static void checkStatus(Preferences& prefs);
  /** Enable AP mode (for when user needs to reconfigure) */
  static void enableAP();

private:
  static void start(Preferences& prefs);
  /** Boards with Ethernet: run WiFi only while Ethernet is down. */
  static bool superviseFallback(Preferences& prefs);
};

#endif
