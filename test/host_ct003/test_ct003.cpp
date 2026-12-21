#include "marstek_ct003/protocol.h"
#include "marstek_ct003_meter.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using namespace MarstekCT003;

static std::string frame(const std::string& fields) {
  const auto baseSize = fields.size() + 5;
  const auto size = baseSize + (baseSize + 2 < 100 ? 2 : 3);
  std::string message = "\x01\x02" + std::to_string(size) + fields + "\x03";
  unsigned check = 0;
  for (unsigned char c : message) check ^= c;
  char hex[3];
  std::snprintf(hex, sizeof(hex), "%02x", check);
  return message + hex;
}

static bool receive(Protocol& protocol, uint32_t now, const std::string& mac,
                    const std::string& phasePower, uint32_t ip = 1, uint16_t port = 22222) {
  const auto message = frame("|HMG-50|" + mac + "|HME-3|000000000000|" + phasePower);
  return protocol.receive(message.data(), message.size(), ip, port, now);
}

static std::vector<std::string> decode(const char* packet, size_t size) {
  assert(size && packet[0] == 1 && packet[1] == 2 && packet[size - 3] == 3);
  const std::string message(packet, size);
  const auto first = message.find('|');
  assert(std::stoul(message.substr(2, first - 2)) == size);
  unsigned check = 0;
  for (size_t i = 0; i < size - 2; ++i) check ^= static_cast<unsigned char>(packet[i]);
  assert(check == std::stoul(message.substr(size - 2), nullptr, 16));
  std::vector<std::string> fields;
  size_t cursor = first + 1;
  while (cursor < size - 3) {
    size_t end = message.find('|', cursor);
    if (end == std::string::npos) end = size - 3;
    fields.emplace_back(message.substr(cursor, end - cursor));
    cursor = end + 1;
  }
  assert(fields.size() == 28);
  return fields;
}

static void checkCoordination() {
  Protocol ct;
  ct.setMac("021234abcd01");
  assert(receive(ct, 0, "abcd00000001", "A|-400"));
  assert(receive(ct, 1, "abcd00000002", "A|230", 2));
  assert(receive(ct, 2, "abcd00000003", "C|400", 3));
  assert(receive(ct, 3, "abcd00000004", "D|-310", 4));
  assert(receive(ct, 4, "abcd00000005", "|-70", 5));
  assert(receive(ct, 5, "abcd00000006", "B|999|0", 6));
  assert(receive(ct, 6, "abcd00000007", "A|0", 7));
  assert(receive(ct, 7, "ABCD00000001", "A|-450", 8, 34567));
  const auto& a = ct.totals().buckets[1];
  assert(a.count == 3 && a.chargeW == -450 && a.dischargeW == 230);

  Grid grid;
  char output[MaxPacket];
  uint32_t ip;
  uint16_t port;
  assert(!ct.reply(10, grid, -59, output, ip, port));
  grid.valid = true;
  grid.phaseMask = 7;
  grid.phaseW[0] = 42000;
  grid.phaseW[1] = -250;
  grid.phaseW[2] = 50;
  grid.totalW = 41800;
  grid.energy[0] = 12345678;
  grid.energy[3] = 480;
  auto fields = decode(output, ct.reply(10, grid, -59, output, ip, port));
  assert(ip == 8 && port == 34567);
  assert(fields[0] == "HME-3" && fields[1] == "021234abcd01");
  assert(fields[2] == "HMG-50" && fields[3] == "ABCD00000001");
  assert(fields[4] == "42000" && fields[5] == "-250" && fields[6] == "50" && fields[7] == "41800");
  assert(fields[8] == "3" && fields[9] == "0" && fields[10] == "1" && fields[11] == "1");
  assert(fields[12] == "-59" && fields[13] == "0");
  assert(fields[14] == "-70" && fields[15] == "-450" && fields[18] == "-310");
  assert(fields[20] == "230" && fields[21] == "0" && fields[22] == "400" && fields[23] == "0");
  assert(fields[24] == "12345678" && fields[27] == "480");
  assert(!ct.reply(509, grid, -59, output, ip, port));
  for (uint32_t i = 1; i < 7; ++i) {
    fields = decode(output, ct.reply(10 + i * 500, grid, -59, output, ip, port));
    assert(ip == i + 1 && fields[13] == std::to_string(i));
  }
  assert(!ct.reply(4010, grid, -59, output, ip, port));
  assert(receive(ct, 5000, "abcd00000001", "D|900", 9));
  ct.expire(60007);
  assert(ct.totals().buckets[1].count == 0 && ct.totals().buckets[4].count == 1);
  assert(receive(ct, 65000, "abcd00000001", "A|-300", 10));
  fields = decode(output, ct.reply(65000, grid, -59, output, ip, port));
  assert(ip == 10 && fields[8] == "1" && fields[11] == "0");
}

