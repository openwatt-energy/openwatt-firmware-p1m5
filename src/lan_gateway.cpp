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

// Task-exclusive scratch buffers (owned solely by the single LAN_Gateway task).
// Poll and scan execute sequentially in runTaskLoop() and never overlap, so
// sharing a union keeps static DRAM compact while eliminating stack frames
// and dynamic heap churn.
struct PollScratch {
    LanConfig::DeviceConfig devCopy;
    LanModbusCodec::RegSpan spans[LanConfig::MAX_REGS_PER_DEVICE];
    LanModbusCodec::DecodedValue values[LanConfig::MAX_REGS_PER_DEVICE];
    bool hasValue[LanConfig::MAX_REGS_PER_DEVICE];
    uint16_t regBuf[LanModbusCodec::MAX_BATCH_REGS];
    char telBuf[LanConfig::MAX_TELEMETRY_BYTES + 1u];
    uint32_t healSwIps[LanConfig::MAX_DISCOVERED_DEVICES];
};

struct ScanScratch {
    LanConfig::DiscoveredDevice found[LanConfig::MAX_DISCOVERED_DEVICES];
    char outBuf[LanConfig::MAX_PAYLOAD_BYTES + 1u];
};

union TaskWorkBuffers {
    PollScratch poll;
    ScanScratch scan;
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
char g_pendingScanReqId[25] = {0};
bool g_hasAnyScan = false;
uint32_t g_lastAnyScanEndMs = 0u;
bool g_hasDeepScan = false;
uint32_t g_lastDeepScanEndMs = 0u;

// OTA pause flag
volatile bool g_otaPaused = false;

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

bool saveConfigToNvs(const LanConfig::GatewayConfig& cfg) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        LOG_ERROR(MODULE_LAN, "nvs_open failed: %d", static_cast<int>(err));
        return false;
    }
    err = nvs_set_blob(h, NVS_KEY_LAN_CONFIG, &cfg, sizeof(cfg));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        LOG_ERROR(MODULE_LAN, "nvs_set_blob/commit failed: %d", static_cast<int>(err));
        return false;
    }
    return true;
}

bool eraseConfigFromNvs() {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        LOG_ERROR(MODULE_LAN, "nvs_open failed: %d", static_cast<int>(err));
        return false;
    }
    err = nvs_erase_key(h, NVS_KEY_LAN_CONFIG);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        LOG_ERROR(MODULE_LAN, "nvs_erase_key/commit failed: %d", static_cast<int>(err));
        return false;
    }
    return true;
}

void loadConfigFromNvs() {
    LanConfig::initEmpty(&g_config);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return;
    }

    size_t blobLen = sizeof(g_config);
    err = nvs_get_blob(h, NVS_KEY_LAN_CONFIG, &g_config, &blobLen);
    nvs_close(h);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        LanConfig::initEmpty(&g_config);
        LOG_INFO(MODULE_LAN, "No saved LAN config in NVS (starting empty)");
        return;
    }

    if (err != ESP_OK || blobLen != sizeof(g_config) ||
        !LanConfig::validateBlob(&g_config)) {
        LOG_WARN(MODULE_LAN, "Corrupt/incompatible LAN config in NVS; resetting empty");
        LanConfig::initEmpty(&g_config);
        return;
    }

    LOG_INFO(MODULE_LAN, "Loaded %u LAN device(s) from NVS", g_config.device_count);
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

__attribute__((noinline)) void tryHealDeviceIp(uint8_t devIdx,
                                               uint32_t expectedGen,
                                               const LanConfig::DeviceConfig& dev,
                                               uint32_t localIp,
                                               uint32_t subnetMask) {
    uint32_t* swIps = g_taskWork.poll.healSwIps;
    const uint8_t swCount = LanDiscovery::discoverSpeedwireIps(
        localIp, subnetMask, swIps, LanConfig::MAX_DISCOVERED_DEVICES, &g_otaPaused);

    for (uint8_t k = 0u; k < swCount; ++k) {
        if (isPausedForOta()) {
            return;
        }
        char foundSerial[21] = {0};
        if (!LanDiscovery::readSmaSerial(swIps[k],
                                         localIp,
                                         subnetMask,
                                         LanDiscovery::TIER1_READ_TIMEOUT_MS,
                                         &g_txIdCounter,
                                         foundSerial,
                                         sizeof(foundSerial))) {
            continue;
        }
        if (strcmp(foundSerial, dev.serial) == 0 && swIps[k] != dev.ip) {
            bool updated = false;
            LanConfig::GatewayConfig* snapshot =
                new (std::nothrow) LanConfig::GatewayConfig;
            if (!snapshot) {
                return;
            }
            if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (g_configGen == expectedGen && devIdx < g_config.device_count) {
                    g_config.devices[devIdx].ip = swIps[k];
                    LanConfig::finalizeCrc(&g_config);
                    g_runtime[devIdx].fails = 0u;
                    g_runtime[devIdx].hasSentOfflinePulse = false;
                    *snapshot = g_config;
                    updated = true;
                }
                xSemaphoreGive(g_mutex);
            }
            if (updated) {
                saveConfigToNvs(*snapshot);
                char ipBuf[16];
                LanSecurity::formatIpv4(swIps[k], ipBuf, sizeof(ipBuf));
                LOG_INFO(MODULE_LAN,
                         "DHCP IP healed for %s -> %s",
                         dev.sub_id,
                         ipBuf);
                enqueueConfigSnapshot("ip_healed");
            }
            delete snapshot;
            return;
        }
    }
}

