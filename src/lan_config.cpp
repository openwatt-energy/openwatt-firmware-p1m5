#include "lan_config.h"

#include <ArduinoJson.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include <esp_crc.h>
#endif

#include "lan_security.h"

namespace LanConfig {

namespace {

bool extractStrictLong(JsonVariantConst v, long* out) {
    if (v.isNull() || v.is<bool>() || !v.is<long>()) {
        return false;
    }
    *out = v.as<long>();
    return true;
}

bool extractStrictDouble(JsonVariantConst v, double* out) {
    if (v.isNull() || v.is<bool>() || !v.is<double>()) {
        return false;
    }
    *out = v.as<double>();
    return true;
}

ParseResult makeOk() {
    ParseResult r;
    r.ok = true;
    r.errorCode = "";
    r.detail[0] = '\0';
    return r;
}

ParseResult makeError(const char* code, const char* detail) {
    ParseResult r;
    r.ok = false;
    r.errorCode = code;
    snprintf(r.detail, sizeof(r.detail), "%s", detail ? detail : "");
    return r;
}

bool isNullTerminated(const char* buf, size_t size) {
    return memchr(buf, '\0', size) != nullptr;
}

// Lean zero-heap RFC 8259 JSON buffer writer (avoids ArduinoJson serializer template bloat)
class JsonBuf {
public:
    JsonBuf(char* buf, size_t cap)
        : buf_(buf), cap_(cap), pos_(0u), overflow_(false) {
        if (buf_ && cap_ > 0u) {
            buf_[0] = '\0';
        }
    }

    void raw(const char* s) {
        if (!s || overflow_) {
            return;
        }
        while (*s != '\0') {
            ch(*s++);
        }
    }

    void ch(char c) {
        if (overflow_ || !buf_ || pos_ + 1u >= cap_) {
            overflow_ = true;
            return;
        }
        buf_[pos_++] = c;
        buf_[pos_] = '\0';
    }

    void fmt(const char* pattern, ...) {
        if (overflow_ || !buf_ || pos_ >= cap_) {
            overflow_ = true;
            return;
        }
        va_list args;
        va_start(args, pattern);
        int n = vsnprintf(buf_ + pos_, cap_ - pos_, pattern, args);
        va_end(args);
        if (n < 0 || static_cast<size_t>(n) >= (cap_ - pos_)) {
            overflow_ = true;
            return;
        }
        pos_ += static_cast<size_t>(n);
    }

    void str(const char* s) {
        ch('"');
        if (s) {
            for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
                 *p != '\0' && !overflow_;
                 ++p) {
                switch (*p) {
                    case '"':
                        raw("\\\"");
                        break;
                    case '\\':
                        raw("\\\\");
                        break;
                    case '\b':
                        raw("\\b");
                        break;
                    case '\f':
                        raw("\\f");
                        break;
                    case '\n':
                        raw("\\n");
                        break;
                    case '\r':
                        raw("\\r");
                        break;
                    case '\t':
                        raw("\\t");
                        break;
                    default:
                        if (*p < 0x20u) {
                            fmt("\\u%04x", static_cast<unsigned>(*p));
                        } else {
                            ch(static_cast<char>(*p));
                        }
                        break;
                }
            }
        }
        ch('"');
    }

    void key(const char* k, bool needComma) {
        if (needComma) {
            ch(',');
        }
        str(k);
        ch(':');
    }

