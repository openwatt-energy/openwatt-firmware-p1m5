#pragma once

#include <ArduinoJson.h>
#include <stdint.h>

namespace APIWatchdog {

constexpr uint32_t FailureTimeoutMs = 4 * 60 * 1000;

class FailureWindow {
public:
    bool observe(bool failed, uint32_t now) {
        if (!failed) {
            failing = false;
            return false;
        }
        if (!failing) {
            failing = true;
            firstFailure = now;
        }
        return now - firstFailure >= FailureTimeoutMs;
    }

private:
    bool failing = false;
    uint32_t firstFailure = 0;
};

void begin();
void addDiagnostics(JsonObject system);

}  // namespace APIWatchdog
