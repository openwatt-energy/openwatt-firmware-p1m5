#include "protocol.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace MarstekCT003 {
namespace {

int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool normalizeMac(const char* input, char (&mac)[13]) {
  if (std::strlen(input) != 12) return false;
  for (size_t i = 0; i < 12; ++i) {
    const int value = hexDigit(input[i]);
    if (value < 0) return false;
    mac[i] = "0123456789abcdef"[value];
  }
  mac[12] = '\0';
  return true;
}

bool decimal(const char* input, int minimum, int maximum, int& result) {
  const bool negative = *input == '-';
  const char* digit = input + (negative ? 1 : 0);
  if (!*digit) return false;
  int magnitude = 0;
  for (; *digit; ++digit) {
    if (*digit < '0' || *digit > '9') return false;
    magnitude = magnitude * 10 + (*digit - '0');
    if (magnitude > (negative ? -minimum : maximum)) return false;
  }
  result = negative ? -magnitude : magnitude;
  return result >= minimum && result <= maximum;
}

uint8_t checksum(const char* data, size_t size) {
  uint8_t value = 0;
  for (size_t i = 0; i < size; ++i) value ^= static_cast<uint8_t>(data[i]);
  return value;
}

size_t bucketFor(char phase) {
  return phase >= 'A' && phase <= 'D' ? phase - 'A' + 1 : 0;
}

int wirePower(int32_t value) {
  return std::max<int32_t>(-32768, std::min<int32_t>(32767, value));
}

} // namespace

void Protocol::setMac(const char* mac) {
  if (!normalizeMac(mac, mac_)) mac_[0] = '\0';
}

void Protocol::expire(uint32_t now) {
  for (auto& battery : batteries_) {
    if (battery.mac[0] && now - battery.lastSeen >= BatteryTimeoutMs) battery = Battery{};
  }
}

void Protocol::clearBatteries() {
  for (auto& battery : batteries_) battery = Battery{};
  hasReplied_ = false;
}

bool Protocol::receive(const char* data, size_t size, uint32_t ip, uint16_t port, uint32_t now) {
  if (!mac_[0] || size < 8 || size >= MaxPacket || data[0] != '\x01' || data[1] != '\x02' ||
      data[size - 3] != '\x03') return false;

  const int high = data[size - 2] == ' ' ? 0 : hexDigit(data[size - 2]);
  const int low = hexDigit(data[size - 1]);
  if (high < 0 || low < 0 || ((high << 4) | low) != checksum(data, size - 2)) return false;

  char body[MaxPacket];
  const size_t bodySize = size - 5;
  std::memcpy(body, data + 2, bodySize);
  body[bodySize] = '\0';
  char* fields[8] = {body}; // length and 6 or 7 payload fields
  size_t count = 1;
  for (size_t i = 0; i < bodySize; ++i) {
    if (body[i] < '!' || body[i] > '~') return false;
    if (body[i] != '|') continue;
    if (count == 8) return false;
    body[i] = '\0';
    fields[count++] = body + i + 1;
  }

  int declaredSize, watts, participate = 1;
  char target[13];
  Battery report;
  if (count < 7 || !decimal(fields[0], 0, MaxPacket, declaredSize) ||
      static_cast<size_t>(declaredSize) != size ||
      !*fields[1] || std::strlen(fields[1]) >= sizeof(report.type) ||
      !normalizeMac(fields[2], report.mac) || std::strcmp(fields[3], "HME-3") ||
      !normalizeMac(fields[4], target) ||
      (std::strcmp(target, mac_) && std::strcmp(target, "000000000000")) ||
      std::strlen(fields[5]) > 1 || !decimal(fields[6], -32768, 32767, watts) ||
      (count == 8 && !decimal(fields[7], 0, 255, participate))) return false;

  // The type is also included in the app's CSV-like linked-device response.
  for (const char* c = fields[1]; *c; ++c) {
    if (*c == ',' || *c == ';' || *c == '=') return false;
  }
  std::strcpy(report.type, fields[1]);
  std::strcpy(report.wireMac, fields[2]);
  report.phase = bucketFor(*fields[5]) ? *fields[5] : '0';
  report.watts = static_cast<int16_t>(watts);
  report.participates = participate != 0;
  report.ip = ip;
  report.port = port;
  report.lastSeen = now;
  report.pending = true;

  expire(now);
  Battery* slot = nullptr;
  for (auto& battery : batteries_) {
    if (std::strcmp(battery.mac, report.mac) == 0) {
      slot = &battery;
      break;
    }
    if (!battery.mac[0] && !slot) slot = &battery;
  }
  if (!slot) return false;
  *slot = report;
  return true;
}

