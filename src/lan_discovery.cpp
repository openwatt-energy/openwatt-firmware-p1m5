#include "lan_discovery.h"

#include <Arduino.h>
#include <WiFiUdp.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>
#include <string.h>

#include "debug_logger.h"
#include "lan_security.h"
#include "lan_speedwire_codec.h"

namespace LanDiscovery {

namespace {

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

}  // namespace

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

    const uint32_t startMs = millis();
    if (!client.connect(hostOrderToIp(targetIp), port, connectTimeoutMs)) {
        const uint32_t elapsed = millis() - startMs;
        client.stop();
        if (outErr) {
            *outErr = (elapsed < (connectTimeoutMs / 2u)) ? "tcp_refused" : "tcp_timeout";
        }
        return false;
    }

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
        while (pktLen > 0) {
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

bool probeModbusDevice(uint32_t targetIp,
                       uint32_t localIp,
                       uint32_t subnetMask,
                       uint16_t connectTimeoutMs,
                       uint16_t readTimeoutMs,
                       bool fromSpeedwire,
                       uint16_t* txIdCounter,
                       LanConfig::DiscoveredDevice* out) {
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
        if (fromSpeedwire) {
            snprintf(out->proto, sizeof(out->proto), "%s", "sma");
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

    // If Unit 3 caused a timeout/close on a non-SMA device, reconnect cleanly for SunSpec
    if (!socketHealthy) {
        client.stop();
        socketHealthy = connectTarget(client,
                                      targetIp,
                                      LanConfig::DEFAULT_PORT,
                                      localIp,
                                      subnetMask,
                                      connectTimeoutMs,
                                      &err);
    }

    // Probe SunSpec Unit 126: reg 40000..40001 == "SunS"
    bool isSunSpec = false;
    if (socketHealthy) {
        uint16_t sunWords[2] = {0u, 0u};
        uint8_t exCode = 0u;
        st = readRegisters(client,
                           txIdCounter,
                           LanSpeedwireCodec::SUNSPEC_UNIT_ID,
                           LanModbusCodec::FC_READ_HOLDING,
                           LanSpeedwireCodec::SUNSPEC_REG_MAGIC,
                           2u,
                           readTimeoutMs,
                           sunWords,
                           &exCode);
        if (st == LanModbusCodec::Status::Ok &&
            LanSpeedwireCodec::isSunSpecMagic(sunWords[0], sunWords[1])) {
            isSunSpec = true;
        }
    }

    client.stop();

    out->modbus = true;
    if (isSma || fromSpeedwire) {
        snprintf(out->proto, sizeof(out->proto), "%s", "sma");
        out->unit_id = LanSpeedwireCodec::SMA_UNIT_ID;
        out->has_sunspec = true;
        out->sunspec = isSunSpec;
    } else if (isSunSpec) {
        snprintf(out->proto, sizeof(out->proto), "%s", "sunspec");
        out->unit_id = LanSpeedwireCodec::SUNSPEC_UNIT_ID;
        out->has_sunspec = true;
        out->sunspec = true;
    } else {
        snprintf(out->proto, sizeof(out->proto), "%s", "modbus_tcp");
        out->unit_id = 0u;
        out->has_sunspec = false;
    }
    return true;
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
                uint32_t localIp,
                uint32_t subnetMask,
                uint16_t* txIdCounter,
                LanConfig::DiscoveredDevice* outDevices,
                uint8_t maxDevices,
                bool* outTruncated,
                uint32_t* outDurationMs,
                const volatile bool* abortFlag) {
    const uint32_t scanStartMs = millis();
    if (outTruncated) {
        *outTruncated = false;
    }

    uint32_t speedwireIps[LanConfig::MAX_DISCOVERED_DEVICES];
    const uint8_t swCount = discoverSpeedwireIps(
        localIp, subnetMask, speedwireIps, LanConfig::MAX_DISCOVERED_DEVICES, abortFlag);

    uint8_t foundCount = 0u;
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
            if (containsIp(speedwireIps, swCount, cand)) {
                continue;
            }

            LanConfig::DiscoveredDevice dev;
            if (probeModbusDevice(cand,
                                  localIp,
                                  subnetMask,
                                  TIER2_CONNECT_TIMEOUT_MS,
                                  TIER2_READ_TIMEOUT_MS,
                                  false,
                                  txIdCounter,
                                  &dev)) {
                if (foundCount >= maxDevices) {
                    if (outTruncated) {
                        *outTruncated = true;
                    }
                    break;
                }
                outDevices[foundCount++] = dev;
            }

            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    if (outDurationMs) {
        *outDurationMs = millis() - scanStartMs;
    }
    return foundCount;
}

}  // namespace LanDiscovery
