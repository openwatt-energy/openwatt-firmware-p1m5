#include "lan_modbus_codec.h"

#include <math.h>
#include <string.h>

namespace LanModbusCodec {

uint8_t expectedRegCount(RegType type) {
    switch (type) {
        case RegType::U16:
        case RegType::S16:
            return 1u;
        case RegType::U32:
        case RegType::S32:
            return 2u;
        case RegType::U64:
            return 4u;
        default:
            return 0u;
    }
}

bool parseRegType(const char* str, RegType* outType) {
    if (!str || !outType) {
        return false;
    }
    if (strcmp(str, "u16") == 0) {
        *outType = RegType::U16;
        return true;
    }
    if (strcmp(str, "s16") == 0) {
        *outType = RegType::S16;
        return true;
    }
    if (strcmp(str, "u32") == 0) {
        *outType = RegType::U32;
        return true;
    }
    if (strcmp(str, "s32") == 0) {
        *outType = RegType::S32;
        return true;
    }
    if (strcmp(str, "u64") == 0) {
        *outType = RegType::U64;
        return true;
    }
    return false;
}

const char* regTypeToString(RegType type) {
    switch (type) {
        case RegType::U16:
            return "u16";
        case RegType::S16:
            return "s16";
        case RegType::U32:
            return "u32";
        case RegType::S32:
            return "s32";
        case RegType::U64:
            return "u64";
        default:
            return "";
    }
}

bool buildReadRequest(uint16_t txId,
                      uint8_t unitId,
                      uint8_t fc,
                      uint16_t startAddr,
                      uint16_t count,
                      uint8_t outFrame[REQ_FRAME_LEN]) {
    if (!outFrame || !isReadOnlyFc(fc)) {
        return false;
    }
    if (count == 0u || count > MAX_BATCH_REGS) {
        return false;
    }
    if (static_cast<uint32_t>(startAddr) + static_cast<uint32_t>(count) > 65536u) {
        return false;
    }

    outFrame[0] = static_cast<uint8_t>((txId >> 8) & 0xFFu);
    outFrame[1] = static_cast<uint8_t>(txId & 0xFFu);
    outFrame[2] = 0x00u;  // Protocol ID high
    outFrame[3] = 0x00u;  // Protocol ID low
    outFrame[4] = 0x00u;  // Length high
    outFrame[5] = 0x06u;  // Length low (Unit ID + 5-byte read PDU)
    outFrame[6] = unitId;
    outFrame[7] = fc;
    outFrame[8] = static_cast<uint8_t>((startAddr >> 8) & 0xFFu);
    outFrame[9] = static_cast<uint8_t>(startAddr & 0xFFu);
    outFrame[10] = static_cast<uint8_t>((count >> 8) & 0xFFu);
    outFrame[11] = static_cast<uint8_t>(count & 0xFFu);
    return true;
}

MbapHeaderResult validateMbapHeader(const uint8_t hdr[MBAP_HEADER_LEN],
                                    uint16_t expectedTxId,
                                    uint8_t expectedUnitId) {
    MbapHeaderResult res = {Status::ProtocolError, 0u};
    if (!hdr) {
        return res;
    }

    const uint16_t rxTid =
        (static_cast<uint16_t>(hdr[0]) << 8) | static_cast<uint16_t>(hdr[1]);
    const uint16_t protoId =
        (static_cast<uint16_t>(hdr[2]) << 8) | static_cast<uint16_t>(hdr[3]);
    const uint16_t length =
        (static_cast<uint16_t>(hdr[4]) << 8) | static_cast<uint16_t>(hdr[5]);
    const uint8_t rxUid = hdr[6];

    if (rxTid != expectedTxId || protoId != 0x0000u || rxUid != expectedUnitId) {
        return res;
    }
    if (length < MIN_MBAP_LENGTH || length > MAX_MBAP_LENGTH) {
        return res;
    }

    res.status = Status::Ok;
    res.pduLen = static_cast<uint16_t>(length - 1u);
    return res;
}

Status parseReadResponsePdu(const uint8_t* pdu,
                            uint16_t pduLen,
                            uint8_t expectedFc,
                            uint16_t expectedCount,
                            uint16_t* outRegs,
                            uint8_t* outExceptionCode) {
    if (outExceptionCode) {
        *outExceptionCode = 0u;
    }
    if (!pdu || !outRegs || !isReadOnlyFc(expectedFc)) {
        return Status::InvalidRequest;
    }
    if (expectedCount == 0u || expectedCount > MAX_BATCH_REGS) {
        return Status::InvalidRequest;
    }
    if (pduLen < 2u) {
        return Status::ProtocolError;
    }

    const uint8_t rxFc = pdu[0];
    if (rxFc == static_cast<uint8_t>(expectedFc | 0x80u)) {
        if (pduLen != 2u) {
            return Status::ProtocolError;
        }
        if (outExceptionCode) {
            *outExceptionCode = pdu[1];
        }
        return Status::Exception;
    }

    const uint16_t expectedBytes = static_cast<uint16_t>(expectedCount * 2u);
    if (rxFc != expectedFc ||
        pdu[1] != static_cast<uint8_t>(expectedBytes) ||
        pduLen != static_cast<uint16_t>(2u + expectedBytes)) {
        return Status::ProtocolError;
    }

    for (uint16_t i = 0u; i < expectedCount; ++i) {
        const size_t offset = 2u + static_cast<size_t>(i) * 2u;
        outRegs[i] = (static_cast<uint16_t>(pdu[offset]) << 8) |
                     static_cast<uint16_t>(pdu[offset + 1u]);
    }
    return Status::Ok;
}

bool decodeRegisterValue(RegType type,
                         const uint16_t* regs,
                         float scale,
                         DecodedValue* out) {
    if (!regs || !out || isnan(scale) || isinf(scale) || scale == 0.0f) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    const bool unitScale = (scale == 1.0f);

    switch (type) {
        case RegType::U16: {
            const uint16_t raw = regs[0];
            if (raw == 0xFFFFu) {
                out->isNan = true;
                return true;
            }
            if (unitScale) {
                out->isInteger = true;
                out->isSigned = false;
                out->uVal = raw;
            } else {
                out->fVal = static_cast<double>(raw) * static_cast<double>(scale);
            }
            return true;
        }
        case RegType::S16: {
            const uint16_t rawBits = regs[0];
            if (rawBits == 0x8000u) {
                out->isNan = true;
                return true;
            }
            const int16_t raw = static_cast<int16_t>(rawBits);
            if (unitScale) {
                out->isInteger = true;
                out->isSigned = true;
                out->sVal = raw;
            } else {
                out->fVal = static_cast<double>(raw) * static_cast<double>(scale);
            }
            return true;
        }
        case RegType::U32: {
            const uint32_t raw =
                (static_cast<uint32_t>(regs[0]) << 16) |
                static_cast<uint32_t>(regs[1]);
            if (raw == 0xFFFFFFFFu) {
                out->isNan = true;
                return true;
            }
            if (unitScale) {
                out->isInteger = true;
                out->isSigned = false;
                out->uVal = raw;
            } else {
                out->fVal = static_cast<double>(raw) * static_cast<double>(scale);
            }
            return true;
        }
        case RegType::S32: {
            const uint32_t rawBits =
                (static_cast<uint32_t>(regs[0]) << 16) |
                static_cast<uint32_t>(regs[1]);
            if (rawBits == 0x80000000u) {
                out->isNan = true;
                return true;
            }
            const int32_t raw = static_cast<int32_t>(rawBits);
            if (unitScale) {
                out->isInteger = true;
                out->isSigned = true;
                out->sVal = raw;
            } else {
                out->fVal = static_cast<double>(raw) * static_cast<double>(scale);
            }
            return true;
        }
        case RegType::U64: {
            const uint64_t raw =
                (static_cast<uint64_t>(regs[0]) << 48) |
                (static_cast<uint64_t>(regs[1]) << 32) |
                (static_cast<uint64_t>(regs[2]) << 16) |
                static_cast<uint64_t>(regs[3]);
            if (raw == 0xFFFFFFFFFFFFFFFFULL) {
                out->isNan = true;
                return true;
            }
            if (unitScale) {
                out->isInteger = true;
                out->isSigned = false;
                out->uVal = raw;
            } else {
                out->fVal = static_cast<double>(raw) * static_cast<double>(scale);
            }
            return true;
        }
        default:
            return false;
    }
}

BatchPlan planNextBatch(const RegSpan* spans, uint8_t totalEntries, uint8_t startIdx) {
    BatchPlan plan = {startIdx, 0u, 0u, 0u, 0u};
    if (!spans || startIdx >= totalEntries) {
        return plan;
    }

    const RegSpan& first = spans[startIdx];
    plan.fc = first.fc;
    plan.startAddr = first.addr;
    plan.entryCount = 1u;
    plan.totalWords = first.count;

    uint32_t nextAddr = static_cast<uint32_t>(first.addr) + first.count;

    for (uint8_t i = static_cast<uint8_t>(startIdx + 1u); i < totalEntries; ++i) {
        const RegSpan& cur = spans[i];
        if (cur.fc != plan.fc) {
            break;
        }
        if (static_cast<uint32_t>(cur.addr) != nextAddr) {
            break;  // Gap != 0: do not coalesce across unread registers
        }
        if (static_cast<uint16_t>(plan.totalWords + cur.count) > MAX_BATCH_REGS) {
            break;
        }
        if (nextAddr + cur.count > 65536u) {
            break;
        }
        plan.totalWords = static_cast<uint16_t>(plan.totalWords + cur.count);
        plan.entryCount++;
        nextAddr += cur.count;
    }

    return plan;
}

}  // namespace LanModbusCodec
