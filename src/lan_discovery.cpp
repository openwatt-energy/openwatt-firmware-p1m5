#include "lan_discovery.h"

#include <Arduino.h>
#include <WiFiUdp.h>
#include <errno.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/etharp.h>
#include <lwip/netif.h>
#include <lwip/priv/tcpip_priv.h>
#include <lwip/sockets.h>
#include <mdns.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#undef connect
#undef read
#undef write

#include "debug_logger.h"
#include "lan_security.h"
#include "lan_speedwire_codec.h"

namespace LanDiscovery {

namespace {

struct LwipSocketOps {
    int createSocket() const {
        return ::socket(AF_INET, SOCK_STREAM, 0);
    }

    bool setNonBlocking(int fd, bool nonBlocking) const {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0) {
            return false;
        }
        const int next = nonBlocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
        return ::fcntl(fd, F_SETFL, next) >= 0;
    }

    int connectIpv4(int fd, uint32_t targetIpHostOrder, uint16_t port, int* outErrno) const {
        struct sockaddr_in serverAddr;
        memset(&serverAddr, 0, sizeof(serverAddr));
        serverAddr.sin_family = AF_INET;
        serverAddr.sin_addr.s_addr = htonl(targetIpHostOrder);
        serverAddr.sin_port = htons(port);

        errno = 0;
        const int res = lwip_connect(
            fd, reinterpret_cast<struct sockaddr*>(&serverAddr), sizeof(serverAddr));
        *outErrno = (res < 0) ? errno : 0;
        return res;
    }

    int selectWritable(int fd, uint16_t timeoutMs) const {
        if (fd < 0 || fd >= FD_SETSIZE) {
            return -1;
        }
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);

        struct timeval tv;
        tv.tv_sec = static_cast<long>(timeoutMs / 1000u);
        tv.tv_usec = static_cast<long>((timeoutMs % 1000u) * 1000u);
        return ::select(fd + 1, nullptr, &wfds, nullptr, &tv);
    }

    int getSocketError(int fd, int* outSoErr) const {
        int sockErr = 0;
        socklen_t len = static_cast<socklen_t>(sizeof(sockErr));
        const int res = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &len);
        if (res >= 0) {
            *outSoErr = sockErr;
        }
        return res;
    }

    bool configureConnectedSocket(int fd, uint16_t /*timeoutMs*/) const {
        return setNonBlocking(fd, false);
    }

    void closeSocket(int fd) const {
        ::close(fd);
    }
};

