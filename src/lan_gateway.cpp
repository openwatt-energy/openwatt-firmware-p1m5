#include "lan_gateway.h"

#if ENABLE_LAN_GATEWAY

#include <WiFi.h>
#include <WiFiClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <new>
#include <nvs.h>
#include <stdio.h>
#include <string.h>

#include "debug_logger.h"
#include "lan_config.h"
#include "lan_discovery.h"
#include "lan_http_codec.h"
#include "lan_modbus_codec.h"
#include "lan_security.h"
#include "led_handler.h"
#if ENABLE_MQTT
#include "mqtt_client.h"
#endif

namespace {

static constexpr uint32_t SHALLOW_SCAN_COOLDOWN_MS = 15000u;
static constexpr uint32_t DEEP_SCAN_COOLDOWN_MS = 60000u;
static constexpr uint32_t OFFLINE_PULSE_INTERVAL_MS = 60000u;
static constexpr uint32_t HEAL_COOLDOWN_MS = 300000u;
static constexpr uint16_t HEAL_TRIGGER_FAILS = 3u;
static constexpr uint16_t OFFLINE_BACKOFF_INTERVAL_S = 60u;
static constexpr size_t OUTBOX_CAPACITY = 4u;
static constexpr uint32_t GATEWAY_TASK_STACK_BYTES = 6144u;
static constexpr UBaseType_t GATEWAY_TASK_PRIORITY = 1u;  // Strictly < P1_Reader (3)

struct DeviceRuntime {
    uint16_t fails;
    bool hasPolled;
    uint32_t lastPollMs;
    bool hasSentOfflinePulse;
    uint32_t lastOfflinePulseMs;
    bool hasHealedOnce;
    uint32_t lastHealMs;
};

struct OutboxItem {
    String topic;
    String payload;
};

struct ModbusPollScratch {
    LanModbusCodec::RegSpan spans[LanConfig::MAX_REGS_PER_DEVICE];
    LanModbusCodec::DecodedValue values[LanConfig::MAX_REGS_PER_DEVICE];
    bool hasValue[LanConfig::MAX_REGS_PER_DEVICE];
    uint16_t regBuf[LanModbusCodec::MAX_BATCH_REGS];
};

struct HttpPollScratch {
    LanHttpCodec::ExtractedValue values[LanConfig::MAX_HTTP_FIELDS];
    bool hasValue[LanConfig::MAX_HTTP_FIELDS];
};

// Task-exclusive scratch buffers (owned solely by the single LAN_Gateway task).
// Poll and scan execute sequentially in runTaskLoop() and never overlap;
// httpBody, scanOutBuf, and telBuf never overlap in time either.
struct PollScratch {
    LanConfig::DeviceConfig devCopy;
    union {
        ModbusPollScratch modbus;
        HttpPollScratch http;
    };
    uint32_t healIps[LanConfig::MAX_DISCOVERED_DEVICES];
};

struct ScanScratch {
    LanConfig::DiscoveredDevice found[LanConfig::MAX_DISCOVERED_DEVICES];
};

struct TaskWorkBuffers {
    union {
        char httpBody[LanHttpCodec::MAX_HTTP_BODY_BYTES + 1u];
        char scanOutBuf[LanConfig::MAX_PAYLOAD_BYTES + 1u];
        char telBuf[LanConfig::MAX_TELEMETRY_BYTES + 1u];
    };
    char httpHdr[LanHttpCodec::MAX_HTTP_HEADER_BYTES + 1u];
    union {
        PollScratch poll;
        ScanScratch scan;
    };
};

static TaskWorkBuffers g_taskWork;

SemaphoreHandle_t g_mutex = nullptr;
TaskHandle_t g_taskHandle = nullptr;
String g_deviceId;

LanConfig::GatewayConfig g_config;
DeviceRuntime g_runtime[LanConfig::MAX_DEVICES];
uint32_t g_configGen = 0u;
uint16_t g_txIdCounter = 0u;

// Outbox ring buffer drained exclusively in Arduino loop()
OutboxItem g_outbox[OUTBOX_CAPACITY];
size_t g_outboxHead = 0u;
size_t g_outboxCount = 0u;

// Scan state
bool g_scanPending = false;
bool g_scanInProgress = false;
bool g_pendingScanDeep = false;
LanDiscovery::ScanScope g_pendingScanScope = LanDiscovery::ScanScope::All;
char g_pendingScanReqId[25] = {0};
bool g_hasAnyScan = false;
uint32_t g_lastAnyScanEndMs = 0u;
bool g_hasDeepScan = false;
uint32_t g_lastDeepScanEndMs = 0u;

// OTA pause flag
volatile bool g_otaPaused = false;

void formatSlotKey(uint8_t slot, char out[8]) {
    snprintf(out, 8u, "%s%u", NVS_KEY_LAN_SLOT_PREFIX, static_cast<unsigned>(slot));
}

bool isPausedForOta() {
    return g_otaPaused || (LEDHandler::getStatus() == LEDStatus::OTA_IN_PROGRESS);
}

bool isScanPending() {
    bool pending = false;
    if (g_mutex && xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        pending = g_scanPending;
        xSemaphoreGive(g_mutex);
    }
    return pending;
}

void finishScanState(bool recordCooldown, bool deep, uint32_t endMs) {
    // Retry until g_mutex is acquired so g_scanInProgress can never wedge true.
    while (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    g_scanInProgress = false;
    if (recordCooldown) {
        g_hasAnyScan = true;
        g_lastAnyScanEndMs = endMs;
        if (deep) {
            g_hasDeepScan = true;
            g_lastDeepScanEndMs = endMs;
        }
    }
    xSemaphoreGive(g_mutex);
}

void resetRuntimeAll() {
    memset(g_runtime, 0, sizeof(g_runtime));
}

bool enqueueMqtt(const String& topic, const char* payload, size_t payloadLen) {
    if (!g_mutex || !payload || payloadLen == 0u ||
        payloadLen > LanConfig::MAX_PAYLOAD_BYTES) {
        return false;
    }
    if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    if (g_outboxCount == OUTBOX_CAPACITY) {
        // Drop oldest slot to keep heap strictly bounded
        g_outbox[g_outboxHead].topic = "";
        g_outbox[g_outboxHead].payload = "";
        g_outboxHead = (g_outboxHead + 1u) % OUTBOX_CAPACITY;
        --g_outboxCount;
    }
    const size_t tail = (g_outboxHead + g_outboxCount) % OUTBOX_CAPACITY;
    g_outbox[tail].topic = topic;
    g_outbox[tail].payload = String(payload);
    ++g_outboxCount;
    xSemaphoreGive(g_mutex);
    return true;
}

void getWifiLocalNet(uint32_t* outIp, uint32_t* outMask) {
    if (WiFi.status() == WL_CONNECTED) {
        *outIp = LanDiscovery::ipToHostOrder(WiFi.localIP());
        *outMask = LanDiscovery::ipToHostOrder(WiFi.subnetMask());
    } else {
        *outIp = 0u;
        *outMask = 0u;
    }
}

esp_err_t eraseNvsKeyIfPresent(nvs_handle_t h, const char* key) {
    esp_err_t e = nvs_erase_key(h, key);
    return (e == ESP_ERR_NVS_NOT_FOUND) ? ESP_OK : e;
}

bool saveSlotToNvs(uint8_t slot, const LanConfig::DeviceConfig& dev) {
    if (slot >= LanConfig::MAX_DEVICES) {
        return false;
    }
    auto* blob = new (std::nothrow) uint8_t[LanConfig::MAX_SLOT_BLOB_BYTES];
    if (!blob) {
        return false;
    }
    const size_t blobLen =
        LanConfig::encodeSlotBlob(dev, blob, LanConfig::MAX_SLOT_BLOB_BYTES);
    if (blobLen == 0u) {
        delete[] blob;
        return false;
    }

    char key[8];
    formatSlotKey(slot, key);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, key, blob, blobLen);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    delete[] blob;
    if (err != ESP_OK) {
        LOG_ERROR(MODULE_LAN, "NVS save %s err %d", key, static_cast<int>(err));
    }
    return err == ESP_OK;
}

bool eraseSlotFromNvs(uint8_t slot) {
    if (slot >= LanConfig::MAX_DEVICES) {
        return false;
    }
    char key[8];
    formatSlotKey(slot, key);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = eraseNvsKeyIfPresent(h, key);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err == ESP_OK;
}

bool saveAllSlotsToNvs(const LanConfig::GatewayConfig* cfg) {
    uint8_t* blob = nullptr;
    if (cfg) {
        blob = new (std::nothrow) uint8_t[LanConfig::MAX_SLOT_BLOB_BYTES];
        if (!blob) {
            return false;
        }
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        char key[8];
        for (uint8_t s = 0u; s < LanConfig::MAX_DEVICES && err == ESP_OK; ++s) {
            formatSlotKey(s, key);
            if (cfg && cfg->active[s]) {
                const size_t blobLen = LanConfig::encodeSlotBlob(
                    cfg->devices[s], blob, LanConfig::MAX_SLOT_BLOB_BYTES);
                err = (blobLen == 0u) ? ESP_ERR_INVALID_ARG : nvs_set_blob(h, key, blob, blobLen);
            } else {
                err = eraseNvsKeyIfPresent(h, key);
            }
        }
        if (err == ESP_OK) {
            err = eraseNvsKeyIfPresent(h, NVS_KEY_LAN_CONFIG);
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    delete[] blob;
    return err == ESP_OK;
}

bool eraseAllSlotsFromNvs() {
    return saveAllSlotsToNvs(nullptr);
}

void loadConfigFromNvs() {
    LanConfig::initEmpty(&g_config);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return;
    }

    auto* blob = new (std::nothrow) uint8_t[LanConfig::MAX_SLOT_BLOB_BYTES];
    if (!blob) {
        nvs_close(h);
        return;
    }

    bool anySlotFound = false;
    char key[8];
    for (uint8_t s = 0u; s < LanConfig::MAX_DEVICES; ++s) {
        formatSlotKey(s, key);
        size_t blobLen = LanConfig::MAX_SLOT_BLOB_BYTES;
        esp_err_t e = nvs_get_blob(h, key, blob, &blobLen);
        if (e == ESP_ERR_NVS_NOT_FOUND) {
            continue;
        }
        anySlotFound = true;
        if (e == ESP_OK && LanConfig::decodeSlotBlob(blob, blobLen, &g_config.devices[s])) {
            g_config.active[s] = true;
        } else {
            LOG_WARN(MODULE_LAN, "Corrupt LAN NVS slot %s; skipping", key);
        }
    }
    delete[] blob;

    if (anySlotFound) {
        nvs_close(h);
        LOG_INFO(MODULE_LAN,
                 "Loaded %u LAN device(s) from per-slot NVS",
                 static_cast<unsigned>(g_config.activeCount()));
        return;
    }

    // One-time automatic migration from v1.1.0-rc1 legacy "lan_cfg"
    size_t legacyLen = 0u;
    err = nvs_get_blob(h, NVS_KEY_LAN_CONFIG, nullptr, &legacyLen);
    if (err == ESP_OK && legacyLen == sizeof(LanConfig::LegacyGatewayConfigV1)) {
        auto* raw = new (std::nothrow) uint8_t[legacyLen];
        if (raw) {
            if (nvs_get_blob(h, NVS_KEY_LAN_CONFIG, raw, &legacyLen) == ESP_OK &&
                LanConfig::migrateLegacyV1Blob(raw, legacyLen, &g_config)) {
                nvs_close(h);
                delete[] raw;
                if (saveAllSlotsToNvs(&g_config)) {
                    LOG_INFO(MODULE_LAN,
                             "Migrated %u legacy LAN device(s) from lan_cfg to lan_d*",
                             static_cast<unsigned>(g_config.activeCount()));
                }
                return;
            }
            delete[] raw;
        }
        LOG_WARN(MODULE_LAN, "Corrupt legacy lan_cfg blob; starting empty");
        LanConfig::initEmpty(&g_config);
    } else {
        LOG_INFO(MODULE_LAN, "No saved LAN config in NVS (starting empty)");
    }
    nvs_close(h);
}

__attribute__((noinline)) void enqueueConfigSnapshot(const char* event) {
    char* buf = new (std::nothrow) char[LanConfig::MAX_PAYLOAD_BYTES + 1u];
    if (!buf) {
        return;
    }

    size_t len = 0u;
    if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        uint16_t fails[LanConfig::MAX_DEVICES];
        for (uint8_t i = 0u; i < LanConfig::MAX_DEVICES; ++i) {
            fails[i] = g_runtime[i].fails;
        }
        len = LanConfig::serializeConfigSnapshot(g_config,
                                                 fails,
                                                 g_deviceId.c_str(),
                                                 millis() / 1000u,
                                                 ESP.getFreeHeap(),
                                                 event,
                                                 buf,
                                                 LanConfig::MAX_PAYLOAD_BYTES + 1u);
        xSemaphoreGive(g_mutex);
    }

    if (len > 0u) {
        enqueueMqtt(g_deviceId + "/lan/config", buf, len);
    }
    delete[] buf;
}

__attribute__((noinline)) void enqueueDiscoveredStatus(const char* reqId,
                                                       const char* status,
                                                       uint32_t retryAfterS) {
    char buf[256];
    const size_t len = LanConfig::serializeDiscovered(g_deviceId.c_str(),
                                                      millis() / 1000u,
                                                      reqId,
                                                      status,
                                                      false,
                                                      0u,
                                                      "",
                                                      false,
                                                      nullptr,
                                                      0u,
                                                      retryAfterS,
                                                      buf,
                                                      sizeof(buf));
    if (len > 0u) {
        enqueueMqtt(g_deviceId + "/lan/discovered", buf, len);
    }
}

__attribute__((noinline)) void commitHealedIp(uint8_t slot,
                                              uint32_t expectedGen,
                                              uint32_t newIp) {
    auto* updatedDev = new (std::nothrow) LanConfig::DeviceConfig;
    if (!updatedDev) {
        return;
    }
    bool updated = false;
    if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (g_configGen == expectedGen &&
            slot < LanConfig::MAX_DEVICES &&
            g_config.active[slot]) {
            g_config.devices[slot].ip = newIp;
            g_runtime[slot].fails = 0u;
            g_runtime[slot].hasSentOfflinePulse = false;
            *updatedDev = g_config.devices[slot];
            updated = true;
        }
        xSemaphoreGive(g_mutex);
    }
    if (updated) {
        saveSlotToNvs(slot, *updatedDev);
        char ipBuf[16];
        LanSecurity::formatIpv4(newIp, ipBuf, sizeof(ipBuf));
        LOG_INFO(MODULE_LAN, "DHCP IP healed for %s -> %s", updatedDev->sub_id, ipBuf);
        enqueueConfigSnapshot("ip_healed");
    }
    delete updatedDev;
}

