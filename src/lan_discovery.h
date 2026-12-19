#ifndef LAN_DISCOVERY_H
#define LAN_DISCOVERY_H

#include <IPAddress.h>
#include <WiFiClient.h>
#include <stddef.h>
#include <stdint.h>

#include "lan_config.h"
#include "lan_modbus_codec.h"

namespace LanDiscovery {

static constexpr uint16_t POLL_CONNECT_TIMEOUT_MS = 1500u;
static constexpr uint16_t POLL_READ_TIMEOUT_MS = 1500u;
static constexpr uint16_t TIER1_CONNECT_TIMEOUT_MS = 1000u;
static constexpr uint16_t TIER1_READ_TIMEOUT_MS = 1000u;
static constexpr uint16_t TIER2_CONNECT_TIMEOUT_MS = 175u;
static constexpr uint16_t TIER2_READ_TIMEOUT_MS = 1000u;
static constexpr uint32_t DEEP_SCAN_MAX_DURATION_MS = 60000u;

inline uint32_t ipToHostOrder(const IPAddress& ip) {
    return (static_cast<uint32_t>(ip[0]) << 24) |
           (static_cast<uint32_t>(ip[1]) << 16) |
           (static_cast<uint32_t>(ip[2]) << 8) |
           static_cast<uint32_t>(ip[3]);
}

inline IPAddress hostOrderToIp(uint32_t ipHost) {
    return IPAddress(static_cast<uint8_t>((ipHost >> 24) & 0xFFu),
                     static_cast<uint8_t>((ipHost >> 16) & 0xFFu),
                     static_cast<uint8_t>((ipHost >> 8) & 0xFFu),
                     static_cast<uint8_t>(ipHost & 0xFFu));
}

// Re-validates RFC1918 + same-subnet + port allowlist and connects WiFiClient.
// On failure, sets *outErr to "ip_disallowed", "tcp_refused", or "tcp_timeout".
bool connectTarget(WiFiClient& client,
                   uint32_t targetIp,
                   uint16_t port,
                   uint32_t localIp,
                   uint32_t subnetMask,
                   uint16_t connectTimeoutMs,
                   const char** outErr);

// Executes a single read-only Modbus TCP FC03/FC04 transaction on an open WiFiClient.
LanModbusCodec::Status readRegisters(WiFiClient& client,
                                     uint16_t* txIdCounter,
                                     uint8_t unitId,
                                     uint8_t fc,
                                     uint16_t startAddr,
                                     uint16_t count,
                                     uint16_t timeoutMs,
                                     uint16_t* outRegs,
                                     uint8_t* outExceptionCode);

// Tier 1: SMA Speedwire multicast (239.12.255.254:9522), transmitted at 0 ms & 250 ms,
// listening 1500 ms total. Returns count of unique same-subnet responding IPs.
uint8_t discoverSpeedwireIps(uint32_t localIp,
                             uint32_t subnetMask,
                             uint32_t* outIps,
                             uint8_t maxIps,
                             const volatile bool* abortFlag);

// Probes a single host on port 502 (SMA Unit 3 + SunSpec Unit 126).
// Always calls client.stop() before returning.
bool probeModbusDevice(uint32_t targetIp,
                       uint32_t localIp,
                       uint32_t subnetMask,
                       uint16_t connectTimeoutMs,
                       uint16_t readTimeoutMs,
                       bool fromSpeedwire,
                       uint16_t* txIdCounter,
                       LanConfig::DiscoveredDevice* out);

// Reads SMA Unit 3 reg 30057 (U32 serial) for DHCP IP self-healing.
bool readSmaSerial(uint32_t targetIp,
                   uint32_t localIp,
                   uint32_t subnetMask,
                   uint16_t timeoutMs,
                   uint16_t* txIdCounter,
                   char* outSerial,
                   size_t outSerialLen);

// Runs Tier 1 (and optionally Tier 2 bounded /24) LAN discovery scan.
uint8_t runScan(bool deep,
                uint32_t localIp,
                uint32_t subnetMask,
                uint16_t* txIdCounter,
                LanConfig::DiscoveredDevice* outDevices,
                uint8_t maxDevices,
                bool* outTruncated,
                uint32_t* outDurationMs,
                const volatile bool* abortFlag);

}  // namespace LanDiscovery

#endif