    bool overflow() const { return overflow_; }
    size_t length() const { return overflow_ ? 0u : pos_; }

private:
    char* buf_;
    size_t cap_;
    size_t pos_;
    bool overflow_;
};

size_t writeConfigSnapshot(const GatewayConfig& cfg,
                           const uint16_t fails[MAX_DEVICES],
                           const char* dongleId,
                           uint32_t ts,
                           uint32_t freeHeap,
                           const char* event,
                           bool includeRegs,
                           char* outBuf,
                           size_t limitPlusOne) {
    JsonBuf w(outBuf, limitPlusOne);
    w.ch('{');
    w.key("ts", false);
    w.fmt("%lu", static_cast<unsigned long>(ts));
    w.key("dongle_id", true);
    w.str(dongleId ? dongleId : "");
    w.key("status", true);
    w.str("ok");
    w.key("event", true);
    w.str(event ? event : "get");
    w.key("free_heap", true);
    w.fmt("%lu", static_cast<unsigned long>(freeHeap));
    w.key("count", true);
    w.fmt("%u", static_cast<unsigned>(cfg.device_count));
    if (!includeRegs) {
        w.key("regs_omitted", true);
        w.raw("true");
    }
    w.key("devices", true);
    w.ch('[');

    char ipBuf[16];
    for (uint8_t i = 0u; i < cfg.device_count && i < MAX_DEVICES; ++i) {
        if (i > 0u) {
            w.ch(',');
        }
        const DeviceConfig& d = cfg.devices[i];
        LanSecurity::formatIpv4(d.ip, ipBuf, sizeof(ipBuf));
        w.ch('{');
        w.key("sub_id", false);
        w.str(d.sub_id);
        w.key("adapter", true);
        w.str(d.adapter);
        w.key("ip", true);
        w.str(ipBuf);
        w.key("port", true);
        w.fmt("%u", static_cast<unsigned>(d.port));
        w.key("unit_id", true);
        w.fmt("%u", static_cast<unsigned>(d.unit_id));
        w.key("interval_s", true);
        w.fmt("%u", static_cast<unsigned>(d.interval_s));
        w.key("serial", true);
        w.str(d.serial);
        w.key("reg_count", true);
        w.fmt("%u", static_cast<unsigned>(d.reg_count));
        w.key("fails", true);
        w.fmt("%u", static_cast<unsigned>(fails ? fails[i] : 0u));

        if (includeRegs) {
            w.key("regs", true);
            w.ch('[');
            for (uint8_t j = 0u; j < d.reg_count && j < MAX_REGS_PER_DEVICE; ++j) {
                if (j > 0u) {
                    w.ch(',');
                }
                const RegDef& r = d.regs[j];
                w.ch('[');
                w.fmt("%u,%u,%u,",
                      static_cast<unsigned>(r.fc),
                      static_cast<unsigned>(r.addr),
                      static_cast<unsigned>(r.count));
                w.str(LanModbusCodec::regTypeToString(
                    static_cast<LanModbusCodec::RegType>(r.type)));
                w.ch(',');
                if (r.scale == 1.0f) {
                    w.ch('1');
                } else {
                    w.fmt("%.7g", static_cast<double>(r.scale));
                }
                w.ch(',');
                w.str(r.key);
                w.ch(']');
            }
            w.ch(']');
        }
        w.ch('}');
    }

    w.raw("]}");
    return w.length();
}

size_t writeDiscovered(const char* dongleId,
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
                       size_t limitPlusOne) {
    JsonBuf w(outBuf, limitPlusOne);
    w.ch('{');
    w.key("ts", false);
    w.fmt("%lu", static_cast<unsigned long>(ts));
    w.key("dongle_id", true);
    w.str(dongleId ? dongleId : "");
    if (reqId && reqId[0] != '\0') {
        w.key("req_id", true);
        w.str(reqId);
    }
    w.key("status", true);
    w.str(status ? status : "ok");

    if (status && strcmp(status, "rate_limited") == 0) {
        w.key("retry_after_s", true);
        w.fmt("%lu", static_cast<unsigned long>(retryAfterS));
    } else if (status && strcmp(status, "ok") == 0) {
        w.key("deep", true);
        w.raw(deep ? "true" : "false");
        w.key("duration_ms", true);
        w.fmt("%lu", static_cast<unsigned long>(durationMs));
        if (subnetCidr && subnetCidr[0] != '\0') {
            w.key("subnet", true);
            w.str(subnetCidr);
        }
        w.key("truncated", true);
        w.raw(truncated ? "true" : "false");
    }

    w.key("devices", true);
    w.ch('[');
    char ipBuf[16];
    for (uint8_t i = 0u; i < deviceCount; ++i) {
        if (i > 0u) {
            w.ch(',');
        }
        const DiscoveredDevice& d = devices[i];
        LanSecurity::formatIpv4(d.ip, ipBuf, sizeof(ipBuf));
        w.ch('{');
        w.key("ip", false);
        w.str(ipBuf);
        w.key("port", true);
        w.fmt("%u", static_cast<unsigned>(d.port));
        w.key("proto", true);
        w.str(d.proto);
        if (d.unit_id != 0u) {
            w.key("unit_id", true);
            w.fmt("%u", static_cast<unsigned>(d.unit_id));
        }
        w.key("modbus", true);
        w.raw(d.modbus ? "true" : "false");
        if (d.has_model_id) {
            w.key("model_id", true);
            w.fmt("%lu", static_cast<unsigned long>(d.model_id));
        }
        if (d.serial[0] != '\0') {
            w.key("serial", true);
            w.str(d.serial);
        }
        if (d.has_sunspec) {
            w.key("sunspec", true);
            w.raw(d.sunspec ? "true" : "false");
        }
        w.ch('}');
    }
    w.raw("]}");
    return w.length();
}

}  // namespace

