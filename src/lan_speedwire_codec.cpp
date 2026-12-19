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

}  // namespace LanSpeedwireCodec