__attribute__((noinline)) void tryHealDeviceIp(uint8_t slot,
                                               uint32_t expectedGen,
                                               const LanConfig::DeviceConfig& dev,
                                               uint32_t localIp,
                                               uint32_t subnetMask) {
    uint32_t* ips = g_taskWork.poll.healIps;

    if (dev.proto == LanConfig::Proto::HttpJson) {
        const uint8_t mdnsCount = LanDiscovery::discoverMdnsHttpIps(
            localIp, subnetMask, ips, LanConfig::MAX_DISCOVERED_DEVICES, &g_otaPaused);
        for (uint8_t k = 0u; k < mdnsCount; ++k) {
            if (isPausedForOta()) {
                return;
            }
            LanConfig::DiscoveredDevice found;
            if (!LanDiscovery::probeHttpDevice(ips[k],
                                               localIp,
                                               subnetMask,
                                               LanDiscovery::TIER3_FAST_CONNECT_TIMEOUT_MS,
                                               LanDiscovery::TIER3_FAST_READ_TIMEOUT_MS,
                                               g_taskWork.httpHdr,
                                               sizeof(g_taskWork.httpHdr),
                                               g_taskWork.httpBody,
                                               sizeof(g_taskWork.httpBody),
                                               &found)) {
                continue;
            }
            if (found.serial[0] != '\0' &&
                strcmp(found.serial, dev.serial) == 0 &&
                ips[k] != dev.ip) {
                commitHealedIp(slot, expectedGen, ips[k]);
                return;
            }
        }
        return;
    }

    const uint8_t swCount = LanDiscovery::discoverSpeedwireIps(
        localIp, subnetMask, ips, LanConfig::MAX_DISCOVERED_DEVICES, &g_otaPaused);

    for (uint8_t k = 0u; k < swCount; ++k) {
        if (isPausedForOta()) {
            return;
        }
        char foundSerial[21] = {0};
        if (!LanDiscovery::readSmaSerial(ips[k],
                                         localIp,
                                         subnetMask,
                                         LanDiscovery::TIER1_READ_TIMEOUT_MS,
                                         &g_txIdCounter,
                                         foundSerial,
                                         sizeof(foundSerial))) {
            continue;
        }
        if (strcmp(foundSerial, dev.serial) == 0 && ips[k] != dev.ip) {
            commitHealedIp(slot, expectedGen, ips[k]);
            return;
        }
    }
}

