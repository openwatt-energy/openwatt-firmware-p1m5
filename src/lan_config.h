#ifndef LAN_CONFIG_H
#define LAN_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "lan_modbus_codec.h"

namespace LanConfig {

static constexpr uint32_t CONFIG_MAGIC = 0x4F574C47u;  // "OWLG"
static constexpr uint8_t CONFIG_VERSION = 1u;
static constexpr uint8_t MAX_DEVICES = 4u;
static constexpr uint8_t MAX_REGS_PER_DEVICE = 16u;
static constexpr uint8_t MAX_DISCOVERED_DEVICES = 16u;
static constexpr size_t MAX_PAYLOAD_BYTES = 3584u;
static constexpr size_t MAX_TELEMETRY_BYTES = 1024u;

static constexpr uint16_t DEFAULT_PORT = 502u;
static constexpr uint16_t DEFAULT_INTERVAL_S = 15u;
static constexpr uint16_t MIN_INTERVAL_S = 10u;
static constexpr uint16_t MAX_INTERVAL_S = 3600u;

struct RegDef {
    float scale;        // finite, non-zero
    uint16_t addr;      // 0..65535
    uint8_t fc;         // 3 or 4 only
    uint8_t count;      // 1, 2, or 4
    uint8_t type;       // LanModbusCodec::RegType
    char key[24];       // 1..23 chars + NUL
};

struct DeviceConfig {
    uint32_t ip;        // host-order IPv4
    uint16_t port;      // 502 or 1024..65535
    uint16_t interval_s;
    uint8_t unit_id;    // 0..255
    uint8_t reg_count;  // 1..16
    uint8_t reserved[2];
    char sub_id[33];    // 4..32 chars + NUL
    char adapter[25];   // 2..24 chars + NUL
    char serial[21];    // 0..20 chars + NUL
    uint8_t pad[1];
    RegDef regs[MAX_REGS_PER_DEVICE];
};

struct GatewayConfig {
    uint32_t magic;
    uint8_t version;
    uint8_t device_count;  // 0..4
    uint16_t reserved;
    DeviceConfig devices[MAX_DEVICES];
    uint32_t crc32;
};

struct ParseResult {
    bool ok;
    const char* errorCode;
    char detail[96];
};

struct DiscoveredDevice {
    uint32_t ip;
    uint16_t port;
    uint8_t unit_id;      // 3 (SMA), 126 (SunSpec), or 0 (omitted)
    bool modbus;
    bool has_model_id;
    uint32_t model_id;
    bool has_sunspec;
    bool sunspec;
    char proto[12];       // "sma", "sunspec", "modbus_tcp"
    char serial[21];
};

// Computes IEEE 802.3 CRC32 (uses ROM esp_crc32_le on ESP32).
uint32_t computeCrc32(const uint8_t* data, size_t len);

// Initializes a clean, zeroed empty GatewayConfig with valid header & CRC32.
void initEmpty(GatewayConfig* cfg);

// Sets magic/version and writes CRC32 footer.
void finalizeCrc(GatewayConfig* cfg);

// Verifies magic, version, CRC32, and structural invariants of an NVS blob.
bool validateBlob(const GatewayConfig* cfg);

// Atomically parses and validates a `set_lan_devices` JSON command payload.
// On failure, returns ok=false with enumerated errorCode and human detail;
// caller must leave existing config untouched.
ParseResult parseSetLanDevices(const char* json,
                               size_t len,
                               uint32_t localIp,
                               uint32_t subnetMask,
                               GatewayConfig* outCfg);

// Serializes `P1M5/{id}/lan/config` success snapshot (auto-omits `regs` with
// `"regs_omitted": true` if full JSON would exceed MAX_PAYLOAD_BYTES).
size_t serializeConfigSnapshot(const GatewayConfig& cfg,
                               const uint16_t fails[MAX_DEVICES],
                               const char* dongleId,
                               uint32_t ts,
                               uint32_t freeHeap,
                               const char* event,
                               char* outBuf,
                               size_t outBufSize);

// Serializes `P1M5/{id}/lan/config` validation/storage error ack.
size_t serializeConfigError(const char* dongleId,
                            uint32_t ts,
                            const char* event,
                            const char* errorCode,
                            const char* detail,
                            char* outBuf,
                            size_t outBufSize);

// Serializes `P1M5/{id}/lan/{sub_id}/telemetry` offline pulse.
size_t serializeTelemetryOffline(const DeviceConfig& dev,
                                 uint32_t ts,
                                 const char* errCode,
                                 char* outBuf,
                                 size_t outBufSize);

// Serializes `P1M5/{id}/lan/{sub_id}/telemetry` online reading from decoded values.
// Only entries with hasValue[i] == true and !values[i].isNan are emitted.
size_t serializeTelemetryOnline(const DeviceConfig& dev,
                                uint32_t ts,
                                const LanModbusCodec::DecodedValue* values,
                                const bool* hasValue,
                                char* outBuf,
                                size_t outBufSize);

// Serializes `P1M5/{id}/lan/discovered` scan result (enforcing MAX_PAYLOAD_BYTES
// and setting `"truncated": true` if entries had to be dropped to fit).
size_t serializeDiscovered(const char* dongleId,
                           uint32_t ts,
                           const char* reqId,
                           const char* status,
                           bool deep,
                           uint32_t durationMs,
                           const char* subnetCidr,
                           bool truncated,
                           const DiscoveredDevice* devices,
                           uint8_t deviceCount,
                           uint32_t retryAfterS,
                           char* outBuf,
                           size_t outBufSize);

}  // namespace LanConfig

#endif
