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
    return port == 80u || port == 502u || port >= 1024u;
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

__attribute__((noinline)) bool checkCharset(const char* s,
                                            size_t minLen,
                                            size_t maxLen,
                                            bool allowUpper,
                                            const char* extra) {
    if (!s) {
        return false;
    }
    size_t len = 0u;
    for (; s[len] != '\0'; ++len) {
        if (len >= maxLen) {
            return false;
        }
        const char c = s[len];
        const bool baseOk = allowUpper ? isAsciiAlphaNum(c) : isLowerAlphaNum(c);
        if (!baseOk && (!extra || strchr(extra, c) == nullptr)) {
            return false;
        }
    }
    return len >= minLen && len <= maxLen;
}

bool isValidSubId(const char* s) { return checkCharset(s, 4u, 32u, true, "_-"); }
bool isValidAdapter(const char* s) { return checkCharset(s, 2u, 24u, false, "_-"); }
bool isValidSerial(const char* s) { return checkCharset(s, 0u, 20u, true, "_-"); }
bool isValidReqId(const char* s) { return checkCharset(s, 1u, 24u, true, "_-"); }

bool isValidRegKey(const char* s) {
    if (!s || !isAsciiLower(s[0]) || !checkCharset(s, 1u, 23u, false, "_")) {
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

bool isValidHttpPath(const char* s) {
    if (!s || s[0] != '/') {
        return false;
    }
    size_t len = 1u;
    char prev = '/';
    for (; s[len] != '\0'; ++len) {
        const char c = s[len];
        if (len >= 65u) {
            return false;
        }
        if (!isAsciiAlphaNum(c) && c != '/' && c != '_' && c != '.' && c != '-') {
            return false;
        }
        if ((prev == '.' && c == '.') || (prev == '/' && c == '/')) {
            return false;
        }
        prev = c;
    }
    return len >= 2u && len <= 65u;
}

bool isValidJsonPath(const char* s) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t len = 0u;
    size_t segCount = 1u;
    size_t segLen = 0u;
    for (; s[len] != '\0'; ++len) {
        if (len >= 35u) {
            return false;
        }
        const char c = s[len];
        if (c == '.') {
            if (segLen == 0u || segCount >= 6u) {
                return false;
            }
            ++segCount;
            segLen = 0u;
        } else if (isAsciiAlphaNum(c) || c == '_' || c == '-') {
            ++segLen;
        } else {
            return false;
        }
    }
    return len >= 1u && len <= 35u && segLen > 0u;
}

bool isValidPartNumber(const char* s) { return checkCharset(s, 1u, 24u, true, "_.-"); }
bool isValidFwVersion(const char* s) { return checkCharset(s, 1u, 32u, true, "_.+-"); }
bool isValidModelName(const char* s) { return checkCharset(s, 1u, 32u, true, "_ .-"); }

}  // namespace LanSecurity