uint32_t computeCrc32(const uint8_t* data, size_t len) {
#ifdef ESP_PLATFORM
    return esp_crc32_le(0u, data, static_cast<uint32_t>(len));
#else
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
#endif
}

void initEmpty(GatewayConfig* cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    finalizeCrc(cfg);
}

void finalizeCrc(GatewayConfig* cfg) {
    if (!cfg) {
        return;
    }
    cfg->magic = CONFIG_MAGIC;
    cfg->version = CONFIG_VERSION;
    cfg->reserved = 0u;
    cfg->crc32 = computeCrc32(reinterpret_cast<const uint8_t*>(cfg),
                              offsetof(GatewayConfig, crc32));
}

bool validateBlob(const GatewayConfig* cfg) {
    if (!cfg) {
        return false;
    }
    if (cfg->magic != CONFIG_MAGIC || cfg->version != CONFIG_VERSION) {
        return false;
    }
    if (cfg->device_count > MAX_DEVICES) {
        return false;
    }
    const uint32_t expected = computeCrc32(reinterpret_cast<const uint8_t*>(cfg),
                                           offsetof(GatewayConfig, crc32));
    if (cfg->crc32 != expected) {
        return false;
    }

    for (uint8_t i = 0u; i < cfg->device_count; ++i) {
        const DeviceConfig& d = cfg->devices[i];
        if (!isNullTerminated(d.sub_id, sizeof(d.sub_id)) ||
            !isNullTerminated(d.adapter, sizeof(d.adapter)) ||
            !isNullTerminated(d.serial, sizeof(d.serial))) {
            return false;
        }
        if (!LanSecurity::isValidSubId(d.sub_id) ||
            !LanSecurity::isValidAdapter(d.adapter) ||
            !LanSecurity::isValidSerial(d.serial)) {
            return false;
        }
        if (!LanSecurity::isRfc1918(d.ip) || !LanSecurity::isAllowedPort(d.port)) {
            return false;
        }
        if (d.interval_s < MIN_INTERVAL_S || d.interval_s > MAX_INTERVAL_S) {
            return false;
        }
        if (d.reg_count == 0u || d.reg_count > MAX_REGS_PER_DEVICE) {
            return false;
        }
        for (uint8_t j = 0u; j < d.reg_count; ++j) {
            const RegDef& r = d.regs[j];
            if (!LanModbusCodec::isReadOnlyFc(r.fc)) {
                return false;
            }
            if (r.type > static_cast<uint8_t>(LanModbusCodec::RegType::U64)) {
                return false;
            }
            const auto rt = static_cast<LanModbusCodec::RegType>(r.type);
            if (r.count != LanModbusCodec::expectedRegCount(rt)) {
                return false;
            }
            if (isnan(r.scale) || isinf(r.scale) || r.scale == 0.0f) {
                return false;
            }
            if (!isNullTerminated(r.key, sizeof(r.key)) ||
                !LanSecurity::isValidRegKey(r.key)) {
                return false;
            }
        }
    }
    return true;
}

