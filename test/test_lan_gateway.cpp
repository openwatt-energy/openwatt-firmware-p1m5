#include <ArduinoJson.h>
#include <math.h>
#include <string.h>
#include <unity.h>

#include "lan_config.h"
#include "lan_discovery_policy.h"
#include "lan_http_codec.h"
#include "lan_modbus_codec.h"
#include "lan_security.h"
#include "lan_speedwire_codec.h"
#include "ota_image.h"

static constexpr uint32_t kLocalIp = 0xC0A8010Au;      // 192.168.1.10
static constexpr uint32_t kSubnetMask24 = 0xFFFFFF00u; // /24

// ============================================================================
// 1. Modbus TCP MBAP/PDU Codec, Exception Frames & Write-FC Rejection
// ============================================================================

void test_modbus_build_read_fc03_fc04(void) {
    uint8_t frame[LanModbusCodec::REQ_FRAME_LEN];
    TEST_ASSERT_TRUE(LanModbusCodec::buildReadRequest(
        0x1234u, 3u, LanModbusCodec::FC_READ_INPUT, 30775u, 2u, frame));

    const uint8_t expected[12] = {
        0x12u, 0x34u,  // Transaction ID
        0x00u, 0x00u,  // Protocol ID
        0x00u, 0x06u,  // Length
        0x03u,         // Unit ID
        0x04u,         // FC04
        0x78u, 0x37u,  // 30775 (0x7837)
        0x00u, 0x02u   // Count = 2
    };
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, frame, 12);

    TEST_ASSERT_TRUE(LanModbusCodec::buildReadRequest(
        0x0001u, 126u, LanModbusCodec::FC_READ_HOLDING, 40000u, 2u, frame));
    TEST_ASSERT_EQUAL_UINT8(0x03u, frame[7]);
    TEST_ASSERT_EQUAL_UINT8(0x9Cu, frame[8]);
    TEST_ASSERT_EQUAL_UINT8(0x40u, frame[9]);

    // Boundary: address 65535 with count 1 is valid; count 2 wraps 16-bit space
    TEST_ASSERT_TRUE(LanModbusCodec::buildReadRequest(
        1u, 1u, LanModbusCodec::FC_READ_HOLDING, 65535u, 1u, frame));
    TEST_ASSERT_FALSE(LanModbusCodec::buildReadRequest(
        1u, 1u, LanModbusCodec::FC_READ_HOLDING, 65535u, 2u, frame));
    TEST_ASSERT_FALSE(LanModbusCodec::buildReadRequest(
        1u, 1u, LanModbusCodec::FC_READ_HOLDING, 0u, 0u, frame));
    TEST_ASSERT_FALSE(LanModbusCodec::buildReadRequest(
        1u, 1u, LanModbusCodec::FC_READ_HOLDING, 0u, 33u, frame));
}

void test_modbus_reject_write_and_unknown_fcs(void) {
    uint8_t frame[LanModbusCodec::REQ_FRAME_LEN];
    const uint8_t forbiddenFcs[] = {
        0x00u, 0x01u, 0x02u, 0x05u, 0x06u, 0x0Fu, 0x10u, 0x16u, 0x17u, 0x83u, 0xFFu
    };
    for (size_t i = 0u; i < sizeof(forbiddenFcs); ++i) {
        TEST_ASSERT_FALSE(LanModbusCodec::isReadOnlyFc(forbiddenFcs[i]));
        TEST_ASSERT_FALSE(LanModbusCodec::buildReadRequest(
            1u, 3u, forbiddenFcs[i], 30775u, 2u, frame));
    }
}

void test_modbus_mbap_and_pdu_parse_and_exceptions(void) {
    // Valid 2-register FC04 response (length = 1 + 2 + 4 = 7)
    const uint8_t hdrOk[7] = {0x12u, 0x34u, 0x00u, 0x00u, 0x00u, 0x07u, 0x03u};
    auto hRes = LanModbusCodec::validateMbapHeader(hdrOk, 0x1234u, 3u);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanModbusCodec::Status::Ok),
                            static_cast<uint8_t>(hRes.status));
    TEST_ASSERT_EQUAL_UINT16(6u, hRes.pduLen);

    const uint8_t pduOk[6] = {0x04u, 0x04u, 0x00u, 0x00u, 0x0Du, 0x5Cu};  // 3420
    uint16_t regs[2] = {0u, 0u};
    uint8_t exCode = 0xFFu;
    auto pSt = LanModbusCodec::parseReadResponsePdu(
        pduOk, 6u, LanModbusCodec::FC_READ_INPUT, 2u, regs, &exCode);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanModbusCodec::Status::Ok),
                            static_cast<uint8_t>(pSt));
    TEST_ASSERT_EQUAL_UINT16(0x0000u, regs[0]);
    TEST_ASSERT_EQUAL_UINT16(0x0D5Cu, regs[1]);
    TEST_ASSERT_EQUAL_UINT8(0u, exCode);

    // Exception frame: FC04 | 0x80 = 0x84, exception 0x02 (Illegal Data Address)
    const uint8_t hdrEx[7] = {0x12u, 0x34u, 0x00u, 0x00u, 0x00u, 0x03u, 0x03u};
    hRes = LanModbusCodec::validateMbapHeader(hdrEx, 0x1234u, 3u);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanModbusCodec::Status::Ok),
                            static_cast<uint8_t>(hRes.status));
    TEST_ASSERT_EQUAL_UINT16(2u, hRes.pduLen);

    const uint8_t pduEx[2] = {0x84u, 0x02u};
    pSt = LanModbusCodec::parseReadResponsePdu(
        pduEx, 2u, LanModbusCodec::FC_READ_INPUT, 2u, regs, &exCode);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanModbusCodec::Status::Exception),
                            static_cast<uint8_t>(pSt));
    TEST_ASSERT_EQUAL_UINT8(0x02u, exCode);

    // Bad MBAP: mismatched txId, non-zero protoId, wrong unitId, bad length
    const uint8_t hdrBadTid[7] = {0x12u, 0x35u, 0x00u, 0x00u, 0x00u, 0x07u, 0x03u};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanModbusCodec::Status::ProtocolError),
        static_cast<uint8_t>(
            LanModbusCodec::validateMbapHeader(hdrBadTid, 0x1234u, 3u).status));

    const uint8_t hdrBadProto[7] = {0x12u, 0x34u, 0x00u, 0x01u, 0x00u, 0x07u, 0x03u};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanModbusCodec::Status::ProtocolError),
        static_cast<uint8_t>(
            LanModbusCodec::validateMbapHeader(hdrBadProto, 0x1234u, 3u).status));

    const uint8_t hdrBadUid[7] = {0x12u, 0x34u, 0x00u, 0x00u, 0x00u, 0x07u, 0x04u};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanModbusCodec::Status::ProtocolError),
        static_cast<uint8_t>(
            LanModbusCodec::validateMbapHeader(hdrBadUid, 0x1234u, 3u).status));

    const uint8_t hdrBadLenSmall[7] = {0x12u, 0x34u, 0x00u, 0x00u, 0x00u, 0x02u, 0x03u};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanModbusCodec::Status::ProtocolError),
        static_cast<uint8_t>(
            LanModbusCodec::validateMbapHeader(hdrBadLenSmall, 0x1234u, 3u).status));

    const uint8_t hdrBadLenBig[7] = {0x12u, 0x34u, 0x00u, 0x00u, 0x00u, 0x44u, 0x03u};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanModbusCodec::Status::ProtocolError),
        static_cast<uint8_t>(
            LanModbusCodec::validateMbapHeader(hdrBadLenBig, 0x1234u, 3u).status));

    // Bad PDU: wrong byte count
    const uint8_t pduBadCnt[6] = {0x04u, 0x02u, 0x00u, 0x00u, 0x0Du, 0x5Cu};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanModbusCodec::Status::ProtocolError),
        static_cast<uint8_t>(LanModbusCodec::parseReadResponsePdu(
            pduBadCnt, 6u, LanModbusCodec::FC_READ_INPUT, 2u, regs, &exCode)));
}

void test_modbus_contiguous_batching_gap0(void) {
    // 30513 (4w, FC04) + 30517 (4w, FC04) -> contiguous (gap=0), batch of 8w
    // 30773 (2w, FC04) + 30775 (2w, FC04) -> contiguous (gap=0), batch of 4w
    // 30777 (2w, FC03) -> different FC, separate batch
    // 30780 (2w, FC03) -> gap=1, separate batch
    const LanModbusCodec::RegSpan spans[6] = {
        {4u, 30513u, 4u},
        {4u, 30517u, 4u},
        {4u, 30773u, 2u},
        {4u, 30775u, 2u},
        {3u, 30777u, 2u},
        {3u, 30780u, 2u}
    };

    auto b0 = LanModbusCodec::planNextBatch(spans, 6u, 0u);
    TEST_ASSERT_EQUAL_UINT8(0u, b0.startIdx);
    TEST_ASSERT_EQUAL_UINT8(2u, b0.entryCount);
    TEST_ASSERT_EQUAL_UINT8(4u, b0.fc);
    TEST_ASSERT_EQUAL_UINT16(30513u, b0.startAddr);
    TEST_ASSERT_EQUAL_UINT16(8u, b0.totalWords);

    auto b1 = LanModbusCodec::planNextBatch(spans, 6u, 2u);
    TEST_ASSERT_EQUAL_UINT8(2u, b1.startIdx);
    TEST_ASSERT_EQUAL_UINT8(2u, b1.entryCount);
    TEST_ASSERT_EQUAL_UINT16(30773u, b1.startAddr);
    TEST_ASSERT_EQUAL_UINT16(4u, b1.totalWords);

    auto b2 = LanModbusCodec::planNextBatch(spans, 6u, 4u);
    TEST_ASSERT_EQUAL_UINT8(1u, b2.entryCount);
    TEST_ASSERT_EQUAL_UINT8(3u, b2.fc);
    TEST_ASSERT_EQUAL_UINT16(30777u, b2.startAddr);

    auto b3 = LanModbusCodec::planNextBatch(spans, 6u, 5u);
    TEST_ASSERT_EQUAL_UINT8(1u, b3.entryCount);
    TEST_ASSERT_EQUAL_UINT16(30780u, b3.startAddr);

    // 32-word cap: 9 contiguous u64 (4w each = 36w) must split into 8 (32w) + 1 (4w)
    LanModbusCodec::RegSpan nineU64[9];
    for (uint8_t i = 0u; i < 9u; ++i) {
        nineU64[i] = {4u, static_cast<uint16_t>(30500u + i * 4u), 4u};
    }
    auto bCap = LanModbusCodec::planNextBatch(nineU64, 9u, 0u);
    TEST_ASSERT_EQUAL_UINT8(8u, bCap.entryCount);
    TEST_ASSERT_EQUAL_UINT16(32u, bCap.totalWords);
    auto bRem = LanModbusCodec::planNextBatch(nineU64, 9u, 8u);
    TEST_ASSERT_EQUAL_UINT8(1u, bRem.entryCount);
    TEST_ASSERT_EQUAL_UINT16(4u, bRem.totalWords);
}

