#if ENABLE_MARSTEK_CT003

#include "service.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <WiFiUdp.h>
#include <esp_mac.h>
#include <cstdio>
#include <cstring>

namespace MarstekCT003 {
namespace {

WiFiUDP udp;
Protocol protocol;
char meterMac[13]{};
uint32_t listenIp = 0;
portMUX_TYPE stateLock = portMUX_INITIALIZER_UNLOCKED;
Grid grid;
uint32_t gridReceivedAt = 0;
Network bleNetwork;
Grid bleGrid;
Battery bleBatteries[Capacity]{};

// NimBLE callbacks run on a different task. Only trivially copyable state is
// shared with that task, and notifications are sent after releasing the lock.
class Phone final : public NimBLECharacteristicCallbacks, public NimBLEServerCallbacks {
public:
  void onWrite(NimBLECharacteristic* source) override {
    const auto value = source->getValue();
    for (size_t i = 0; i < value.size(); ++i) {
      const auto byte = static_cast<uint8_t>(value.data()[i]);
      if (used_ == 0 && byte != 0x73) continue;
      request_[used_++] = byte;
      if ((used_ == 2 && (byte < 5 || byte > sizeof(request_))) ||
          (used_ == 3 && byte != 0x23)) {
        used_ = 0;
        continue;
      }
      if (used_ != request_[1] || used_ < 5) continue;
      used_ = 0;
      uint8_t checksum = 0;
      for (size_t j = 0; j < request_[1]; ++j) checksum ^= request_[j];
      if (checksum == 0) answer(request_[3]);
      std::memset(request_, 0, sizeof(request_));
    }
  }

  void onDisconnect(NimBLEServer*) override {
    used_ = 0;
    std::memset(request_, 0, sizeof(request_));
    requestedSsid_[0] = '\0';
    NimBLEDevice::startAdvertising();
  }

  NimBLECharacteristic* notify = nullptr;

private:
  uint8_t request_[128]{};
  size_t used_ = 0;
  char requestedSsid_[33]{};

  void send(uint8_t command, const uint8_t* payload, size_t size) {
    uint8_t frame[255] = {0x73, static_cast<uint8_t>(size + 5), 0x23, command};
    if (size > sizeof(frame) - 5) return;
    std::memcpy(frame + 4, payload, size);
    for (size_t i = 0; i < size + 4; ++i) frame[size + 4] ^= frame[i];
    notify->setValue(frame, size + 5);
    notify->notify();
  }

  void put32(uint8_t* output, int32_t value) {
    for (size_t i = 0; i < 4; ++i) output[i] = static_cast<uint32_t>(value) >> (8 * i);
  }