__attribute__((noinline)) void handlePollFailure(uint8_t slot,
                                                 uint32_t expectedGen,
                                                 const LanConfig::DeviceConfig& dev,
                                                 const char* errCode,
                                                 uint32_t localIp,
                                                 uint32_t subnetMask) {
    const uint32_t now = millis();
    bool emitPulse = false;
    bool shouldHeal = false;
    const bool isDisallowed = (errCode && strcmp(errCode, "ip_disallowed") == 0);

    if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (g_configGen == expectedGen &&
            slot < LanConfig::MAX_DEVICES &&
            g_config.active[slot]) {
            DeviceRuntime& rt = g_runtime[slot];
            if (!isDisallowed && rt.fails < 65535u) {
                ++rt.fails;
            }
            if (!rt.hasSentOfflinePulse ||
                (now - rt.lastOfflinePulseMs) >= OFFLINE_PULSE_INTERVAL_MS) {
                rt.hasSentOfflinePulse = true;
                rt.lastOfflinePulseMs = now;
                emitPulse = true;
            }
            if (!isDisallowed &&
                rt.fails >= HEAL_TRIGGER_FAILS &&
                dev.serial[0] != '\0' &&
                (!rt.hasHealedOnce || (now - rt.lastHealMs) >= HEAL_COOLDOWN_MS)) {
                rt.hasHealedOnce = true;
                rt.lastHealMs = now;
                shouldHeal = true;
            }
        }
        xSemaphoreGive(g_mutex);
    }

    if (emitPulse) {
        const size_t len = LanConfig::serializeTelemetryOffline(
            dev,
            now / 1000u,
            errCode,
            g_taskWork.telBuf,
            sizeof(g_taskWork.telBuf));
        if (len > 0u) {
            String topic = g_deviceId + "/lan/" + String(dev.sub_id) + "/telemetry";
            enqueueMqtt(topic, g_taskWork.telBuf, len);
        }
    }

    if (shouldHeal && !isPausedForOta()) {
        tryHealDeviceIp(slot, expectedGen, dev, localIp, subnetMask);
    }
}

