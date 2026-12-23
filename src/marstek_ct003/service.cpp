#include "config.h"

#if ENABLE_MARSTEK_CT003

#include "service.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_mac.h>
#include <atomic>
#include <cstdio>

#include "net_link.h"
#include "serial_console.h"

namespace MarstekCT003 {
namespace {

constexpr uint32_t GridTimeoutMs = 10000;

WiFiUDP udp;
Protocol protocol;
char meterMac[13]{};
uint32_t listenIp = 0;
portMUX_TYPE stateLock = portMUX_INITIALIZER_UNLOCKED;
Grid grid;
uint32_t gridReceivedAt = 0;

std::atomic<bool> enabled{false};
std::atomic<bool> listening{false};
std::atomic<uint8_t> batteryCount{0};
TaskHandle_t networkTaskHandle = nullptr;
std::atomic<bool> taskStarting{false};

struct Network {
  uint32_t ip = 0;
  int8_t rssi = 0;
};

bool begin() {
  if (meterMac[0]) return true;

  uint8_t mac[6];
  if (esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) {
    SerialConsole::println("[CT003] Could not read the meter identity");
    return false;
  }
  std::snprintf(meterMac, sizeof(meterMac), "%02x%02x%02x%02x%02x%02x",
                unsigned(mac[0]), unsigned(mac[1]), unsigned(mac[2]),
                unsigned(mac[3]), unsigned(mac[4]), unsigned(mac[5]));
  protocol.setMac(meterMac);
  return true;
}

void updateDiagnostics() {
  listening.store(listenIp != 0);
  uint8_t count = 0;
  if (listenIp) {
    const Battery* batteries = protocol.batteries();
    for (size_t i = 0; i < Capacity; ++i) {
      if (batteries[i].mac[0]) ++count;
    }
  }
  batteryCount.store(count);
}

void shutdown() {
  if (listenIp) {
    udp.stop();
    protocol.clearBatteries();
    listenIp = 0;
  }
  listening.store(false);
  batteryCount.store(0);
}

void loop(const Network& network, uint32_t now) {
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
  updateDiagnostics();
}

void networkTask(void*) {
  for (;;) {
    if (!enabled.load()) {
      shutdown();
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    Network network;
    if (NetLink::isUp()) {
      network.ip = NetLink::localIP();
      // Wired links have no RSSI; report a strong signal to the batteries.
      network.rssi = NetLink::ethernetUp() ? -40 : WiFi.RSSI();
    }
    loop(network, millis());
    vTaskDelay(pdMS_TO_TICKS(40));
  }
}

}  // namespace

void setEnabled(bool value) {
  if (!value) {
    enabled.store(false);
    listening.store(false);
    batteryCount.store(0);
    return;
  }

  if (enabled.load()) return;
  if (!begin()) return;

  enabled.store(true);
  if (networkTaskHandle) return;

  bool expected = false;
  if (!taskStarting.compare_exchange_strong(expected, true)) return;
  if (xTaskCreate(networkTask, "ct003_net", 4096, nullptr, 1, &networkTaskHandle) != pdPASS) {
    networkTaskHandle = nullptr;
    enabled.store(false);
    SerialConsole::println("[CT003] Could not start the UDP task");
  }
  taskStarting.store(false);
}

bool isEnabled() {
  return enabled.load();
}

bool isListening() {
  return listening.load();
}

uint8_t activeBatteryCount() {
  return batteryCount.load();
}

const char* identity() {
  return meterMac;
}

void publishGrid(const Grid& reading, uint32_t now) {
  taskENTER_CRITICAL(&stateLock);
  grid = reading;
  gridReceivedAt = now;
  taskEXIT_CRITICAL(&stateLock);
}

}  // namespace MarstekCT003

#endif  // ENABLE_MARSTEK_CT003