// ============================================================================
// 2. Typed Big-Endian Decode, Scaling & All 5 NaN Sentinels
// ============================================================================

void test_decode_types_scaling_and_precision(void) {
    LanModbusCodec::DecodedValue out;

    // u16 scale == 1 -> exact integer
    const uint16_t rU16[1] = {42000u};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U16, rU16, 1.0f, &out));
    TEST_ASSERT_FALSE(out.isNan);
    TEST_ASSERT_TRUE(out.isInteger);
    TEST_ASSERT_FALSE(out.isSigned);
    TEST_ASSERT_EQUAL_UINT64(42000ULL, out.uVal);

    // s16 negative scale == 1
    const uint16_t rS16[1] = {static_cast<uint16_t>(-1234)};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::S16, rS16, 1.0f, &out));
    TEST_ASSERT_FALSE(out.isNan);
    TEST_ASSERT_TRUE(out.isInteger);
    TEST_ASSERT_TRUE(out.isSigned);
    TEST_ASSERT_EQUAL_INT64(-1234LL, out.sVal);

    // u32 scaled by 0.01 (SMA grid voltage: 23642 -> 236.42 V)
    const uint16_t rU32[2] = {0x0000u, 0x5C5Au};  // 23642
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U32, rU32, 0.01f, &out));
    TEST_ASSERT_FALSE(out.isNan);
    TEST_ASSERT_FALSE(out.isInteger);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 236.42f, static_cast<float>(out.fVal));

    // s32 negative (SMA AC power export/standby draw: -50 W)
    const uint32_t neg50 = static_cast<uint32_t>(-50);
    const uint16_t rS32[2] = {
        static_cast<uint16_t>(neg50 >> 16),
        static_cast<uint16_t>(neg50 & 0xFFFFu)
    };
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::S32, rS32, 1.0f, &out));
    TEST_ASSERT_FALSE(out.isNan);
    TEST_ASSERT_TRUE(out.isInteger);
    TEST_ASSERT_TRUE(out.isSigned);
    TEST_ASSERT_EQUAL_INT64(-50LL, out.sVal);

    // u64 scale == 1 -> preserves full 64-bit precision beyond 32-bit float / 53-bit double
    const uint64_t bigWh = 9007199254740995ULL;  // 0x0020000000000003
    const uint16_t rU64[4] = {
        static_cast<uint16_t>((bigWh >> 48) & 0xFFFFu),
        static_cast<uint16_t>((bigWh >> 32) & 0xFFFFu),
        static_cast<uint16_t>((bigWh >> 16) & 0xFFFFu),
        static_cast<uint16_t>(bigWh & 0xFFFFu)
    };
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U64, rU64, 1.0f, &out));
    TEST_ASSERT_FALSE(out.isNan);
    TEST_ASSERT_TRUE(out.isInteger);
    TEST_ASSERT_EQUAL_UINT64(bigWh, out.uVal);

    // Invalid scales rejected
    TEST_ASSERT_FALSE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U16, rU16, 0.0f, &out));
    TEST_ASSERT_FALSE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U16, rU16, NAN, &out));
    TEST_ASSERT_FALSE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U16, rU16, INFINITY, &out));
}

void test_decode_all_five_nan_sentinels(void) {
    LanModbusCodec::DecodedValue out;

    // 1. u16 NaN: 0xFFFF (even when scaled!)
    const uint16_t nanU16[1] = {0xFFFFu};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U16, nanU16, 0.01f, &out));
    TEST_ASSERT_TRUE(out.isNan);
    const uint16_t okU16[1] = {0xFFFEu};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U16, okU16, 1.0f, &out));
    TEST_ASSERT_FALSE(out.isNan);

    // 2. s16 NaN: 0x8000 (-32768)
    const uint16_t nanS16[1] = {0x8000u};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::S16, nanS16, 1.0f, &out));
    TEST_ASSERT_TRUE(out.isNan);
    const uint16_t okS16[1] = {0x8001u};  // -32767
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::S16, okS16, 1.0f, &out));
    TEST_ASSERT_FALSE(out.isNan);
    TEST_ASSERT_EQUAL_INT64(-32767LL, out.sVal);

    // 3. u32 NaN: 0xFFFFFFFF
    const uint16_t nanU32[2] = {0xFFFFu, 0xFFFFu};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U32, nanU32, 0.01f, &out));
    TEST_ASSERT_TRUE(out.isNan);

    // 4. s32 NaN: 0x80000000 (-2147483648, SMA nighttime power sentinel!)
    const uint16_t nanS32[2] = {0x8000u, 0x0000u};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::S32, nanS32, 1.0f, &out));
    TEST_ASSERT_TRUE(out.isNan);

    // 5. u64 NaN: 0xFFFFFFFFFFFFFFFF
    const uint16_t nanU64[4] = {0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu};
    TEST_ASSERT_TRUE(LanModbusCodec::decodeRegisterValue(
        LanModbusCodec::RegType::U64, nanU64, 1.0f, &out));
    TEST_ASSERT_TRUE(out.isNan);
}

// ============================================================================
// 3. Strict RFC1918 + Same-Subnet & Port Allowlist Security
// ============================================================================

void test_security_rfc1918_and_subnet_validator(void) {
    // Allowed same-subnet targets across all 3 RFC1918 ranges
    TEST_ASSERT_TRUE(LanSecurity::isAllowedLanTarget(
        0xC0A8012Au, 0xC0A8010Au, 0xFFFFFF00u));  // 192.168.1.42 in /24
    TEST_ASSERT_TRUE(LanSecurity::isAllowedLanTarget(
        0x0A000005u, 0x0A000001u, 0xFF000000u));  // 10.0.0.5 in /8
    TEST_ASSERT_TRUE(LanSecurity::isAllowedLanTarget(
        0xAC100509u, 0xAC100501u, 0xFFFFF000u));  // 172.16.5.9 in /20
    TEST_ASSERT_TRUE(LanSecurity::isAllowedLanTarget(
        0xAC1FFF02u, 0xAC1FFF01u, 0xFFFFFF00u));  // 172.31.255.2 in /24

    // Blocked: self, network address, subnet broadcast
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8010Au, 0xC0A8010Au, 0xFFFFFF00u));  // self
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A80100u, 0xC0A8010Au, 0xFFFFFF00u));  // network .0
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A801FFu, 0xC0A8010Au, 0xFFFFFF00u));  // broadcast .255

    // Blocked: smaller /25 subnet boundary (.127 broadcast, .128 outside)
    TEST_ASSERT_TRUE(LanSecurity::isAllowedLanTarget(
        0xC0A8017Eu, 0xC0A8010Au, 0xFFFFFF80u));  // .126 valid
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8017Fu, 0xC0A8010Au, 0xFFFFFF80u));  // .127 broadcast
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A80180u, 0xC0A8010Au, 0xFFFFFF80u));  // .128 other /25

    // Blocked: different RFC1918 subnet
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8022Au, 0xC0A8010Au, 0xFFFFFF00u));  // 192.168.2.42

    // Blocked: non-RFC1918 even if localIp/mask were misconfigured to match
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0x00000001u, 0x00000002u, 0xFF000000u));  // 0.0.0.0/8
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0x7F000001u, 0x7F000002u, 0xFF000000u));  // 127.0.0.0/8 loopback
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xA9FE0102u, 0xA9FE0101u, 0xFFFF0000u));  // 169.254.0.0/16 link-local
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0x64400002u, 0x64400001u, 0xFFC00000u));  // 100.64.0.0/10 CGNAT
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xEF0CFFFEu, 0xEF0C0001u, 0xFFFF0000u));  // 224.0.0.0/4 multicast
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xF0000002u, 0xF0000001u, 0xF0000000u));  // 240.0.0.0/4 reserved
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0x08080808u, 0x08080801u, 0xFFFFFF00u));  // 8.8.8.8 public
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xAC0F0002u, 0xAC0F0001u, 0xFFFFFF00u));  // 172.15.0.2 (just below 172.16/12)
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xAC200002u, 0xAC200001u, 0xFFFFFF00u));  // 172.32.0.2 (just above 172.31/12)

    // Blocked: invalid local/mask inputs
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8012Au, 0u, 0xFFFFFF00u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8012Au, 0xC0A8010Au, 0u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8012Au, 0xC0A8010Au, 0xFFFFFFFFu));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A8012Au, 0xC0A8010Au, 0x00FF00FFu));

    // /31 point-to-point allows peer and rejects self
    TEST_ASSERT_TRUE(LanSecurity::isAllowedLanTarget(
        0xC0A80101u, 0xC0A80100u, 0xFFFFFFFEu));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedLanTarget(
        0xC0A80100u, 0xC0A80100u, 0xFFFFFFFEu));
}