void decodeEntry(const LanConfig::RegDef& reg,
                 const uint16_t* words,
                 LanModbusCodec::DecodedValue* outVal,
                 bool* outHasVal) {
    if (LanModbusCodec::decodeRegisterValue(
            static_cast<LanModbusCodec::RegType>(reg.type), words, reg.scale, outVal)) {
        *outHasVal = !outVal->isNan;
    }
}

__attribute__((noinline)) void pollModbusDevice(uint8_t slot,
                                                uint32_t expectedGen,
                                                const LanConfig::DeviceConfig& dev,
                                                uint32_t localIp,
                                                uint32_t subnetMask) {
    WiFiClient client;
    const char* connErr = nullptr;
    if (!LanDiscovery::connectTarget(client,
                                     dev.ip,
                                     dev.port,
                                     localIp,
                                     subnetMask,
                                     LanDiscovery::POLL_CONNECT_TIMEOUT_MS,
                                     &connErr)) {
        handlePollFailure(slot, expectedGen, dev, connErr, localIp, subnetMask);
        return;
    }

    ModbusPollScratch& mp = g_taskWork.poll.modbus;
    for (uint8_t i = 0u; i < dev.modbus.reg_count; ++i) {
        mp.spans[i].fc = dev.modbus.regs[i].fc;
        mp.spans[i].addr = dev.modbus.regs[i].addr;
        mp.spans[i].count = dev.modbus.regs[i].count;
    }
    memset(mp.hasValue, 0, sizeof(mp.hasValue));

    bool anyModbusOk = false;
    bool socketBroken = false;
    const char* fatalErr = nullptr;

    uint8_t idx = 0u;
    while (idx < dev.modbus.reg_count && !socketBroken) {
        if (isPausedForOta()) {
            client.stop();
            return;
        }

        const LanModbusCodec::BatchPlan batch =
            LanModbusCodec::planNextBatch(mp.spans, dev.modbus.reg_count, idx);
        uint8_t exCode = 0u;
        const LanModbusCodec::Status st =
            LanDiscovery::readRegisters(client,
                                        &g_txIdCounter,
                                        dev.modbus.unit_id,
                                        batch.fc,
                                        batch.startAddr,
                                        batch.totalWords,
                                        LanDiscovery::POLL_READ_TIMEOUT_MS,
                                        mp.regBuf,
                                        &exCode);

        if (st == LanModbusCodec::Status::Ok) {
            anyModbusOk = true;
            uint16_t wordOff = 0u;
            for (uint8_t k = 0u; k < batch.entryCount; ++k) {
                const uint8_t regIdx = static_cast<uint8_t>(batch.startIdx + k);
                const LanConfig::RegDef& r = dev.modbus.regs[regIdx];
                decodeEntry(r, mp.regBuf + wordOff, &mp.values[regIdx], &mp.hasValue[regIdx]);
                wordOff = static_cast<uint16_t>(wordOff + r.count);
            }
        } else if (st == LanModbusCodec::Status::Exception &&
                   exCode == 0x02u &&
                   batch.entryCount > 1u) {
            for (uint8_t k = 0u; k < batch.entryCount; ++k) {
                const uint8_t regIdx = static_cast<uint8_t>(batch.startIdx + k);
                const LanConfig::RegDef& r = dev.modbus.regs[regIdx];
                uint8_t singleEx = 0u;
                const LanModbusCodec::Status stSingle =
                    LanDiscovery::readRegisters(client,
                                                &g_txIdCounter,
                                                dev.modbus.unit_id,
                                                r.fc,
                                                r.addr,
                                                r.count,
                                                LanDiscovery::POLL_READ_TIMEOUT_MS,
                                                mp.regBuf,
                                                &singleEx);
                if (stSingle == LanModbusCodec::Status::Ok) {
                    anyModbusOk = true;
                    decodeEntry(r, mp.regBuf, &mp.values[regIdx], &mp.hasValue[regIdx]);
                } else if (stSingle == LanModbusCodec::Status::Exception) {
                    LOG_WARN(MODULE_LAN,
                             "%s reg %u exception 0x%02X (omitted)",
                             dev.sub_id,
                             r.addr,
                             singleEx);
                } else {
                    socketBroken = true;
                    fatalErr = (stSingle == LanModbusCodec::Status::Timeout)
                                   ? "tcp_timeout"
                                   : "modbus_error";
                    break;
                }
            }
        } else if (st == LanModbusCodec::Status::Exception) {
            LOG_WARN(MODULE_LAN,
                     "%s reg %u exception 0x%02X (omitted)",
                     dev.sub_id,
                     batch.startAddr,
                     exCode);
        } else {
            socketBroken = true;
            fatalErr = (st == LanModbusCodec::Status::Timeout)
                           ? "tcp_timeout"
                           : "modbus_error";
        }

        idx = static_cast<uint8_t>(idx + batch.entryCount);
    }

    client.stop();

    if (anyModbusOk && !socketBroken) {
        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (g_configGen == expectedGen &&
                slot < LanConfig::MAX_DEVICES &&
                g_config.active[slot]) {
                g_runtime[slot].fails = 0u;
                g_runtime[slot].hasSentOfflinePulse = false;
            }
            xSemaphoreGive(g_mutex);
        }

        const size_t len = LanConfig::serializeTelemetryOnline(
            dev,
            millis() / 1000u,
            mp.values,
            mp.hasValue,
            g_taskWork.telBuf,
            sizeof(g_taskWork.telBuf));
        if (len > 0u) {
            String topic = g_deviceId + "/lan/" + String(dev.sub_id) + "/telemetry";
            enqueueMqtt(topic, g_taskWork.telBuf, len);
        } else {
            LOG_WARN(MODULE_LAN, "%s telemetry exceeded 1024 B cap", dev.sub_id);
        }
    } else {
        handlePollFailure(slot,
                          expectedGen,
                          dev,
                          fatalErr ? fatalErr : "modbus_error",
                          localIp,
                          subnetMask);
    }
}

