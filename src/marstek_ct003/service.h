#pragma once

#include "protocol.h"

namespace MarstekCT003 {

// The caller supplies committed readings and network state. The service does
// not own the meter, Wi-Fi provisioning, or any of the existing HTTP services.
struct Network {
  uint32_t ip = 0; // zero while offline; accepts Wi-Fi or Ethernet IPv4
  int8_t rssi = 0;  // zero for Ethernet
  char ssid[33]{};
};

constexpr uint32_t GridTimeoutMs = 10000;
void begin();
void publishGrid(const Grid& grid, uint32_t now);
void loop(const Network& network, uint32_t now);

} // namespace MarstekCT003
