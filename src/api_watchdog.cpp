#include "api_watchdog.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <atomic>
#include <esp_attr.h>
#include <esp_system.h>

#include "serial_console.h"

namespace APIWatchdog {
namespace {

constexpr uint32_t ProbeIntervalMs = 15000;
constexpr uint16_t ProbeTimeoutMs = 3000;
constexpr uint32_t RestartMarker = 0x41504957;
RTC_NOINIT_ATTR uint32_t restartMarker;

std::atomic<uint32_t> successfulChecks{0};
std::atomic<uint32_t> consecutiveFailures{0};
std::atomic<bool> running{false};
std::atomic<bool> restartedAPI{false};

bool respondsOn(IPAddress address) {
    WiFiClient client;
    HTTPClient http;
    http.setConnectTimeout(ProbeTimeoutMs);
    http.setTimeout(ProbeTimeoutMs);
    if (!http.begin(client, address.toString(), 80, "/api/v1/data")) {
        return false;
    }

    bool responded = false;
    if (http.GET() == HTTP_CODE_OK && http.getSize() > 0 && http.getSize() <= 4096) {
        JsonDocument data;
        responded = !deserializeJson(data, http.getString()) && data.is<JsonObject>();
    }
    http.end();
    return responded;
}

void task(void*) {
    FailureWindow failures;
    TickType_t lastWake = xTaskGetTickCount();
    for (;;) {
        const IPAddress address = WiFi.localIP();
        const bool online = WiFi.status() == WL_CONNECTED && address != IPAddress();
        const bool responded = online && respondsOn(address);
        // A station disconnect or DHCP address change belongs to WiFi recovery.
        const bool sameNetwork = online && WiFi.status() == WL_CONNECTED
            && WiFi.localIP() == address;

        if (responded || !sameNetwork) {
            consecutiveFailures.store(0);
            if (responded) ++successfulChecks;
        } else {
            ++consecutiveFailures;
        }
        if (failures.observe(sameNetwork && !responded, millis())) {
            restartMarker = RestartMarker;
            ESP.restart();
        }
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(ProbeIntervalMs));
    }
}

}  // namespace

void begin() {
    restartedAPI.store(esp_reset_reason() == ESP_RST_SW && restartMarker == RestartMarker);
    restartMarker = 0;
    if (restartedAPI.load()) {
        SerialConsole::println("[API watchdog] Restarted after 4 minutes without an API response");
    }
    running.store(xTaskCreate(task, "api_watchdog", 5120, nullptr, 1, nullptr) == pdPASS);
    if (!running.load()) {
        SerialConsole::println("[API watchdog] Task creation failed");
    }
}

void addDiagnostics(JsonObject system) {
    JsonObject health = system["api_watchdog"].to<JsonObject>();
    health["running"] = running.load();
    health["successful_checks"] = successfulChecks.load();
    health["consecutive_failures"] = consecutiveFailures.load();
    health["restarted_api"] = restartedAPI.load();
}

}  // namespace APIWatchdog