__attribute__((noinline)) void pollHttpDevice(uint8_t slot,
                                              uint32_t expectedGen,
                                              const LanConfig::DeviceConfig& dev,
                                              uint32_t localIp,
                                              uint32_t subnetMask) {
    HttpPollScratch& hp = g_taskWork.poll.http;
    memset(hp.hasValue, 0, sizeof(hp.hasValue));

    bool anyOk = false;
    const char* lastErr = "http_error";

    for (uint8_t epIdx = 0u; epIdx < dev.http.endpoint_count; ++epIdx) {
        if (isPausedForOta()) {
            return;
        }
        size_t bodyLen = 0u;
        bool connected = false;
        const char* connErr = nullptr;
        const LanHttpCodec::Status st =
            LanDiscovery::httpGetJson(dev.ip,
                                      dev.port,
                                      dev.http.endpoints[epIdx],
                                      localIp,
                                      subnetMask,
                                      LanDiscovery::POLL_CONNECT_TIMEOUT_MS,
                                      LanDiscovery::POLL_READ_TIMEOUT_MS,
                                      g_taskWork.httpHdr,
                                      sizeof(g_taskWork.httpHdr),
                                      g_taskWork.httpBody,
                                      sizeof(g_taskWork.httpBody),
                                      &bodyLen,
                                      &connected,
                                      &connErr);
        if (st == LanHttpCodec::Status::Ok) {
            const LanHttpCodec::Status exSt =
                LanHttpCodec::extractEndpointFields(g_taskWork.httpBody,
                                                    bodyLen,
                                                    epIdx,
                                                    dev.http.fields,
                                                    dev.http.field_count,
                                                    hp.values,
                                                    hp.hasValue);
            if (exSt == LanHttpCodec::Status::Ok) {
                anyOk = true;
            } else {
                lastErr = LanHttpCodec::statusToErrCode(exSt);
                LOG_WARN(MODULE_LAN,
                         "%s ep[%u] JSON parse error",
                         dev.sub_id,
                         static_cast<unsigned>(epIdx));
            }
        } else {
            lastErr = (!connected && connErr && connErr[0] != '\0')
                          ? connErr
                          : LanHttpCodec::statusToErrCode(st);
            LOG_WARN(MODULE_LAN,
                     "%s ep[%u] HTTP failed (%s)",
                     dev.sub_id,
                     static_cast<unsigned>(epIdx),
                     lastErr);
        }
    }

    if (anyOk) {
        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (g_configGen == expectedGen &&
                slot < LanConfig::MAX_DEVICES &&
                g_config.active[slot]) {
                g_runtime[slot].fails = 0u;
                g_runtime[slot].hasSentOfflinePulse = false;
            }
            xSemaphoreGive(g_mutex);
        }

        // httpBody is no longer needed; safely reuse union as telBuf
        const size_t len = LanConfig::serializeTelemetryHttpOnline(
            dev,
            millis() / 1000u,
            hp.values,
            hp.hasValue,
            g_taskWork.telBuf,
            sizeof(g_taskWork.telBuf));
        if (len > 0u) {
            String topic = g_deviceId + "/lan/" + String(dev.sub_id) + "/telemetry";
            enqueueMqtt(topic, g_taskWork.telBuf, len);
        } else {
            LOG_WARN(MODULE_LAN, "%s HTTP telemetry exceeded 1024 B cap", dev.sub_id);
        }
    } else {
        handlePollFailure(slot, expectedGen, dev, lastErr, localIp, subnetMask);
    }
}