ParseResult parseSetLanDevices(const char* json,
                               size_t len,
                               uint32_t localIp,
                               uint32_t subnetMask,
                               GatewayConfig* outCfg) {
    if (!json || !outCfg) {
        return makeError("invalid_json", "null payload");
    }
    if (len > MAX_PAYLOAD_BYTES) {
        return makeError("payload_too_large", "payload exceeds 3584 bytes");
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, json, len);
    if (err) {
        return makeError("invalid_json", err.c_str());
    }

    if (!doc["devices"].is<JsonArrayConst>()) {
        return makeError("invalid_json", "missing or non-array 'devices' field");
    }

    JsonArrayConst devArr = doc["devices"].as<JsonArrayConst>();
    if (devArr.size() > MAX_DEVICES) {
        return makeError("too_many_devices", "max 4 devices allowed");
    }

    initEmpty(outCfg);

    if (devArr.size() == 0u) {
        return makeOk();
    }

    if (localIp == 0u || subnetMask == 0u) {
        return makeError("wifi_disconnected", "WiFi STA not connected");
    }

    char detail[96];
    uint8_t devIdx = 0u;

    for (JsonVariantConst devVar : devArr) {
        if (!devVar.is<JsonObjectConst>()) {
            snprintf(detail, sizeof(detail), "device[%u] is not an object", devIdx);
            return makeError("invalid_json", detail);
        }
        JsonObjectConst devObj = devVar.as<JsonObjectConst>();
        DeviceConfig& dev = outCfg->devices[devIdx];

        // sub_id (required, unique)
        if (!devObj["sub_id"].is<const char*>()) {
            snprintf(detail, sizeof(detail), "device[%u] missing sub_id", devIdx);
            return makeError("invalid_sub_id", detail);
        }
        const char* subId = devObj["sub_id"].as<const char*>();
        if (!LanSecurity::isValidSubId(subId)) {
            snprintf(detail, sizeof(detail), "device[%u] invalid sub_id", devIdx);
            return makeError("invalid_sub_id", detail);
        }
        for (uint8_t prev = 0u; prev < devIdx; ++prev) {
            if (strcmp(outCfg->devices[prev].sub_id, subId) == 0) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u] duplicate sub_id %s",
                         devIdx,
                         subId);
                return makeError("duplicate_sub_id", detail);
            }
        }
        snprintf(dev.sub_id, sizeof(dev.sub_id), "%s", subId);

        // adapter (optional, default "p1m5_lan_modbus")
        JsonVariantConst adapterVar = devObj["adapter"];
        if (adapterVar.isUnbound()) {
            snprintf(dev.adapter, sizeof(dev.adapter), "%s", "p1m5_lan_modbus");
        } else if (!adapterVar.is<const char*>() ||
                   !LanSecurity::isValidAdapter(adapterVar.as<const char*>())) {
            snprintf(detail, sizeof(detail), "device[%u] invalid adapter", devIdx);
            return makeError("invalid_adapter", detail);
        } else {
            snprintf(dev.adapter,
                     sizeof(dev.adapter),
                     "%s",
                     adapterVar.as<const char*>());
        }

        // ip (required, RFC1918 + same subnet)
        if (!devObj["ip"].is<const char*>()) {
            snprintf(detail, sizeof(detail), "device[%u] missing ip", devIdx);
            return makeError("ip_not_allowed", detail);
        }
        const char* ipStr = devObj["ip"].as<const char*>();
        uint32_t ipHost = 0u;
        if (!LanSecurity::parseIpv4(ipStr, &ipHost) ||
            !LanSecurity::isAllowedLanTarget(ipHost, localIp, subnetMask)) {
            snprintf(detail,
                     sizeof(detail),
                     "device[%u] ip %s outside local RFC1918 subnet",
                     devIdx,
                     ipStr);
            return makeError("ip_not_allowed", detail);
        }
        dev.ip = ipHost;

        // port (optional, default 502, allowlist 502 or 1024..65535)
        JsonVariantConst portVar = devObj["port"];
        if (portVar.isUnbound()) {
            dev.port = DEFAULT_PORT;
        } else {
            long portVal = 0;
            if (!extractStrictLong(portVar, &portVal) ||
                portVal < 1L || portVal > 65535L ||
                !LanSecurity::isAllowedPort(static_cast<uint16_t>(portVal))) {
                snprintf(detail, sizeof(detail), "device[%u] invalid port", devIdx);
                return makeError("invalid_port", detail);
            }
            dev.port = static_cast<uint16_t>(portVal);
        }

        // unit_id (required, 0..255)
        long unitVal = 0;
        if (!extractStrictLong(devObj["unit_id"], &unitVal) ||
            unitVal < 0L || unitVal > 255L) {
            snprintf(detail, sizeof(detail), "device[%u] invalid unit_id", devIdx);
            return makeError("invalid_unit_id", detail);
        }
        dev.unit_id = static_cast<uint8_t>(unitVal);

        // interval_s (optional, default 15, 10..3600)
        JsonVariantConst intVar = devObj["interval_s"];
        if (intVar.isUnbound()) {
            dev.interval_s = DEFAULT_INTERVAL_S;
        } else {
            long iv = 0;
            if (!extractStrictLong(intVar, &iv) ||
                iv < MIN_INTERVAL_S || iv > MAX_INTERVAL_S) {
                snprintf(detail, sizeof(detail), "device[%u] invalid interval_s", devIdx);
                return makeError("invalid_interval", detail);
            }
            dev.interval_s = static_cast<uint16_t>(iv);
        }

        // serial (optional, default "")
        JsonVariantConst serVar = devObj["serial"];
        if (serVar.isUnbound()) {
            dev.serial[0] = '\0';
        } else if (!serVar.is<const char*>() ||
                   !LanSecurity::isValidSerial(serVar.as<const char*>())) {
            snprintf(detail, sizeof(detail), "device[%u] invalid serial", devIdx);
            return makeError("invalid_serial", detail);
        } else {
            snprintf(dev.serial,
                     sizeof(dev.serial),
                     "%s",
                     serVar.as<const char*>());
        }

        // regs (required non-empty array, 1..16 tuples)
        if (!devObj["regs"].is<JsonArrayConst>()) {
            snprintf(detail, sizeof(detail), "device[%u] missing regs array", devIdx);
            return makeError("too_many_regs", detail);
        }
        JsonArrayConst regsArr = devObj["regs"].as<JsonArrayConst>();
        if (regsArr.size() == 0u || regsArr.size() > MAX_REGS_PER_DEVICE) {
            snprintf(detail,
                     sizeof(detail),
                     "device[%u] regs count must be 1..16",
                     devIdx);
            return makeError("too_many_regs", detail);
        }

        uint8_t regIdx = 0u;
        for (JsonVariantConst regVar : regsArr) {
            if (!regVar.is<JsonArrayConst>()) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] not an array",
                         devIdx,
                         regIdx);
                return makeError("invalid_json", detail);
            }
            JsonArrayConst tup = regVar.as<JsonArrayConst>();
            if (tup.size() != 6u) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] must have 6 elements",
                         devIdx,
                         regIdx);
                return makeError("invalid_json", detail);
            }

            // [0] fc: 3 or 4 ONLY
            long fcVal = 0;
            if (!extractStrictLong(tup[0], &fcVal) ||
                fcVal < 0L || fcVal > 255L ||
                !LanModbusCodec::isReadOnlyFc(static_cast<uint8_t>(fcVal))) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] fc must be 3 or 4",
                         devIdx,
                         regIdx);
                return makeError("invalid_fc", detail);
            }

            // [1] addr: 0..65535
            long addrVal = 0;
            if (!extractStrictLong(tup[1], &addrVal) ||
                addrVal < 0L || addrVal > 65535L) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] addr out of range 0..65535",
                         devIdx,
                         regIdx);
                return makeError("invalid_json", detail);
            }

            // [3] type: u16, s16, u32, s32, u64
            LanModbusCodec::RegType regType;
            if (!tup[3].is<const char*>() ||
                !LanModbusCodec::parseRegType(tup[3].as<const char*>(), &regType)) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] unsupported type",
                         devIdx,
                         regIdx);
                return makeError("invalid_reg_type", detail);
            }

            // [2] count: must match type and not overflow 16-bit address space
            long countVal = 0;
            const uint8_t expectedCnt = LanModbusCodec::expectedRegCount(regType);
            if (!extractStrictLong(tup[2], &countVal) ||
                countVal != static_cast<long>(expectedCnt) ||
                (addrVal + countVal) > 65536L) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] count mismatch for type",
                         devIdx,
                         regIdx);
                return makeError("invalid_reg_count", detail);
            }

            // [4] scale: finite non-zero number
            double scaleD = 0.0;
            if (!extractStrictDouble(tup[4], &scaleD) ||
                isnan(scaleD) || isinf(scaleD) || scaleD == 0.0) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] invalid scale",
                         devIdx,
                         regIdx);
                return makeError("invalid_scale", detail);
            }
            const float scaleF = static_cast<float>(scaleD);
            if (isnan(scaleF) || isinf(scaleF) || scaleF == 0.0f) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] scale out of float range",
                         devIdx,
                         regIdx);
                return makeError("invalid_scale", detail);
            }

            // [5] key: valid identifier, not reserved, unique within device
            if (!tup[5].is<const char*>() ||
                !LanSecurity::isValidRegKey(tup[5].as<const char*>())) {
                snprintf(detail,
                         sizeof(detail),
                         "device[%u].regs[%u] invalid key",
                         devIdx,
                         regIdx);
                return makeError("invalid_reg_key", detail);
            }
            const char* keyStr = tup[5].as<const char*>();
            for (uint8_t k = 0u; k < regIdx; ++k) {
                if (strcmp(dev.regs[k].key, keyStr) == 0) {
                    snprintf(detail,
                             sizeof(detail),
                             "device[%u].regs[%u] duplicate key %s",
                             devIdx,
                             regIdx,
                             keyStr);
                    return makeError("duplicate_reg_key", detail);
                }
            }

            RegDef& r = dev.regs[regIdx];
            r.fc = static_cast<uint8_t>(fcVal);
            r.addr = static_cast<uint16_t>(addrVal);
            r.count = static_cast<uint8_t>(countVal);
            r.type = static_cast<uint8_t>(regType);
            r.scale = scaleF;
            snprintf(r.key, sizeof(r.key), "%s", keyStr);
            ++regIdx;
        }

        dev.reg_count = regIdx;
        ++devIdx;
    }

    outCfg->device_count = devIdx;
    finalizeCrc(outCfg);
    return makeOk();
}

