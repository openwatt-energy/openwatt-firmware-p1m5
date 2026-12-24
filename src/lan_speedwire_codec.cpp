#include "lan_speedwire_codec.h"

namespace LanSpeedwireCodec {

const uint8_t DISCOVERY_PACKET[DISCOVERY_PACKET_LEN] = {
    0x53u, 0x4Du, 0x41u, 0x00u,
    0x00u, 0x04u, 0x02u, 0xA0u,
    0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0x00u, 0x00u, 0x00u, 0x20u,
    0x00u, 0x00u, 0x00u, 0x00u
};

bool isSpeedwireReply(const uint8_t* data, size_t len) {
    if (!data || len < 4u) {
        return false;
    }
    return data[0] == 0x53u &&
           data[1] == 0x4Du &&
           data[2] == 0x41u &&
           data[3] == 0x00u;
}

bool isSunSpecMagic(uint16_t reg0, uint16_t reg1) {
    return reg0 == SUNSPEC_MAGIC_0 && reg1 == SUNSPEC_MAGIC_1;
}

void decodeSunSpecString(const uint16_t* regs, size_t regCount, char* out, size_t outCap) {
    if (!out || outCap == 0u) {
        return;
    }
    size_t len = 0u;
    for (size_t i = 0u; regs && i < regCount * 2u && len + 1u < outCap; ++i) {
        const uint16_t reg = regs[i / 2u];
        const uint8_t ch = static_cast<uint8_t>((i % 2u == 0u) ? (reg >> 8) : (reg & 0xFFu));
        if (ch == 0u) {
            break;
        }
        if (ch < 0x20u || ch > 0x7Eu || (len == 0u && ch == 0x20u)) {
            continue;
        }
        out[len++] = static_cast<char>(ch);
    }
    while (len > 0u && out[len - 1u] == ' ') {
        --len;
    }
    out[len] = '\0';
}

}  // namespace LanSpeedwireCodec