__attribute__((noinline)) void pollSingleDevice(uint8_t slot, uint32_t expectedGen) {
    const LanConfig::DeviceConfig& dev = g_taskWork.poll.devCopy;
    const uint32_t localIp = LanDiscovery::ipToHostOrder(WiFi.localIP());
    const uint32_t subnetMask = LanDiscovery::ipToHostOrder(WiFi.subnetMask());

    if (dev.proto == LanConfig::Proto::HttpJson) {
        pollHttpDevice(slot, expectedGen, dev, localIp, subnetMask);
    } else {
        pollModbusDevice(slot, expectedGen, dev, localIp, subnetMask);
    }
}

__attribute__((noinline)) void executePendingScan() {
    bool deep = false;
    LanDiscovery::ScanScope scope = LanDiscovery::ScanScope::All;
    char reqId[25] = {0};

    if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    if (!g_scanPending) {
        xSemaphoreGive(g_mutex);
        return;
    }
    g_scanPending = false;
    g_scanInProgress = true;
    deep = g_pendingScanDeep;
    scope = g_pendingScanScope;
    snprintf(reqId, sizeof(reqId), "%s", g_pendingScanReqId);
    xSemaphoreGive(g_mutex);

    if (WiFi.status() != WL_CONNECTED) {
        enqueueDiscoveredStatus(reqId, "wifi_disconnected", 0u);
        finishScanState(false, false, 0u);
        return;
    }

    const uint32_t localIp = LanDiscovery::ipToHostOrder(WiFi.localIP());
    const uint32_t subnetMask = LanDiscovery::ipToHostOrder(WiFi.subnetMask());

    bool truncated = false;
    uint32_t durationMs = 0u;
    const uint8_t count =
        LanDiscovery::runScan(deep,
                              scope,
                              localIp,
                              subnetMask,
                              &g_txIdCounter,
                              g_taskWork.httpHdr,
                              sizeof(g_taskWork.httpHdr),
                              g_taskWork.httpBody,
                              sizeof(g_taskWork.httpBody),
                              g_taskWork.scan.found,
                              LanConfig::MAX_DISCOVERED_DEVICES,
                              &truncated,
                              &durationMs,
                              &g_otaPaused);

    char cidrBuf[24];
    LanSecurity::formatSubnetCidr(localIp, subnetMask, cidrBuf, sizeof(cidrBuf));

    // httpBody is no longer needed; safely reuse union as scanOutBuf
    const size_t len =
        LanConfig::serializeDiscovered(g_deviceId.c_str(),
                                       millis() / 1000u,
                                       reqId,
                                       "ok",
                                       deep,
                                       durationMs,
                                       cidrBuf,
                                       truncated,
                                       g_taskWork.scan.found,
                                       count,
                                       0u,
                                       g_taskWork.scanOutBuf,
                                       sizeof(g_taskWork.scanOutBuf));
    if (len > 0u) {
        enqueueMqtt(g_deviceId + "/lan/discovered", g_taskWork.scanOutBuf, len);
    }

    finishScanState(true, deep, millis());
}

}  // namespace

void LanGateway::begin(const String& deviceId) {
    g_deviceId = deviceId;
    if (!g_mutex) {
        g_mutex = xSemaphoreCreateMutex();
    }
    resetRuntimeAll();
    loadConfigFromNvs();

    if (!g_taskHandle) {
        BaseType_t ok = xTaskCreate(taskEntry,
                                    "LAN_Gateway",
                                    GATEWAY_TASK_STACK_BYTES,
                                    nullptr,
                                    GATEWAY_TASK_PRIORITY,
                                    &g_taskHandle);
        if (ok != pdPASS) {
            LOG_ERROR(MODULE_LAN, "Failed to create LAN_Gateway task");
        } else {
            LOG_INFO(MODULE_LAN,
                     "LAN_Gateway task started (prio=%u, stack=%u)",
                     static_cast<unsigned>(GATEWAY_TASK_PRIORITY),
                     static_cast<unsigned>(GATEWAY_TASK_STACK_BYTES));
        }
    }
}

void LanGateway::loop() {
#if ENABLE_MQTT
    if (!g_mutex || !MQTTClient::isConnected()) {
        return;
    }

    for (size_t i = 0u; i < OUTBOX_CAPACITY; ++i) {
        String topic;
        String payload;
        bool hasItem = false;

        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (g_outboxCount > 0u) {
                topic = g_outbox[g_outboxHead].topic;
                payload = g_outbox[g_outboxHead].payload;
                g_outbox[g_outboxHead].topic = "";
                g_outbox[g_outboxHead].payload = "";
                g_outboxHead = (g_outboxHead + 1u) % OUTBOX_CAPACITY;
                --g_outboxCount;
                hasItem = true;
            }
            xSemaphoreGive(g_mutex);
        }

        if (!hasItem) {
            break;
        }
        MQTTClient::publish(topic, payload);
        yield();
    }
