#ifndef LAN_SPEEDWIRE_CODEC_H
#define LAN_SPEEDWIRE_CODEC_H

#include <stddef.h>
#include <stdint.h>

namespace LanSpeedwireCodec {

// SMA Speedwire multicast discovery endpoint: 239.12.255.254:9522
static constexpr uint8_t MULTICAST_IP_0 = 239u;
static constexpr uint8_t MULTICAST_IP_1 = 12u;
static constexpr uint8_t MULTICAST_IP_2 = 255u;
static constexpr uint8_t MULTICAST_IP_3 = 254u;
static constexpr uint16_t MULTICAST_PORT = 9522u;
static constexpr uint16_t LOCAL_UDP_PORT = 19522u;

static constexpr size_t DISCOVERY_PACKET_LEN = 20u;

// SMA Modbus TCP identification registers (Unit ID 3)
static constexpr uint8_t SMA_UNIT_ID = 3u;
static constexpr uint16_t SMA_REG_MODEL_ID = 30053u;
static constexpr uint16_t SMA_REG_SERIAL = 30057u;

// SunSpec identification registers (Unit ID 126, reg 40000..40001 == "SunS")
static constexpr uint8_t SUNSPEC_UNIT_ID = 126u;
// SolarEdge and most non-SMA inverters expose the SunSpec map on Unit ID 1.
static constexpr uint8_t SUNSPEC_UNIT_ID_ALT = 1u;
// SolarEdge's default Modbus TCP port (SetApp "Modbus TCP" setting).
static constexpr uint16_t SUNSPEC_ALT_PORT = 1502u;
static constexpr uint16_t SUNSPEC_REG_MAGIC = 40000u;
// SunSpec Common Model (ID 1): manufacturer + model, then version + serial
static constexpr uint16_t SUNSPEC_COMMON_MODEL_ID = 1u;
static constexpr uint16_t SUNSPEC_REG_COMMON_ID = 40002u;
static constexpr uint16_t SUNSPEC_REG_MANUFACTURER = 40004u;
static constexpr uint16_t SUNSPEC_REG_VERSION = 40044u;
static constexpr uint16_t SUNSPEC_NAME_REGS = 16u;     // Mn, Md, SN
static constexpr uint16_t SUNSPEC_VERSION_REGS = 8u;   // Vr
static constexpr uint16_t SUNSPEC_MAGIC_0 = 0x5375u;  // "Su"
static constexpr uint16_t SUNSPEC_MAGIC_1 = 0x6E53u;  // "nS"

// Exact 20-byte SMA Speedwire multicast discovery payload
extern const uint8_t DISCOVERY_PACKET[DISCOVERY_PACKET_LEN];

// Returns true iff UDP payload has >= 4 bytes starting with "SMA\0" (53 4D 41 00).
bool isSpeedwireReply(const uint8_t* data, size_t len);

// Returns true iff the two 16-bit registers at SunSpec 40000..40001 equal "SunS".
bool isSunSpecMagic(uint16_t reg0, uint16_t reg1);

// Decodes a big-endian, NUL/space-padded SunSpec string (two chars per register).
// Stops at the first NUL, drops non-printable bytes, trims trailing spaces, and
// truncates to outCap - 1. Always NUL-terminates when outCap > 0.
void decodeSunSpecString(const uint16_t* regs, size_t regCount, char* out, size_t outCap);

}  // namespace LanSpeedwireCodec

#endif
