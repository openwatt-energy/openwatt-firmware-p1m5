#include "lan_http_codec.h"

#include <ArduinoJson.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "lan_security.h"

namespace LanHttpCodec {

namespace {

char toAsciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool startsWithCi(const char* s, size_t len, const char* prefix) {
    for (size_t i = 0u; prefix[i] != '\0'; ++i) {
        if (i >= len || toAsciiLower(s[i]) != toAsciiLower(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool containsCi(const char* s, size_t len, const char* needle) {
    const size_t nlen = strlen(needle);
    if (nlen == 0u || nlen > len) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= len; ++i) {
        size_t j = 0u;
        for (; j < nlen && toAsciiLower(s[i + j]) == toAsciiLower(needle[j]); ++j) {
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

bool isPrintableAscii(const char* s, size_t maxLen) {
    if (!s) {
        return false;
    }
    for (size_t len = 0u; s[len] != '\0'; ++len) {
        const unsigned char c = static_cast<unsigned char>(s[len]);
        if (c < 0x20u || c > 0x7Eu || len >= maxLen) {
            return false;
        }
    }
    return true;
}

void addPathToFilter(JsonObject root, const char* dotPath) {
    if (!dotPath || dotPath[0] == '\0') {
        return;
    }
    JsonObject cur = root;
    const char* p = dotPath;
    char seg[36];
    for (uint8_t depth = 0u; depth < MAX_JSON_NESTING_LIMIT; ++depth) {
        const char* dot = strchr(p, '.');
        const size_t segLen = dot ? static_cast<size_t>(dot - p) : strlen(p);
        if (segLen == 0u || segLen >= sizeof(seg)) {
            return;
        }
        memcpy(seg, p, segLen);
        seg[segLen] = '\0';
        if (!dot) {
            cur[seg] = true;
            return;
        }
        cur = cur[seg].is<JsonObject>() ? cur[seg].as<JsonObject>()
                                        : cur[seg].to<JsonObject>();
        p = dot + 1;
    }
}

JsonVariantConst resolveDotPath(JsonObjectConst root, const char* dotPath) {
    if (!dotPath || dotPath[0] == '\0') {
        return JsonVariantConst();
    }
    JsonObjectConst cur = root;
    const char* p = dotPath;
    char seg[36];
    for (uint8_t depth = 0u; depth < MAX_JSON_NESTING_LIMIT; ++depth) {
        const char* dot = strchr(p, '.');
        const size_t segLen = dot ? static_cast<size_t>(dot - p) : strlen(p);
        if (segLen == 0u || segLen >= sizeof(seg)) {
            return JsonVariantConst();
        }
        memcpy(seg, p, segLen);
        seg[segLen] = '\0';
        JsonVariantConst v = cur[seg];
        if (!dot) {
            return v;
        }
        if (!v.is<JsonObjectConst>()) {
            return JsonVariantConst();
        }
        cur = v.as<JsonObjectConst>();
        p = dot + 1;
    }
    return JsonVariantConst();
}

// Single shared ArduinoJson v7 filtered deserializer call site (minimizes template flash size)
bool deserializeFilteredObject(const char* body,
                               size_t bodyLen,
                               const JsonDocument& filterDoc,
                               JsonDocument* outDoc) {
    if (!body || bodyLen == 0u || bodyLen > MAX_HTTP_BODY_BYTES || !outDoc) {
        return false;
    }
    DeserializationError err = deserializeJson(
        *outDoc,
        body,
        bodyLen,
        DeserializationOption::Filter(filterDoc),
        DeserializationOption::NestingLimit(MAX_JSON_NESTING_LIMIT));
    return !err && outDoc->is<JsonObjectConst>();
}

bool deserializeFlatKeys(const char* body,
                         size_t bodyLen,
                         const char* const* keys,
                         size_t keyCount,
                         JsonDocument* outDoc) {
    JsonDocument filter;
    JsonObject obj = filter.to<JsonObject>();
    for (size_t i = 0u; i < keyCount; ++i) {
        obj[keys[i]] = true;
    }
    return deserializeFilteredObject(body, bodyLen, filter, outDoc);
}

const char* getStrField(JsonObjectConst obj, const char* key) {
    JsonVariantConst v = obj[key];
    return v.is<const char*>() ? v.as<const char*>() : nullptr;
}

}  // namespace

bool parseFieldType(const char* str, FieldType* outType) {
    if (!str || !outType) {
        return false;
    }
    if (strcmp(str, "num") == 0) {
        *outType = FieldType::Num;
        return true;
    }
    if (strcmp(str, "bool") == 0) {
        *outType = FieldType::Bool;
        return true;
    }
    if (strcmp(str, "str") == 0) {
        *outType = FieldType::Str;
        return true;
    }
    return false;
}

const char* fieldTypeToString(FieldType type) {
    if (type == FieldType::Bool) {
        return "bool";
    }
    if (type == FieldType::Str) {
        return "str";
    }
    return "num";
}

const char* statusToErrCode(Status status) {
    switch (status) {
        case Status::Redirect:
            return "http_redirect";
        case Status::TooLarge:
            return "http_too_large";
        case Status::JsonError:
            return "json_error";
        case Status::Timeout:
            return "tcp_timeout";
        case Status::TcpError:
            return "tcp_refused";
        default:
            return "http_error";
    }
}

size_t buildGetRequest(const char* path,
                       const char* ipStr,
                       uint16_t port,
                       char* outBuf,
                       size_t outCap) {
    if (!outBuf || outCap == 0u || !ipStr || ipStr[0] == '\0' ||
        !LanSecurity::isValidHttpPath(path) || !LanSecurity::isAllowedPort(port)) {
        return 0u;
    }
    char portPart[8] = "";
    if (port != 80u) {
        snprintf(portPart, sizeof(portPart), ":%u", static_cast<unsigned>(port));
    }
    int n = snprintf(outBuf,
                     outCap,
                     "GET %s HTTP/1.0\r\nHost: %s%s\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
                     path,
                     ipStr,
                     portPart);
    return (n > 0 && static_cast<size_t>(n) < outCap) ? static_cast<size_t>(n) : 0u;
}

ParsedHeaders parseResponseHeaders(const char* hdrBuf, size_t hdrLen) {
    ParsedHeaders res;
    res.status = Status::HttpError;
    res.httpCode = 0u;
    res.hasContentLength = false;
    res.contentLength = 0u;
    res.isChunked = false;

    if (!hdrBuf || hdrLen < 12u || hdrLen > MAX_HTTP_HEADER_BYTES) {
        return res;
    }

    const char* lineEnd = static_cast<const char*>(memchr(hdrBuf, '\n', hdrLen));
    size_t lineLen = lineEnd ? static_cast<size_t>(lineEnd - hdrBuf) : hdrLen;
    if (lineLen > 0u && hdrBuf[lineLen - 1u] == '\r') {
        --lineLen;
    }
    if (lineLen < 12u ||
        (memcmp(hdrBuf, "HTTP/1.0 ", 9u) != 0 && memcmp(hdrBuf, "HTTP/1.1 ", 9u) != 0) ||
        hdrBuf[9] < '0' || hdrBuf[9] > '9' ||
        hdrBuf[10] < '0' || hdrBuf[10] > '9' ||
        hdrBuf[11] < '0' || hdrBuf[11] > '9' ||
        (lineLen > 12u && hdrBuf[12] != ' ')) {
        return res;
    }
    const uint16_t code = static_cast<uint16_t>((hdrBuf[9] - '0') * 100 +
                                                (hdrBuf[10] - '0') * 10 +
                                                (hdrBuf[11] - '0'));
    res.httpCode = code;
    if (code >= 300u && code <= 399u) {
        res.status = Status::Redirect;
        return res;
    }
    if (code != 200u) {
        return res;
    }

    size_t pos = lineEnd ? static_cast<size_t>((lineEnd - hdrBuf) + 1) : hdrLen;
    while (pos < hdrLen) {
        const char* nl = static_cast<const char*>(memchr(hdrBuf + pos, '\n', hdrLen - pos));
        size_t lLen = nl ? static_cast<size_t>(nl - (hdrBuf + pos)) : (hdrLen - pos);
        const size_t nextPos = nl ? static_cast<size_t>((nl - hdrBuf) + 1) : hdrLen;
        if (lLen > 0u && hdrBuf[pos + lLen - 1u] == '\r') {
            --lLen;
        }
        if (lLen == 0u) {
            break;
        }
        const char* line = hdrBuf + pos;
        if (startsWithCi(line, lLen, "transfer-encoding:")) {
            if (containsCi(line + 18, lLen - 18u, "chunked")) {
                res.isChunked = true;
            } else {
                return res;
            }
        } else if (startsWithCi(line, lLen, "content-length:")) {
            const char* val = line + 15;
            size_t vLen = lLen - 15u;
            while (vLen > 0u && (*val == ' ' || *val == '\t')) {
                ++val;
                --vLen;
            }
            while (vLen > 0u && (val[vLen - 1u] == ' ' || val[vLen - 1u] == '\t')) {
                --vLen;
            }
            if (vLen == 0u) {
                return res;
            }
            size_t cl = 0u;
            for (size_t i = 0u; i < vLen; ++i) {
                if (val[i] < '0' || val[i] > '9') {
                    return res;
                }
                cl = (cl > MAX_HTTP_BODY_BYTES) ? (MAX_HTTP_BODY_BYTES + 1u)
                                                : (cl * 10u + static_cast<size_t>(val[i] - '0'));
            }
            res.hasContentLength = true;
            res.contentLength = cl;
            if (cl > MAX_HTTP_BODY_BYTES) {
                res.status = Status::TooLarge;
                return res;
            }
        }
        pos = nextPos;
    }

    // Reject conflicting Transfer-Encoding: chunked + Content-Length (RFC 7230 §3.3.3 smuggling defense)
    if (res.isChunked && res.hasContentLength) {
        return res;
    }

    res.status = Status::Ok;
    return res;
}

Status parseChunkSizeLine(const char* line, size_t len, size_t* outChunkSize) {
    if (!line || !outChunkSize || len == 0u) {
        return Status::HttpError;
    }
    size_t digits = 0u;
    size_t val = 0u;
    for (size_t i = 0u; i < len; ++i) {
        const char c = line[i];
        if (c == ';' || c == ' ' || c == '\t') {
            break;
        }
        uint8_t nib = 0u;
        if (c >= '0' && c <= '9') {
            nib = static_cast<uint8_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nib = static_cast<uint8_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            nib = static_cast<uint8_t>(c - 'A' + 10);
        } else {
            return Status::HttpError;
        }
        ++digits;
        if (digits > 8u) {
            return Status::TooLarge;
        }
        val = (val << 4) | nib;
        if (val > MAX_HTTP_BODY_BYTES) {
            return Status::TooLarge;
        }
    }
    if (digits == 0u) {
        return Status::HttpError;
    }
    *outChunkSize = val;
    return Status::Ok;
}

Status extractEndpointFields(const char* body,
                             size_t bodyLen,
                             uint8_t epIdx,
                             const HttpFieldSpec* fields,
                             uint8_t fieldCount,
                             ExtractedValue* outVals,
                             bool* outHasVal) {
    if (!fields || !outVals || !outHasVal) {
        return Status::JsonError;
    }

    JsonDocument filterDoc;
    JsonObject filterRoot = filterDoc.to<JsonObject>();
    for (uint8_t i = 0u; i < fieldCount; ++i) {
        if (fields[i].ep_idx == epIdx) {
            addPathToFilter(filterRoot, fields[i].json_path);
        }
    }

    JsonDocument doc;
    if (!deserializeFilteredObject(body, bodyLen, filterDoc, &doc)) {
        return Status::JsonError;
    }

    JsonObjectConst root = doc.as<JsonObjectConst>();
    for (uint8_t i = 0u; i < fieldCount; ++i) {
        if (fields[i].ep_idx != epIdx) {
            continue;
        }
        JsonVariantConst v = resolveDotPath(root, fields[i].json_path);
        if (v.isUnbound() || v.isNull()) {
            continue;
        }
        const FieldType ft = static_cast<FieldType>(fields[i].type);
        ExtractedValue& ev = outVals[i];
        memset(&ev, 0, sizeof(ev));
        ev.type = ft;

        if (ft == FieldType::Num) {
            if (v.is<bool>() || v.is<const char*>() ||
                v.is<JsonArrayConst>() || v.is<JsonObjectConst>() || !v.is<double>()) {
                continue;
            }
            const double raw = v.as<double>();
            const double d = (fields[i].scale == 1.0f)
                                 ? raw
                                 : (raw * static_cast<double>(fields[i].scale));
            if (isnan(d) || isinf(d)) {
                continue;
            }
            if (fields[i].scale == 1.0f &&
                d == trunc(d) &&
                d >= -9007199254740992.0 &&
                d <= 9007199254740992.0) {
                ev.isInteger = true;
                ev.isSigned = true;
                ev.sVal = static_cast<int64_t>(d);
            } else {
                ev.isInteger = false;
                ev.fVal = d;
            }
            outHasVal[i] = true;
        } else if (ft == FieldType::Bool) {
            if (v.is<bool>()) {
                ev.bVal = v.as<bool>();
                outHasVal[i] = true;
            }
        } else if (ft == FieldType::Str) {
            if (v.is<const char*>()) {
                const char* s = v.as<const char*>();
                if (isPrintableAscii(s, MAX_HTTP_STR_VALUE_LEN)) {
                    snprintf(ev.strVal, sizeof(ev.strVal), "%s", s);
                    outHasVal[i] = true;
                }
            }
        }
    }

    return Status::Ok;
}

bool parseTeslaVersionJson(const char* body, size_t bodyLen, TeslaVersionInfo* out) {
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    static const char* const kKeys[3] = {"part_number", "serial_number", "firmware_version"};
    JsonDocument doc;
    if (!deserializeFlatKeys(body, bodyLen, kKeys, 3u, &doc)) {
        return false;
    }
    JsonObjectConst obj = doc.as<JsonObjectConst>();
    const char* pn = getStrField(obj, "part_number");
    if (!pn || !LanSecurity::isValidPartNumber(pn)) {
        return false;
    }
    const char* sn = getStrField(obj, "serial_number");
    const char* fw = getStrField(obj, "firmware_version");
    const bool hasSn = (sn && sn[0] != '\0' && LanSecurity::isValidSerial(sn));
    const bool hasFw = (fw && fw[0] != '\0' && LanSecurity::isValidFwVersion(fw));
    if (!hasSn && !hasFw) {
        return false;
    }
    snprintf(out->part_number, sizeof(out->part_number), "%s", pn);
    if (hasSn) {
        snprintf(out->serial, sizeof(out->serial), "%s", sn);
    }
    if (hasFw) {
        snprintf(out->fw_version, sizeof(out->fw_version), "%s", fw);
    }
    return true;
}

bool parseSolisEcoReadingsJson(const char* body, size_t bodyLen, SolisEcoReadingsInfo* out) {
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    static const char* const kKeys[3] = {"soliseco_model", "serial_number", "version"};
    JsonDocument doc;
    if (!deserializeFlatKeys(body, bodyLen, kKeys, 3u, &doc)) {
        return false;
    }
    JsonObjectConst obj = doc.as<JsonObjectConst>();
    const char* model = getStrField(obj, "soliseco_model");
    const char* sn = getStrField(obj, "serial_number");
    if (!model || !LanSecurity::isValidModelName(model) ||
        !sn || sn[0] == '\0' || !LanSecurity::isValidSerial(sn)) {
        return false;
    }
    snprintf(out->model_name, sizeof(out->model_name), "%s", model);
    snprintf(out->serial, sizeof(out->serial), "%s", sn);
    const char* ver = getStrField(obj, "version");
    if (ver && LanSecurity::isValidFwVersion(ver)) {
        snprintf(out->fw_version, sizeof(out->fw_version), "%s", ver);
    }
    return true;
}

bool parseFroniusVersionJson(const char* body, size_t bodyLen, FroniusVersionInfo* out) {
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    static const char* const kKeys[3] = {"APIVersion", "BaseURL", "CompatibilityRange"};
    JsonDocument doc;
    if (!deserializeFlatKeys(body, bodyLen, kKeys, 3u, &doc)) {
        return false;
    }
    JsonObjectConst obj = doc.as<JsonObjectConst>();
    JsonVariantConst apiVar = obj["APIVersion"];
    if (apiVar.isNull() || apiVar.is<bool>() || !apiVar.is<long>()) {
        return false;
    }
    const long apiVer = apiVar.as<long>();
    if (apiVer < 1L) {
        return false;
    }
    const char* baseUrl = getStrField(obj, "BaseURL");
    if (!baseUrl || strncmp(baseUrl, "/solar_api/", 11u) != 0) {
        return false;
    }
    out->api_version = static_cast<uint32_t>(apiVer);
    const char* compat = getStrField(obj, "CompatibilityRange");
    if (compat && LanSecurity::isValidFwVersion(compat)) {
        snprintf(out->fw_version, sizeof(out->fw_version), "%s", compat);
    }
    return true;
}

}  // namespace LanHttpCodec