#endif
}

void LanGateway::enqueueConfigError(const char* event,
                                    const char* errorCode,
                                    const char* detail) {
    char buf[384];
    const size_t len = LanConfig::serializeConfigError(g_deviceId.c_str(),
                                                       millis() / 1000u,
                                                       event,
                                                       errorCode,
                                                       detail,
                                                       buf,
                                                       sizeof(buf));
    if (len > 0u) {
        enqueueMqtt(g_deviceId + "/lan/config", buf, len);
    }
}

bool LanGateway::handleCommand(const char* cmd,
                               const String& rawPayload,
                               const JsonDocument& doc) {
    if (!cmd || !g_mutex) {
        return false;
    }

    if (strcmp(cmd, "lan_scan") == 0) {
        const bool deep = doc["deep"].is<bool>() ? doc["deep"].as<bool>() : false;
        const LanDiscovery::ScanScope scope =
            doc["scope"].is<const char*>()
                ? LanDiscovery::parseScanScope(doc["scope"].as<const char*>())
                : LanDiscovery::ScanScope::All;
        char reqId[25] = {0};
        if (doc["req_id"].is<const char*>()) {
            const char* candidate = doc["req_id"].as<const char*>();
            if (LanSecurity::isValidReqId(candidate)) {
                snprintf(reqId, sizeof(reqId), "%s", candidate);
            }
        }

        if (WiFi.status() != WL_CONNECTED) {
            enqueueDiscoveredStatus(reqId, "wifi_disconnected", 0u);
            return true;
        }

        bool busy = false;
        uint32_t retryAfterS = 0u;
        const uint32_t now = millis();

        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (g_scanInProgress || g_scanPending) {
                busy = true;
            } else {
                uint32_t remMs = 0u;
                if (g_hasAnyScan) {
                    const uint32_t elapsed = now - g_lastAnyScanEndMs;
                    if (elapsed < SHALLOW_SCAN_COOLDOWN_MS) {
                        remMs = SHALLOW_SCAN_COOLDOWN_MS - elapsed;
                    }
                }
                if (deep && g_hasDeepScan) {
                    const uint32_t elapsedDeep = now - g_lastDeepScanEndMs;
                    if (elapsedDeep < DEEP_SCAN_COOLDOWN_MS) {
                        const uint32_t deepRem = DEEP_SCAN_COOLDOWN_MS - elapsedDeep;
                        if (deepRem > remMs) {
                            remMs = deepRem;
                        }
                    }
                }

                if (remMs > 0u) {
                    retryAfterS = (remMs + 999u) / 1000u;
                } else {
                    g_scanPending = true;
                    g_pendingScanDeep = deep;
                    g_pendingScanScope = scope;
                    snprintf(g_pendingScanReqId, sizeof(g_pendingScanReqId), "%s", reqId);
                }
            }
            xSemaphoreGive(g_mutex);
        } else {
            busy = true;
        }

        if (busy) {
            enqueueDiscoveredStatus(reqId, "busy", 0u);
        } else if (retryAfterS > 0u) {
            enqueueDiscoveredStatus(reqId, "rate_limited", retryAfterS);
        }
        return true;
    }

    if (strcmp(cmd, "upsert_lan_device") == 0) {
        auto* parsed = new (std::nothrow) LanConfig::DeviceConfig;
        if (!parsed) {
            enqueueConfigError("upserted", "nvs_error", "out of memory");
            return true;
        }

        uint32_t localIp = 0u, subnetMask = 0u;
        getWifiLocalNet(&localIp, &subnetMask);

        const LanConfig::ParseResult res = LanConfig::parseUpsertLanDevice(
            rawPayload.c_str(), rawPayload.length(), localIp, subnetMask, parsed);
        if (!res.ok) {
            enqueueConfigError("upserted", res.errorCode, res.detail);
            delete parsed;
            return true;
        }

        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
            delete parsed;
            enqueueConfigError("upserted", "busy", "gateway mutex busy; retry");
            return true;
        }

        int slot = g_config.findSlotBySubId(parsed->sub_id);
        if (slot < 0) {
            slot = g_config.findFirstFreeSlot();
        }
        if (slot < 0) {
            xSemaphoreGive(g_mutex);
            delete parsed;
            enqueueConfigError("upserted", "too_many_devices", "max 8 devices allowed");
            return true;
        }

        const bool nvsOk = saveSlotToNvs(static_cast<uint8_t>(slot), *parsed);
        if (nvsOk) {
            g_config.active[slot] = true;
            g_config.devices[slot] = *parsed;
            memset(&g_runtime[slot], 0, sizeof(DeviceRuntime));
            ++g_configGen;
        }
        xSemaphoreGive(g_mutex);
        delete parsed;

        if (!nvsOk) {
            enqueueConfigError("upserted", "nvs_error", "failed to save LAN slot to NVS");
            return true;
        }

        LOG_INFO(MODULE_LAN, "Upserted LAN device into slot %d", slot);
        enqueueConfigSnapshot("upserted");
        return true;
    }

    if (strcmp(cmd, "delete_lan_device") == 0) {
        char subId[33] = {0};
        const LanConfig::ParseResult res = LanConfig::parseDeleteLanDevice(
            rawPayload.c_str(), rawPayload.length(), subId, sizeof(subId));
        if (!res.ok) {
            enqueueConfigError("deleted", res.errorCode, res.detail);
            return true;
        }

        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
            enqueueConfigError("deleted", "busy", "gateway mutex busy; retry");
            return true;
        }

        const int slot = g_config.findSlotBySubId(subId);
        if (slot < 0) {
            xSemaphoreGive(g_mutex);
            enqueueConfigError("deleted", "device_not_found", "sub_id not found");
            return true;
        }

        const bool nvsOk = eraseSlotFromNvs(static_cast<uint8_t>(slot));
        if (nvsOk) {
            g_config.active[slot] = false;
            memset(&g_config.devices[slot], 0, sizeof(LanConfig::DeviceConfig));
            memset(&g_runtime[slot], 0, sizeof(DeviceRuntime));
            ++g_configGen;
        }
        xSemaphoreGive(g_mutex);

        if (!nvsOk) {
            enqueueConfigError("deleted", "nvs_error", "failed to erase LAN slot from NVS");
            return true;
        }

        LOG_INFO(MODULE_LAN, "Deleted LAN device %s from slot %d", subId, slot);
        enqueueConfigSnapshot("deleted");
        return true;
    }

    if (strcmp(cmd, "set_lan_devices") == 0) {
        auto* parsed = new (std::nothrow) LanConfig::GatewayConfig;
        if (!parsed) {
            enqueueConfigError("set", "nvs_error", "out of memory");
            return true;
        }

        uint32_t localIp = 0u, subnetMask = 0u;
        getWifiLocalNet(&localIp, &subnetMask);

        const LanConfig::ParseResult res = LanConfig::parseSetLanDevices(
            rawPayload.c_str(), rawPayload.length(), localIp, subnetMask, parsed);
        if (!res.ok) {
            enqueueConfigError("set", res.errorCode, res.detail);
            delete parsed;
            return true;
        }

        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
            delete parsed;
            LOG_WARN(MODULE_LAN, "set_lan_devices timed out acquiring g_mutex");
            enqueueConfigError("set", "busy", "gateway mutex busy; retry");
            return true;
        }

        const uint8_t parsedCount = parsed->activeCount();
        const bool nvsOk = (parsedCount == 0u)
                               ? eraseAllSlotsFromNvs()
                               : saveAllSlotsToNvs(parsed);
        if (nvsOk) {
            g_config = *parsed;
            ++g_configGen;
            resetRuntimeAll();
        }
        xSemaphoreGive(g_mutex);
        delete parsed;

        if (!nvsOk) {
            enqueueConfigError("set", "nvs_error", "failed to save LAN slots to NVS");
            return true;
        }

        LOG_INFO(MODULE_LAN, "Updated LAN config (%u devices)", static_cast<unsigned>(parsedCount));
        enqueueConfigSnapshot("set");
        return true;
    }

    if (strcmp(cmd, "get_lan_devices") == 0) {
        enqueueConfigSnapshot("get");
        return true;
    }

    if (strcmp(cmd, "clear_lan_devices") == 0) {
        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
            LOG_WARN(MODULE_LAN, "clear_lan_devices timed out acquiring g_mutex");
            enqueueConfigError("cleared", "busy", "gateway mutex busy; retry");
            return true;
        }

        const bool nvsOk = eraseAllSlotsFromNvs();
        if (nvsOk) {
            LanConfig::initEmpty(&g_config);
            ++g_configGen;
            resetRuntimeAll();
        }
        xSemaphoreGive(g_mutex);

        if (!nvsOk) {
            enqueueConfigError("cleared", "nvs_error", "failed to erase LAN slots");
            return true;
        }
        LOG_INFO(MODULE_LAN, "Cleared LAN devices config");
        enqueueConfigSnapshot("cleared");
        return true;
    }

    return false;
}

