#ifndef LAN_SECURITY_H
#define LAN_SECURITY_H

#include <stddef.h>
#include <stdint.h>

namespace LanSecurity {

// Returns true iff ipHostOrder is in RFC1918 private address space:
// 10.0.0.0/8, 172.16.0.0/12, or 192.168.0.0/16.
bool isRfc1918(uint32_t ipHostOrder);

// Enforces RFC1918 + same-subnet + non-self + non-network/broadcast check.
// All IPv4 arguments are in host byte order (e.g. 192.168.1.42 == 0xC0A8012A).
bool isAllowedLanTarget(uint32_t targetIp, uint32_t localIp, uint32_t subnetMask);

// Port allowlist: 80 (local HTTP), 502 (Modbus TCP), or unprivileged 1024..65535.
bool isAllowedPort(uint16_t port);

// Strict dotted-quad IPv4 parser -> host byte order.
bool parseIpv4(const char* str, uint32_t* outHostOrder);

// Formats host-order IPv4 into dotted-quad string (bufLen >= 16 recommended).
void formatIpv4(uint32_t ipHostOrder, char* buf, size_t bufLen);

// Returns base address for bounded /24 scan: localIp & 0xFFFFFF00.
uint32_t computeScanBase24(uint32_t localIp);

// Formats local subnet CIDR string (e.g. "192.168.1.0/24").
void formatSubnetCidr(uint32_t localIp, uint32_t subnetMask, char* buf, size_t bufLen);

// Strict character-class validators (no regex).
bool isValidSubId(const char* s);
bool isValidAdapter(const char* s);
bool isValidSerial(const char* s);
bool isValidReqId(const char* s);
bool isValidRegKey(const char* s);
bool isValidHttpPath(const char* s);
bool isValidJsonPath(const char* s);
bool isValidPartNumber(const char* s);
bool isValidFwVersion(const char* s);
bool isValidModelName(const char* s);

}  // namespace LanSecurity

#endif
