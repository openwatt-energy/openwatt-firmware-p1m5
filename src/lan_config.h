#ifndef LAN_CONFIG_H
#define LAN_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "lan_http_codec.h"
#include "lan_modbus_codec.h"

namespace LanConfig {

static constexpr uint32_t LEGACY_CONFIG_MAGIC = 0x4F574C47u;  // "OWLG" (v1.1.0-rc1)
static constexpr uint8_t LEGACY_CONFIG_VERSION = 1u;
static constexpr uint8_t LEGACY_MAX_DEVICES = 4u;

static constexpr uint32_t SLOT_MAGIC = 0x4F574C44u;           // "OWLD" (v1.1.0-rc2)
static constexpr uint8_t SLOT_VERSION = 2u;

static constexpr uint8_t MAX_DEVICES = 8u;
static constexpr uint8_t MAX_REGS_PER_DEVICE = 16u;
static constexpr uint8_t MAX_HTTP_ENDPOINTS = 3u;
static constexpr uint8_t MAX_HTTP_FIELDS = 16u;
static constexpr uint8_t MAX_DISCOVERED_DEVICES = 16u;
static constexpr size_t MAX_PAYLOAD_BYTES = 3584u;
static constexpr size_t MAX_TELEMETRY_BYTES = 1024u;
static constexpr size_t MAX_SLOT_BLOB_BYTES = 1440u;

static constexpr uint16_t DEFAULT_PORT = 502u;
static constexpr uint16_t DEFAULT_HTTP_PORT = 80u;
static constexpr uint16_t DEFAULT_INTERVAL_S = 15u;
static constexpr uint16_t MIN_INTERVAL_S = 10u;
static constexpr uint16_t MAX_INTERVAL_S = 3600u;

enum class Proto : uint8_t {
    ModbusTcp = 0,
    HttpJson = 1,
};

struct RegDef {
    float scale;        // finite, non-zero
    uint16_t addr;      // 0..65535
    uint8_t fc;         // 3 or 4 only
    uint8_t count;      // 1, 2, or 4
    uint8_t type;       // LanModbusCodec::RegType
    char key[24];       // 1..23 chars + NUL
};

struct ModbusData {
    uint8_t unit_id;    // 0..255
    uint8_t reg_count;  // 1..16
    RegDef regs[MAX_REGS_PER_DEVICE];
};

struct HttpData {
    uint8_t endpoint_count;                  // 1..3
    uint8_t field_count;                     // 1..16
    char endpoints[MAX_HTTP_ENDPOINTS][66];  // 2..65 chars + NUL
    LanHttpCodec::HttpFieldSpec fields[MAX_HTTP_FIELDS];
};

struct DeviceConfig {
    uint32_t ip;        // host-order IPv4
    uint16_t port;      // 80, 502, or 1024..65535
    uint16_t interval_s;
    Proto proto;
    char sub_id[33];    // 4..32 chars + NUL
    char adapter[25];   // 2..24 chars + NUL
    char serial[21];    // 0..20 chars + NUL
    union {
        ModbusData modbus;
        HttpData http;
    };
};

// Sparse 1:1 slot table in RAM: slot s (0..7) maps directly to NVS key "lan_d{s}".
struct GatewayConfig {
    bool active[MAX_DEVICES];
    DeviceConfig devices[MAX_DEVICES];

    uint8_t activeCount() const;
    int findSlotBySubId(const char* subId) const;
    int findFirstFreeSlot() const;
};

// Exact v1.1.0-rc1 NVS layout for automatic one-time migration from "lan_cfg".
struct LegacyDeviceConfigV1 {
    uint32_t ip;
    uint16_t port;
    uint16_t interval_s;
    uint8_t unit_id;
    uint8_t reg_count;
    uint8_t reserved[2];
    char sub_id[33];
    char adapter[25];
    char serial[21];
    uint8_t pad[1];
    RegDef regs[MAX_REGS_PER_DEVICE];
};

struct LegacyGatewayConfigV1 {
    uint32_t magic;
    uint8_t version;
    uint8_t device_count;
    uint16_t reserved;
    LegacyDeviceConfigV1 devices[LEGACY_MAX_DEVICES];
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
    uint8_t unit_id;      // 3 (SMA), 1 or 126 (SunSpec), or 0 (omitted)
    bool modbus;
    bool http;
    bool has_model_id;
    uint32_t model_id;
    bool has_api_version;
    uint32_t api_version;
    bool has_sunspec;
    bool sunspec;
    char proto[12];       // "sma", "sunspec", "modbus_tcp", "tesla_wc3", "soliseco", "fronius"
    char serial[21];
    char model_name[33];
    char part_number[25];
    char fw_version[33];
};

const char* protoToString(Proto p);
bool parseProto(const char* s, Proto* out);

// Computes IEEE 802.3 CRC32 (uses ROM esp_crc32_le on ESP32).
uint32_t computeCrc32(const uint8_t* data, size_t len);

// Initializes a clean, zeroed empty sparse GatewayConfig.
void initEmpty(GatewayConfig* cfg);

// Validates structural and security invariants of a single DeviceConfig.
bool validateDeviceConfig(const DeviceConfig* dev);

// Compact variable-length packed binary encoding per NVS slot ("lan_d0".."lan_d7") + CRC32.
size_t encodeSlotBlob(const DeviceConfig& dev, uint8_t* outBuf, size_t outCap);
bool decodeSlotBlob(const uint8_t* blob, size_t blobLen, DeviceConfig* outDev);

// Validates and migrates a v1.1.0-rc1 "lan_cfg" blob into sparse GatewayConfig slots 0..3.
bool migrateLegacyV1Blob(const uint8_t* raw, size_t rawLen, GatewayConfig* outCfg);

// Atomically parses and validates a `set_lan_devices` JSON command payload (0..8 devices).
ParseResult parseSetLanDevices(const char* json,
                               size_t len,
                               uint32_t localIp,
                               uint32_t subnetMask,
                               GatewayConfig* outCfg);

// Atomically parses and validates an `upsert_lan_device` JSON command payload (1 device).
ParseResult parseUpsertLanDevice(const char* json,
                                 size_t len,
                                 uint32_t localIp,
                                 uint32_t subnetMask,
                                 DeviceConfig* outDev);

// Parses and validates a `delete_lan_device` JSON command payload (`sub_id`).
ParseResult parseDeleteLanDevice(const char* json,
                                 size_t len,
                                 char* outSubId,
                                 size_t outSubIdCap);

// Serializes `P1M5/{id}/lan/config` success snapshot (auto-omits regs/endpoints/fields with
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

// Serializes `P1M5/{id}/lan/{sub_id}/telemetry` online Modbus reading.
size_t serializeTelemetryOnline(const DeviceConfig& dev,
                                uint32_t ts,
                                const LanModbusCodec::DecodedValue* values,
                                const bool* hasValue,
                                char* outBuf,
                                size_t outBufSize);

// Serializes `P1M5/{id}/lan/{sub_id}/telemetry` online HTTP JSON reading.
size_t serializeTelemetryHttpOnline(const DeviceConfig& dev,
                                    uint32_t ts,
                                    const LanHttpCodec::ExtractedValue* values,
                                    const bool* hasValue,
                                    char* outBuf,
                                    size_t outBufSize);

// Serializes `P1M5/{id}/lan/discovered` scan result (enforcing MAX_PAYLOAD_BYTES).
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
