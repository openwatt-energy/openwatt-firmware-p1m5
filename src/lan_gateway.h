#ifndef LAN_GATEWAY_H
#define LAN_GATEWAY_H

#include <Arduino.h>
#include <ArduinoJson.h>

#include "config.h"

#if ENABLE_LAN_GATEWAY

class LanGateway {
public:
    static void begin(const String& deviceId);
    static void loop();

    // Non-blocking (< 10 ms) MQTT command dispatcher for:
    // lan_scan, upsert_lan_device, delete_lan_device, set_lan_devices,
    // get_lan_devices, clear_lan_devices.
    // Returns true if cmd was handled by LanGateway.
    static bool handleCommand(const char* cmd,
                              const String& rawPayload,
                              const JsonDocument& doc);

    // Enqueues a structured error ack to P1M5/{deviceId}/lan/config.
    static void enqueueConfigError(const char* event,
                                   const char* errorCode,
                                   const char* detail);

    // OTA coexistence hooks (called from OTAUpdate::checkUpdate).
    static void pauseForOTA();
    static void resumeAfterOTA();

private:
    static void taskEntry(void* param);
    static void runTaskLoop();
};

#endif  // ENABLE_LAN_GATEWAY

#endif