bool readUntilMatch(WiFiClient& client,
                    char* buf,
                    size_t maxLen,
                    const char* term,
                    size_t termLen,
                    uint32_t startMs,
                    uint16_t timeoutMs,
                    size_t* outLen) {
    size_t got = 0u;
    while (got < maxLen) {
        if ((millis() - startMs) >= timeoutMs) {
            return false;
        }
        if (client.available() > 0) {
            int ch = client.read();
            if (ch >= 0) {
                buf[got++] = static_cast<char>(ch);
                if (got >= termLen && memcmp(buf + got - termLen, term, termLen) == 0) {
                    *outLen = got;
                    return true;
                }
                continue;
            }
        }
        if (!client.connected() && client.available() == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    *outLen = got;
    return false;
}

bool readExact(WiFiClient& client,
               uint8_t* buf,
               size_t len,
               uint32_t startMs,
               uint16_t timeoutMs) {
    size_t got = 0u;
    while (got < len) {
        if ((millis() - startMs) >= timeoutMs) {
            return false;
        }
        int avail = client.available();
        if (avail > 0) {
            int n = client.read(buf + got, len - got);
            if (n > 0) {
                got += static_cast<size_t>(n);
                continue;
            }
        }
        if (!client.connected() && client.available() == 0) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return true;
}

LanModbusCodec::Status readSmaU32WithFallback(WiFiClient& client,
                                              uint16_t* txIdCounter,
                                              uint16_t regAddr,
                                              uint16_t timeoutMs,
                                              uint32_t* outValue,
                                              bool* outIsNan) {
    uint16_t words[2] = {0u, 0u};
    uint8_t exCode = 0u;
    LanModbusCodec::Status st = readRegisters(client,
                                              txIdCounter,
                                              LanSpeedwireCodec::SMA_UNIT_ID,
                                              LanModbusCodec::FC_READ_INPUT,
                                              regAddr,
                                              2u,
                                              timeoutMs,
                                              words,
                                              &exCode);
    if (st == LanModbusCodec::Status::Exception && exCode == 0x01u) {
        st = readRegisters(client,
                           txIdCounter,
                           LanSpeedwireCodec::SMA_UNIT_ID,
                           LanModbusCodec::FC_READ_HOLDING,
                           regAddr,
                           2u,
                           timeoutMs,
                           words,
                           &exCode);
    }
    if (st == LanModbusCodec::Status::Ok) {
        uint32_t val =
            (static_cast<uint32_t>(words[0]) << 16) | static_cast<uint32_t>(words[1]);
        if (outIsNan) {
            *outIsNan = (val == 0xFFFFFFFFu);
        }
        if (outValue) {
            *outValue = val;
        }
    }
    return st;
}

constexpr uint8_t SUNSPEC_UNITS[2] = {LanSpeedwireCodec::SUNSPEC_UNIT_ID_ALT,
                                      LanSpeedwireCodec::SUNSPEC_UNIT_ID};

// Reads SunSpec Common Model strings (best effort): "<Mn> <Md>", version, serial.
__attribute__((noinline)) void readSunSpecIdentity(WiFiClient& client,
                                                   uint8_t unitId,
                                                   uint16_t readTimeoutMs,
                                                   uint16_t* txIdCounter,
                                                   LanConfig::DiscoveredDevice* out) {
    using namespace LanSpeedwireCodec;
    uint16_t regs[LanModbusCodec::MAX_BATCH_REGS] = {0u};
    uint8_t exCode = 0u;
    const auto read = [&](uint16_t addr, uint16_t count) {
        return readRegisters(client, txIdCounter, unitId, LanModbusCodec::FC_READ_HOLDING,
                             addr, count, readTimeoutMs, regs, &exCode) ==
               LanModbusCodec::Status::Ok;
    };

    if (!read(SUNSPEC_REG_COMMON_ID, 1u) || regs[0] != SUNSPEC_COMMON_MODEL_ID) {
        return;
    }
    if (!read(SUNSPEC_REG_MANUFACTURER, 2u * SUNSPEC_NAME_REGS)) {
        return;
    }
    char vendor[17];
    char model[33];
    decodeSunSpecString(regs, SUNSPEC_NAME_REGS, vendor, sizeof(vendor));
    decodeSunSpecString(regs + SUNSPEC_NAME_REGS, SUNSPEC_NAME_REGS, model, sizeof(model));
    snprintf(out->model_name, sizeof(out->model_name), "%s%s%s", vendor,
             (vendor[0] != '\0' && model[0] != '\0') ? " " : "", model);

    if (!read(SUNSPEC_REG_VERSION, SUNSPEC_VERSION_REGS + SUNSPEC_NAME_REGS)) {
        return;
    }
    decodeSunSpecString(regs, SUNSPEC_VERSION_REGS, out->fw_version, sizeof(out->fw_version));
    decodeSunSpecString(regs + SUNSPEC_VERSION_REGS, SUNSPEC_NAME_REGS, out->serial,
                        sizeof(out->serial));
}

// Tries each unit ID for the "SunS" marker, reconnecting after a timeout or close.
// On a match, sets out->unit_id and (for non-SMA hosts) the identity strings.
bool findSunSpec(WiFiClient& client,
                 uint32_t targetIp,
                 uint16_t port,
                 uint32_t localIp,
                 uint32_t subnetMask,
                 uint16_t connectTimeoutMs,
                 uint16_t readTimeoutMs,
                 const uint8_t* units,
                 uint8_t unitCount,
                 uint16_t* txIdCounter,
                 LanConfig::DiscoveredDevice* out) {
    for (uint8_t i = 0u; i < unitCount; ++i) {
        const char* err = nullptr;
        if (!client.connected() &&
            !connectTarget(client, targetIp, port, localIp, subnetMask, connectTimeoutMs, &err)) {
            return false;
        }
        uint16_t words[2] = {0u, 0u};
        uint8_t exCode = 0u;
        const LanModbusCodec::Status st = readRegisters(client,
                                                        txIdCounter,
                                                        units[i],
                                                        LanModbusCodec::FC_READ_HOLDING,
                                                        LanSpeedwireCodec::SUNSPEC_REG_MAGIC,
                                                        2u,
                                                        readTimeoutMs,
                                                        words,
                                                        &exCode);
        if (st == LanModbusCodec::Status::Ok &&
            LanSpeedwireCodec::isSunSpecMagic(words[0], words[1])) {
            out->unit_id = units[i];
            if (unitCount > 1u) {
                readSunSpecIdentity(client, units[i], readTimeoutMs, txIdCounter, out);
            }
            return true;
        }
        if (st != LanModbusCodec::Status::Ok && st != LanModbusCodec::Status::Exception) {
            client.stop();
        }
    }
    return false;
}

void markSunSpec(LanConfig::DiscoveredDevice* out) {
    strlcpy(out->proto, "sunspec", sizeof(out->proto));
    out->modbus = true;
    out->has_sunspec = true;
    out->sunspec = true;
}

struct ArpLookupCall {
    struct tcpip_api_call_data base;  // must be first
    ip4_addr_t ip;
    bool found;
};

err_t arpLookupInTcpipThread(struct tcpip_api_call_data* data) {
    ArpLookupCall* call = reinterpret_cast<ArpLookupCall*>(data);
    struct eth_addr* mac = nullptr;
    const ip4_addr_t* entryIp = nullptr;
    call->found = netif_default != nullptr &&
                  etharp_find_addr(netif_default, &call->ip, &mac, &entryIp) >= 0;
    return ERR_OK;
}

// True iff the host answered ARP recently, i.e. it exists but dropped our SYN.
bool isArpResolved(uint32_t targetIp) {
    ArpLookupCall call;
    memset(&call, 0, sizeof(call));
    call.ip.addr = htonl(targetIp);
    return tcpip_api_call(arpLookupInTcpipThread, &call.base) == ERR_OK && call.found;
}

bool containsIp(const uint32_t* list, uint8_t count, uint32_t ip) {
    for (uint8_t i = 0u; i < count; ++i) {
        if (list[i] == ip) {
            return true;
        }
    }
    return false;
}

void sendSpeedwireProbe(WiFiUDP& udp) {
    IPAddress mcast(LanSpeedwireCodec::MULTICAST_IP_0,
                    LanSpeedwireCodec::MULTICAST_IP_1,
                    LanSpeedwireCodec::MULTICAST_IP_2,
                    LanSpeedwireCodec::MULTICAST_IP_3);
    if (udp.beginPacket(mcast, LanSpeedwireCodec::MULTICAST_PORT)) {
        udp.write(LanSpeedwireCodec::DISCOVERY_PACKET,
                  LanSpeedwireCodec::DISCOVERY_PACKET_LEN);
        udp.endPacket();
    }
}

void queryMdnsService(const char* service,
                      uint32_t timeoutMs,
                      uint32_t localIp,
                      uint32_t subnetMask,
                      uint32_t* outIps,
                      uint8_t maxIps,
                      uint8_t* ioCount) {
    if (!outIps || !ioCount || *ioCount >= maxIps) {
        return;
    }
    mdns_result_t* results = nullptr;
    esp_err_t err = mdns_query_ptr(service, "_tcp", timeoutMs, 16u, &results);
    if (err != ESP_OK || !results) {
        if (results) {
            mdns_query_results_free(results);
        }
        return;
    }
    for (mdns_result_t* r = results; r != nullptr && *ioCount < maxIps; r = r->next) {
        for (mdns_ip_addr_t* a = r->addr; a != nullptr && *ioCount < maxIps; a = a->next) {
            if (a->addr.type != ESP_IPADDR_TYPE_V4) {
                continue;
            }
            IPAddress ip(a->addr.u_addr.ip4.addr);
            const uint32_t hostIp = ipToHostOrder(ip);
            if (LanSecurity::isAllowedLanTarget(hostIp, localIp, subnetMask) &&
                !containsIp(outIps, *ioCount, hostIp)) {
                outIps[(*ioCount)++] = hostIp;
            }
        }
    }
    mdns_query_results_free(results);
}

}  // namespace

ScanScope parseScanScope(const char* s) {
    if (!s) {
        return ScanScope::All;
    }
    if (strcmp(s, "modbus") == 0) {
        return ScanScope::Modbus;
    }
    if (strcmp(s, "http") == 0) {
        return ScanScope::Http;
    }
    return ScanScope::All;
}

bool connectTarget(WiFiClient& client,
                   uint32_t targetIp,
                   uint16_t port,
                   uint32_t localIp,
                   uint32_t subnetMask,
                   uint16_t connectTimeoutMs,
                   const char** outErr) {
    if (!LanSecurity::isAllowedLanTarget(targetIp, localIp, subnetMask) ||
        !LanSecurity::isAllowedPort(port)) {
        if (outErr) {
            *outErr = "ip_disallowed";
        }
        return false;
    }

    client.stop();
    int sockfd = -1;
    const LwipSocketOps ops;
    const TcpConnectOutcome outcome =
        connectNonBlockingSocket(ops, targetIp, port, connectTimeoutMs, &sockfd);
    if (outcome != TcpConnectOutcome::Connected || sockfd < 0) {
        if (outErr) {
            *outErr = connectOutcomeToError(outcome);
        }
        return false;
    }

    client = WiFiClient(sockfd);
    if (outErr) {
        *outErr = "";
    }
    return true;
}

LanModbusCodec::Status readRegisters(WiFiClient& client,
                                     uint16_t* txIdCounter,
                                     uint8_t unitId,
                                     uint8_t fc,
                                     uint16_t startAddr,
                                     uint16_t count,
                                     uint16_t timeoutMs,
                                     uint16_t* outRegs,
                                     uint8_t* outExceptionCode) {
    if (outExceptionCode) {
        *outExceptionCode = 0u;
    }
    if (!txIdCounter || !outRegs) {
        return LanModbusCodec::Status::InvalidRequest;
    }

    uint16_t txId = ++(*txIdCounter);
    if (txId == 0u) {
        txId = ++(*txIdCounter);
    }

    uint8_t req[LanModbusCodec::REQ_FRAME_LEN];
    if (!LanModbusCodec::buildReadRequest(txId, unitId, fc, startAddr, count, req)) {
        return LanModbusCodec::Status::InvalidRequest;
    }

    const uint32_t startMs = millis();
    if (client.write(req, sizeof(req)) != sizeof(req)) {
        return LanModbusCodec::Status::TcpError;
    }

    uint8_t hdr[LanModbusCodec::MBAP_HEADER_LEN];
    if (!readExact(client, hdr, sizeof(hdr), startMs, timeoutMs)) {
        return ((millis() - startMs) >= timeoutMs)
                   ? LanModbusCodec::Status::Timeout
                   : LanModbusCodec::Status::TcpError;
    }

    LanModbusCodec::MbapHeaderResult hdrRes =
        LanModbusCodec::validateMbapHeader(hdr, txId, unitId);
    if (hdrRes.status != LanModbusCodec::Status::Ok) {
        return hdrRes.status;
    }

    uint8_t pdu[LanModbusCodec::MAX_MBAP_LENGTH];
    if (hdrRes.pduLen > sizeof(pdu)) {
        return LanModbusCodec::Status::ProtocolError;
    }
    if (!readExact(client, pdu, hdrRes.pduLen, startMs, timeoutMs)) {
        return ((millis() - startMs) >= timeoutMs)
                   ? LanModbusCodec::Status::Timeout
                   : LanModbusCodec::Status::TcpError;
    }

    return LanModbusCodec::parseReadResponsePdu(
        pdu, hdrRes.pduLen, fc, count, outRegs, outExceptionCode);
}

LanHttpCodec::Status httpGetJson(uint32_t targetIp,
                                 uint16_t port,
                                 const char* path,
                                 uint32_t localIp,
                                 uint32_t subnetMask,
                                 uint16_t connectTimeoutMs,
                                 uint16_t readTimeoutMs,
                                 char* hdrBuf,
                                 size_t hdrCap,
                                 char* bodyBuf,
                                 size_t bodyCap,
                                 size_t* outBodyLen,
                                 bool* outConnected,
                                 const char** outConnErr) {
    if (outBodyLen) {
        *outBodyLen = 0u;
    }
    if (outConnected) {
        *outConnected = false;
    }
    if (outConnErr) {
        *outConnErr = "";
    }
    if (!hdrBuf || hdrCap < (LanHttpCodec::MAX_HTTP_HEADER_BYTES + 1u) ||
        !bodyBuf || bodyCap < (LanHttpCodec::MAX_HTTP_BODY_BYTES + 1u)) {
        return LanHttpCodec::Status::InvalidRequest;
    }

    char ipStr[16];
    LanSecurity::formatIpv4(targetIp, ipStr, sizeof(ipStr));
    char reqBuf[192];
    const size_t reqLen = LanHttpCodec::buildGetRequest(path, ipStr, port, reqBuf, sizeof(reqBuf));
    if (reqLen == 0u) {
        return LanHttpCodec::Status::InvalidRequest;
    }

    WiFiClient client;
    const char* connErr = nullptr;
    if (!connectTarget(client, targetIp, port, localIp, subnetMask, connectTimeoutMs, &connErr)) {
        if (outConnErr) {
            *outConnErr = connErr ? connErr : "tcp_timeout";
        }
        return (connErr && strcmp(connErr, "tcp_timeout") == 0)
                   ? LanHttpCodec::Status::Timeout
                   : LanHttpCodec::Status::TcpError;
    }
    if (outConnected) {
        *outConnected = true;
    }

    const uint32_t startMs = millis();
    const auto readErr = [startMs, readTimeoutMs]() {
        return ((millis() - startMs) >= readTimeoutMs)
                   ? LanHttpCodec::Status::Timeout
                   : LanHttpCodec::Status::HttpError;
    };

    if (client.write(reinterpret_cast<const uint8_t*>(reqBuf), reqLen) != reqLen) {
        return LanHttpCodec::Status::TcpError;
    }

    // Read HTTP headers up to MAX_HTTP_HEADER_BYTES until \r\n\r\n
    size_t hdrLen = 0u;
    if (!readUntilMatch(client,
                        hdrBuf,
                        LanHttpCodec::MAX_HTTP_HEADER_BYTES,
                        "\r\n\r\n",
                        4u,
                        startMs,
                        readTimeoutMs,
                        &hdrLen)) {
        return readErr();
    }
    hdrBuf[hdrLen] = '\0';

    const LanHttpCodec::ParsedHeaders hdr =
        LanHttpCodec::parseResponseHeaders(hdrBuf, hdrLen);
    if (hdr.status != LanHttpCodec::Status::Ok) {
        return hdr.status;
    }

    // Read body: chunked (Tesla WC3), Content-Length (SolisEco), or read-to-EOF; cap 6144 B
    size_t bodyLen = 0u;
    if (hdr.isChunked) {
        bool done = false;
        for (uint8_t chunkIdx = 0u; chunkIdx < 64u && !done; ++chunkIdx) {
            char sizeLine[32];
            size_t lineLen = 0u;
            if (!readUntilMatch(client,
                                sizeLine,
                                sizeof(sizeLine) - 1u,
                                "\r\n",
                                2u,
                                startMs,
                                readTimeoutMs,
                                &lineLen)) {
                return readErr();
            }
            lineLen -= 2u;
            size_t chunkSize = 0u;
            LanHttpCodec::Status cs =
                LanHttpCodec::parseChunkSizeLine(sizeLine, lineLen, &chunkSize);
            if (cs != LanHttpCodec::Status::Ok) {
                return cs;
            }
            if (chunkSize == 0u) {
                done = true;
                break;
            }
            if (bodyLen + chunkSize > LanHttpCodec::MAX_HTTP_BODY_BYTES) {
                return LanHttpCodec::Status::TooLarge;
            }
            if (!readExact(client,
                           reinterpret_cast<uint8_t*>(bodyBuf + bodyLen),
                           chunkSize,
                           startMs,
                           readTimeoutMs)) {
                return readErr();
            }
            bodyLen += chunkSize;
            uint8_t crlf[2] = {0u, 0u};
            if (!readExact(client, crlf, 2u, startMs, readTimeoutMs) ||
                crlf[0] != '\r' || crlf[1] != '\n') {
                return LanHttpCodec::Status::HttpError;
            }
        }
        if (!done) {
            return LanHttpCodec::Status::HttpError;
        }
    } else if (hdr.hasContentLength) {
        if (hdr.contentLength > 0u &&
            !readExact(client,
                       reinterpret_cast<uint8_t*>(bodyBuf),
                       hdr.contentLength,
                       startMs,
                       readTimeoutMs)) {
            return readErr();
        }
        bodyLen = hdr.contentLength;
    } else {
        for (;;) {
            if ((millis() - startMs) >= readTimeoutMs) {
                return LanHttpCodec::Status::Timeout;
            }
            int avail = client.available();
            if (avail > 0) {
                if (bodyLen >= LanHttpCodec::MAX_HTTP_BODY_BYTES) {
                    return LanHttpCodec::Status::TooLarge;
                }
                const size_t space = LanHttpCodec::MAX_HTTP_BODY_BYTES - bodyLen;
                int n = client.read(reinterpret_cast<uint8_t*>(bodyBuf + bodyLen), space);
                if (n > 0) {
                    bodyLen += static_cast<size_t>(n);
                    continue;
                }
            }
            if (!client.connected() && client.available() == 0) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    bodyBuf[bodyLen] = '\0';
    if (outBodyLen) {
        *outBodyLen = bodyLen;
    }
    return LanHttpCodec::Status::Ok;
}

uint8_t discoverSpeedwireIps(uint32_t localIp,
                             uint32_t subnetMask,
                             uint32_t* outIps,
                             uint8_t maxIps,
                             const volatile bool* abortFlag) {
    if (!outIps || maxIps == 0u || localIp == 0u || subnetMask == 0u) {
        return 0u;
    }

    WiFiUDP udp;
    if (!udp.begin(LanSpeedwireCodec::LOCAL_UDP_PORT)) {
        if (!udp.begin(0u)) {
            LOG_WARN(MODULE_LAN, "Speedwire UDP bind failed");
            return 0u;
        }
    }

    uint8_t foundCount = 0u;
    bool secondSent = false;
    uint8_t rxBuf[64];

    const uint32_t startMs = millis();
    sendSpeedwireProbe(udp);

    while ((millis() - startMs) < 1500u) {
        if (abortFlag && *abortFlag) {
            break;
        }
        if (!secondSent && (millis() - startMs) >= 250u) {
            sendSpeedwireProbe(udp);
            secondSent = true;
        }

        int pktLen = udp.parsePacket();
        while (pktLen > 0 &&
               (millis() - startMs) < 1500u &&
               !(abortFlag && *abortFlag)) {
            int toRead = (pktLen < static_cast<int>(sizeof(rxBuf)))
                             ? pktLen
                             : static_cast<int>(sizeof(rxBuf));
            int n = udp.read(rxBuf, static_cast<size_t>(toRead));
            if (n >= 4 &&
                LanSpeedwireCodec::isSpeedwireReply(rxBuf, static_cast<size_t>(n))) {
                const uint32_t remoteIp = ipToHostOrder(udp.remoteIP());
                if (LanSecurity::isAllowedLanTarget(remoteIp, localIp, subnetMask) &&
                    !containsIp(outIps, foundCount, remoteIp)) {
                    if (foundCount < maxIps) {
                        outIps[foundCount++] = remoteIp;
                    }
                }
            }
            pktLen = udp.parsePacket();
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    udp.stop();
    return foundCount;
}

uint8_t discoverMdnsHttpIps(uint32_t localIp,
                            uint32_t subnetMask,
                            uint32_t* outIps,
                            uint8_t maxIps,
                            const volatile bool* abortFlag) {
    if (!outIps || maxIps == 0u || localIp == 0u || subnetMask == 0u) {
        return 0u;
    }
    uint8_t count = 0u;
    if (abortFlag && *abortFlag) {
        return 0u;
    }
    queryMdnsService("_tesla", 450u, localIp, subnetMask, outIps, maxIps, &count);
    if (abortFlag && *abortFlag) {
        return count;
    }
    queryMdnsService("_http", 450u, localIp, subnetMask, outIps, maxIps, &count);
    return count;
}

bool probeModbusDevice(uint32_t targetIp,
                       uint32_t localIp,
                       uint32_t subnetMask,
                       uint16_t connectTimeoutMs,
                       uint16_t readTimeoutMs,
                       bool fromSpeedwire,
                       uint16_t* txIdCounter,
                       LanConfig::DiscoveredDevice* out,
                       const char** outConnErr) {
    if (outConnErr) {
        *outConnErr = "";
    }
    if (!out || !txIdCounter) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->ip = targetIp;
    out->port = LanConfig::DEFAULT_PORT;

    WiFiClient client;
    const char* err = nullptr;
    if (!connectTarget(client,
                       targetIp,
                       LanConfig::DEFAULT_PORT,
                       localIp,
                       subnetMask,
                       connectTimeoutMs,
                       &err)) {
        if (outConnErr) {
            *outConnErr = err ? err : "tcp_timeout";
        }
        if (fromSpeedwire) {
            strlcpy(out->proto, "sma", sizeof(out->proto));
            out->unit_id = LanSpeedwireCodec::SMA_UNIT_ID;
            out->modbus = false;
            return true;
        }
        return false;
    }

    bool isSma = false;
    bool socketHealthy = true;

    // Probe SMA Unit 3: model_id (30053)
    uint32_t modelId = 0u;
    bool modelNan = true;
    LanModbusCodec::Status st = readSmaU32WithFallback(
        client, txIdCounter, LanSpeedwireCodec::SMA_REG_MODEL_ID, readTimeoutMs,
        &modelId, &modelNan);
    if (st == LanModbusCodec::Status::Ok) {
        isSma = true;
        if (!modelNan) {
            out->has_model_id = true;
            out->model_id = modelId;
        }
    } else if (st != LanModbusCodec::Status::Exception) {
        socketHealthy = false;
    }

    // Probe SMA Unit 3: serial (30057)
    if (socketHealthy) {
        uint32_t serialNum = 0u;
        bool serialNan = true;
        st = readSmaU32WithFallback(
            client, txIdCounter, LanSpeedwireCodec::SMA_REG_SERIAL, readTimeoutMs,
            &serialNum, &serialNan);
        if (st == LanModbusCodec::Status::Ok) {
            isSma = true;
            if (!serialNan) {
                snprintf(out->serial,
                         sizeof(out->serial),
                         "%lu",
                         static_cast<unsigned long>(serialNum));
            }
        } else if (st != LanModbusCodec::Status::Exception) {
            socketHealthy = false;
        }
    }

    // Drop the connection if Unit 3 caused a timeout/close; findSunSpec reconnects
    if (!socketHealthy) {
        client.stop();
    }

    // SMA serves SunSpec on Unit 126; other vendors (SolarEdge, Fronius) on Unit 1
    static const uint8_t kSmaUnits[] = {LanSpeedwireCodec::SUNSPEC_UNIT_ID};
    const bool smaHost = isSma || fromSpeedwire;
    const bool isSunSpec = findSunSpec(client,
                                       targetIp,
                                       LanConfig::DEFAULT_PORT,
                                       localIp,
                                       subnetMask,
                                       connectTimeoutMs,
                                       readTimeoutMs,
                                       smaHost ? kSmaUnits : SUNSPEC_UNITS,
                                       smaHost ? 1u : 2u,
                                       txIdCounter,
                                       out);

    client.stop();

    out->modbus = true;
    if (isSma || fromSpeedwire) {
        strlcpy(out->proto, "sma", sizeof(out->proto));
        out->unit_id = LanSpeedwireCodec::SMA_UNIT_ID;
        out->has_sunspec = true;
        out->sunspec = isSunSpec;
    } else if (isSunSpec) {
        markSunSpec(out);
    } else {
        strlcpy(out->proto, "modbus_tcp", sizeof(out->proto));
        out->unit_id = 0u;
        out->has_sunspec = false;
    }
    return true;
}

bool probeSunSpecAltPort(uint32_t targetIp,
                         uint32_t localIp,
                         uint32_t subnetMask,
                         uint16_t* txIdCounter,
                         LanConfig::DiscoveredDevice* out) {
    if (!out || !txIdCounter) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->ip = targetIp;
    out->port = LanSpeedwireCodec::SUNSPEC_ALT_PORT;

    WiFiClient client;
    const bool found = findSunSpec(client,
                                   targetIp,
                                   LanSpeedwireCodec::SUNSPEC_ALT_PORT,
                                   localIp,
                                   subnetMask,
                                   ALT_PORT_CONNECT_TIMEOUT_MS,
                                   ALT_PORT_READ_TIMEOUT_MS,
                                   SUNSPEC_UNITS,
                                   2u,
                                   txIdCounter,
                                   out);
    client.stop();
    if (found) {
        markSunSpec(out);
    }
    return found;
}

bool probeHttpDevice(uint32_t targetIp,
                     uint32_t localIp,
                     uint32_t subnetMask,
                     uint16_t connectTimeoutMs,
                     uint16_t readTimeoutMs,
                     char* hdrBuf,
                     size_t hdrCap,
                     char* bodyBuf,
                     size_t bodyCap,
                     LanConfig::DiscoveredDevice* out) {
    if (!out || !hdrBuf || !bodyBuf) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->ip = targetIp;
    out->port = LanConfig::DEFAULT_HTTP_PORT;
    out->http = true;

    static const char* const kPaths[3] = {
        "/api/1/version",
        "/readings",
        "/solar_api/GetAPIVersion.cgi",
    };
    const uint16_t followConnectMs =
        (connectTimeoutMs < TIER3_DEEP_ALIVE_CONNECT_MS)
            ? TIER3_DEEP_ALIVE_CONNECT_MS
            : connectTimeoutMs;

    for (uint8_t idx = 0u; idx < 3u; ++idx) {
        size_t bodyLen = 0u;
        bool connected = false;
        const char* connErr = nullptr;
        const LanHttpCodec::Status st = httpGetJson(
            targetIp,
            LanConfig::DEFAULT_HTTP_PORT,
            kPaths[idx],
            localIp,
            subnetMask,
            (idx == 0u) ? connectTimeoutMs : followConnectMs,
            readTimeoutMs,
            hdrBuf,
            hdrCap,
            bodyBuf,
            bodyCap,
            &bodyLen,
            &connected,
            &connErr);
        if (idx == 0u && !connected) {
            return false;
        }
        if (st != LanHttpCodec::Status::Ok) {
            continue;
        }
        if (idx == 0u) {
            LanHttpCodec::TeslaVersionInfo twc;
            if (LanHttpCodec::parseTeslaVersionJson(bodyBuf, bodyLen, &twc)) {
                strlcpy(out->proto, "tesla_wc3", sizeof(out->proto));
                strlcpy(out->serial, twc.serial, sizeof(out->serial));
                strlcpy(out->part_number, twc.part_number, sizeof(out->part_number));
                strlcpy(out->fw_version, twc.fw_version, sizeof(out->fw_version));
                return true;
            }
        } else if (idx == 1u) {
            LanHttpCodec::SolisEcoReadingsInfo sol;
            if (LanHttpCodec::parseSolisEcoReadingsJson(bodyBuf, bodyLen, &sol)) {
                strlcpy(out->proto, "soliseco", sizeof(out->proto));
                strlcpy(out->model_name, sol.model_name, sizeof(out->model_name));
                strlcpy(out->serial, sol.serial, sizeof(out->serial));
                strlcpy(out->fw_version, sol.fw_version, sizeof(out->fw_version));
                return true;
            }
        } else {
            LanHttpCodec::FroniusVersionInfo fr;
            if (LanHttpCodec::parseFroniusVersionJson(bodyBuf, bodyLen, &fr)) {
                strlcpy(out->proto, "fronius", sizeof(out->proto));
                out->has_api_version = true;
                out->api_version = fr.api_version;
                strlcpy(out->fw_version, fr.fw_version, sizeof(out->fw_version));
                return true;
            }
        }
    }
    return false;
}

bool readSmaSerial(uint32_t targetIp,
                   uint32_t localIp,
                   uint32_t subnetMask,
                   uint16_t timeoutMs,
                   uint16_t* txIdCounter,
                   char* outSerial,
                   size_t outSerialLen) {
    if (!outSerial || outSerialLen == 0u || !txIdCounter) {
        return false;
    }
    outSerial[0] = '\0';

    WiFiClient client;
    const char* err = nullptr;
    if (!connectTarget(client,
                       targetIp,
                       LanConfig::DEFAULT_PORT,
                       localIp,
                       subnetMask,
                       timeoutMs,
                       &err)) {
        return false;
    }

    uint32_t serialNum = 0u;
    bool isNan = true;
    LanModbusCodec::Status st = readSmaU32WithFallback(
        client, txIdCounter, LanSpeedwireCodec::SMA_REG_SERIAL, timeoutMs,
        &serialNum, &isNan);
    client.stop();

    if (st == LanModbusCodec::Status::Ok && !isNan) {
        snprintf(outSerial,
                 outSerialLen,
                 "%lu",
                 static_cast<unsigned long>(serialNum));
        return true;
    }
    return false;
}

uint8_t runScan(bool deep,
                ScanScope scope,
                uint32_t localIp,
                uint32_t subnetMask,
                uint16_t* txIdCounter,
                char* hdrBuf,
                size_t hdrCap,
                char* bodyBuf,
                size_t bodyCap,
                LanConfig::DiscoveredDevice* outDevices,
                uint8_t maxDevices,
                bool* outTruncated,
                uint32_t* outDurationMs,
                const volatile bool* abortFlag) {
    const uint32_t scanStartMs = millis();
    if (outTruncated) {
        *outTruncated = false;
    }

    uint8_t foundCount = 0u;
    uint32_t speedwireIps[LanConfig::MAX_DISCOVERED_DEVICES];
    uint8_t swCount = 0u;
    uint32_t mdnsHttpIps[LanConfig::MAX_DISCOVERED_DEVICES];
    uint8_t mdnsCount = 0u;

    // Tier 1: Speedwire multicast (for scope "all" or "modbus")
    if (scope != ScanScope::Http) {
        swCount = discoverSpeedwireIps(
            localIp, subnetMask, speedwireIps, LanConfig::MAX_DISCOVERED_DEVICES, abortFlag);

        for (uint8_t i = 0u; i < swCount; ++i) {
            if (abortFlag && *abortFlag) {
                if (outTruncated) {
                    *outTruncated = true;
                }
                break;
            }
            if (foundCount >= maxDevices) {
                if (outTruncated) {
                    *outTruncated = true;
                }
                break;
            }
            LanConfig::DiscoveredDevice dev;
            if (probeModbusDevice(speedwireIps[i],
                                  localIp,
                                  subnetMask,
                                  TIER1_CONNECT_TIMEOUT_MS,
                                  TIER1_READ_TIMEOUT_MS,
                                  true,
                                  txIdCounter,
                                  &dev)) {
                outDevices[foundCount++] = dev;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    // Tier 3a: Fast mDNS + HTTP probe (for scope "all" or "http")
    if (scope != ScanScope::Modbus && !(abortFlag && *abortFlag)) {
        mdnsCount = discoverMdnsHttpIps(
            localIp, subnetMask, mdnsHttpIps, LanConfig::MAX_DISCOVERED_DEVICES, abortFlag);

        for (uint8_t i = 0u; i < mdnsCount; ++i) {
            if (abortFlag && *abortFlag) {
                if (outTruncated) {
                    *outTruncated = true;
                }
                break;
            }
            if (foundCount >= maxDevices) {
                if (outTruncated) {
                    *outTruncated = true;
                }
                break;
            }
            LanConfig::DiscoveredDevice dev;
            if (probeHttpDevice(mdnsHttpIps[i],
                                localIp,
                                subnetMask,
                                TIER3_FAST_CONNECT_TIMEOUT_MS,
                                TIER3_FAST_READ_TIMEOUT_MS,
                                hdrBuf,
                                hdrCap,
                                bodyBuf,
                                bodyCap,
                                &dev)) {
                outDevices[foundCount++] = dev;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    // Tier 2 / Tier 3b: Deep bounded /24 scan (<= 254 hosts, <= 60 s wall-clock cap)
    if (deep && !(abortFlag && *abortFlag)) {
        const uint32_t base = LanSecurity::computeScanBase24(localIp);
        for (uint32_t host = 1u; host <= 254u; ++host) {
            if (abortFlag && *abortFlag) {
                if (outTruncated) {
                    *outTruncated = true;
                }
                break;
            }
            if ((millis() - scanStartMs) >= DEEP_SCAN_MAX_DURATION_MS) {
                if (outTruncated) {
                    *outTruncated = true;
                }
                break;
            }

            const uint32_t cand = base | host;
            if (!LanSecurity::isAllowedLanTarget(cand, localIp, subnetMask)) {
                continue;
            }

            if (scope == ScanScope::Http) {
                if (containsIp(mdnsHttpIps, mdnsCount, cand)) {
                    continue;
                }
                LanConfig::DiscoveredDevice httpDev;
                if (probeHttpDevice(cand,
                                    localIp,
                                    subnetMask,
                                    TIER3_DEEP_CONNECT_TIMEOUT_MS,
                                    TIER3_DEEP_READ_TIMEOUT_MS,
                                    hdrBuf,
                                    hdrCap,
                                    bodyBuf,
                                    bodyCap,
                                    &httpDev)) {
                    if (foundCount >= maxDevices) {
                        if (outTruncated) {
                            *outTruncated = true;
                        }
                        break;
                    }
                    outDevices[foundCount++] = httpDev;
                }
            } else {
                const bool alreadySw = containsIp(speedwireIps, swCount, cand);
                const bool alreadyMdns = containsIp(mdnsHttpIps, mdnsCount, cand);
                if (!alreadySw) {
                    LanConfig::DiscoveredDevice modDev;
                    const char* connErr = nullptr;
                    const bool modOk = probeModbusDevice(cand,
                                                         localIp,
                                                         subnetMask,
                                                         TIER2_CONNECT_TIMEOUT_MS,
                                                         TIER2_READ_TIMEOUT_MS,
                                                         false,
                                                         txIdCounter,
                                                         &modDev,
                                                         &connErr);
                    if (modOk) {
                        if (foundCount >= maxDevices) {
                            if (outTruncated) {
                                *outTruncated = true;
                            }
                            break;
                        }
                        outDevices[foundCount++] = modDev;
                    }

                    // Tier 2b: alive host without port 502 -> SolarEdge SunSpec on :1502
                    if (shouldProbeSunSpecAltPort(
                            scope,
                            modOk,
                            connErr,
                            !modOk && connErr && strcmp(connErr, "tcp_timeout") == 0 &&
                                isArpResolved(cand)) &&
                        probeSunSpecAltPort(cand, localIp, subnetMask, txIdCounter, &modDev)) {
                        if (foundCount >= maxDevices) {
                            if (outTruncated) {
                                *outTruncated = true;
                            }
                            break;
                        }
                        outDevices[foundCount++] = modDev;
                    }

                    // Tier 3b: alive host with port 502 refused (e.g. Tesla WC3,
                    // SolisEco) or non-SMA Modbus host (e.g. Fronius) -> probe :80
                    if (shouldProbeHttpAfterModbus(scope,
                                                   alreadyMdns,
                                                   modOk,
                                                   modOk ? modDev.proto : nullptr,
                                                   connErr) &&
                        (foundCount < maxDevices || !modOk)) {
                        LanConfig::DiscoveredDevice httpDev;
                        if (probeHttpDevice(cand,
                                            localIp,
                                            subnetMask,
                                            TIER3_DEEP_ALIVE_CONNECT_MS,
                                            TIER3_DEEP_READ_TIMEOUT_MS,
                                            hdrBuf,
                                            hdrCap,
                                            bodyBuf,
                                            bodyCap,
                                            &httpDev)) {
                            if (foundCount >= maxDevices) {
                                if (outTruncated) {
                                    *outTruncated = true;
                                }
                                break;
                            }
                            outDevices[foundCount++] = httpDev;
                        }
                    }
                }
            }

            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }

    if (outDurationMs) {
        *outDurationMs = millis() - scanStartMs;
    }
    return foundCount;
}

}  // namespace LanDiscovery