size_t serializeConfigSnapshot(const GatewayConfig& cfg,
                               const uint16_t fails[MAX_DEVICES],
                               const char* dongleId,
                               uint32_t ts,
                               uint32_t freeHeap,
                               const char* event,
                               char* outBuf,
                               size_t outBufSize) {
    if (!outBuf || outBufSize == 0u) {
        return 0u;
    }
    const size_t cap =
        (outBufSize <= MAX_PAYLOAD_BYTES + 1u) ? outBufSize : (MAX_PAYLOAD_BYTES + 1u);

    size_t len = writeConfigSnapshot(
        cfg, fails, dongleId, ts, freeHeap, event, true, outBuf, cap);
    if (len > 0u) {
        return len;
    }
    return writeConfigSnapshot(
        cfg, fails, dongleId, ts, freeHeap, event, false, outBuf, cap);
}

size_t serializeConfigError(const char* dongleId,
                            uint32_t ts,
                            const char* event,
                            const char* errorCode,
                            const char* detail,
                            char* outBuf,
                            size_t outBufSize) {
    if (!outBuf || outBufSize == 0u) {
        return 0u;
    }
    JsonBuf w(outBuf, outBufSize);
    w.ch('{');
    w.key("ts", false);
    w.fmt("%lu", static_cast<unsigned long>(ts));
    w.key("dongle_id", true);
    w.str(dongleId ? dongleId : "");
    w.key("status", true);
    w.str("error");
    w.key("event", true);
    w.str(event ? event : "set");
    w.key("error", true);
    w.str(errorCode ? errorCode : "invalid_json");
    w.key("detail", true);
    w.str(detail ? detail : "");
    w.ch('}');
    return w.length();
}

