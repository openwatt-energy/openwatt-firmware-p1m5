#pragma once

#include "protocol.h"

namespace MarstekCT003 {

// Enables the UDP meter service on demand. No Bluetooth stack is used.
void setEnabled(bool enabled);
bool isEnabled();

// Runtime diagnostics for the settings API. These are independent of the
// configured enabled flag: Wi-Fi may be down or the P1 grid may be stale.
bool isListening();
uint8_t activeBatteryCount();
const char* identity();

// Called by the P1 reader path with a fully merged meter snapshot.
void publishGrid(const Grid& grid, uint32_t now);

}  // namespace MarstekCT003