__attribute__((noinline)) void handlePollFailure(uint8_t devIdx,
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
        if (g_configGen == expectedGen && devIdx < g_config.device_count) {
            DeviceRuntime& rt = g_runtime[devIdx];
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
            g_taskWork.poll.telBuf,
            sizeof(g_taskWork.poll.telBuf));
        if (len > 0u) {
            String topic = g_deviceId + "/lan/" + String(dev.sub_id) + "/telemetry";
            enqueueMqtt(topic, g_taskWork.poll.telBuf, len);
        }
    }

    if (shouldHeal && !isPausedForOta()) {
        tryHealDeviceIp(devIdx, expectedGen, dev, localIp, subnetMask);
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

__attribute__((noinline)) void pollSingleDevice(uint8_t devIdx,
                                                uint32_t expectedGen) {
    const LanConfig::DeviceConfig& dev = g_taskWork.poll.devCopy;
    const uint32_t localIp = LanDiscovery::ipToHostOrder(WiFi.localIP());
    const uint32_t subnetMask = LanDiscovery::ipToHostOrder(WiFi.subnetMask());

    WiFiClient client;
    const char* connErr = nullptr;
    if (!LanDiscovery::connectTarget(client,
                                     dev.ip,
                                     dev.port,
                                     localIp,
                                     subnetMask,
                                     LanDiscovery::POLL_CONNECT_TIMEOUT_MS,
                                     &connErr)) {
        handlePollFailure(devIdx, expectedGen, dev, connErr, localIp, subnetMask);
        return;
    }

    LanModbusCodec::RegSpan* spans = g_taskWork.poll.spans;
    for (uint8_t i = 0u; i < dev.reg_count; ++i) {
        spans[i].fc = dev.regs[i].fc;
        spans[i].addr = dev.regs[i].addr;
        spans[i].count = dev.regs[i].count;
    }

    LanModbusCodec::DecodedValue* values = g_taskWork.poll.values;
    bool* hasValue = g_taskWork.poll.hasValue;
    memset(hasValue, 0, sizeof(g_taskWork.poll.hasValue));

    uint16_t* regBuf = g_taskWork.poll.regBuf;
    bool anyModbusOk = false;
    bool socketBroken = false;
    const char* fatalErr = nullptr;

    uint8_t idx = 0u;
    while (idx < dev.reg_count && !socketBroken) {
        if (isPausedForOta()) {
            client.stop();
            return;
        }

        const LanModbusCodec::BatchPlan batch =
            LanModbusCodec::planNextBatch(spans, dev.reg_count, idx);
        uint8_t exCode = 0u;
        const LanModbusCodec::Status st =
            LanDiscovery::readRegisters(client,
                                        &g_txIdCounter,
                                        dev.unit_id,
                                        batch.fc,
                                        batch.startAddr,
                                        batch.totalWords,
                                        LanDiscovery::POLL_READ_TIMEOUT_MS,
                                        regBuf,
                                        &exCode);

        if (st == LanModbusCodec::Status::Ok) {
            anyModbusOk = true;
            uint16_t wordOff = 0u;
            for (uint8_t k = 0u; k < batch.entryCount; ++k) {
                const uint8_t regIdx = static_cast<uint8_t>(batch.startIdx + k);
                const LanConfig::RegDef& r = dev.regs[regIdx];
                decodeEntry(r, regBuf + wordOff, &values[regIdx], &hasValue[regIdx]);
                wordOff = static_cast<uint16_t>(wordOff + r.count);
            }
        } else if (st == LanModbusCodec::Status::Exception &&
                   exCode == 0x02u &&
                   batch.entryCount > 1u) {
            // Coalesced batch hit Illegal Data Address: fall back to individual reads
            for (uint8_t k = 0u; k < batch.entryCount; ++k) {
                const uint8_t regIdx = static_cast<uint8_t>(batch.startIdx + k);
                const LanConfig::RegDef& r = dev.regs[regIdx];
                uint8_t singleEx = 0u;
                const LanModbusCodec::Status stSingle =
                    LanDiscovery::readRegisters(client,
                                                &g_txIdCounter,
                                                dev.unit_id,
                                                r.fc,
                                                r.addr,
                                                r.count,
                                                LanDiscovery::POLL_READ_TIMEOUT_MS,
                                                regBuf,
                                                &singleEx);
                if (stSingle == LanModbusCodec::Status::Ok) {
                    anyModbusOk = true;
                    decodeEntry(r, regBuf, &values[regIdx], &hasValue[regIdx]);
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

    // Unconditionally close socket after every device poll cycle
    client.stop();

    if (anyModbusOk && !socketBroken) {
        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (g_configGen == expectedGen && devIdx < g_config.device_count) {
                g_runtime[devIdx].fails = 0u;
                g_runtime[devIdx].hasSentOfflinePulse = false;
            }
            xSemaphoreGive(g_mutex);
        }

        const size_t len = LanConfig::serializeTelemetryOnline(
            dev,
            millis() / 1000u,
            values,
            hasValue,
            g_taskWork.poll.telBuf,
            sizeof(g_taskWork.poll.telBuf));
        if (len > 0u) {
            String topic = g_deviceId + "/lan/" + String(dev.sub_id) + "/telemetry";
            enqueueMqtt(topic, g_taskWork.poll.telBuf, len);
        } else {
            LOG_WARN(MODULE_LAN, "%s telemetry exceeded 1024 B cap", dev.sub_id);
        }
    } else {
        handlePollFailure(devIdx,
                          expectedGen,
                          dev,
                          fatalErr ? fatalErr : "modbus_error",
                          localIp,
                          subnetMask);
    }
}

__attribute__((noinline)) void executePendingScan() {
    bool deep = false;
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
                              localIp,
                              subnetMask,
                              &g_txIdCounter,
                              g_taskWork.scan.found,
                              LanConfig::MAX_DISCOVERED_DEVICES,
                              &truncated,
                              &durationMs,
                              &g_otaPaused);

    char cidrBuf[24];
    LanSecurity::formatSubnetCidr(localIp, subnetMask, cidrBuf, sizeof(cidrBuf));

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
                                       g_taskWork.scan.outBuf,
                                       sizeof(g_taskWork.scan.outBuf));
    if (len > 0u) {
        enqueueMqtt(g_deviceId + "/lan/discovered", g_taskWork.scan.outBuf, len);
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

    // Drain queued outbound publishes exclusively on the Arduino loop() thread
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

    if (strcmp(cmd, "set_lan_devices") == 0) {
        auto* parsed = new (std::nothrow) LanConfig::GatewayConfig;
        if (!parsed) {
            enqueueConfigError("set", "nvs_error", "out of memory");
            return true;
        }

        const bool wifiUp = (WiFi.status() == WL_CONNECTED);
        const uint32_t localIp =
            wifiUp ? LanDiscovery::ipToHostOrder(WiFi.localIP()) : 0u;
        const uint32_t subnetMask =
            wifiUp ? LanDiscovery::ipToHostOrder(WiFi.subnetMask()) : 0u;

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

        const bool nvsOk = (parsed->device_count == 0u)
                               ? eraseConfigFromNvs()
                               : saveConfigToNvs(*parsed);
        uint8_t newCount = 0u;
        if (nvsOk) {
            g_config = *parsed;
            ++g_configGen;
            resetRuntimeAll();
            newCount = g_config.device_count;
        }
        xSemaphoreGive(g_mutex);
        delete parsed;

        if (!nvsOk) {
            enqueueConfigError("set", "nvs_error", "failed to save lan_cfg to NVS");
            return true;
        }

        LOG_INFO(MODULE_LAN, "Updated LAN config (%u devices)", newCount);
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

        const bool nvsOk = eraseConfigFromNvs();
        if (nvsOk) {
            LanConfig::initEmpty(&g_config);
            ++g_configGen;
            resetRuntimeAll();
        }
        xSemaphoreGive(g_mutex);

        if (!nvsOk) {
            enqueueConfigError("cleared", "nvs_error", "failed to erase lan_cfg");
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

        uint8_t devCount = 0u;
        uint32_t gen = 0u;
        if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            devCount = g_config.device_count;
            gen = g_configGen;
            xSemaphoreGive(g_mutex);
        }

        for (uint8_t i = 0u; i < devCount; ++i) {
            if (isScanPending() || isPausedForOta() || WiFi.status() != WL_CONNECTED) {
                break;
            }

            bool due = false;
            const uint32_t now = millis();

            if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (g_configGen == gen && i < g_config.device_count) {
                    const DeviceRuntime& rt = g_runtime[i];
                    uint16_t effIntervalS = g_config.devices[i].interval_s;
                    if (rt.fails >= HEAL_TRIGGER_FAILS &&
                        effIntervalS < OFFLINE_BACKOFF_INTERVAL_S) {
                        effIntervalS = OFFLINE_BACKOFF_INTERVAL_S;
                    }
                    const uint32_t intervalMs =
                        static_cast<uint32_t>(effIntervalS) * 1000u;
                    if (!rt.hasPolled || (now - rt.lastPollMs) >= intervalMs) {
                        due = true;
                        g_taskWork.poll.devCopy = g_config.devices[i];
                        g_runtime[i].hasPolled = true;
                        g_runtime[i].lastPollMs = now;
                    }
                }
                xSemaphoreGive(g_mutex);
            }

            if (due) {
                pollSingleDevice(i, gen);
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

#endif  // ENABLE_LAN_GATEWAY