void test_security_port_allowlist_and_ipv4_helpers(void) {
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(80u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(502u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(1024u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(1502u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(65535u));

    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(0u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(22u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(53u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(79u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(81u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(443u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(501u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(503u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(1023u));

    uint32_t ip = 0u;
    TEST_ASSERT_TRUE(LanSecurity::parseIpv4("192.168.1.42", &ip));
    TEST_ASSERT_EQUAL_HEX32(0xC0A8012Au, ip);
    TEST_ASSERT_FALSE(LanSecurity::parseIpv4("192.168.01.42", &ip));
    TEST_ASSERT_FALSE(LanSecurity::parseIpv4("256.168.1.1", &ip));
    TEST_ASSERT_FALSE(LanSecurity::parseIpv4("192.168.1", &ip));
    TEST_ASSERT_FALSE(LanSecurity::parseIpv4("192.168.1.1.1", &ip));
    TEST_ASSERT_FALSE(LanSecurity::parseIpv4("192.168.1.1 ", &ip));

    char cidr[24];
    LanSecurity::formatSubnetCidr(kLocalIp, kSubnetMask24, cidr, sizeof(cidr));
    TEST_ASSERT_EQUAL_STRING("192.168.1.0/24", cidr);
    TEST_ASSERT_EQUAL_HEX32(0xC0A80100u, LanSecurity::computeScanBase24(kLocalIp));
}

// ============================================================================
// 4. SMA Speedwire 20-Byte Packet & Response Validation
// ============================================================================

void test_speedwire_packet_and_reply_validation(void) {
    const uint8_t expected[20] = {
        0x53u, 0x4Du, 0x41u, 0x00u,
        0x00u, 0x04u, 0x02u, 0xA0u,
        0xFFu, 0xFFu, 0xFFu, 0xFFu,
        0x00u, 0x00u, 0x00u, 0x20u,
        0x00u, 0x00u, 0x00u, 0x00u
    };
    TEST_ASSERT_EQUAL_UINT8_ARRAY(
        expected, LanSpeedwireCodec::DISCOVERY_PACKET, 20);

    const uint8_t validReply[8] = {0x53u, 0x4Du, 0x41u, 0x00u, 0x00u, 0x04u, 0x02u, 0xA0u};
    TEST_ASSERT_TRUE(LanSpeedwireCodec::isSpeedwireReply(validReply, sizeof(validReply)));
    TEST_ASSERT_TRUE(LanSpeedwireCodec::isSpeedwireReply(validReply, 4u));
    TEST_ASSERT_FALSE(LanSpeedwireCodec::isSpeedwireReply(validReply, 3u));
    TEST_ASSERT_FALSE(LanSpeedwireCodec::isSpeedwireReply(nullptr, 4u));

    const uint8_t badReply[4] = {0x53u, 0x4Du, 0x42u, 0x00u};
    TEST_ASSERT_FALSE(LanSpeedwireCodec::isSpeedwireReply(badReply, sizeof(badReply)));

    TEST_ASSERT_TRUE(LanSpeedwireCodec::isSunSpecMagic(0x5375u, 0x6E53u));
    TEST_ASSERT_FALSE(LanSpeedwireCodec::isSunSpecMagic(0x5375u, 0x6E54u));
}

void test_sunspec_string_decode(void) {
    char out[33];
    // "SolarEdge" NUL-padded across 16 registers
    const uint16_t vendor[16] = {0x536Fu, 0x6C61u, 0x7245u, 0x6467u, 0x6500u};
    LanSpeedwireCodec::decodeSunSpecString(vendor, 16u, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("SolarEdge", out);

    // Truncates to capacity
    char small[6];
    LanSpeedwireCodec::decodeSunSpecString(vendor, 16u, small, sizeof(small));
    TEST_ASSERT_EQUAL_STRING("Solar", small);

    // Full-width string without NUL, space padding trimmed, control bytes dropped
    const uint16_t padded[4] = {0x2053u, 0x4501u, 0x3548u, 0x2020u};
    LanSpeedwireCodec::decodeSunSpecString(padded, 4u, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("SE5H", out);

    // Unimplemented (0xFFFF) and null input decode to empty
    const uint16_t blank[2] = {0xFFFFu, 0xFFFFu};
    LanSpeedwireCodec::decodeSunSpecString(blank, 2u, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("", out);
    LanSpeedwireCodec::decodeSunSpecString(nullptr, 4u, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("", out);
}

void test_sunspec_alt_port_policy(void) {
    using LanDiscovery::ScanScope;
    using LanDiscovery::shouldProbeSunSpecAltPort;
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(LanSpeedwireCodec::SUNSPEC_ALT_PORT));
    // Alive hosts: 502 refused, or 502 dropped with ARP resolved
    TEST_ASSERT_TRUE(shouldProbeSunSpecAltPort(ScanScope::All, false, "tcp_refused", false));
    TEST_ASSERT_TRUE(shouldProbeSunSpecAltPort(ScanScope::Modbus, false, "tcp_refused", false));
    TEST_ASSERT_TRUE(shouldProbeSunSpecAltPort(ScanScope::All, false, "tcp_timeout", true));
    // Absent hosts, 502 already open, HTTP-only scans, and disallowed IPs are skipped
    TEST_ASSERT_FALSE(shouldProbeSunSpecAltPort(ScanScope::All, false, "tcp_timeout", false));
    TEST_ASSERT_FALSE(shouldProbeSunSpecAltPort(ScanScope::All, true, "", true));
    TEST_ASSERT_FALSE(shouldProbeSunSpecAltPort(ScanScope::Http, false, "tcp_refused", true));
    TEST_ASSERT_FALSE(shouldProbeSunSpecAltPort(ScanScope::All, false, "ip_disallowed", true));
    TEST_ASSERT_FALSE(shouldProbeSunSpecAltPort(ScanScope::All, false, nullptr, true));
}

// ============================================================================
// 5. set_lan_devices JSON Validation, Serialization & NVS Blob CRC Round-Trip
// ============================================================================

void test_config_parse_valid_and_crc_roundtrip(void) {
    // IEEE 802.3 CRC32 standard vector: "123456789" -> 0xCBF43926
    const char* vec = "123456789";
    TEST_ASSERT_EQUAL_HEX32(
        0xCBF43926u,
        LanConfig::computeCrc32(reinterpret_cast<const uint8_t*>(vec), 9u));

    const char* json =
        "{"
        "\"cmd\":\"set_lan_devices\","
        "\"devices\":[{"
        "\"sub_id\":\"sma_3001234567\","
        "\"adapter\":\"sma_modbus_tcp\","
        "\"ip\":\"192.168.1.42\","
        "\"port\":502,"
        "\"unit_id\":3,"
        "\"interval_s\":15,"
        "\"serial\":\"3001234567\","
        "\"regs\":["
        "[4,30775,2,\"s32\",1,\"ac_power_w\"],"
        "[4,30517,4,\"u64\",1,\"daily_yield_wh\"],"
        "[4,30783,2,\"u32\",0.01,\"grid_voltage_l1_v\"]"
        "]"
        "}]"
        "}";

    LanConfig::GatewayConfig cfg;
    auto res = LanConfig::parseSetLanDevices(
        json, strlen(json), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_TRUE_MESSAGE(res.ok, res.detail);
    TEST_ASSERT_EQUAL_UINT8(1u, cfg.activeCount());
    TEST_ASSERT_TRUE(cfg.active[0]);
    TEST_ASSERT_EQUAL_STRING("sma_3001234567", cfg.devices[0].sub_id);
    TEST_ASSERT_EQUAL_STRING("sma_modbus_tcp", cfg.devices[0].adapter);
    TEST_ASSERT_EQUAL_HEX32(0xC0A8012Au, cfg.devices[0].ip);
    TEST_ASSERT_EQUAL_UINT16(502u, cfg.devices[0].port);
    TEST_ASSERT_EQUAL_UINT8(3u, cfg.devices[0].modbus.unit_id);
    TEST_ASSERT_EQUAL_UINT16(15u, cfg.devices[0].interval_s);
    TEST_ASSERT_EQUAL_STRING("3001234567", cfg.devices[0].serial);
    TEST_ASSERT_EQUAL_UINT8(3u, cfg.devices[0].modbus.reg_count);
    TEST_ASSERT_EQUAL_UINT16(30775u, cfg.devices[0].modbus.regs[0].addr);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.01f, cfg.devices[0].modbus.regs[2].scale);

    // Per-slot NVS packed binary blob round-trip + CRC32 integrity
    uint8_t blob[LanConfig::MAX_SLOT_BLOB_BYTES];
    size_t blobLen = LanConfig::encodeSlotBlob(cfg.devices[0], blob, sizeof(blob));
    TEST_ASSERT_TRUE(blobLen > 20u && blobLen < 400u);
    LanConfig::DeviceConfig decoded;
    TEST_ASSERT_TRUE(LanConfig::decodeSlotBlob(blob, blobLen, &decoded));
    TEST_ASSERT_EQUAL_STRING("sma_3001234567", decoded.sub_id);
    TEST_ASSERT_EQUAL_UINT16(30775u, decoded.modbus.regs[0].addr);

    // Bit-flip corruption must be caught by CRC32
    blob[10] ^= 0x01u;
    TEST_ASSERT_FALSE(LanConfig::decodeSlotBlob(blob, blobLen, &decoded));
    blob[10] ^= 0x01u;

    // Bad magic or version rejected
    blob[0] ^= 0xFFu;
    TEST_ASSERT_FALSE(LanConfig::decodeSlotBlob(blob, blobLen, &decoded));
    blob[0] ^= 0xFFu;
    blob[4] = 99u;
    TEST_ASSERT_FALSE(LanConfig::decodeSlotBlob(blob, blobLen, &decoded));

    // Empty devices array clears config cleanly
    const char* emptyJson = "{\"cmd\":\"set_lan_devices\",\"devices\":[]}";
    res = LanConfig::parseSetLanDevices(
        emptyJson, strlen(emptyJson), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_TRUE(res.ok);
    TEST_ASSERT_EQUAL_UINT8(0u, cfg.activeCount());
}

void test_config_parse_validation_errors(void) {
    LanConfig::GatewayConfig cfg;

    // payload_too_large
    auto res = LanConfig::parseSetLanDevices(
        "{}", LanConfig::MAX_PAYLOAD_BYTES + 1u, kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("payload_too_large", res.errorCode);

    // invalid_json
    const char* badJson = "{not valid";
    res = LanConfig::parseSetLanDevices(
        badJson, strlen(badJson), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_json", res.errorCode);

    // ip_not_allowed (public IP 8.8.8.8)
    const char* pubIp =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"8.8.8.8\",\"unit_id\":3,\"regs\":[[4,30775,2,\"s32\",1,\"p\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        pubIp, strlen(pubIp), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("ip_not_allowed", res.errorCode);

    // invalid_port (22 - SSH still blocked!)
    const char* badPort =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"port\":22,\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"s32\",1,\"p\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badPort, strlen(badPort), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_port", res.errorCode);

    // invalid_fc (FC06 write single register rejected!)
    const char* writeFc =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[6,30775,2,\"s32\",1,\"p\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        writeFc, strlen(writeFc), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_fc", res.errorCode);

    // invalid_reg_type ("f32")
    const char* badType =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"f32\",1,\"p\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badType, strlen(badType), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_reg_type", res.errorCode);

    // invalid_reg_count (u64 with count 2)
    const char* badCount =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,30517,2,\"u64\",1,\"y\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badCount, strlen(badCount), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_reg_count", res.errorCode);

    // invalid_scale (0)
    const char* badScale =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"s32\",0,\"p\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badScale, strlen(badScale), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_scale", res.errorCode);

    // invalid_reg_key (reserved envelope key "online")
    const char* reservedKey =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"s32\",1,\"online\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        reservedKey, strlen(reservedKey), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_reg_key", res.errorCode);

    // duplicate_reg_key
    const char* dupKey =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"s32\",1,\"pwr\"],[4,30773,2,\"s32\",1,\"pwr\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        dupKey, strlen(dupKey), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("duplicate_reg_key", res.errorCode);

    // duplicate_sub_id
    const char* dupSub =
        "{\"cmd\":\"set_lan_devices\",\"devices\":["
        "{\"sub_id\":\"dev_0001\",\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"s32\",1,\"p\"]]},"
        "{\"sub_id\":\"dev_0001\",\"ip\":\"192.168.1.43\",\"unit_id\":3,"
        "\"regs\":[[4,30775,2,\"s32\",1,\"p\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        dupSub, strlen(dupSub), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("duplicate_sub_id", res.errorCode);

    // too_many_devices (9 > MAX_DEVICES=8)
    const char* nineDevs =
        "{\"cmd\":\"set_lan_devices\",\"devices\":["
        "{\"sub_id\":\"dev_0001\",\"ip\":\"192.168.1.41\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0002\",\"ip\":\"192.168.1.42\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0003\",\"ip\":\"192.168.1.43\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0004\",\"ip\":\"192.168.1.44\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0005\",\"ip\":\"192.168.1.45\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0006\",\"ip\":\"192.168.1.46\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0007\",\"ip\":\"192.168.1.47\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0008\",\"ip\":\"192.168.1.48\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0009\",\"ip\":\"192.168.1.49\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        nineDevs, strlen(nineDevs), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("too_many_devices", res.errorCode);

    // too_many_regs (empty regs)
    const char* emptyRegs =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,\"regs\":[]}]}";
    res = LanConfig::parseSetLanDevices(
        emptyRegs, strlen(emptyRegs), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("too_many_regs", res.errorCode);

    // invalid_interval (< 10)
    const char* badInt =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,\"interval_s\":5,"
        "\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badInt, strlen(badInt), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_interval", res.errorCode);

    // wifi_disconnected
    const char* validDev =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(validDev, strlen(validDev), 0u, 0u, &cfg);
    TEST_ASSERT_FALSE(res.ok);
    TEST_ASSERT_EQUAL_STRING("wifi_disconnected", res.errorCode);

    // All 7 reserved envelope keys rejected
    const char* reservedKeys[7] = {"ts", "sub_id", "adapter", "ip", "online", "err", "ok"};
    char reqBuf[256];
    for (size_t i = 0u; i < 7u; ++i) {
        snprintf(reqBuf,
                 sizeof(reqBuf),
                 "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
                 "\"ip\":\"192.168.1.42\",\"unit_id\":3,"
                 "\"regs\":[[4,1,1,\"u16\",1,\"%s\"]]}]}",
                 reservedKeys[i]);
        res = LanConfig::parseSetLanDevices(
            reqBuf, strlen(reqBuf), kLocalIp, kSubnetMask24, &cfg);
        TEST_ASSERT_FALSE(res.ok);
        TEST_ASSERT_EQUAL_STRING("invalid_reg_key", res.errorCode);
    }

    // invalid_sub_id, invalid_adapter, invalid_unit_id, invalid_serial
    const char* badSub =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"ab\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(badSub, strlen(badSub), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_EQUAL_STRING("invalid_sub_id", res.errorCode);

    const char* badAdapter =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"adapter\":\"BAD_UPPER\",\"ip\":\"192.168.1.42\",\"unit_id\":3,"
        "\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badAdapter, strlen(badAdapter), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_EQUAL_STRING("invalid_adapter", res.errorCode);

    const char* badUnit =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":256,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(badUnit, strlen(badUnit), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_EQUAL_STRING("invalid_unit_id", res.errorCode);

    const char* badSerial =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,\"serial\":\"bad serial!\","
        "\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        badSerial, strlen(badSerial), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_EQUAL_STRING("invalid_serial", res.errorCode);
}

void test_telemetry_and_config_serialization(void) {
    LanConfig::GatewayConfig cfg;
    const char* json =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{"
        "\"sub_id\":\"sma_3001234567\",\"adapter\":\"sma_modbus_tcp\","
        "\"ip\":\"192.168.1.42\",\"unit_id\":3,\"serial\":\"3001234567\","
        "\"regs\":["
        "[4,30775,2,\"s32\",1,\"ac_power_w\"],"
        "[4,30513,4,\"u64\",1,\"total_yield_wh\"],"
        "[4,30783,2,\"u32\",0.01,\"grid_voltage_l1_v\"]"
        "]}]}";
    auto res = LanConfig::parseSetLanDevices(
        json, strlen(json), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_TRUE(res.ok);

    // Online telemetry: 1 valid int, 1 valid u64, 1 NaN sentinel (must be omitted!)
    LanModbusCodec::DecodedValue vals[3];
    bool hasVal[3] = {true, true, true};
    const uint16_t rPwr[2] = {0x0000u, 0x0D5Cu};  // 3420 W
    const uint16_t rWh[4] = {0x0000u, 0x0000u, 0x0119u, 0x1D5Cu};  // 18423132 Wh
    const uint16_t rNan[2] = {0xFFFFu, 0xFFFFu};  // u32 NaN
    LanModbusCodec::decodeRegisterValue(LanModbusCodec::RegType::S32, rPwr, 1.0f, &vals[0]);
    LanModbusCodec::decodeRegisterValue(LanModbusCodec::RegType::U64, rWh, 1.0f, &vals[1]);
    LanModbusCodec::decodeRegisterValue(LanModbusCodec::RegType::U32, rNan, 0.01f, &vals[2]);

    char buf[LanConfig::MAX_PAYLOAD_BYTES + 1u];
    size_t len = LanConfig::serializeTelemetryOnline(
        cfg.devices[0], 123475u, vals, hasVal, buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    TEST_ASSERT_TRUE(len <= LanConfig::MAX_TELEMETRY_BYTES);

    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_EQUAL_UINT32(123475u, doc["ts"].as<uint32_t>());
    TEST_ASSERT_EQUAL_STRING("sma_3001234567", doc["sub_id"].as<const char*>());
    TEST_ASSERT_TRUE(doc["online"].as<bool>());
    TEST_ASSERT_EQUAL_INT32(3420, doc["ac_power_w"].as<int32_t>());
    TEST_ASSERT_EQUAL_UINT64(18423132ULL, doc["total_yield_wh"].as<uint64_t>());
    TEST_ASSERT_TRUE(doc["grid_voltage_l1_v"].isUnbound());  // NaN omitted!

    // Offline pulse: online=false, err="tcp_timeout", zero fake power fields
    len = LanConfig::serializeTelemetryOffline(
        cfg.devices[0], 123520u, "tcp_timeout", buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_FALSE(doc["online"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("tcp_timeout", doc["err"].as<const char*>());
    TEST_ASSERT_TRUE(doc["ac_power_w"].isUnbound());

    // Config snapshot round-trip + regs_omitted fallback on tight buffer
    const uint16_t fails[LanConfig::MAX_DEVICES] = {2u, 0u, 0u, 0u};
    len = LanConfig::serializeConfigSnapshot(
        cfg, fails, "P1000001", 123460u, 98432u, "set", buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_EQUAL_STRING("ok", doc["status"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", doc["event"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT32(2u, doc["devices"][0]["fails"].as<uint32_t>());
    TEST_ASSERT_EQUAL_UINT32(3u, doc["devices"][0]["regs"].size());

    // Tight buffer forces regs_omitted=true while still emitting valid JSON
    char smallBuf[340];
    len = LanConfig::serializeConfigSnapshot(
        cfg, fails, "P1000001", 123460u, 98432u, "get", smallBuf, sizeof(smallBuf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, smallBuf));
    TEST_ASSERT_TRUE(doc["regs_omitted"].as<bool>());
    TEST_ASSERT_TRUE(doc["devices"][0]["regs"].isUnbound());

    // Discovered serialization with SMA (modbus:false) + SunSpec
    LanConfig::DiscoveredDevice found[2];
    memset(found, 0, sizeof(found));
    found[0].ip = 0xC0A8012Au;
    found[0].port = 502u;
    found[0].unit_id = 3u;
    found[0].modbus = false;
    snprintf(found[0].proto, sizeof(found[0].proto), "sma");

    found[1].ip = 0xC0A8012Bu;
    found[1].port = 502u;
    found[1].unit_id = 126u;
    found[1].modbus = true;
    found[1].has_sunspec = true;
    found[1].sunspec = true;
    snprintf(found[1].proto, sizeof(found[1].proto), "sunspec");

    len = LanConfig::serializeDiscovered(
        "P1000001", 123456u, "scan_01", "ok", false, 1820u,
        "192.168.1.0/24", false, found, 2u, 0u, buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_EQUAL_STRING("scan_01", doc["req_id"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT32(2u, doc["devices"].size());
    TEST_ASSERT_FALSE(doc["devices"][0]["modbus"].as<bool>());
    TEST_ASSERT_TRUE(doc["devices"][1]["sunspec"].as<bool>());

    // Nighttime all-NaN reading: online=true with all NaN fields omitted
    LanModbusCodec::DecodedValue allNan[3];
    allNan[0].isNan = true;
    allNan[1].isNan = true;
    allNan[2].isNan = true;
    len = LanConfig::serializeTelemetryOnline(
        cfg.devices[0], 123600u, allNan, hasVal, buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_TRUE(doc["online"].as<bool>());
    TEST_ASSERT_TRUE(doc["ac_power_w"].isUnbound());
    TEST_ASSERT_TRUE(doc["total_yield_wh"].isUnbound());
    TEST_ASSERT_TRUE(doc["grid_voltage_l1_v"].isUnbound());

    // Rate-limited discovery status
    len = LanConfig::serializeDiscovered(
        "P1000001", 123700u, "scan_02", "rate_limited", false, 0u,
        "", false, nullptr, 0u, 42u, buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_EQUAL_STRING("rate_limited", doc["status"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT32(42u, doc["retry_after_s"].as<uint32_t>());
    TEST_ASSERT_EQUAL_UINT32(0u, doc["devices"].size());

    // Worst-case 4 devices x 16 registers fits <= 3584 B and validates atomically
    char bigJson[LanConfig::MAX_PAYLOAD_BYTES + 1u];
    size_t pos = static_cast<size_t>(
        snprintf(bigJson, sizeof(bigJson), "{\"cmd\":\"set_lan_devices\",\"devices\":["));
    for (int d = 0; d < 4; ++d) {
        pos += static_cast<size_t>(snprintf(
            bigJson + pos,
            sizeof(bigJson) - pos,
            "%s{\"sub_id\":\"dev_%04d\",\"ip\":\"192.168.1.%d\",\"unit_id\":3,\"regs\":[",
            (d > 0) ? "," : "",
            d + 1,
            40 + d));
        for (int r = 0; r < 16; ++r) {
            pos += static_cast<size_t>(snprintf(
                bigJson + pos,
                sizeof(bigJson) - pos,
                "%s[4,%d,2,\"s32\",1,\"k_%02d\"]",
                (r > 0) ? "," : "",
                30000 + r * 2,
                r));
        }
        pos += static_cast<size_t>(snprintf(bigJson + pos, sizeof(bigJson) - pos, "]}"));
    }
    pos += static_cast<size_t>(snprintf(bigJson + pos, sizeof(bigJson) - pos, "]}"));
    TEST_ASSERT_TRUE(pos <= LanConfig::MAX_PAYLOAD_BYTES);

    LanConfig::GatewayConfig fullCfg;
    auto fullRes = LanConfig::parseSetLanDevices(
        bigJson, pos, kLocalIp, kSubnetMask24, &fullCfg);
    TEST_ASSERT_TRUE_MESSAGE(fullRes.ok, fullRes.detail);
    TEST_ASSERT_EQUAL_UINT8(4u, fullCfg.activeCount());
    TEST_ASSERT_EQUAL_UINT8(16u, fullCfg.devices[3].modbus.reg_count);
    TEST_ASSERT_TRUE(LanConfig::validateDeviceConfig(&fullCfg.devices[3]));

    const uint16_t zeroFails[LanConfig::MAX_DEVICES] = {0u};
    len = LanConfig::serializeConfigSnapshot(
        fullCfg, zeroFails, "P1000001", 123800u, 90000u, "get", buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    TEST_ASSERT_TRUE(len <= LanConfig::MAX_PAYLOAD_BYTES);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_EQUAL_UINT32(4u, doc["count"].as<uint32_t>());
}

// ============================================================================
// 6. Phase 2A: Local HTTP/1.0 GET Codec, 6144 B Filtered JSON, Discovery & CRUD
// ============================================================================

void test_http_request_builder_and_security_validators(void) {
    // Valid HTTP paths
    TEST_ASSERT_TRUE(LanSecurity::isValidHttpPath("/readings"));
    TEST_ASSERT_TRUE(LanSecurity::isValidHttpPath("/api/1/vitals"));
    TEST_ASSERT_TRUE(LanSecurity::isValidHttpPath("/solar_api/v1/GetPowerFlowRealtimeData.fcgi"));

    // Malicious / invalid HTTP paths
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath(nullptr));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath(""));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("api/1/vitals"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/../etc/passwd"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api//vitals"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/1/vitals?token=abc"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/1/vitals#frag"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/%2e%2e"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/user@host"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/bad space"));
    TEST_ASSERT_FALSE(LanSecurity::isValidHttpPath("/api/bad\r\nHost:evil"));

    // JSON dot paths
    TEST_ASSERT_TRUE(LanSecurity::isValidJsonPath("contactor_closed"));
    TEST_ASSERT_TRUE(LanSecurity::isValidJsonPath("Body.Data.Site.P_PV"));
    TEST_ASSERT_TRUE(LanSecurity::isValidJsonPath("a.b.c.d.e.f"));
    TEST_ASSERT_FALSE(LanSecurity::isValidJsonPath(""));
    TEST_ASSERT_FALSE(LanSecurity::isValidJsonPath(".lead"));
    TEST_ASSERT_FALSE(LanSecurity::isValidJsonPath("trail."));
    TEST_ASSERT_FALSE(LanSecurity::isValidJsonPath("a..b"));
    TEST_ASSERT_FALSE(LanSecurity::isValidJsonPath("items[0].w"));
    TEST_ASSERT_FALSE(LanSecurity::isValidJsonPath("a.b.c.d.e.f.g"));

    // Metadata sanitizers
    TEST_ASSERT_TRUE(LanSecurity::isValidPartNumber("1529455-02-D"));
    TEST_ASSERT_FALSE(LanSecurity::isValidPartNumber("bad part"));
    TEST_ASSERT_TRUE(LanSecurity::isValidFwVersion("24.36.0+g529f6d73377a"));
    TEST_ASSERT_TRUE(LanSecurity::isValidFwVersion("v5.1.0-rc1-201"));
    TEST_ASSERT_FALSE(LanSecurity::isValidFwVersion("bad\nfw"));
    TEST_ASSERT_TRUE(LanSecurity::isValidModelName("1P_Intraheat"));
    TEST_ASSERT_FALSE(LanSecurity::isValidModelName("bad$model"));

    // Request builder: port 80 omits :80, custom port includes :port, strictly GET HTTP/1.0
    char req[256];
    size_t n = LanHttpCodec::buildGetRequest("/api/1/vitals", "10.13.20.30", 80u, req, sizeof(req));
    TEST_ASSERT_TRUE(n > 0u);
    TEST_ASSERT_EQUAL_STRING(
        "GET /api/1/vitals HTTP/1.0\r\n"
        "Host: 10.13.20.30\r\n"
        "Accept: application/json\r\n"
        "Connection: close\r\n\r\n",
        req);

    n = LanHttpCodec::buildGetRequest("/readings", "10.13.20.109", 8080u, req, sizeof(req));
    TEST_ASSERT_TRUE(n > 0u);
    TEST_ASSERT_NOT_NULL(strstr(req, "Host: 10.13.20.109:8080\r\n"));

    // Reject disallowed port or invalid path
    TEST_ASSERT_EQUAL_UINT32(0u, LanHttpCodec::buildGetRequest("/readings", "10.13.20.109", 443u, req, sizeof(req)));
    TEST_ASSERT_EQUAL_UINT32(0u, LanHttpCodec::buildGetRequest("/../etc", "10.13.20.109", 80u, req, sizeof(req)));
}

void test_http_response_header_parser(void) {
    // 200 OK HTTP/1.1 with Content-Length: 4091 (live SolisEco size!)
    const char* okSolis =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 4091\r\n"
        "Connection: close\r\n\r\n";
    auto h = LanHttpCodec::parseResponseHeaders(okSolis, strlen(okSolis));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Ok), static_cast<uint8_t>(h.status));
    TEST_ASSERT_EQUAL_UINT16(200u, h.httpCode);
    TEST_ASSERT_TRUE(h.hasContentLength);
    TEST_ASSERT_EQUAL_UINT32(4091u, h.contentLength);

    // Exact boundary 6144 B accepted; 6145 B rejected as TooLarge
    const char* okMax = "HTTP/1.0 200 OK\r\ncontent-length: 6144\r\n\r\n";
    h = LanHttpCodec::parseResponseHeaders(okMax, strlen(okMax));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Ok), static_cast<uint8_t>(h.status));

    const char* tooBig = "HTTP/1.1 200 OK\r\nContent-Length: 6145\r\n\r\n";
    h = LanHttpCodec::parseResponseHeaders(tooBig, strlen(tooBig));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::TooLarge), static_cast<uint8_t>(h.status));

    // 3xx redirects strictly rejected (SSRF protection)
    const char* redirs[4] = {
        "HTTP/1.1 301 Moved Permanently\r\nLocation: http://169.254.169.254/\r\n\r\n",
        "HTTP/1.1 302 Found\r\nLocation: https://evil.test/\r\n\r\n",
        "HTTP/1.1 307 Temporary Redirect\r\n\r\n",
        "HTTP/1.1 308 Permanent Redirect\r\n\r\n",
    };
    for (int i = 0; i < 4; ++i) {
        h = LanHttpCodec::parseResponseHeaders(redirs[i], strlen(redirs[i]));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Redirect), static_cast<uint8_t>(h.status));
    }

    // 404 / 500 -> HttpError
    const char* notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
    h = LanHttpCodec::parseResponseHeaders(notFound, strlen(notFound));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::HttpError), static_cast<uint8_t>(h.status));

    // Transfer-Encoding: chunked accepted (Tesla WC3 sends chunked even on HTTP/1.0!)
    const char* chunked =
        "HTTP/1.1 200 OK\r\n"
        "Connection: keep-alive\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Type: application/json\r\n\r\n";
    h = LanHttpCodec::parseResponseHeaders(chunked, strlen(chunked));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Ok), static_cast<uint8_t>(h.status));
    TEST_ASSERT_TRUE(h.isChunked);
    TEST_ASSERT_FALSE(h.hasContentLength);

    // Reject smuggling combo: Transfer-Encoding: chunked + Content-Length
    const char* smuggle =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 10\r\n\r\n";
    h = LanHttpCodec::parseResponseHeaders(smuggle, strlen(smuggle));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::HttpError), static_cast<uint8_t>(h.status));

    // Chunk-size hex parser boundary tests
    size_t csz = 999u;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Ok),
                            static_cast<uint8_t>(LanHttpCodec::parseChunkSizeLine("0", 1u, &csz)));
    TEST_ASSERT_EQUAL_UINT32(0u, csz);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Ok),
                            static_cast<uint8_t>(LanHttpCodec::parseChunkSizeLine("12a", 3u, &csz)));
    TEST_ASSERT_EQUAL_UINT32(0x12Au, csz);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::Ok),
                            static_cast<uint8_t>(LanHttpCodec::parseChunkSizeLine("1800;ext=1", 10u, &csz)));
    TEST_ASSERT_EQUAL_UINT32(6144u, csz);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::TooLarge),
                            static_cast<uint8_t>(LanHttpCodec::parseChunkSizeLine("1801", 4u, &csz)));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::HttpError),
                            static_cast<uint8_t>(LanHttpCodec::parseChunkSizeLine("xyz", 3u, &csz)));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanHttpCodec::Status::HttpError),
                            static_cast<uint8_t>(LanHttpCodec::parseChunkSizeLine("", 0u, &csz)));
}

void test_http_filtered_extraction_tesla_soliseco_fronius(void) {
    // 1. Tesla Wall Connector Gen 3: 2 endpoints (/api/1/vitals + /api/1/lifetime)
    const char* twcCfgJson =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{"
        "\"sub_id\":\"twc3_PGT12345678901\","
        "\"proto\":\"http_json\","
        "\"adapter\":\"tesla_wc3_http\","
        "\"ip\":\"192.168.1.30\","
        "\"port\":80,"
        "\"interval_s\":15,"
        "\"serial\":\"PGT12345678901\","
        "\"endpoints\":[\"/api/1/vitals\",\"/api/1/lifetime\"],"
        "\"fields\":["
        "[0,\"contactor_closed\",\"bool\",1,\"contactor_closed\"],"
        "[0,\"vehicle_connected\",\"bool\",1,\"vehicle_connected\"],"
        "[0,\"grid_v\",\"num\",1,\"grid_v\"],"
        "[0,\"vehicle_current_a\",\"num\",1,\"vehicle_current_a\"],"
        "[0,\"evse_state\",\"num\",1,\"evse_state\"],"
        "[1,\"energy_wh\",\"num\",1,\"total_wh\"]"
        "]}}";
    LanConfig::DeviceConfig twcDev;
    auto res = LanConfig::parseUpsertLanDevice(
        twcCfgJson, strlen(twcCfgJson), kLocalIp, kSubnetMask24, &twcDev);
    TEST_ASSERT_TRUE_MESSAGE(res.ok, res.detail);

    const char* vitals =
        "{\"contactor_closed\":true,\"vehicle_connected\":true,\"session_s\":1234,"
        "\"grid_v\":234.5,\"grid_hz\":50.01,\"vehicle_current_a\":16.0,"
        "\"currentA_a\":16.1,\"evse_state\":11,\"handle_temp_c\":28.4}";
    const char* lifetime =
        "{\"contactor_cycles\":42,\"charge_starts\":40,\"energy_wh\":1254300,"
        "\"uptime_s\":999999}";

    LanHttpCodec::ExtractedValue vals[LanConfig::MAX_HTTP_FIELDS];
    bool hasVal[LanConfig::MAX_HTTP_FIELDS] = {false};
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanHttpCodec::Status::Ok),
        static_cast<uint8_t>(LanHttpCodec::extractEndpointFields(
            vitals, strlen(vitals), 0u, twcDev.http.fields, twcDev.http.field_count, vals, hasVal)));
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanHttpCodec::Status::Ok),
        static_cast<uint8_t>(LanHttpCodec::extractEndpointFields(
            lifetime, strlen(lifetime), 1u, twcDev.http.fields, twcDev.http.field_count, vals, hasVal)));

    char outBuf[LanConfig::MAX_TELEMETRY_BYTES + 1u];
    size_t len = LanConfig::serializeTelemetryHttpOnline(
        twcDev, 5000u, vals, hasVal, outBuf, sizeof(outBuf));
    TEST_ASSERT_TRUE(len > 0u && len <= LanConfig::MAX_TELEMETRY_BYTES);

    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, outBuf));
    TEST_ASSERT_TRUE(doc["online"].as<bool>());
    TEST_ASSERT_TRUE(doc["contactor_closed"].as<bool>());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 234.5f, doc["grid_v"].as<float>());
    TEST_ASSERT_EQUAL_INT32(11, doc["evse_state"].as<int32_t>());
    TEST_ASSERT_EQUAL_UINT64(1254300ULL, doc["total_wh"].as<uint64_t>());

    // 2. SolisEco Boiler: realistic > 4091 B GET /readings payload filtered cleanly
    char solBody[4500];
    size_t p = static_cast<size_t>(snprintf(
        solBody,
        sizeof(solBody),
        "{\"soliseco_model\":\"1P_Intraheat\",\"serial_number\":\"6CC84019B7A8\","
        "\"version\":\"v5.1.0-rc1-201\",\"powerTotal\":1450,\"power_percentage\":72,"
        "\"current_temperature\":54.25,\"boiler_saturated\":0,\"state\":\"HEATING\","
        "\"boost\":\"DISABLED\""));
    for (int i = 0; i < 200 && p < 4100u; ++i) {
        p += static_cast<size_t>(snprintf(
            solBody + p, sizeof(solBody) - p, ",\"unused_metric_%03d\":12345.6789", i));
    }
    p += static_cast<size_t>(snprintf(solBody + p, sizeof(solBody) - p, "}"));
    TEST_ASSERT_TRUE(p >= 4091u && p <= LanHttpCodec::MAX_HTTP_BODY_BYTES);

    const char* solCfgJson =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{"
        "\"sub_id\":\"soliseco_6CC84019B7A8\",\"proto\":\"http_json\","
        "\"adapter\":\"soliseco_boiler_http\",\"ip\":\"192.168.1.109\",\"port\":80,"
        "\"endpoints\":[\"/readings\"],"
        "\"fields\":["
        "[0,\"powerTotal\",\"num\",1,\"power_w\"],"
        "[0,\"current_temperature\",\"num\",1,\"temp_c\"],"
        "[0,\"boiler_saturated\",\"num\",1,\"saturated\"],"
        "[0,\"state\",\"str\",1,\"state\"],"
        "[0,\"boost\",\"str\",1,\"boost\"]"
        "]}}";
    LanConfig::DeviceConfig solDev;
    res = LanConfig::parseUpsertLanDevice(
        solCfgJson, strlen(solCfgJson), kLocalIp, kSubnetMask24, &solDev);
    TEST_ASSERT_TRUE_MESSAGE(res.ok, res.detail);

    memset(hasVal, 0, sizeof(hasVal));
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanHttpCodec::Status::Ok),
        static_cast<uint8_t>(LanHttpCodec::extractEndpointFields(
            solBody, p, 0u, solDev.http.fields, solDev.http.field_count, vals, hasVal)));
    len = LanConfig::serializeTelemetryHttpOnline(
        solDev, 5001u, vals, hasVal, outBuf, sizeof(outBuf));
    TEST_ASSERT_TRUE(len > 0u);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, outBuf));
    TEST_ASSERT_EQUAL_INT32(1450, doc["power_w"].as<int32_t>());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 54.25f, doc["temp_c"].as<float>());
    TEST_ASSERT_EQUAL_STRING("HEATING", doc["state"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("DISABLED", doc["boost"].as<const char*>());

    // 3. Fronius nested dot-path with nighttime null ("P_PV": null -> omitted cleanly)
    const char* frCfgJson =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{"
        "\"sub_id\":\"fronius_0001\",\"proto\":\"http_json\","
        "\"adapter\":\"fronius_solar_api\",\"ip\":\"192.168.1.40\",\"port\":80,"
        "\"endpoints\":[\"/solar_api/v1/GetPowerFlowRealtimeData.fcgi\"],"
        "\"fields\":["
        "[0,\"Body.Data.Site.P_PV\",\"num\",1,\"ac_power_w\"],"
        "[0,\"Body.Data.Site.E_Day\",\"num\",0.001,\"daily_yield_kwh\"]"
        "]}}";
    LanConfig::DeviceConfig frDev;
    res = LanConfig::parseUpsertLanDevice(
        frCfgJson, strlen(frCfgJson), kLocalIp, kSubnetMask24, &frDev);
    TEST_ASSERT_TRUE_MESSAGE(res.ok, res.detail);

    const char* frNight = "{\"Body\":{\"Data\":{\"Site\":{\"P_PV\":null,\"E_Day\":12450}}}}";
    memset(hasVal, 0, sizeof(hasVal));
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanHttpCodec::Status::Ok),
        static_cast<uint8_t>(LanHttpCodec::extractEndpointFields(
            frNight, strlen(frNight), 0u, frDev.http.fields, frDev.http.field_count, vals, hasVal)));
    TEST_ASSERT_FALSE(hasVal[0]);
    TEST_ASSERT_TRUE(hasVal[1]);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 12.45f, static_cast<float>(vals[1].fVal));

    // Reject non-object JSON & excessive nesting (> 6)
    const char* arrJson = "[1,2,3]";
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanHttpCodec::Status::JsonError),
        static_cast<uint8_t>(LanHttpCodec::extractEndpointFields(
            arrJson, strlen(arrJson), 0u, frDev.http.fields, frDev.http.field_count, vals, hasVal)));
    const char* deepJson = "{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":{\"f\":{\"g\":1}}}}}}}";
    TEST_ASSERT_EQUAL_UINT8(
        static_cast<uint8_t>(LanHttpCodec::Status::JsonError),
        static_cast<uint8_t>(LanHttpCodec::extractEndpointFields(
            deepJson, strlen(deepJson), 0u, frDev.http.fields, frDev.http.field_count, vals, hasVal)));
}