static void checkValidationAndLimits() {
  Protocol ct;
  ct.setMac("021234abcd01");
  const auto valid = frame("|VNSE3-0|abcd00000001|HME-3|021234ABCD01|A|-32768|255");
  auto damaged = valid;
  damaged.back() = '!';
  assert(!ct.receive(damaged.data(), damaged.size(), 1, 2, 0));
  assert(!ct.receive(valid.data(), valid.size() - 1, 1, 2, 0));
  // Change the declared length and recompute the checksum.
  damaged = valid;
  damaged[2] = damaged[2] == '9' ? '8' : '9';
  unsigned check = 0;
  for (size_t i = 0; i < damaged.size() - 2; ++i) check ^= static_cast<unsigned char>(damaged[i]);
  char hex[3];
  std::snprintf(hex, sizeof(hex), "%02x", check);
  damaged.replace(damaged.size() - 2, 2, hex);
  assert(!ct.receive(damaged.data(), damaged.size(), 1, 2, 0));
  for (const char* body : {"|HMG-50|abcd00000001|HME-4|000000000000|A|23",
                           "|HMG-50|abcd00000001|HME-3|000000000001|A|23",
                           "|HMG-50|abcd00000001|HME-3|000000000000|A|32768",
                           "|HMG-50|abcd00000001|HME-3|000000000000|A|23|256"}) {
    const auto invalid = frame(body);
    assert(!ct.receive(invalid.data(), invalid.size(), 1, 2, 0));
  }
  assert(ct.receive(valid.data(), valid.size(), 1, 2, UINT32_MAX - 100));
  for (size_t i = 2; i <= Capacity; ++i) {
    assert(receive(ct, UINT32_MAX - 100, "abcd0000000" + std::to_string(i), "A|-32768"));
  }
  assert(!receive(ct, 20, "abcd00000010", "D|100"));
  assert(ct.totals().buckets[1].chargeW == -32768 * int(Capacity));
  Grid grid;
  grid.valid = true;
  char output[MaxPacket];
  uint32_t ip;
  uint16_t port;
  assert(!ct.reply(20, grid, 0, output, ip, port)); // no valid phase A reading
  grid.phaseMask = 1;
  const auto fields = decode(output, ct.reply(20, grid, 0, output, ip, port));
  assert(fields[15] == "-32768");
  ct.expire(59900);
  assert(ct.totals().buckets[1].count == 0);
  assert(receive(ct, 59900, "abcd00000010", "D|100"));
  for (uint32_t i = 1; i <= 257; ++i) {
    const uint32_t now = 59900 + i * 500;
    assert(receive(ct, now, "abcd00000010", "D|100"));
    const auto reply = decode(output, ct.reply(now, grid, 0, output, ip, port));
    assert(reply[13] == std::to_string(i % 256));
  }
}

static void checkMeterData() {
  P1Data data;
  data.valid = true;
  data.powerConsumed = 0.250f;
  data.powerProduced = -1;
  data.powerImportL1 = data.powerImportL2 = data.powerImportL3 = -1;
  data.powerExportL1 = data.powerExportL2 = data.powerExportL3 = -1;
  assert(!makeCT003Grid(data, data).valid);

  data.powerProduced = 0.435f;
  data.voltageL1 = 230;
  data.consumptionT1 = 1.234f;
  auto grid = makeCT003Grid(data, data);
  assert(grid.valid && grid.totalW == -185 && grid.phaseMask == 1 && grid.phaseW[0] == -185);
  assert(grid.energy[0] == 12340);
  data.consumptionT1 = 12555.733;
  assert(makeCT003Grid(data, data).energy[0] == 125557330);
  data.powerConsumed = 0.580f;
  assert(makeCT003Grid(data, data).totalW == 145);
  data.powerConsumed = 0.250f;

  data.voltageL2 = 229;
  data.powerImportL1 = 0.250f;
  data.powerImportL2 = 0.0f;
  data.powerExportL2 = 0.435f;
  grid = makeCT003Grid(data, data);
  assert(grid.valid && grid.phaseMask == 2 && grid.phaseW[0] == 0 && grid.phaseW[1] == -435);
  data.powerImportL1 = 0.250f;
  data.powerExportL1 = 0.000f;
  grid = makeCT003Grid(data, data);
  assert(grid.valid && grid.totalW == -185 && grid.phaseMask == 3);
  assert(grid.phaseW[0] == 250 && grid.phaseW[1] == -435);
}

int main() {
  checkCoordination();
  checkValidationAndLimits();
  checkMeterData();
  std::puts("CT003 coordination, framing, expiry, limits and meter adaptation passed");
}
