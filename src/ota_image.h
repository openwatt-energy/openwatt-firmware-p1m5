#ifndef OTA_IMAGE_H
#define OTA_IMAGE_H

#include <stddef.h>
#include <stdint.h>

namespace OtaImage {

// Bytes needed to read the chip ID from an ESP application image header.
constexpr size_t HEADER_BYTES = 14;

// True when the image header is an application for the given chip ID (0 = ESP32,
// 9 = ESP32-S3). Stops one board from downloading another board's firmware.
inline bool matchesChip(const uint8_t* data, size_t size, uint16_t chipId) {
    if (data == nullptr || size < HEADER_BYTES || data[0] != 0xE9) return false;
    return static_cast<uint16_t>(data[12] | (data[13] << 8)) == chipId;
}

}  // namespace OtaImage

#endif
