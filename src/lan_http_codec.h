#ifndef LAN_HTTP_CODEC_H
#define LAN_HTTP_CODEC_H

#include <stddef.h>
#include <stdint.h>

namespace LanHttpCodec {

static constexpr size_t MAX_HTTP_HEADER_BYTES = 1024u;
static constexpr size_t MAX_HTTP_BODY_BYTES = 6144u;
static constexpr uint8_t MAX_JSON_NESTING_LIMIT = 6u;
static constexpr size_t MAX_HTTP_STR_VALUE_LEN = 32u;

enum class FieldType : uint8_t {
    Num = 0,
    Bool = 1,
    Str = 2,
};

enum class Status : uint8_t {
    Ok = 0,
    Redirect,
    TooLarge,
    HttpError,
    JsonError,
    Timeout,
    TcpError,
    InvalidRequest,
};

struct HttpFieldSpec {
    float scale;        // finite, non-zero (must be 1.0f for Bool/Str)
    uint8_t ep_idx;     // 0..2
    uint8_t type;       // FieldType
    char json_path[36]; // 1..35 chars + NUL
    char key[24];       // 1..23 chars + NUL
};

struct ExtractedValue {
    FieldType type;
    bool isInteger;
    bool isSigned;
    union {
        int64_t sVal;
        uint64_t uVal;
        double fVal;
        bool bVal;
        char strVal[MAX_HTTP_STR_VALUE_LEN + 1u];
    };
};

struct ParsedHeaders {
    Status status;
    uint16_t httpCode;
    bool hasContentLength;
    size_t contentLength;
    bool isChunked;
};

struct TeslaVersionInfo {
    char serial[21];
    char part_number[25];
    char fw_version[33];
};

struct SolisEcoReadingsInfo {
    char model_name[33];
    char serial[21];
    char fw_version[33];
};

struct FroniusVersionInfo {
    uint32_t api_version;
    char fw_version[33];
};

bool parseFieldType(const char* str, FieldType* outType);
const char* fieldTypeToString(FieldType type);
const char* statusToErrCode(Status status);

// Builds a strictly read-only HTTP/1.0 GET request with Connection: close.
// Returns bytes written, or 0 if path/ip/port invalid or buffer too small.
size_t buildGetRequest(const char* path,
                       const char* ipStr,
                       uint16_t port,
                       char* outBuf,
                       size_t outCap);

// Parses HTTP/1.0 or HTTP/1.1 response headers (up to \r\n\r\n).
// Rejects 3xx redirects (Status::Redirect), non-200 status (Status::HttpError),
// Content-Length + Transfer-Encoding smuggling (Status::HttpError), and Content-Length > 6144 (Status::TooLarge).
// Supports bounded Transfer-Encoding: chunked (required by Tesla Wall Connector Gen 3).
ParsedHeaders parseResponseHeaders(const char* hdrBuf, size_t hdrLen);

// Parses a single RFC 7230 hex chunk-size line (without trailing \r\n).
// Rejects non-hex/empty/malformed lines (HttpError) and chunk sizes > MAX_HTTP_BODY_BYTES (TooLarge).
Status parseChunkSizeLine(const char* line, size_t len, size_t* outChunkSize);

// Deserializes JSON body using ArduinoJson v7 DeserializationOption::Filter + NestingLimit(6)
// and extracts all fields matching epIdx into outVals/outHasVal.
Status extractEndpointFields(const char* body,
                             size_t bodyLen,
                             uint8_t epIdx,
                             const HttpFieldSpec* fields,
                             uint8_t fieldCount,
                             ExtractedValue* outVals,
                             bool* outHasVal);

// Tier 3 discovery parsers (all use DeserializationOption::Filter + NestingLimit(6)).
bool parseTeslaVersionJson(const char* body, size_t bodyLen, TeslaVersionInfo* out);
bool parseSolisEcoReadingsJson(const char* body, size_t bodyLen, SolisEcoReadingsInfo* out);
bool parseFroniusVersionJson(const char* body, size_t bodyLen, FroniusVersionInfo* out);

}  // namespace LanHttpCodec

#endif
