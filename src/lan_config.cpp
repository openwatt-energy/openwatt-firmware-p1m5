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

void copyStr(char* dst, size_t dstCap, const char* src) {
    if (!dst || dstCap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = strnlen(src, dstCap - 1u);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

__attribute__((noinline)) ParseResult makeError(const char* code, const char* detail) {
    ParseResult r;
    r.ok = false;
    r.errorCode = code;
    copyStr(r.detail, sizeof(r.detail), detail ? detail : code);
    return r;
}

bool isNullTerminated(const char* buf, size_t size) {
    return memchr(buf, '\0', size) != nullptr;
}

ParseResult deserializeCommandDoc(const char* json, size_t len, JsonDocument* doc) {
    if (!json || !doc) {
        return makeError("invalid_json", "null payload");
    }
    if (len > MAX_PAYLOAD_BYTES) {
        return makeError("payload_too_large", "payload exceeds 3584 bytes");
    }
    DeserializationError err = deserializeJson(*doc, json, len);
    if (err) {
        return makeError("invalid_json", err.c_str());
    }
    return makeOk();
}

class BinWriter {
public:
    BinWriter(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap), pos_(0u), err_(false) {}

    void u8(uint8_t v) {
        if (err_ || pos_ + 1u > cap_) {
            err_ = true;
            return;
        }
        buf_[pos_++] = v;
    }

    void u16(uint16_t v) {
        u8(static_cast<uint8_t>(v & 0xFFu));
        u8(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }

    __attribute__((noinline)) void u32(uint32_t v) {
        u16(static_cast<uint16_t>(v & 0xFFFFu));
        u16(static_cast<uint16_t>((v >> 16) & 0xFFFFu));
    }

    void f32(float v) {
        uint32_t bits = 0u;
        memcpy(&bits, &v, sizeof(bits));
        u32(bits);
    }

    __attribute__((noinline)) void str(const char* s, size_t maxLen) {
        const size_t len = s ? strnlen(s, maxLen) : 0u;
        if (len > 255u || err_ || pos_ + 1u + len > cap_) {
            err_ = true;
            return;
        }
        u8(static_cast<uint8_t>(len));
        if (len > 0u) {
            memcpy(buf_ + pos_, s, len);
            pos_ += len;
        }
    }

    bool ok() const { return !err_; }
    size_t pos() const { return pos_; }

private:
    uint8_t* buf_;
    size_t cap_;
    size_t pos_;
    bool err_;
};

class BinReader {
public:
    BinReader(const uint8_t* buf, size_t len) : buf_(buf), len_(len), pos_(0u), err_(false) {}

    uint8_t u8() {
        if (err_ || pos_ + 1u > len_) {
            err_ = true;
            return 0u;
        }
        return buf_[pos_++];
    }

    uint16_t u16() {
        uint16_t b0 = u8();
        return static_cast<uint16_t>(b0 | (static_cast<uint16_t>(u8()) << 8));
    }

    __attribute__((noinline)) uint32_t u32() {
        uint32_t w0 = u16();
        return w0 | (static_cast<uint32_t>(u16()) << 16);
    }

    float f32() {
        uint32_t bits = u32();
        float v = 0.0f;
        memcpy(&v, &bits, sizeof(v));
        return v;
    }

    __attribute__((noinline)) void str(char* out, size_t outCap) {
        const uint8_t len = u8();
        if (err_ || static_cast<size_t>(len) >= outCap || pos_ + len > len_) {
            err_ = true;
            return;
        }
        if (len > 0u) {
            memcpy(out, buf_ + pos_, len);
            pos_ += len;
        }
        out[len] = '\0';
    }

    bool ok() const { return !err_; }
    size_t remaining() const { return err_ ? 0u : (len_ - pos_); }

private:
    const uint8_t* buf_;
    size_t len_;
    size_t pos_;
    bool err_;
};

// Lean zero-heap RFC 8259 JSON buffer writer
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
                    case '"': raw("\\\""); break;
                    case '\\': raw("\\\\"); break;
                    case '\b': raw("\\b"); break;
                    case '\f': raw("\\f"); break;
                    case '\n': raw("\\n"); break;
                    case '\r': raw("\\r"); break;
                    case '\t': raw("\\t"); break;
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

    __attribute__((noinline)) void key(const char* k, bool comma = true) {
        if (comma) {
            ch(',');
        }
        str(k);
        ch(':');
    }

    __attribute__((noinline)) void kvStr(const char* k, const char* v, bool comma = true) {
        key(k, comma);
        str(v);
    }

    __attribute__((noinline)) void kvU32(const char* k, uint32_t v, bool comma = true) {
        key(k, comma);
        fmt("%lu", static_cast<unsigned long>(v));
    }

    __attribute__((noinline)) void kvBool(const char* k, bool v, bool comma = true) {
        key(k, comma);
        raw(v ? "true" : "false");
    }

    __attribute__((noinline)) void scale(float s) {
        if (s == 1.0f) {
            ch('1');
        } else {
            fmt("%.7g", static_cast<double>(s));
        }
    }

    size_t length() const { return overflow_ ? 0u : pos_; }

private:
    char* buf_;
    size_t cap_;
    size_t pos_;
    bool overflow_;
};

__attribute__((noinline)) JsonVariantConst objGet(JsonObjectConst obj, const char* key) {
    return obj[key];
}

__attribute__((noinline)) const char* objGetStr(JsonObjectConst obj, const char* key) {
    JsonVariantConst v = obj[key];
    return v.is<const char*>() ? v.as<const char*>() : nullptr;
}

__attribute__((noinline)) JsonVariantConst arrGet(JsonArrayConst arr, size_t idx) {
    return arr[idx];
}

__attribute__((noinline)) bool extractScaleFloat(JsonVariantConst v, float* out) {
    double scaleD = 0.0;
    if (!extractStrictDouble(v, &scaleD) || isnan(scaleD) || isinf(scaleD) || scaleD == 0.0) {
        return false;
    }
    const float f = static_cast<float>(scaleD);
    if (isnan(f) || isinf(f) || f == 0.0f) {
        return false;
    }
    *out = f;
    return true;
}

ParseResult parseDeviceObject(JsonObjectConst devObj,
                              uint32_t localIp,
                              uint32_t subnetMask,
                              DeviceConfig* outDev) {
    memset(outDev, 0, sizeof(*outDev));

    // sub_id
    const char* subId = objGetStr(devObj, "sub_id");
    if (!subId || !LanSecurity::isValidSubId(subId)) {
        return makeError("invalid_sub_id", "invalid sub_id");
    }
    copyStr(outDev->sub_id, sizeof(outDev->sub_id), subId);

    // proto (optional, default "modbus_tcp")
    Proto proto = Proto::ModbusTcp;
    JsonVariantConst protoVar = objGet(devObj, "proto");
    if (!protoVar.isUnbound()) {
        const char* pStr = protoVar.is<const char*>() ? protoVar.as<const char*>() : nullptr;
        if (!pStr || !parseProto(pStr, &proto)) {
            return makeError("invalid_proto", "invalid proto");
        }
    }
    outDev->proto = proto;

    // adapter
    JsonVariantConst adapterVar = objGet(devObj, "adapter");
    if (adapterVar.isUnbound()) {
        copyStr(outDev->adapter,
                sizeof(outDev->adapter),
                (proto == Proto::HttpJson) ? "p1m5_lan_http" : "p1m5_lan_modbus");
    } else {
        const char* aStr = adapterVar.is<const char*>() ? adapterVar.as<const char*>() : nullptr;
        if (!aStr || !LanSecurity::isValidAdapter(aStr)) {
            return makeError("invalid_adapter", "invalid adapter");
        }
        copyStr(outDev->adapter, sizeof(outDev->adapter), aStr);
    }

    // ip
    uint32_t ipHost = 0u;
    const char* ipStr = objGetStr(devObj, "ip");
    if (!ipStr || !LanSecurity::parseIpv4(ipStr, &ipHost) ||
        !LanSecurity::isAllowedLanTarget(ipHost, localIp, subnetMask)) {
        return makeError("ip_not_allowed", "ip outside local RFC1918 subnet");
    }
    outDev->ip = ipHost;

    // port
    JsonVariantConst portVar = objGet(devObj, "port");
    if (portVar.isUnbound()) {
        outDev->port = (proto == Proto::HttpJson) ? DEFAULT_HTTP_PORT : DEFAULT_PORT;
    } else {
        long portVal = 0;
        if (!extractStrictLong(portVar, &portVal) ||
            portVal < 1L || portVal > 65535L ||
            !LanSecurity::isAllowedPort(static_cast<uint16_t>(portVal))) {
            return makeError("invalid_port", "invalid port");
        }
        outDev->port = static_cast<uint16_t>(portVal);
    }

    // interval_s
    JsonVariantConst intVar = objGet(devObj, "interval_s");
    if (intVar.isUnbound()) {
        outDev->interval_s = DEFAULT_INTERVAL_S;
    } else {
        long iv = 0;
        if (!extractStrictLong(intVar, &iv) || iv < MIN_INTERVAL_S || iv > MAX_INTERVAL_S) {
            return makeError("invalid_interval", "invalid interval_s");
        }
        outDev->interval_s = static_cast<uint16_t>(iv);
    }

    // serial
    JsonVariantConst serVar = objGet(devObj, "serial");
    if (!serVar.isUnbound()) {
        const char* sStr = serVar.is<const char*>() ? serVar.as<const char*>() : nullptr;
        if (!sStr || !LanSecurity::isValidSerial(sStr)) {
            return makeError("invalid_serial", "invalid serial");
        }
        copyStr(outDev->serial, sizeof(outDev->serial), sStr);
    }

    if (proto == Proto::ModbusTcp) {
        long unitVal = 0;
        if (!extractStrictLong(objGet(devObj, "unit_id"), &unitVal) || unitVal < 0L || unitVal > 255L) {
            return makeError("invalid_unit_id", "invalid unit_id");
        }
        outDev->modbus.unit_id = static_cast<uint8_t>(unitVal);

        JsonVariantConst regsField = objGet(devObj, "regs");
        if (!regsField.is<JsonArrayConst>()) {
            return makeError("too_many_regs", "missing regs");
        }
        JsonArrayConst regsArr = regsField.as<JsonArrayConst>();
        if (regsArr.size() == 0u || regsArr.size() > MAX_REGS_PER_DEVICE) {
            return makeError("too_many_regs", "regs must be 1..16");
        }

        uint8_t regIdx = 0u;
        for (JsonVariantConst regVar : regsArr) {
            if (!regVar.is<JsonArrayConst>()) {
                return makeError("invalid_json", "reg not array");
            }
            JsonArrayConst tup = regVar.as<JsonArrayConst>();
            if (tup.size() != 6u) {
                return makeError("invalid_json", "reg tuple len!=6");
            }
            long fcVal = 0;
            if (!extractStrictLong(arrGet(tup, 0u), &fcVal) || fcVal < 0L || fcVal > 255L ||
                !LanModbusCodec::isReadOnlyFc(static_cast<uint8_t>(fcVal))) {
                return makeError("invalid_fc", "fc must be 3 or 4");
            }
            long addrVal = 0;
            if (!extractStrictLong(arrGet(tup, 1u), &addrVal) || addrVal < 0L || addrVal > 65535L) {
                return makeError("invalid_json", "addr out of range");
            }
            LanModbusCodec::RegType regType;
            JsonVariantConst tVar = arrGet(tup, 3u);
            if (!tVar.is<const char*>() || !LanModbusCodec::parseRegType(tVar.as<const char*>(), &regType)) {
                return makeError("invalid_reg_type", "unsupported reg type");
            }
            long countVal = 0;
            if (!extractStrictLong(arrGet(tup, 2u), &countVal) ||
                countVal != static_cast<long>(LanModbusCodec::expectedRegCount(regType)) ||
                (addrVal + countVal) > 65536L) {
                return makeError("invalid_reg_count", "reg count mismatch");
            }
            float scaleF = 0.0f;
            if (!extractScaleFloat(arrGet(tup, 4u), &scaleF)) {
                return makeError("invalid_scale", "invalid scale");
            }
            JsonVariantConst kVar = arrGet(tup, 5u);
            const char* keyStr = kVar.is<const char*>() ? kVar.as<const char*>() : nullptr;
            if (!keyStr || !LanSecurity::isValidRegKey(keyStr)) {
                return makeError("invalid_reg_key", "invalid reg key");
            }
            for (uint8_t k = 0u; k < regIdx; ++k) {
                if (strcmp(outDev->modbus.regs[k].key, keyStr) == 0) {
                    return makeError("duplicate_reg_key", "duplicate reg key");
                }
            }
            RegDef& r = outDev->modbus.regs[regIdx++];
            r.fc = static_cast<uint8_t>(fcVal);
            r.addr = static_cast<uint16_t>(addrVal);
            r.count = static_cast<uint8_t>(countVal);
            r.type = static_cast<uint8_t>(regType);
            r.scale = scaleF;
            copyStr(r.key, sizeof(r.key), keyStr);
        }
        outDev->modbus.reg_count = regIdx;
        return makeOk();
    }

    // Proto::HttpJson
    JsonVariantConst epField = objGet(devObj, "endpoints");
    if (!epField.is<JsonArrayConst>()) {
        return makeError("invalid_endpoint", "missing endpoints");
    }
    JsonArrayConst epArr = epField.as<JsonArrayConst>();
    if (epArr.size() == 0u || epArr.size() > MAX_HTTP_ENDPOINTS) {
        return makeError("too_many_endpoints", "endpoints must be 1..3");
    }
    uint8_t epIdx = 0u;
    for (JsonVariantConst epVar : epArr) {
        const char* epStr = epVar.is<const char*>() ? epVar.as<const char*>() : nullptr;
        if (!epStr || !LanSecurity::isValidHttpPath(epStr)) {
            return makeError("invalid_endpoint", "invalid endpoint path");
        }
        copyStr(outDev->http.endpoints[epIdx++], sizeof(outDev->http.endpoints[0]), epStr);
    }
    outDev->http.endpoint_count = epIdx;

    JsonVariantConst fldField = objGet(devObj, "fields");
    if (!fldField.is<JsonArrayConst>()) {
        return makeError("too_many_fields", "missing fields");
    }
    JsonArrayConst fldArr = fldField.as<JsonArrayConst>();
    if (fldArr.size() == 0u || fldArr.size() > MAX_HTTP_FIELDS) {
        return makeError("too_many_fields", "fields must be 1..16");
    }
    uint8_t fldIdx = 0u;
    for (JsonVariantConst fldVar : fldArr) {
        if (!fldVar.is<JsonArrayConst>()) {
            return makeError("invalid_json", "field not array");
        }
        JsonArrayConst tup = fldVar.as<JsonArrayConst>();
        if (tup.size() != 5u) {
            return makeError("invalid_json", "field tuple len!=5");
        }
        long epRef = 0;
        if (!extractStrictLong(arrGet(tup, 0u), &epRef) || epRef < 0L || epRef >= static_cast<long>(epIdx)) {
            return makeError("invalid_endpoint_idx", "invalid ep_idx");
        }
        JsonVariantConst jpVar = arrGet(tup, 1u);
        const char* jpStr = jpVar.is<const char*>() ? jpVar.as<const char*>() : nullptr;
        if (!jpStr || !LanSecurity::isValidJsonPath(jpStr)) {
            return makeError("invalid_json_path", "invalid json_path");
        }
        LanHttpCodec::FieldType fType;
        JsonVariantConst ftVar = arrGet(tup, 2u);
        if (!ftVar.is<const char*>() || !LanHttpCodec::parseFieldType(ftVar.as<const char*>(), &fType)) {
            return makeError("invalid_field_type", "invalid field type");
        }
        float scaleF = 0.0f;
        if (!extractScaleFloat(arrGet(tup, 3u), &scaleF) ||
            (fType != LanHttpCodec::FieldType::Num && scaleF != 1.0f)) {
            return makeError("invalid_scale", "invalid scale");
        }
        JsonVariantConst kVar = arrGet(tup, 4u);
        const char* keyStr = kVar.is<const char*>() ? kVar.as<const char*>() : nullptr;
        if (!keyStr || !LanSecurity::isValidRegKey(keyStr)) {
            return makeError("invalid_reg_key", "invalid key");
        }
        for (uint8_t k = 0u; k < fldIdx; ++k) {
            if (strcmp(outDev->http.fields[k].key, keyStr) == 0) {
                return makeError("duplicate_reg_key", "duplicate key");
            }
        }
        LanHttpCodec::HttpFieldSpec& f = outDev->http.fields[fldIdx++];
        f.ep_idx = static_cast<uint8_t>(epRef);
        f.type = static_cast<uint8_t>(fType);
        f.scale = scaleF;
        copyStr(f.json_path, sizeof(f.json_path), jpStr);
        copyStr(f.key, sizeof(f.key), keyStr);
    }
    outDev->http.field_count = fldIdx;
    return makeOk();
}

void writeTelemetryEnvelope(JsonBuf& w, const DeviceConfig& dev, uint32_t ts, bool online) {
    char ipBuf[16];
    LanSecurity::formatIpv4(dev.ip, ipBuf, sizeof(ipBuf));
    w.ch('{');
    w.kvU32("ts", ts, false);
    w.kvStr("sub_id", dev.sub_id);
    w.kvStr("adapter", dev.adapter);
    w.kvStr("ip", ipBuf);
    w.kvBool("online", online);
}

size_t writeConfigSnapshot(const GatewayConfig& cfg,
                           const uint16_t fails[MAX_DEVICES],
                           const char* dongleId,
                           uint32_t ts,
                           uint32_t freeHeap,
                           const char* event,
                           bool includeDetails,
                           char* outBuf,
                           size_t limitPlusOne) {
    JsonBuf w(outBuf, limitPlusOne);
    w.ch('{');
    w.kvU32("ts", ts, false);
    w.kvStr("dongle_id", dongleId ? dongleId : "");
    w.kvStr("status", "ok");
    w.kvStr("event", event ? event : "get");
    w.kvU32("free_heap", freeHeap);
    w.kvU32("count", cfg.activeCount());
    if (!includeDetails) {
        w.kvBool("regs_omitted", true);
    }
    w.key("devices");
    w.ch('[');

    char ipBuf[16];
    bool emittedAny = false;
    for (uint8_t i = 0u; i < MAX_DEVICES; ++i) {
        if (!cfg.active[i]) {
            continue;
        }
        if (emittedAny) {
            w.ch(',');
        }
        emittedAny = true;

        const DeviceConfig& d = cfg.devices[i];
        LanSecurity::formatIpv4(d.ip, ipBuf, sizeof(ipBuf));
        w.ch('{');
        w.kvStr("sub_id", d.sub_id, false);
        w.kvStr("proto", protoToString(d.proto));
        w.kvStr("adapter", d.adapter);
        w.kvStr("ip", ipBuf);
        w.kvU32("port", d.port);
        if (d.proto == Proto::ModbusTcp) {
            w.kvU32("unit_id", d.modbus.unit_id);
        }
        w.kvU32("interval_s", d.interval_s);
        w.kvStr("serial", d.serial);
        if (d.proto == Proto::ModbusTcp) {
            w.kvU32("reg_count", d.modbus.reg_count);
        } else {
            w.kvU32("endpoint_count", d.http.endpoint_count);
            w.kvU32("field_count", d.http.field_count);
        }
        w.kvU32("fails", fails ? fails[i] : 0u);

        if (includeDetails) {
            if (d.proto == Proto::ModbusTcp) {
                w.key("regs");
                w.ch('[');
                for (uint8_t j = 0u; j < d.modbus.reg_count && j < MAX_REGS_PER_DEVICE; ++j) {
                    if (j > 0u) {
                        w.ch(',');
                    }
                    const RegDef& r = d.modbus.regs[j];
                    w.fmt("[%u,%u,%u,", r.fc, r.addr, r.count);
                    w.str(LanModbusCodec::regTypeToString(
                        static_cast<LanModbusCodec::RegType>(r.type)));
                    w.ch(',');
                    w.scale(r.scale);
                    w.ch(',');
                    w.str(r.key);
                    w.ch(']');
                }
                w.ch(']');
            } else {
                w.key("endpoints");
                w.ch('[');
                for (uint8_t j = 0u; j < d.http.endpoint_count && j < MAX_HTTP_ENDPOINTS; ++j) {
                    if (j > 0u) {
                        w.ch(',');
                    }
                    w.str(d.http.endpoints[j]);
                }
                w.ch(']');
                w.key("fields");
                w.ch('[');
                for (uint8_t j = 0u; j < d.http.field_count && j < MAX_HTTP_FIELDS; ++j) {
                    if (j > 0u) {
                        w.ch(',');
                    }
                    const LanHttpCodec::HttpFieldSpec& f = d.http.fields[j];
                    w.fmt("[%u,", f.ep_idx);
                    w.str(f.json_path);
                    w.ch(',');
                    w.str(LanHttpCodec::fieldTypeToString(
                        static_cast<LanHttpCodec::FieldType>(f.type)));
                    w.ch(',');
                    w.scale(f.scale);
                    w.ch(',');
                    w.str(f.key);
                    w.ch(']');
                }
                w.ch(']');
            }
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
    w.kvU32("ts", ts, false);
    w.kvStr("dongle_id", dongleId ? dongleId : "");
    if (reqId && reqId[0] != '\0') {
        w.kvStr("req_id", reqId);
    }
    w.kvStr("status", status ? status : "ok");

    if (status && strcmp(status, "rate_limited") == 0) {
        w.kvU32("retry_after_s", retryAfterS);
    } else if (status && strcmp(status, "ok") == 0) {
        w.kvBool("deep", deep);
        w.kvU32("duration_ms", durationMs);
        if (subnetCidr && subnetCidr[0] != '\0') {
            w.kvStr("subnet", subnetCidr);
        }
        w.kvBool("truncated", truncated);
    }

    w.key("devices");
    w.ch('[');
    char ipBuf[16];
    for (uint8_t i = 0u; i < deviceCount; ++i) {
        if (i > 0u) {
            w.ch(',');
        }
        const DiscoveredDevice& d = devices[i];
        LanSecurity::formatIpv4(d.ip, ipBuf, sizeof(ipBuf));
        w.ch('{');
        w.kvStr("ip", ipBuf, false);
        w.kvU32("port", d.port);
        w.kvStr("proto", d.proto);
        if (d.unit_id != 0u) {
            w.kvU32("unit_id", d.unit_id);
        }
        if (d.http) {
            w.kvBool("http", true);
        } else {
            w.kvBool("modbus", d.modbus);
        }
        if (d.has_model_id) {
            w.kvU32("model_id", d.model_id);
        }
        if (d.model_name[0] != '\0') {
            w.kvStr("model_name", d.model_name);
        }
        if (d.serial[0] != '\0') {
            w.kvStr("serial", d.serial);
        }
        if (d.part_number[0] != '\0') {
            w.kvStr("part_number", d.part_number);
        }
        if (d.fw_version[0] != '\0') {
            w.kvStr("fw_version", d.fw_version);
        }
        if (d.has_api_version) {
            w.kvU32("api_version", d.api_version);
        }
        if (d.has_sunspec) {
            w.kvBool("sunspec", d.sunspec);
        }
        w.ch('}');
    }
    w.raw("]}");
    return w.length();
}

}  // namespace

uint8_t GatewayConfig::activeCount() const {
    uint8_t n = 0u;
    for (uint8_t i = 0u; i < MAX_DEVICES; ++i) {
        if (active[i]) {
            ++n;
        }
    }
    return n;
}

int GatewayConfig::findSlotBySubId(const char* subId) const {
    if (!subId) {
        return -1;
    }
    for (uint8_t i = 0u; i < MAX_DEVICES; ++i) {
        if (active[i] && strcmp(devices[i].sub_id, subId) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int GatewayConfig::findFirstFreeSlot() const {
    for (uint8_t i = 0u; i < MAX_DEVICES; ++i) {
        if (!active[i]) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

const char* protoToString(Proto p) {
    return (p == Proto::HttpJson) ? "http_json" : "modbus_tcp";
}

bool parseProto(const char* s, Proto* out) {
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "modbus_tcp") == 0) {
        *out = Proto::ModbusTcp;
        return true;
    }
    if (strcmp(s, "http_json") == 0) {
        *out = Proto::HttpJson;
        return true;
    }
    return false;
}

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
    if (cfg) {
        memset(cfg, 0, sizeof(*cfg));
    }
}

bool validateDeviceConfig(const DeviceConfig* dev) {
    if (!dev ||
        !isNullTerminated(dev->sub_id, sizeof(dev->sub_id)) ||
        !isNullTerminated(dev->adapter, sizeof(dev->adapter)) ||
        !isNullTerminated(dev->serial, sizeof(dev->serial)) ||
        !LanSecurity::isValidSubId(dev->sub_id) ||
        !LanSecurity::isValidAdapter(dev->adapter) ||
        !LanSecurity::isValidSerial(dev->serial) ||
        !LanSecurity::isRfc1918(dev->ip) ||
        !LanSecurity::isAllowedPort(dev->port) ||
        dev->interval_s < MIN_INTERVAL_S || dev->interval_s > MAX_INTERVAL_S) {
        return false;
    }

    if (dev->proto == Proto::ModbusTcp) {
        if (dev->modbus.reg_count == 0u || dev->modbus.reg_count > MAX_REGS_PER_DEVICE) {
            return false;
        }
        for (uint8_t j = 0u; j < dev->modbus.reg_count; ++j) {
            const RegDef& r = dev->modbus.regs[j];
            if (!LanModbusCodec::isReadOnlyFc(r.fc) ||
                r.type > static_cast<uint8_t>(LanModbusCodec::RegType::U64) ||
                r.count != LanModbusCodec::expectedRegCount(
                               static_cast<LanModbusCodec::RegType>(r.type)) ||
                isnan(r.scale) || isinf(r.scale) || r.scale == 0.0f ||
                !isNullTerminated(r.key, sizeof(r.key)) ||
                !LanSecurity::isValidRegKey(r.key)) {
                return false;
            }
        }
        return true;
    }

    if (dev->proto == Proto::HttpJson) {
        if (dev->http.endpoint_count == 0u || dev->http.endpoint_count > MAX_HTTP_ENDPOINTS ||
            dev->http.field_count == 0u || dev->http.field_count > MAX_HTTP_FIELDS) {
            return false;
        }
        for (uint8_t j = 0u; j < dev->http.endpoint_count; ++j) {
            if (!isNullTerminated(dev->http.endpoints[j], sizeof(dev->http.endpoints[j])) ||
                !LanSecurity::isValidHttpPath(dev->http.endpoints[j])) {
                return false;
            }
        }
        for (uint8_t j = 0u; j < dev->http.field_count; ++j) {
            const LanHttpCodec::HttpFieldSpec& f = dev->http.fields[j];
            if (f.ep_idx >= dev->http.endpoint_count ||
                f.type > static_cast<uint8_t>(LanHttpCodec::FieldType::Str) ||
                isnan(f.scale) || isinf(f.scale) || f.scale == 0.0f ||
                (f.type != static_cast<uint8_t>(LanHttpCodec::FieldType::Num) && f.scale != 1.0f) ||
                !isNullTerminated(f.json_path, sizeof(f.json_path)) ||
                !LanSecurity::isValidJsonPath(f.json_path) ||
                !isNullTerminated(f.key, sizeof(f.key)) ||
                !LanSecurity::isValidRegKey(f.key)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

size_t encodeSlotBlob(const DeviceConfig& dev, uint8_t* outBuf, size_t outCap) {
    if (!outBuf || outCap < 24u || !validateDeviceConfig(&dev)) {
        return 0u;
    }
    BinWriter w(outBuf, outCap);
    w.u32(SLOT_MAGIC);
    w.u8(SLOT_VERSION);
    w.u8(static_cast<uint8_t>(dev.proto));
    w.u32(dev.ip);
    w.u16(dev.port);
    w.u16(dev.interval_s);
    w.str(dev.sub_id, sizeof(dev.sub_id) - 1u);
    w.str(dev.adapter, sizeof(dev.adapter) - 1u);
    w.str(dev.serial, sizeof(dev.serial) - 1u);

    if (dev.proto == Proto::ModbusTcp) {
        w.u8(dev.modbus.unit_id);
        w.u8(dev.modbus.reg_count);
        for (uint8_t i = 0u; i < dev.modbus.reg_count; ++i) {
            const RegDef& r = dev.modbus.regs[i];
            w.f32(r.scale);
            w.u16(r.addr);
            w.u8(r.fc);
            w.u8(r.count);
            w.u8(r.type);
            w.str(r.key, sizeof(r.key) - 1u);
        }
    } else {
        w.u8(dev.http.endpoint_count);
        w.u8(dev.http.field_count);
        for (uint8_t i = 0u; i < dev.http.endpoint_count; ++i) {
            w.str(dev.http.endpoints[i], sizeof(dev.http.endpoints[i]) - 1u);
        }
        for (uint8_t i = 0u; i < dev.http.field_count; ++i) {
            const LanHttpCodec::HttpFieldSpec& f = dev.http.fields[i];
            w.f32(f.scale);
            w.u8(f.ep_idx);
            w.u8(f.type);
            w.str(f.json_path, sizeof(f.json_path) - 1u);
            w.str(f.key, sizeof(f.key) - 1u);
        }
    }

    if (!w.ok() || w.pos() + 4u > outCap) {
        return 0u;
    }
    w.u32(computeCrc32(outBuf, w.pos()));
    return w.ok() ? w.pos() : 0u;
}

bool decodeSlotBlob(const uint8_t* blob, size_t blobLen, DeviceConfig* outDev) {
    if (!blob || !outDev || blobLen < 20u || blobLen > MAX_SLOT_BLOB_BYTES) {
        return false;
    }
    const size_t bodyLen = blobLen - 4u;
    const uint32_t storedCrc =
        static_cast<uint32_t>(blob[bodyLen]) |
        (static_cast<uint32_t>(blob[bodyLen + 1u]) << 8) |
        (static_cast<uint32_t>(blob[bodyLen + 2u]) << 16) |
        (static_cast<uint32_t>(blob[bodyLen + 3u]) << 24);
    if (storedCrc != computeCrc32(blob, bodyLen)) {
        return false;
    }

    memset(outDev, 0, sizeof(*outDev));
    BinReader r(blob, bodyLen);
    if (r.u32() != SLOT_MAGIC || r.u8() != SLOT_VERSION) {
        return false;
    }
    const uint8_t protoByte = r.u8();
    if (protoByte > static_cast<uint8_t>(Proto::HttpJson)) {
        return false;
    }
    outDev->proto = static_cast<Proto>(protoByte);
    outDev->ip = r.u32();
    outDev->port = r.u16();
    outDev->interval_s = r.u16();
    r.str(outDev->sub_id, sizeof(outDev->sub_id));
    r.str(outDev->adapter, sizeof(outDev->adapter));
    r.str(outDev->serial, sizeof(outDev->serial));

    if (outDev->proto == Proto::ModbusTcp) {
        outDev->modbus.unit_id = r.u8();
        outDev->modbus.reg_count = r.u8();
        if (!r.ok() || outDev->modbus.reg_count > MAX_REGS_PER_DEVICE) {
            return false;
        }
        for (uint8_t i = 0u; i < outDev->modbus.reg_count; ++i) {
            RegDef& reg = outDev->modbus.regs[i];
            reg.scale = r.f32();
            reg.addr = r.u16();
            reg.fc = r.u8();
            reg.count = r.u8();
            reg.type = r.u8();
            r.str(reg.key, sizeof(reg.key));
        }
    } else {
        outDev->http.endpoint_count = r.u8();
        outDev->http.field_count = r.u8();
        if (!r.ok() || outDev->http.endpoint_count > MAX_HTTP_ENDPOINTS ||
            outDev->http.field_count > MAX_HTTP_FIELDS) {
            return false;
        }
        for (uint8_t i = 0u; i < outDev->http.endpoint_count; ++i) {
            r.str(outDev->http.endpoints[i], sizeof(outDev->http.endpoints[i]));
        }
        for (uint8_t i = 0u; i < outDev->http.field_count; ++i) {
            LanHttpCodec::HttpFieldSpec& f = outDev->http.fields[i];
            f.scale = r.f32();
            f.ep_idx = r.u8();
            f.type = r.u8();
            r.str(f.json_path, sizeof(f.json_path));
            r.str(f.key, sizeof(f.key));
        }
    }

    return r.ok() && r.remaining() == 0u && validateDeviceConfig(outDev);
}

bool migrateLegacyV1Blob(const uint8_t* raw, size_t rawLen, GatewayConfig* outCfg) {
    if (!raw || !outCfg || rawLen != sizeof(LegacyGatewayConfigV1)) {
        return false;
    }
    LegacyGatewayConfigV1 legacy;
    memcpy(&legacy, raw, sizeof(legacy));
    if (legacy.magic != LEGACY_CONFIG_MAGIC ||
        legacy.version != LEGACY_CONFIG_VERSION ||
        legacy.device_count > LEGACY_MAX_DEVICES ||
        legacy.crc32 != computeCrc32(reinterpret_cast<const uint8_t*>(&legacy),
                                     offsetof(LegacyGatewayConfigV1, crc32))) {
        return false;
    }

    initEmpty(outCfg);
    for (uint8_t i = 0u; i < legacy.device_count; ++i) {
        const LegacyDeviceConfigV1& src = legacy.devices[i];
        DeviceConfig& dst = outCfg->devices[i];
        memset(&dst, 0, sizeof(dst));
        dst.ip = src.ip;
        dst.port = src.port;
        dst.interval_s = src.interval_s;
        dst.proto = Proto::ModbusTcp;
        memcpy(dst.sub_id, src.sub_id, sizeof(dst.sub_id));
        memcpy(dst.adapter, src.adapter, sizeof(dst.adapter));
        memcpy(dst.serial, src.serial, sizeof(dst.serial));
        dst.modbus.unit_id = src.unit_id;
        dst.modbus.reg_count = src.reg_count;
        memcpy(dst.modbus.regs, src.regs, sizeof(dst.modbus.regs));
        if (!validateDeviceConfig(&dst)) {
            initEmpty(outCfg);
            return false;
        }
        outCfg->active[i] = true;
    }
    return true;
}

ParseResult parseSetLanDevices(const char* json,
                               size_t len,
                               uint32_t localIp,
                               uint32_t subnetMask,
                               GatewayConfig* outCfg) {
    if (!outCfg) {
        return makeError("invalid_json", "null cfg");
    }
    JsonDocument doc;
    ParseResult dr = deserializeCommandDoc(json, len, &doc);
    if (!dr.ok) {
        return dr;
    }
    if (!doc["devices"].is<JsonArrayConst>()) {
        return makeError("invalid_json", "missing devices array");
    }
    JsonArrayConst devArr = doc["devices"].as<JsonArrayConst>();
    if (devArr.size() > MAX_DEVICES) {
        return makeError("too_many_devices", "max 8 devices allowed");
    }

    initEmpty(outCfg);
    if (devArr.size() == 0u) {
        return makeOk();
    }
    if (localIp == 0u || subnetMask == 0u) {
        return makeError("wifi_disconnected", "WiFi STA not connected");
    }

    uint8_t devIdx = 0u;
    for (JsonVariantConst devVar : devArr) {
        if (!devVar.is<JsonObjectConst>()) {
            return makeError("invalid_json", "device not object");
        }
        ParseResult res = parseDeviceObject(
            devVar.as<JsonObjectConst>(), localIp, subnetMask, &outCfg->devices[devIdx]);
        if (!res.ok) {
            return res;
        }
        for (uint8_t prev = 0u; prev < devIdx; ++prev) {
            if (strcmp(outCfg->devices[prev].sub_id, outCfg->devices[devIdx].sub_id) == 0) {
                return makeError("duplicate_sub_id", "duplicate sub_id");
            }
        }
        outCfg->active[devIdx++] = true;
    }
    return makeOk();
}

ParseResult parseUpsertLanDevice(const char* json,
                                 size_t len,
                                 uint32_t localIp,
                                 uint32_t subnetMask,
                                 DeviceConfig* outDev) {
    if (!outDev) {
        return makeError("invalid_json", "null dev");
    }
    if (localIp == 0u || subnetMask == 0u) {
        return makeError("wifi_disconnected", "WiFi STA not connected");
    }
    JsonDocument doc;
    ParseResult dr = deserializeCommandDoc(json, len, &doc);
    if (!dr.ok) {
        return dr;
    }
    if (!doc["device"].is<JsonObjectConst>()) {
        return makeError("invalid_json", "missing device object");
    }
    return parseDeviceObject(doc["device"].as<JsonObjectConst>(), localIp, subnetMask, outDev);
}

ParseResult parseDeleteLanDevice(const char* json,
                                 size_t len,
                                 char* outSubId,
                                 size_t outSubIdCap) {
    if (!outSubId || outSubIdCap < 33u) {
        return makeError("invalid_json", "null buf");
    }
    JsonDocument doc;
    ParseResult dr = deserializeCommandDoc(json, len, &doc);
    if (!dr.ok) {
        return dr;
    }
    if (!doc["sub_id"].is<const char*>() ||
        !LanSecurity::isValidSubId(doc["sub_id"].as<const char*>())) {
        return makeError("invalid_sub_id", "invalid sub_id");
    }
    snprintf(outSubId, outSubIdCap, "%s", doc["sub_id"].as<const char*>());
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
    size_t len = writeConfigSnapshot(cfg, fails, dongleId, ts, freeHeap, event, true, outBuf, cap);
    return (len > 0u)
               ? len
               : writeConfigSnapshot(cfg, fails, dongleId, ts, freeHeap, event, false, outBuf, cap);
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
    w.kvU32("ts", ts, false);
    w.kvStr("dongle_id", dongleId ? dongleId : "");
    w.kvStr("status", "error");
    w.kvStr("event", event ? event : "set");
    w.kvStr("error", errorCode ? errorCode : "invalid_json");
    w.kvStr("detail", detail ? detail : "");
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
    JsonBuf w(outBuf, outBufSize);
    writeTelemetryEnvelope(w, dev, ts, false);
    w.kvStr("err", errCode ? errCode : "tcp_timeout");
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
    const size_t cap =
        (outBufSize <= MAX_TELEMETRY_BYTES + 1u) ? outBufSize : (MAX_TELEMETRY_BYTES + 1u);
    JsonBuf w(outBuf, cap);
    writeTelemetryEnvelope(w, dev, ts, true);

    if (values && hasValue) {
        for (uint8_t i = 0u; i < dev.modbus.reg_count && i < MAX_REGS_PER_DEVICE; ++i) {
            if (!hasValue[i] || values[i].isNan) {
                continue;
            }
            w.key(dev.modbus.regs[i].key);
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

size_t serializeTelemetryHttpOnline(const DeviceConfig& dev,
                                    uint32_t ts,
                                    const LanHttpCodec::ExtractedValue* values,
                                    const bool* hasValue,
                                    char* outBuf,
                                    size_t outBufSize) {
    if (!outBuf || outBufSize == 0u) {
        return 0u;
    }
    const size_t cap =
        (outBufSize <= MAX_TELEMETRY_BYTES + 1u) ? outBufSize : (MAX_TELEMETRY_BYTES + 1u);
    JsonBuf w(outBuf, cap);
    writeTelemetryEnvelope(w, dev, ts, true);

    if (values && hasValue) {
        for (uint8_t i = 0u; i < dev.http.field_count && i < MAX_HTTP_FIELDS; ++i) {
            if (!hasValue[i]) {
                continue;
            }
            const LanHttpCodec::ExtractedValue& ev = values[i];
            if (ev.type == LanHttpCodec::FieldType::Bool) {
                w.kvBool(dev.http.fields[i].key, ev.bVal);
            } else if (ev.type == LanHttpCodec::FieldType::Str) {
                w.kvStr(dev.http.fields[i].key, ev.strVal);
            } else {
                w.key(dev.http.fields[i].key);
                if (ev.isInteger) {
                    w.fmt("%lld", static_cast<long long>(ev.sVal));
                } else {
                    w.fmt("%.7g", ev.fVal);
                }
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
        size_t len = writeDiscovered(dongleId, ts, reqId, status, deep, durationMs,
                                     subnetCidr, truncated, devices, count, retryAfterS,
                                     outBuf, cap);
        if (len > 0u || count == 0u) {
            return len;
        }
        --count;
        truncated = true;
    }
}

}  // namespace LanConfig