void LanGateway::pauseForOTA() {
    g_otaPaused = true;
    LOG_INFO(MODULE_LAN, "LAN Gateway paused for OTA");
}

void LanGateway::resumeAfterOTA() {
    g_otaPaused = false;
    LOG_INFO(MODULE_LAN, "LAN Gateway resumed after OTA");
}

void LanGateway::taskEntry(void* param) {
    (void)param;
    runTaskLoop();
}

void LanGateway::runTaskLoop() {
    for (;;) {
        if (isPausedForOta()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        if (isScanPending()) {
            executePendingScan();
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (WiFi.status() != WL_CONNECTED) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        uint32_t gen = 0u;
        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            gen = g_configGen;
            xSemaphoreGive(g_mutex);
        }

        for (uint8_t slot = 0u; slot < LanConfig::MAX_DEVICES; ++slot) {
            if (isScanPending() || isPausedForOta() || WiFi.status() != WL_CONNECTED) {
                break;
            }

            bool due = false;
            const uint32_t now = millis();

            if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (g_configGen == gen && g_config.active[slot]) {
                    const DeviceRuntime& rt = g_runtime[slot];
                    uint16_t effIntervalS = g_config.devices[slot].interval_s;
                    if (rt.fails >= HEAL_TRIGGER_FAILS &&
                        effIntervalS < OFFLINE_BACKOFF_INTERVAL_S) {
                        effIntervalS = OFFLINE_BACKOFF_INTERVAL_S;
                    }
                    const uint32_t intervalMs =
                        static_cast<uint32_t>(effIntervalS) * 1000u;
                    if (!rt.hasPolled || (now - rt.lastPollMs) >= intervalMs) {
                        due = true;
                        g_taskWork.poll.devCopy = g_config.devices[slot];
                        g_runtime[slot].hasPolled = true;
                        g_runtime[slot].lastPollMs = now;
                    }
                }
                xSemaphoreGive(g_mutex);
            }

            if (due) {
                pollSingleDevice(slot, gen);
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

#endif  // ENABLE_LAN_GATEWAY