void test_http_discovery_parsers_tesla_soliseco_fronius_and_noise(void) {
    // Tesla WC3 /api/1/version
    const char* twcVer =
        "{\"firmware_version\":\"24.36.0+g529f6d73377a\","
        "\"part_number\":\"1529455-02-D\",\"serial_number\":\"PGT12345678901\"}";
    LanHttpCodec::TeslaVersionInfo twc;
    TEST_ASSERT_TRUE(LanHttpCodec::parseTeslaVersionJson(twcVer, strlen(twcVer), &twc));
    TEST_ASSERT_EQUAL_STRING("1529455-02-D", twc.part_number);
    TEST_ASSERT_EQUAL_STRING("PGT12345678901", twc.serial);
    TEST_ASSERT_EQUAL_STRING("24.36.0+g529f6d73377a", twc.fw_version);

    // SolisEco /readings (4091+ B)
    char solBody[4500];
    size_t p = static_cast<size_t>(snprintf(
        solBody,
        sizeof(solBody),
        "{\"soliseco_model\":\"1P_Intraheat\",\"serial_number\":\"6CC84019B7A8\","
        "\"version\":\"v5.1.0-rc1-201\""));
    for (int i = 0; i < 400 && p < 4100u; ++i) {
        p += static_cast<size_t>(snprintf(solBody + p, sizeof(solBody) - p, ",\"pad_%03d\":%d", i, i));
    }
    p += static_cast<size_t>(snprintf(solBody + p, sizeof(solBody) - p, "}"));
    LanHttpCodec::SolisEcoReadingsInfo sol;
    TEST_ASSERT_TRUE(LanHttpCodec::parseSolisEcoReadingsJson(solBody, p, &sol));
    TEST_ASSERT_EQUAL_STRING("1P_Intraheat", sol.model_name);
    TEST_ASSERT_EQUAL_STRING("6CC84019B7A8", sol.serial);
    TEST_ASSERT_EQUAL_STRING("v5.1.0-rc1-201", sol.fw_version);

    // Fronius /solar_api/GetAPIVersion.cgi
    const char* frVer =
        "{\"APIVersion\":1,\"BaseURL\":\"/solar_api/v1/\",\"CompatibilityRange\":\"1.5-18\"}";
    LanHttpCodec::FroniusVersionInfo fr;
    TEST_ASSERT_TRUE(LanHttpCodec::parseFroniusVersionJson(frVer, strlen(frVer), &fr));
    TEST_ASSERT_EQUAL_UINT32(1u, fr.api_version);
    TEST_ASSERT_EQUAL_STRING("1.5-18", fr.fw_version);

    // Noise suppression: router HTML & unrelated JSON rejected by all 3
    LanHttpCodec::TeslaVersionInfo twcTmp;
    LanHttpCodec::SolisEcoReadingsInfo solTmp;
    LanHttpCodec::FroniusVersionInfo frTmp;
    const char* html = "<html><body>Router Admin</body></html>";
    const char* noise = "{\"status\":\"ok\",\"version\":\"1.0\"}";
    TEST_ASSERT_FALSE(LanHttpCodec::parseTeslaVersionJson(html, strlen(html), &twcTmp));
    TEST_ASSERT_FALSE(LanHttpCodec::parseSolisEcoReadingsJson(html, strlen(html), &solTmp));
    TEST_ASSERT_FALSE(LanHttpCodec::parseFroniusVersionJson(html, strlen(html), &frTmp));
    TEST_ASSERT_FALSE(LanHttpCodec::parseTeslaVersionJson(noise, strlen(noise), &twcTmp));
    TEST_ASSERT_FALSE(LanHttpCodec::parseSolisEcoReadingsJson(noise, strlen(noise), &solTmp));
    TEST_ASSERT_FALSE(LanHttpCodec::parseFroniusVersionJson(noise, strlen(noise), &frTmp));

    // Serialize discovered HTTP devices
    LanConfig::DiscoveredDevice found[3];
    memset(found, 0, sizeof(found));
    found[0].ip = 0x0A0D141Eu;  // 10.13.20.30
    found[0].port = 80u;
    found[0].http = true;
    snprintf(found[0].proto, sizeof(found[0].proto), "tesla_wc3");
    snprintf(found[0].serial, sizeof(found[0].serial), "%s", twc.serial);
    snprintf(found[0].part_number, sizeof(found[0].part_number), "%s", twc.part_number);
    snprintf(found[0].fw_version, sizeof(found[0].fw_version), "%s", twc.fw_version);

    found[1].ip = 0x0A0D146Du;  // 10.13.20.109
    found[1].port = 80u;
    found[1].http = true;
    snprintf(found[1].proto, sizeof(found[1].proto), "soliseco");
    snprintf(found[1].model_name, sizeof(found[1].model_name), "%s", sol.model_name);
    snprintf(found[1].serial, sizeof(found[1].serial), "%s", sol.serial);
    snprintf(found[1].fw_version, sizeof(found[1].fw_version), "%s", sol.fw_version);

    found[2].ip = 0x0A0D1428u;  // 10.13.20.40
    found[2].port = 80u;
    found[2].http = true;
    found[2].has_api_version = true;
    found[2].api_version = fr.api_version;
    snprintf(found[2].proto, sizeof(found[2].proto), "fronius");
    snprintf(found[2].fw_version, sizeof(found[2].fw_version), "%s", fr.fw_version);

    char outBuf[LanConfig::MAX_PAYLOAD_BYTES + 1u];
    size_t len = LanConfig::serializeDiscovered(
        "P1850D1C", 1000u, "http_1", "ok", true, 24000u,
        "10.13.20.0/24", false, found, 3u, 0u, outBuf, sizeof(outBuf));
    TEST_ASSERT_TRUE(len > 0u);
    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, outBuf));
    TEST_ASSERT_EQUAL_UINT32(3u, doc["devices"].size());
    TEST_ASSERT_EQUAL_STRING("tesla_wc3", doc["devices"][0]["proto"].as<const char*>());
    TEST_ASSERT_TRUE(doc["devices"][0]["http"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("1529455-02-D", doc["devices"][0]["part_number"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("soliseco", doc["devices"][1]["proto"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("1P_Intraheat", doc["devices"][1]["model_name"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("6CC84019B7A8", doc["devices"][1]["serial"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("fronius", doc["devices"][2]["proto"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT32(1u, doc["devices"][2]["api_version"].as<uint32_t>());
}

void test_upsert_delete_8_slots_packed_nvs_and_legacy_v1_migration(void) {
    // 1. Test 8 mixed Modbus + HTTP devices fit comfortably in <= 6000 B total packed NVS
    LanConfig::GatewayConfig cfg;
    LanConfig::initEmpty(&cfg);
    size_t totalNvsBytes = 0u;
    uint8_t blob[LanConfig::MAX_SLOT_BLOB_BYTES];

    for (uint8_t s = 0u; s < LanConfig::MAX_DEVICES; ++s) {
        char cmdBuf[768];
        if (s % 2u == 0u) {
            snprintf(cmdBuf,
                     sizeof(cmdBuf),
                     "{\"cmd\":\"upsert_lan_device\",\"device\":{"
                     "\"sub_id\":\"twc3_dev_%02u\",\"proto\":\"http_json\","
                     "\"adapter\":\"tesla_wc3_http\",\"ip\":\"192.168.1.%u\",\"port\":80,"
                     "\"endpoints\":[\"/api/1/vitals\",\"/api/1/lifetime\"],"
                     "\"fields\":["
                     "[0,\"contactor_closed\",\"bool\",1,\"contactor_closed\"],"
                     "[0,\"grid_v\",\"num\",1,\"grid_v\"],"
                     "[1,\"energy_wh\",\"num\",1,\"total_wh\"]"
                     "]}}",
                     s,
                     30u + s);
        } else {
            snprintf(cmdBuf,
                     sizeof(cmdBuf),
                     "{\"cmd\":\"upsert_lan_device\",\"device\":{"
                     "\"sub_id\":\"sma_dev_%02u\",\"proto\":\"modbus_tcp\","
                     "\"adapter\":\"sma_modbus_tcp\",\"ip\":\"192.168.1.%u\",\"port\":502,"
                     "\"unit_id\":3,\"regs\":[[4,30775,2,\"s32\",1,\"ac_power_w\"]]"
                     "}}",
                     s,
                     30u + s);
        }
        LanConfig::DeviceConfig dev;
        auto res = LanConfig::parseUpsertLanDevice(
            cmdBuf, strlen(cmdBuf), kLocalIp, kSubnetMask24, &dev);
        TEST_ASSERT_TRUE_MESSAGE(res.ok, res.detail);

        size_t blen = LanConfig::encodeSlotBlob(dev, blob, sizeof(blob));
        TEST_ASSERT_TRUE(blen > 20u && blen < 1150u);
        totalNvsBytes += blen;

        LanConfig::DeviceConfig roundtrip;
        TEST_ASSERT_TRUE(LanConfig::decodeSlotBlob(blob, blen, &roundtrip));
        TEST_ASSERT_EQUAL_STRING(dev.sub_id, roundtrip.sub_id);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(dev.proto), static_cast<uint8_t>(roundtrip.proto));

        cfg.active[s] = true;
        cfg.devices[s] = roundtrip;
    }
    TEST_ASSERT_EQUAL_UINT8(8u, cfg.activeCount());
    TEST_ASSERT_TRUE(totalNvsBytes <= 6000u);
    TEST_ASSERT_EQUAL_INT(-1, cfg.findFirstFreeSlot());
    TEST_ASSERT_EQUAL_INT(2, cfg.findSlotBySubId("twc3_dev_02"));

    // 2. delete_lan_device parsing
    char delSub[33] = {0};
    const char* delOk = "{\"cmd\":\"delete_lan_device\",\"sub_id\":\"twc3_dev_02\"}";
    auto dres = LanConfig::parseDeleteLanDevice(delOk, strlen(delOk), delSub, sizeof(delSub));
    TEST_ASSERT_TRUE(dres.ok);
    TEST_ASSERT_EQUAL_STRING("twc3_dev_02", delSub);

    const char* delBad = "{\"cmd\":\"delete_lan_device\",\"sub_id\":\"x\"}";
    dres = LanConfig::parseDeleteLanDevice(delBad, strlen(delBad), delSub, sizeof(delSub));
    TEST_ASSERT_FALSE(dres.ok);
    TEST_ASSERT_EQUAL_STRING("invalid_sub_id", dres.errorCode);

    // 3. HTTP config validation errors
    LanConfig::DeviceConfig badDev;
    const char* badProto =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{\"sub_id\":\"dev_0001\","
        "\"proto\":\"ftp\",\"ip\":\"192.168.1.30\"}}";
    TEST_ASSERT_EQUAL_STRING(
        "invalid_proto",
        LanConfig::parseUpsertLanDevice(badProto, strlen(badProto), kLocalIp, kSubnetMask24, &badDev).errorCode);

    const char* badEp =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{\"sub_id\":\"dev_0001\","
        "\"proto\":\"http_json\",\"ip\":\"192.168.1.30\",\"endpoints\":[\"/bad?q=1\"],"
        "\"fields\":[[0,\"a\",\"num\",1,\"a\"]]}}";
    TEST_ASSERT_EQUAL_STRING(
        "invalid_endpoint",
        LanConfig::parseUpsertLanDevice(badEp, strlen(badEp), kLocalIp, kSubnetMask24, &badDev).errorCode);

    const char* badEpIdx =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{\"sub_id\":\"dev_0001\","
        "\"proto\":\"http_json\",\"ip\":\"192.168.1.30\",\"endpoints\":[\"/readings\"],"
        "\"fields\":[[1,\"a\",\"num\",1,\"a\"]]}}";
    TEST_ASSERT_EQUAL_STRING(
        "invalid_endpoint_idx",
        LanConfig::parseUpsertLanDevice(badEpIdx, strlen(badEpIdx), kLocalIp, kSubnetMask24, &badDev).errorCode);

    const char* badBoolScale =
        "{\"cmd\":\"upsert_lan_device\",\"device\":{\"sub_id\":\"dev_0001\","
        "\"proto\":\"http_json\",\"ip\":\"192.168.1.30\",\"endpoints\":[\"/readings\"],"
        "\"fields\":[[0,\"flag\",\"bool\",2,\"flag\"]]}}";
    TEST_ASSERT_EQUAL_STRING(
        "invalid_scale",
        LanConfig::parseUpsertLanDevice(badBoolScale, strlen(badBoolScale), kLocalIp, kSubnetMask24, &badDev).errorCode);

    // 4. Legacy v1.1.0-rc1 "lan_cfg" automatic migration
    LanConfig::LegacyGatewayConfigV1 leg;
    memset(&leg, 0, sizeof(leg));
    leg.magic = LanConfig::LEGACY_CONFIG_MAGIC;
    leg.version = LanConfig::LEGACY_CONFIG_VERSION;
    leg.device_count = 1u;
    leg.devices[0].ip = 0xC0A8012Au;
    leg.devices[0].port = 502u;
    leg.devices[0].interval_s = 15u;
    leg.devices[0].unit_id = 3u;
    leg.devices[0].reg_count = 1u;
    snprintf(leg.devices[0].sub_id, sizeof(leg.devices[0].sub_id), "sma_3001234567");
    snprintf(leg.devices[0].adapter, sizeof(leg.devices[0].adapter), "sma_modbus_tcp");
    snprintf(leg.devices[0].serial, sizeof(leg.devices[0].serial), "3001234567");
    leg.devices[0].regs[0].fc = 4u;
    leg.devices[0].regs[0].addr = 30775u;
    leg.devices[0].regs[0].count = 2u;
    leg.devices[0].regs[0].type = static_cast<uint8_t>(LanModbusCodec::RegType::S32);
    leg.devices[0].regs[0].scale = 1.0f;
    snprintf(leg.devices[0].regs[0].key, sizeof(leg.devices[0].regs[0].key), "ac_power_w");
    leg.crc32 = LanConfig::computeCrc32(
        reinterpret_cast<const uint8_t*>(&leg),
        offsetof(LanConfig::LegacyGatewayConfigV1, crc32));

    LanConfig::GatewayConfig migrated;
    TEST_ASSERT_TRUE(LanConfig::migrateLegacyV1Blob(
        reinterpret_cast<const uint8_t*>(&leg), sizeof(leg), &migrated));
    TEST_ASSERT_EQUAL_UINT8(1u, migrated.activeCount());
    TEST_ASSERT_TRUE(migrated.active[0]);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(LanConfig::Proto::ModbusTcp),
                            static_cast<uint8_t>(migrated.devices[0].proto));
    TEST_ASSERT_EQUAL_STRING("sma_3001234567", migrated.devices[0].sub_id);

    // Corrupt legacy CRC rejected cleanly
    leg.crc32 ^= 1u;
    TEST_ASSERT_FALSE(LanConfig::migrateLegacyV1Blob(
        reinterpret_cast<const uint8_t*>(&leg), sizeof(leg), &migrated));
}

// ============================================================================
// 7. Non-Blocking TCP Connect SO_ERROR Classification & Tier 3b HTTP Fallback
// ============================================================================

namespace {

struct FakeSocketOps {
    int fdToReturn = 7;
    bool setNonBlockOk = true;
    int connectRet = -1;
    int connectErrno = EINPROGRESS;
    int selectRet = 1;
    uint16_t simulatedElapsedMs = 0u;
    int getsockoptRet = 0;
    int soError = 0;
    bool configureOk = true;

    mutable uint16_t lastSelectTimeoutMs = 0u;
    mutable int selectCalls = 0;
    mutable int getsockoptCalls = 0;
    mutable int configureCalls = 0;
    mutable int closeCalls = 0;
    mutable int lastClosedFd = -1;

    int createSocket() const {
        return fdToReturn;
    }

    bool setNonBlocking(int /*fd*/, bool /*nonBlocking*/) const {
        return setNonBlockOk;
    }

    int connectIpv4(int /*fd*/,
                    uint32_t /*targetIpHostOrder*/,
                    uint16_t /*port*/,
                    int* outErrno) const {
        *outErrno = (connectRet < 0) ? connectErrno : 0;
        return connectRet;
    }

    int selectWritable(int /*fd*/, uint16_t timeoutMs) const {
        ++selectCalls;
        lastSelectTimeoutMs = timeoutMs;
        return selectRet;
    }

    int getSocketError(int /*fd*/, int* outSoErr) const {
        ++getsockoptCalls;
        if (getsockoptRet >= 0) {
            *outSoErr = soError;
        }
        return getsockoptRet;
    }

    bool configureConnectedSocket(int /*fd*/, uint16_t /*timeoutMs*/) const {
        ++configureCalls;
        return configureOk;
    }

    void closeSocket(int fd) const {
        ++closeCalls;
        lastClosedFd = fd;
    }
};

}  // namespace

void test_nonblocking_connect_slow_econnrefused_triggers_http_probe(void) {
    // 1. Slow ECONNREFUSED after 105 ms (SolisEco ESP32 Wi-Fi DTIM wake-up):
    //    elapsed (105 ms) > connectTimeoutMs / 2 for BOTH 150 ms and 200 ms.
    const uint16_t timeouts[2] = {150u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS};
    for (size_t i = 0u; i < 2u; ++i) {
        FakeSocketOps ops;
        ops.connectRet = -1;
        ops.connectErrno = EINPROGRESS;
        ops.selectRet = 1;
        ops.simulatedElapsedMs = 105u;
        ops.getsockoptRet = 0;
        ops.soError = ECONNREFUSED;

        TEST_ASSERT_TRUE(ops.simulatedElapsedMs > (timeouts[i] / 2u));

        int outFd = 99;
        const LanDiscovery::TcpConnectOutcome outcome =
            LanDiscovery::connectNonBlockingSocket(
                ops, 0x0A0D146Du, 502u, timeouts[i], &outFd);
        const char* err = LanDiscovery::connectOutcomeToError(outcome);

        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Refused),
            static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_STRING("tcp_refused", err);
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(1, ops.selectCalls);
        TEST_ASSERT_EQUAL_UINT16(timeouts[i], ops.lastSelectTimeoutMs);
        TEST_ASSERT_EQUAL_INT(1, ops.getsockoptCalls);
        TEST_ASSERT_EQUAL_INT(0, ops.configureCalls);
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
        TEST_ASSERT_EQUAL_INT(7, ops.lastClosedFd);

        // Must trigger Tier 3b HTTP probe in scope="all" (unless already mDNS)
        TEST_ASSERT_TRUE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, false, false, nullptr, err));
        TEST_ASSERT_FALSE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::Modbus, false, false, nullptr, err));
        TEST_ASSERT_FALSE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, true, false, nullptr, err));
    }

    // 2. Immediate ECONNREFUSED from connect() (without EINPROGRESS)
    {
        FakeSocketOps ops;
        ops.connectRet = -1;
        ops.connectErrno = ECONNREFUSED;
        int outFd = 99;
        const auto outcome = LanDiscovery::connectNonBlockingSocket(
            ops, 0x0A0D141Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd);
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Refused),
            static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_STRING("tcp_refused", LanDiscovery::connectOutcomeToError(outcome));
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(0, ops.selectCalls);
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
    }

    // 3. Connected socket (async EINPROGRESS + select>0 + SO_ERROR==0) keeps fd open
    {
        FakeSocketOps ops;
        ops.connectRet = -1;
        ops.connectErrno = EINPROGRESS;
        ops.selectRet = 1;
        ops.getsockoptRet = 0;
        ops.soError = 0;
        int outFd = -1;
        const auto outcome = LanDiscovery::connectNonBlockingSocket(
            ops, 0x0A0D1424u, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd);
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Connected),
            static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_STRING("", LanDiscovery::connectOutcomeToError(outcome));
        TEST_ASSERT_EQUAL_INT(7, outFd);
        TEST_ASSERT_EQUAL_INT(1, ops.configureCalls);
        TEST_ASSERT_EQUAL_INT(0, ops.closeCalls);
    }

    // 4. Connected socket (immediate connectRet==0) and open-Modbus HTTP policy
    {
        FakeSocketOps ops;
        ops.connectRet = 0;
        int outFd = -1;
        const auto outcome = LanDiscovery::connectNonBlockingSocket(
            ops, 0x0A0D1424u, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd);
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Connected),
            static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_INT(7, outFd);
        TEST_ASSERT_EQUAL_INT(0, ops.selectCalls);
        TEST_ASSERT_EQUAL_INT(1, ops.configureCalls);
        TEST_ASSERT_EQUAL_INT(0, ops.closeCalls);

        // Open non-SMA Modbus (e.g. Fronius SunSpec) probes HTTP; SMA skips HTTP
        TEST_ASSERT_TRUE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, false, true, "sunspec", ""));
        TEST_ASSERT_FALSE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, false, true, "sma", ""));
    }
}

