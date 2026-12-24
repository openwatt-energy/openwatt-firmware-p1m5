#ifndef LAN_DISCOVERY_POLICY_H
#define LAN_DISCOVERY_POLICY_H

#include <errno.h>
#include <stdint.h>
#include <string.h>

namespace LanDiscovery {

static constexpr uint16_t POLL_CONNECT_TIMEOUT_MS = 1500u;
static constexpr uint16_t POLL_READ_TIMEOUT_MS = 1500u;
static constexpr uint16_t TIER1_CONNECT_TIMEOUT_MS = 1000u;
static constexpr uint16_t TIER1_READ_TIMEOUT_MS = 1000u;
static constexpr uint16_t TIER2_CONNECT_TIMEOUT_MS = 200u;
static constexpr uint16_t TIER2_READ_TIMEOUT_MS = 1000u;
static constexpr uint16_t TIER3_FAST_CONNECT_TIMEOUT_MS = 500u;
static constexpr uint16_t TIER3_FAST_READ_TIMEOUT_MS = 1200u;
static constexpr uint16_t TIER3_DEEP_CONNECT_TIMEOUT_MS = 200u;
static constexpr uint16_t TIER3_DEEP_ALIVE_CONNECT_MS = 300u;
static constexpr uint16_t TIER3_DEEP_READ_TIMEOUT_MS = 1200u;
static constexpr uint16_t ALT_PORT_CONNECT_TIMEOUT_MS = 300u;
static constexpr uint16_t ALT_PORT_READ_TIMEOUT_MS = 2000u;
static constexpr uint32_t DEEP_SCAN_MAX_DURATION_MS = 60000u;

enum class ScanScope : uint8_t {
    All = 0,
    Modbus = 1,
    Http = 2,
};

enum class TcpConnectOutcome : uint8_t {
    Connected = 0,
    Refused = 1,
    Timeout = 2,
};

// Classifies a non-blocking TCP connect() + select() + getsockopt(SO_ERROR)
// result without any elapsed-time heuristic. Wi-Fi DTIM devices returning
// ECONNREFUSED after >100 ms wake-up are classified as Refused, whereas
// select()==0, ETIMEDOUT, EHOSTUNREACH, and ENETUNREACH are Timeout.
inline TcpConnectOutcome classifyConnectResult(int connectRet,
                                               int connectErrno,
                                               int selectRet,
                                               int getsockoptRet,
                                               int soError) {
    if (connectRet == 0) {
        return TcpConnectOutcome::Connected;
    }
    if (connectErrno != EINPROGRESS) {
        return (connectErrno == ECONNREFUSED) ? TcpConnectOutcome::Refused
                                              : TcpConnectOutcome::Timeout;
    }
    if (selectRet <= 0 || getsockoptRet < 0) {
        return TcpConnectOutcome::Timeout;
    }
    if (soError == 0) {
        return TcpConnectOutcome::Connected;
    }
    return (soError == ECONNREFUSED) ? TcpConnectOutcome::Refused
                                     : TcpConnectOutcome::Timeout;
}

inline const char* connectOutcomeToError(TcpConnectOutcome outcome) {
    switch (outcome) {
        case TcpConnectOutcome::Connected:
            return "";
        case TcpConnectOutcome::Refused:
            return "tcp_refused";
        case TcpConnectOutcome::Timeout:
        default:
            return "tcp_timeout";
    }
}

// Determines whether Tier 3b should probe HTTP port 80 after Tier 2 Modbus
// port 502 probing in a deep scan.
inline bool shouldProbeHttpAfterModbus(ScanScope scope,
                                       bool alreadyMdns,
                                       bool modbusOk,
                                       const char* modbusProto,
                                       const char* connErr) {
    if (scope != ScanScope::All || alreadyMdns) {
        return false;
    }
    if (modbusOk) {
        return !modbusProto || strcmp(modbusProto, "sma") != 0;
    }
    return connErr != nullptr && strcmp(connErr, "tcp_refused") == 0;
}

// Determines whether a deep scan should try the SolarEdge SunSpec port (1502)
// after port 502 failed. Limited to hosts proven alive (502 refused, or 502
// silently dropped but ARP resolved) so absent IPs cost no extra scan time.
inline bool shouldProbeSunSpecAltPort(ScanScope scope,
                                      bool modbusOk,
                                      const char* connErr,
                                      bool arpResolved) {
    if (scope == ScanScope::Http || modbusOk || connErr == nullptr) {
        return false;
    }
    if (strcmp(connErr, "tcp_refused") == 0) {
        return true;
    }
    return strcmp(connErr, "tcp_timeout") == 0 && arpResolved;
}

// Non-blocking TCP connect state machine shared by ESP32 lwIP and native tests.
// Guarantees ops.closeSocket(fd) on every failure path and returns the open fd
// via *outFd on TcpConnectOutcome::Connected.
template <typename SocketOps>
inline TcpConnectOutcome connectNonBlockingSocket(const SocketOps& ops,
                                                  uint32_t targetIpHostOrder,
                                                  uint16_t port,
                                                  uint16_t connectTimeoutMs,
                                                  int* outFd) {
    if (outFd) {
        *outFd = -1;
    }

    const int fd = ops.createSocket();
    if (fd < 0) {
        return TcpConnectOutcome::Timeout;
    }

    if (!ops.setNonBlocking(fd, true)) {
        ops.closeSocket(fd);
        return TcpConnectOutcome::Timeout;
    }

    int connectErrno = 0;
    const int connectRet = ops.connectIpv4(fd, targetIpHostOrder, port, &connectErrno);

    int selectRet = 0;
    int getsockoptRet = 0;
    int soError = 0;
    if (connectRet < 0 && connectErrno == EINPROGRESS) {
        selectRet = ops.selectWritable(fd, connectTimeoutMs);
        if (selectRet > 0) {
            getsockoptRet = ops.getSocketError(fd, &soError);
        }
    }

    const TcpConnectOutcome outcome = classifyConnectResult(
        connectRet, connectErrno, selectRet, getsockoptRet, soError);
    if (outcome != TcpConnectOutcome::Connected) {
        ops.closeSocket(fd);
        return outcome;
    }

    if (!ops.configureConnectedSocket(fd, connectTimeoutMs)) {
        ops.closeSocket(fd);
        return TcpConnectOutcome::Timeout;
    }

    if (outFd) {
        *outFd = fd;
    } else {
        ops.closeSocket(fd);
    }
    return TcpConnectOutcome::Connected;
}

}  // namespace LanDiscovery

#endif