  void answer(uint8_t command) {
    Network network;
    Grid snapshot;
    taskENTER_CRITICAL(&stateLock);
    network = bleNetwork;
    snapshot = bleGrid;
    taskEXIT_CRITICAL(&stateLock);

    switch (command) {
      case 0x03: {
        uint8_t status[37] = {Version};
        put32(status + 1, snapshot.totalW);
        status[13] = network.ip != 0;
        status[15] = static_cast<uint8_t>(network.rssi);
        status[19] = 1; // one grid meter
        for (size_t i = 0; i < 3; ++i) put32(status + 24 + i * 4, snapshot.phaseW[i]);
        send(command, status, sizeof(status));
        break;
      }
      case 0x04: {
        char identity[90];
        const int length = std::snprintf(identity, sizeof(identity),
            "type=HME-3,id=%s,mac=%s,dev_ver=%u,fc_ver=202409090159",
            meterMac, meterMac, unsigned(Version));
        send(command, reinterpret_cast<const uint8_t*>(identity), length);
        break;
      }
      case 0x05: {
        // Keep Soliseco's network setup authoritative. On Ethernet the app
        // can still complete its Wi-Fi step using the name it just provided.
        if (network.ip && !network.ssid[0]) {
          size_t length = request_[1] - 5;
          for (size_t i = 0; i + 5 <= length; ++i) {
            if (std::memcmp(request_ + 4 + i, "<.,.>", 5) != 0) continue;
            length = i;
            break;
          }
          if (length <= 32) {
            std::memcpy(requestedSsid_, request_ + 4, length);
            requestedSsid_[length] = '\0';
          }
        }
        const uint8_t accepted = network.ip != 0;
        send(command, &accepted, 1);
        break;
      }
      case 0x08: {
        const char* ssid = network.ssid[0] ? network.ssid : requestedSsid_;
        send(command, reinterpret_cast<const uint8_t*>(ssid), std::strlen(ssid));
        break;
      }
      case 0x12: {
        Battery batteries[Capacity];
        taskENTER_CRITICAL(&stateLock);
        std::memcpy(batteries, bleBatteries, sizeof(batteries));
        taskEXIT_CRITICAL(&stateLock);
        char list[251];
        size_t used = 0;
        for (const auto& battery : batteries) {
          if (!battery.mac[0]) continue;
          const String ip = IPAddress(battery.ip).toString();
          const int length = std::snprintf(list + used, sizeof(list) - used,
              "type=%s,sid=%s,ip=%s,phpos=%c;", battery.type, battery.mac, ip.c_str(), battery.phase);
          if (length < 0 || static_cast<size_t>(length) >= sizeof(list) - used) break;
          used += length;
        }
        send(command, reinterpret_cast<const uint8_t*>(list), used);
        break;
      }
    }
  }
};

Phone phone;

} // namespace

void begin() {
  if (meterMac[0]) return;
  uint8_t mac[6];
  if (esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) return;
  std::snprintf(meterMac, sizeof(meterMac), "%02x%02x%02x%02x%02x%02x",
                unsigned(mac[0]), unsigned(mac[1]), unsigned(mac[2]),
                unsigned(mac[3]), unsigned(mac[4]), unsigned(mac[5]));
  protocol.setMac(meterMac);

  const String name = String("MST-SMR_") + (meterMac + 8);
  NimBLEDevice::init(name.c_str());
  NimBLEDevice::setMTU(517);
  auto* server = NimBLEDevice::createServer();
  server->setCallbacks(&phone, false);
  auto* service = server->createService("FF00");
  auto* write = service->createCharacteristic("FF01", NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  write->setCallbacks(&phone);
  phone.notify = service->createCharacteristic("FF02", NIMBLE_PROPERTY::NOTIFY);
  service->createCharacteristic("FF06", NIMBLE_PROPERTY::READ);
  service->start();
  auto* advertising = NimBLEDevice::getAdvertising();
  advertising->setName(name.c_str());
  advertising->addServiceUUID(service->getUUID());
  advertising->setMinInterval(150);
  advertising->setMaxInterval(150);
  if (advertising->start()) {
    Serial.printf("[Marstek CT003] BLE advertising as %s\n", name.c_str());
  } else {
    Serial.println("[Marstek CT003] Could not start BLE advertising");
  }
}

void publishGrid(const Grid& reading, uint32_t now) {
  taskENTER_CRITICAL(&stateLock);
  grid = reading;
  gridReceivedAt = now;
  taskEXIT_CRITICAL(&stateLock);
}

void loop(const Network& network, uint32_t now) {
  if (!meterMac[0]) return;
  if (listenIp != network.ip) {
    udp.stop();
    protocol.clearBatteries();
    listenIp = network.ip && udp.begin(Port) ? network.ip : 0;
  }

  Grid snapshot;
  taskENTER_CRITICAL(&stateLock);
  if (now - gridReceivedAt < GridTimeoutMs) snapshot = grid;
  taskEXIT_CRITICAL(&stateLock);

  protocol.expire(now);
  if (listenIp) {
    char packet[MaxPacket];
    // Let bursts update the table before sending a reply, while leaving time
    // in the main loop for the P1 reader, HTTP and OTA.
    for (size_t i = 0; i < 12; ++i) {
      const int size = udp.parsePacket();
      if (size <= 0) break;
      if (static_cast<size_t>(size) >= sizeof(packet)) {
        udp.flush();
        continue;
      }
      const uint32_t ip = udp.remoteIP();
      const uint16_t port = udp.remotePort();
      if (udp.read(reinterpret_cast<uint8_t*>(packet), size) == size) {
        protocol.receive(packet, size, ip, port, now);
      }
      udp.flush();
    }
    uint32_t ip;
    uint16_t port;
    const size_t size = protocol.reply(now, snapshot, network.rssi, packet, ip, port);
    if (size && udp.beginPacket(IPAddress(ip), port)) {
      udp.write(reinterpret_cast<const uint8_t*>(packet), size);
      udp.endPacket();
    }
  }
  taskENTER_CRITICAL(&stateLock);
  bleNetwork = network;
  bleNetwork.ip = listenIp;
  bleGrid = snapshot;
  std::memcpy(bleBatteries, protocol.batteries(), sizeof(bleBatteries));
  taskEXIT_CRITICAL(&stateLock);
}

} // namespace MarstekCT003

#endif
