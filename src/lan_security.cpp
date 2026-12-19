#include "lan_security.h"

#include <stdio.h>
#include <string.h>

namespace LanSecurity {

namespace {

bool isAsciiLower(char c) {
    return c >= 'a' && c <= 'z';
}

bool isAsciiAlphaNum(char c) {
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

bool isLowerAlphaNum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool isContiguousMask(uint32_t mask) {
    if (mask == 0u) {
        return false;
    }
    uint32_t inv = ~mask;
    return (inv & (inv + 1u)) == 0u;
}

}  // namespace

bool isRfc1918(uint32_t ipHostOrder) {
    return ((ipHostOrder & 0xFF000000u) == 0x0A000000u) ||
           ((ipHostOrder & 0xFFF00000u) == 0xAC100000u) ||
           ((ipHostOrder & 0xFFFF0000u) == 0xC0A80000u);
}

bool isAllowedLanTarget(uint32_t targetIp, uint32_t localIp, uint32_t subnetMask) {
    if (localIp == 0u || subnetMask == 0u || subnetMask == 0xFFFFFFFFu) {
        return false;
    }
    if (!isContiguousMask(subnetMask)) {
        return false;
    }
    if (!isRfc1918(targetIp)) {
        return false;
    }
    if (targetIp == localIp) {
        return false;
    }
    const uint32_t net = localIp & subnetMask;
    if ((targetIp & subnetMask) != net) {
        return false;
    }
    if (subnetMask <= 0xFFFFFFFCu) {
        const uint32_t bcast = net | ~subnetMask;
        if (targetIp == net || targetIp == bcast) {
            return false;
        }
    }
    return true;
}

bool isAllowedPort(uint16_t port) {
    return port == 502u || port >= 1024u;
}

bool parseIpv4(const char* str, uint32_t* outHostOrder) {
    if (!str || !outHostOrder || str[0] == '\0') {
        return false;
    }

    uint32_t result = 0u;
    const char* p = str;

    for (int octet = 0; octet < 4; ++octet) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        // Reject leading zeros on multi-digit octets (e.g. "01", "00")
        if (*p == '0' && p[1] >= '0' && p[1] <= '9') {
            return false;
        }
        uint32_t val = 0u;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10u + static_cast<uint32_t>(*p - '0');
            ++p;
            ++digits;
            if (digits > 3 || val > 255u) {
                return false;
            }
        }
        result = (result << 8) | val;
        if (octet < 3) {
            if (*p != '.') {
                return false;
            }
            ++p;
        }
    }

    if (*p != '\0') {
        return false;
    }
    *outHostOrder = result;
    return true;
}

void formatIpv4(uint32_t ipHostOrder, char* buf, size_t bufLen) {
    if (!buf || bufLen == 0u) {
        return;
    }
    snprintf(buf,
             bufLen,
             "%u.%u.%u.%u",
             static_cast<unsigned>((ipHostOrder >> 24) & 0xFFu),
             static_cast<unsigned>((ipHostOrder >> 16) & 0xFFu),
             static_cast<unsigned>((ipHostOrder >> 8) & 0xFFu),
             static_cast<unsigned>(ipHostOrder & 0xFFu));
}

uint32_t computeScanBase24(uint32_t localIp) {
    return localIp & 0xFFFFFF00u;
}

void formatSubnetCidr(uint32_t localIp, uint32_t subnetMask, char* buf, size_t bufLen) {
    if (!buf || bufLen == 0u) {
        return;
    }
    uint32_t net = localIp & subnetMask;
    unsigned prefix = 0u;
    uint32_t m = subnetMask;
    while (m & 0x80000000u) {
        ++prefix;
        m <<= 1;
    }
    snprintf(buf,
             bufLen,
             "%u.%u.%u.%u/%u",
             static_cast<unsigned>((net >> 24) & 0xFFu),
             static_cast<unsigned>((net >> 16) & 0xFFu),
             static_cast<unsigned>((net >> 8) & 0xFFu),
             static_cast<unsigned>(net & 0xFFu),
             prefix);
}

bool isValidSubId(const char* s) {
    if (!s) {
        return false;
    }
    size_t len = 0u;
    for (; s[len] != '\0'; ++len) {
        char c = s[len];
        if (!isAsciiAlphaNum(c) && c != '_' && c != '-') {
            return false;
        }
        if (len >= 32u) {
            return false;
        }
    }
    return len >= 4u && len <= 32u;
}

bool isValidAdapter(const char* s) {
    if (!s) {
        return false;
    }
    size_t len = 0u;
    for (; s[len] != '\0'; ++len) {
        char c = s[len];
        if (!isLowerAlphaNum(c) && c != '_' && c != '-') {
            return false;
        }
        if (len >= 24u) {
            return false;
        }
    }
    return len >= 2u && len <= 24u;
}

bool isValidSerial(const char* s) {
    if (!s) {
        return false;
    }
    size_t len = 0u;
    for (; s[len] != '\0'; ++len) {
        char c = s[len];
        if (!isAsciiAlphaNum(c) && c != '_' && c != '-') {
            return false;
        }
        if (len >= 20u) {
            return false;
        }
    }
    return len <= 20u;
}

bool isValidReqId(const char* s) {
    if (!s) {
        return false;
    }
    size_t len = 0u;
    for (; s[len] != '\0'; ++len) {
        char c = s[len];
        if (!isAsciiAlphaNum(c) && c != '_' && c != '-') {
            return false;
        }
        if (len >= 24u) {
            return false;
        }
    }
    return len >= 1u && len <= 24u;
}

bool isValidRegKey(const char* s) {
    if (!s || !isAsciiLower(s[0])) {
        return false;
    }
    size_t len = 1u;
    for (; s[len] != '\0'; ++len) {
        char c = s[len];
        if (!isLowerAlphaNum(c) && c != '_') {
            return false;
        }
        if (len >= 23u) {
            return false;
        }
    }
    if (len < 1u || len > 23u) {
        return false;
    }

    static const char* const kReserved[] = {
        "ts", "sub_id", "adapter", "ip", "online", "err", "ok"
    };
    for (size_t i = 0u; i < sizeof(kReserved) / sizeof(kReserved[0]); ++i) {
        if (strcmp(s, kReserved[i]) == 0) {
            return false;
        }
    }
    return true;
}

}  // namespace LanSecurity
