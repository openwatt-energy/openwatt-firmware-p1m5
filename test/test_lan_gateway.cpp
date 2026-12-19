#include <ArduinoJson.h>
#include <math.h>
#include <string.h>
#include <unity.h>

#include "lan_config.h"
#include "lan_modbus_codec.h"
#include "lan_security.h"
#include "lan_speedwire_codec.h"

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
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(502u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(1024u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(1502u));
    TEST_ASSERT_TRUE(LanSecurity::isAllowedPort(65535u));

    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(0u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(22u));
    TEST_ASSERT_FALSE(LanSecurity::isAllowedPort(80u));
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
    TEST_ASSERT_EQUAL_UINT8(1u, cfg.device_count);
    TEST_ASSERT_EQUAL_STRING("sma_3001234567", cfg.devices[0].sub_id);
    TEST_ASSERT_EQUAL_STRING("sma_modbus_tcp", cfg.devices[0].adapter);
    TEST_ASSERT_EQUAL_HEX32(0xC0A8012Au, cfg.devices[0].ip);
    TEST_ASSERT_EQUAL_UINT16(502u, cfg.devices[0].port);
    TEST_ASSERT_EQUAL_UINT8(3u, cfg.devices[0].unit_id);
    TEST_ASSERT_EQUAL_UINT16(15u, cfg.devices[0].interval_s);
    TEST_ASSERT_EQUAL_STRING("3001234567", cfg.devices[0].serial);
    TEST_ASSERT_EQUAL_UINT8(3u, cfg.devices[0].reg_count);
    TEST_ASSERT_EQUAL_UINT16(30775u, cfg.devices[0].regs[0].addr);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.01f, cfg.devices[0].regs[2].scale);

    // NVS binary blob validation round-trip
    TEST_ASSERT_TRUE(LanConfig::validateBlob(&cfg));

    // Bit-flip corruption must be caught by CRC32
    LanConfig::GatewayConfig corrupt = cfg;
    corrupt.devices[0].port ^= 1u;
    TEST_ASSERT_FALSE(LanConfig::validateBlob(&corrupt));

    // Bad magic or version rejected
    corrupt = cfg;
    corrupt.magic = 0xDEADBEEFu;
    TEST_ASSERT_FALSE(LanConfig::validateBlob(&corrupt));
    corrupt = cfg;
    corrupt.version = 2u;
    TEST_ASSERT_FALSE(LanConfig::validateBlob(&corrupt));

    // Empty devices array clears config cleanly
    const char* emptyJson = "{\"cmd\":\"set_lan_devices\",\"devices\":[]}";
    res = LanConfig::parseSetLanDevices(
        emptyJson, strlen(emptyJson), kLocalIp, kSubnetMask24, &cfg);
    TEST_ASSERT_TRUE(res.ok);
    TEST_ASSERT_EQUAL_UINT8(0u, cfg.device_count);
    TEST_ASSERT_TRUE(LanConfig::validateBlob(&cfg));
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

    // invalid_port (80)
    const char* badPort =
        "{\"cmd\":\"set_lan_devices\",\"devices\":[{\"sub_id\":\"dev_0001\","
        "\"ip\":\"192.168.1.42\",\"port\":80,\"unit_id\":3,"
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

    // too_many_devices (5)
    const char* fiveDevs =
        "{\"cmd\":\"set_lan_devices\",\"devices\":["
        "{\"sub_id\":\"dev_0001\",\"ip\":\"192.168.1.41\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0002\",\"ip\":\"192.168.1.42\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0003\",\"ip\":\"192.168.1.43\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0004\",\"ip\":\"192.168.1.44\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]},"
        "{\"sub_id\":\"dev_0005\",\"ip\":\"192.168.1.45\",\"unit_id\":3,\"regs\":[[4,1,1,\"u16\",1,\"a\"]]}]}";
    res = LanConfig::parseSetLanDevices(
        fiveDevs, strlen(fiveDevs), kLocalIp, kSubnetMask24, &cfg);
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
    TEST_ASSERT_EQUAL_UINT8(4u, fullCfg.device_count);
    TEST_ASSERT_EQUAL_UINT8(16u, fullCfg.devices[3].reg_count);
    TEST_ASSERT_TRUE(LanConfig::validateBlob(&fullCfg));

    const uint16_t zeroFails[LanConfig::MAX_DEVICES] = {0u, 0u, 0u, 0u};
    len = LanConfig::serializeConfigSnapshot(
        fullCfg, zeroFails, "P1000001", 123800u, 90000u, "get", buf, sizeof(buf));
    TEST_ASSERT_TRUE(len > 0u);
    TEST_ASSERT_TRUE(len <= LanConfig::MAX_PAYLOAD_BYTES);
    doc.clear();
    TEST_ASSERT_FALSE(deserializeJson(doc, buf));
    TEST_ASSERT_EQUAL_UINT32(4u, doc["count"].as<uint32_t>());
}
