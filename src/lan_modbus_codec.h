#ifndef LAN_MODBUS_CODEC_H
#define LAN_MODBUS_CODEC_H

#include <stddef.h>
#include <stdint.h>

namespace LanModbusCodec {

// Compile-time read-only function codes ONLY. No write FC encoders exist.
static constexpr uint8_t FC_READ_HOLDING = 0x03u;
static constexpr uint8_t FC_READ_INPUT = 0x04u;

static constexpr size_t REQ_FRAME_LEN = 12u;
static constexpr size_t MBAP_HEADER_LEN = 7u;
static constexpr uint16_t MAX_BATCH_REGS = 32u;
static constexpr uint16_t MIN_MBAP_LENGTH = 3u;   // unit_id + 2-byte exception PDU
static constexpr uint16_t MAX_MBAP_LENGTH = 67u;  // unit_id + fc + byte_count + 32*2

enum class RegType : uint8_t {
    U16 = 0,
    S16 = 1,
    U32 = 2,
    S32 = 3,
    U64 = 4
};

enum class Status : uint8_t {
    Ok = 0,
    InvalidRequest,
    Timeout,
    TcpError,
    ProtocolError,
    Exception
};

struct MbapHeaderResult {
    Status status;
    uint16_t pduLen;
};

struct DecodedValue {
    bool isNan;
    bool isInteger;
    bool isSigned;
    uint64_t uVal;
    int64_t sVal;
    double fVal;
};

struct RegSpan {
    uint8_t fc;
    uint16_t addr;
    uint8_t count;
};

struct BatchPlan {
    uint8_t startIdx;
    uint8_t entryCount;
    uint8_t fc;
    uint16_t startAddr;
    uint16_t totalWords;
};

inline bool isReadOnlyFc(uint8_t fc) {
    return fc == FC_READ_HOLDING || fc == FC_READ_INPUT;
}

uint8_t expectedRegCount(RegType type);
bool parseRegType(const char* str, RegType* outType);
const char* regTypeToString(RegType type);

// Encodes a 12-byte read-only Modbus TCP MBAP+PDU request.
// Rejects any function code other than FC03 (0x03) or FC04 (0x04).
bool buildReadRequest(uint16_t txId,
                      uint8_t unitId,
                      uint8_t fc,
                      uint16_t startAddr,
                      uint16_t count,
                      uint8_t outFrame[REQ_FRAME_LEN]);

// Validates 7-byte MBAP response header and returns remaining PDU byte count.
MbapHeaderResult validateMbapHeader(const uint8_t hdr[MBAP_HEADER_LEN],
                                    uint16_t expectedTxId,
                                    uint8_t expectedUnitId);

// Parses Modbus response PDU (starting at FC byte) for FC03/FC04.
// Recognizes exception frames (fc | 0x80) and extracts exception code.
Status parseReadResponsePdu(const uint8_t* pdu,
                            uint16_t pduLen,
                            uint8_t expectedFc,
                            uint16_t expectedCount,
                            uint16_t* outRegs,
                            uint8_t* outExceptionCode);

// Big-endian decode + pre-scale SMA/SunSpec NaN sentinel check + scaling.
bool decodeRegisterValue(RegType type,
                         const uint16_t* regs,
                         float scale,
                         DecodedValue* out);

// Plans the next strictly contiguous (gap == 0) same-FC batch starting at startIdx,
// capped at MAX_BATCH_REGS (32) 16-bit registers per Modbus PDU.
BatchPlan planNextBatch(const RegSpan* spans, uint8_t totalEntries, uint8_t startIdx);

}  // namespace LanModbusCodec

#endif