size_t serializeTelemetryOffline(const DeviceConfig& dev,
                                 uint32_t ts,
                                 const char* errCode,
                                 char* outBuf,
                                 size_t outBufSize) {
    if (!outBuf || outBufSize == 0u) {
        return 0u;
    }
    char ipBuf[16];
    LanSecurity::formatIpv4(dev.ip, ipBuf, sizeof(ipBuf));

    JsonBuf w(outBuf, outBufSize);
    w.ch('{');
    w.key("ts", false);
    w.fmt("%lu", static_cast<unsigned long>(ts));
    w.key("sub_id", true);
    w.str(dev.sub_id);
    w.key("adapter", true);
    w.str(dev.adapter);
    w.key("ip", true);
    w.str(ipBuf);
    w.key("online", true);
    w.raw("false");
    w.key("err", true);
    w.str(errCode ? errCode : "tcp_timeout");
    w.ch('}');
    return w.length();
}

size_t serializeTelemetryOnline(const DeviceConfig& dev,
                                uint32_t ts,
                                const LanModbusCodec::DecodedValue* values,
                                const bool* hasValue,
                                char* outBuf,
                                size_t outBufSize) {
    if (!outBuf || outBufSize == 0u) {
        return 0u;
    }
    const size_t cap = (outBufSize <= MAX_TELEMETRY_BYTES + 1u)
                           ? outBufSize
                           : (MAX_TELEMETRY_BYTES + 1u);
    char ipBuf[16];
    LanSecurity::formatIpv4(dev.ip, ipBuf, sizeof(ipBuf));

    JsonBuf w(outBuf, cap);
    w.ch('{');
    w.key("ts", false);
    w.fmt("%lu", static_cast<unsigned long>(ts));
    w.key("sub_id", true);
    w.str(dev.sub_id);
    w.key("adapter", true);
    w.str(dev.adapter);
    w.key("ip", true);
    w.str(ipBuf);
    w.key("online", true);
    w.raw("true");

    if (values && hasValue) {
        for (uint8_t i = 0u; i < dev.reg_count && i < MAX_REGS_PER_DEVICE; ++i) {
            if (!hasValue[i] || values[i].isNan) {
                continue;
            }
            w.key(dev.regs[i].key, true);
            if (values[i].isInteger) {
                if (values[i].isSigned) {
                    w.fmt("%lld", static_cast<long long>(values[i].sVal));
                } else {
                    w.fmt("%llu", static_cast<unsigned long long>(values[i].uVal));
                }
            } else {
                w.fmt("%.7g", values[i].fVal);
            }
        }
    }

    w.ch('}');
    return w.length();
}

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
                           size_t outBufSize) {
    if (!outBuf || outBufSize == 0u) {
        return 0u;
    }
    const size_t cap =
        (outBufSize <= MAX_PAYLOAD_BYTES + 1u) ? outBufSize : (MAX_PAYLOAD_BYTES + 1u);

    uint8_t count = deviceCount;
    if (count > MAX_DISCOVERED_DEVICES) {
        count = MAX_DISCOVERED_DEVICES;
        truncated = true;
    }

    while (true) {
        size_t len = writeDiscovered(dongleId,
                                     ts,
                                     reqId,
                                     status,
                                     deep,
                                     durationMs,
                                     subnetCidr,
                                     truncated,
                                     devices,
                                     count,
                                     retryAfterS,
                                     outBuf,
                                     cap);
        if (len > 0u || count == 0u) {
            return len;
        }
        --count;
        truncated = true;
    }
}

}  // namespace LanConfig
