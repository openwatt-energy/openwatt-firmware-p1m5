#ifndef OTA_UPDATE_H
#define OTA_UPDATE_H

#include <Arduino.h>

class OTAUpdate {
public:
  static void begin(const String& deviceSerial, const String& currentVersion);
  static void loop();
  /** Queue work for loop(). Web handlers must use these: a transfer inside the
      async_tcp task starves its watchdog and reboots the device. */
  static void requestCheck();
  static void requestPull(const String& url);
  static bool checkUpdate();  // Manual check (can be called from API)
  
private:
  static String deviceSerial;
  static String currentVersion;
  static unsigned long lastCheckTime;
  static const unsigned long CHECK_INTERVAL_MS = 60 * 60 * 1000;  // 1 hour
};

#endif
