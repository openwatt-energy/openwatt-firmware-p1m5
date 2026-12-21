#pragma once

#include <cstddef>
#include <cstdint>

namespace MarstekCT003 {

constexpr uint16_t Port = 12345;
constexpr size_t Capacity = 9;
constexpr size_t MaxPacket = 256;
constexpr uint32_t BatteryTimeoutMs = 60000;
constexpr uint32_t ReplyIntervalMs = 500;
constexpr uint8_t Version = 122;

struct Grid {
  int32_t phaseW[3]{};
  int32_t totalW = 0;
  uint32_t energy[4]{}; // 0.1 Wh, off-peak/peak import then off-peak/peak export
  uint8_t phaseMask = 0;
  bool valid = false;
};

struct Battery {
  char mac[13]{};
  char wireMac[13]{};
  char type[11]{};
  char phase = '0';
  int16_t watts = 0;
  bool participates = true;
  uint32_t ip = 0;
  uint16_t port = 0;
  uint32_t lastSeen = 0;
  bool pending = false;
};

struct Bucket {
  int32_t chargeW = 0;
  int32_t dischargeW = 0;
  uint8_t count = 0;
};

// Buckets are ordered as inspection, A, B, C, and combined (D).
struct Totals {
  Bucket buckets[5]{};
};

class Protocol {
public:
  void setMac(const char* mac);
  void expire(uint32_t now);
  void clearBatteries();
  bool receive(const char* data, size_t size, uint32_t ip, uint16_t port, uint32_t now);
  Totals totals() const;
  const Battery* batteries() const { return batteries_; }
  size_t reply(uint32_t now, const Grid& grid, int8_t rssi, char (&output)[MaxPacket],
               uint32_t& ip, uint16_t& port);

private:
  Battery batteries_[Capacity]{};
  char mac_[13]{};
  size_t nextSlot_ = 0;
  uint32_t lastReply_ = 0;
  uint8_t sequence_ = 0;
  bool hasReplied_ = false;
};

} // namespace MarstekCT003