void test_nonblocking_connect_timeout_and_unreachable_skip_http_probe(void) {
    // 1. select() == 0 (timeout) -> tcp_timeout, socket closed, skips HTTP probe
    {
        FakeSocketOps ops;
        ops.connectRet = -1;
        ops.connectErrno = EINPROGRESS;
        ops.selectRet = 0;
        int outFd = 99;
        const auto outcome = LanDiscovery::connectNonBlockingSocket(
            ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd);
        const char* err = LanDiscovery::connectOutcomeToError(outcome);
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_STRING("tcp_timeout", err);
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(0, ops.getsockoptCalls);
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
        TEST_ASSERT_FALSE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, false, false, nullptr, err));
    }

    // 2. Async SO_ERROR == ETIMEDOUT / EHOSTUNREACH / ENETUNREACH -> tcp_timeout, skips HTTP
    const int asyncTimeouts[3] = {ETIMEDOUT, EHOSTUNREACH, ENETUNREACH};
    for (size_t i = 0u; i < 3u; ++i) {
        FakeSocketOps ops;
        ops.connectRet = -1;
        ops.connectErrno = EINPROGRESS;
        ops.selectRet = 1;
        ops.getsockoptRet = 0;
        ops.soError = asyncTimeouts[i];
        int outFd = 99;
        const auto outcome = LanDiscovery::connectNonBlockingSocket(
            ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd);
        const char* err = LanDiscovery::connectOutcomeToError(outcome);
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_STRING("tcp_timeout", err);
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
        TEST_ASSERT_FALSE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, false, false, nullptr, err));
    }

    // 3. Immediate EHOSTUNREACH / ENETUNREACH from connect() -> tcp_timeout, skips HTTP
    const int immErrs[2] = {EHOSTUNREACH, ENETUNREACH};
    for (size_t i = 0u; i < 2u; ++i) {
        FakeSocketOps ops;
        ops.connectRet = -1;
        ops.connectErrno = immErrs[i];
        int outFd = 99;
        const auto outcome = LanDiscovery::connectNonBlockingSocket(
            ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd);
        const char* err = LanDiscovery::connectOutcomeToError(outcome);
        TEST_ASSERT_EQUAL_STRING("tcp_timeout", err);
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(0, ops.selectCalls);
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
        TEST_ASSERT_FALSE(LanDiscovery::shouldProbeHttpAfterModbus(
            LanDiscovery::ScanScope::All, false, false, nullptr, err));
    }

    // 4. Socket / select / getsockopt / configure failures never leak fd
    {
        FakeSocketOps ops;
        ops.fdToReturn = -1;
        int outFd = 99;
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(LanDiscovery::connectNonBlockingSocket(
                ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd)));
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(0, ops.closeCalls);
    }
    {
        FakeSocketOps ops;
        ops.setNonBlockOk = false;
        int outFd = 99;
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(LanDiscovery::connectNonBlockingSocket(
                ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd)));
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
    }
    {
        FakeSocketOps ops;
        ops.selectRet = -1;
        int outFd = 99;
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(LanDiscovery::connectNonBlockingSocket(
                ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd)));
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
    }
    {
        FakeSocketOps ops;
        ops.getsockoptRet = -1;
        int outFd = 99;
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(LanDiscovery::connectNonBlockingSocket(
                ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd)));
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
    }
    {
        FakeSocketOps ops;
        ops.soError = 0;
        ops.configureOk = false;
        int outFd = 99;
        TEST_ASSERT_EQUAL_UINT8(
            static_cast<uint8_t>(LanDiscovery::TcpConnectOutcome::Timeout),
            static_cast<uint8_t>(LanDiscovery::connectNonBlockingSocket(
                ops, 0x0A0D146Eu, 502u, LanDiscovery::TIER2_CONNECT_TIMEOUT_MS, &outFd)));
        TEST_ASSERT_EQUAL_INT(-1, outFd);
        TEST_ASSERT_EQUAL_INT(1, ops.closeCalls);
    }

    // 5. Deep scan timeout budget: enough headroom for ~104 ms Wi-Fi DTIM wake-up
    //    AND full /24 worst-case (Tier 1 1.5s + Tier 3a 0.9s + 253 * (timeout + 2ms)) < 60s
    TEST_ASSERT_TRUE(LanDiscovery::TIER2_CONNECT_TIMEOUT_MS >= 200u);
    TEST_ASSERT_TRUE(LanDiscovery::TIER3_DEEP_CONNECT_TIMEOUT_MS >= 200u);
    const uint32_t worstCase24Ms =
        1500u + 900u + 253u * (static_cast<uint32_t>(LanDiscovery::TIER2_CONNECT_TIMEOUT_MS) + 2u);
    TEST_ASSERT_TRUE(worstCase24Ms < LanDiscovery::DEEP_SCAN_MAX_DURATION_MS);
}

// ============================================================================
// OTA image header
// ============================================================================

void test_ota_image_rejects_other_chips(void) {
    uint8_t header[OtaImage::HEADER_BYTES] = {0xE9u};
    TEST_ASSERT_TRUE(OtaImage::matchesChip(header, sizeof(header), 0u));   // ESP32
    TEST_ASSERT_FALSE(OtaImage::matchesChip(header, sizeof(header), 9u));  // S3
    header[12] = 9u;
    TEST_ASSERT_TRUE(OtaImage::matchesChip(header, sizeof(header), 9u));
    TEST_ASSERT_FALSE(OtaImage::matchesChip(header, sizeof(header), 0u));
    TEST_ASSERT_FALSE(OtaImage::matchesChip(header, sizeof(header) - 1u, 9u));
    header[0] = 0x3Cu;  // e.g. an HTML error page
    TEST_ASSERT_FALSE(OtaImage::matchesChip(header, sizeof(header), 9u));
}