Totals Protocol::totals() const {
  Totals result;
  for (const auto& battery : batteries_) {
    if (!battery.mac[0] || !battery.participates) continue;
    const size_t index = bucketFor(battery.phase);
    auto& bucket = result.buckets[index];
    if (index) ++bucket.count;
    bucket.chargeW += std::min<int>(0, battery.watts);
    bucket.dischargeW += std::max<int>(0, battery.watts);
  }
  return result;
}

size_t Protocol::reply(uint32_t now, const Grid& grid, int8_t rssi, char (&output)[MaxPacket],
                       uint32_t& ip, uint16_t& port) {
  expire(now);
  if (!grid.valid || (hasReplied_ && now - lastReply_ < ReplyIntervalMs)) return 0;

  for (size_t i = 0; i < Capacity; ++i) {
    const size_t slot = (nextSlot_ + i) % Capacity;
    auto& battery = batteries_[slot];
    if (!battery.pending) continue;
    const size_t phase = bucketFor(battery.phase);
    if (phase >= 1 && phase <= 3 && !(grid.phaseMask & (1u << (phase - 1)))) continue;

    const auto aggregate = totals();
    const auto& b = aggregate.buckets;
    char body[MaxPacket];
    const int bodySize = std::snprintf(body, sizeof(body),
        "|HME-3|%s|%s|%s|%ld|%ld|%ld|%ld|%u|%u|%u|%u|%d|%u"
        "|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%lu|%lu|%lu|%lu",
        mac_, battery.type, battery.wireMac,
        static_cast<long>(grid.phaseW[0]), static_cast<long>(grid.phaseW[1]),
        static_cast<long>(grid.phaseW[2]), static_cast<long>(grid.totalW),
        unsigned(b[1].count), unsigned(b[2].count), unsigned(b[3].count), unsigned(b[4].count),
        int(rssi), unsigned(sequence_),
        wirePower(b[0].chargeW), wirePower(b[1].chargeW), wirePower(b[2].chargeW),
        wirePower(b[3].chargeW), wirePower(b[4].chargeW), wirePower(b[0].dischargeW),
        wirePower(b[1].dischargeW), wirePower(b[2].dischargeW), wirePower(b[3].dischargeW),
        wirePower(b[4].dischargeW), static_cast<unsigned long>(grid.energy[0]),
        static_cast<unsigned long>(grid.energy[1]), static_cast<unsigned long>(grid.energy[2]),
        static_cast<unsigned long>(grid.energy[3]));
    if (bodySize < 0 || static_cast<size_t>(bodySize) >= sizeof(body)) return 0;
    const int baseSize = bodySize + 5;
    const int packetSize = baseSize + (baseSize + 2 < 100 ? 2 : 3);
    if (static_cast<size_t>(packetSize) >= MaxPacket) return 0;
    const int prefixSize = std::snprintf(output, MaxPacket, "\x01\x02%d%s\x03", packetSize, body);
    std::snprintf(output + prefixSize, MaxPacket - prefixSize, "%02X",
                  unsigned(checksum(output, prefixSize)));

    ip = battery.ip;
    port = battery.port;
    battery.pending = false;
    nextSlot_ = (slot + 1) % Capacity;
    lastReply_ = now;
    hasReplied_ = true;
    ++sequence_;
    return packetSize;
  }
  return 0;
}

} // namespace MarstekCT003
