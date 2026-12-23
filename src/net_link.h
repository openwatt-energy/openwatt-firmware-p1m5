#ifndef NET_LINK_H
#define NET_LINK_H

#include <Arduino.h>
#include <IPAddress.h>

// Transport-independent view of the network. Ethernet (when the board has it)
// takes priority over the WiFi station. The setup access point never counts as
// being up, because it has no route to the internet.
namespace NetLink {

enum class Path : uint8_t { None, Wifi, Ethernet };

// Starts the Ethernet controller, if any. Safe to call on every board.
void begin(const String& hostname);

// Waits for Ethernet to get an IP address. Gives up after linkTimeoutMs when no
// cable is detected, or after ipTimeoutMs when DHCP does not answer.
bool waitForEthernet(uint32_t linkTimeoutMs, uint32_t ipTimeoutMs);

bool ethernetLinked();
bool ethernetUp();

Path activePath();
const char* activeName();
bool isUp();

// Address of the active path, or 0.0.0.0 when the network is down.
IPAddress localIP();
IPAddress subnetMask();

}  // namespace NetLink

#endif
