#ifndef BOARD_H
#define BOARD_H

// Per-board pin map and capabilities. Select a board with a -DHW_* build flag;
// the default is the original M5Stack Atom based dongle.

#if defined(HW_P1M5_S3)
// ESP32-S3 (8 MB flash) with W5500 Ethernet (RJ45).
#define P1_RX_PIN 4
#define P1_TX_PIN -1  // Not wired. The P1 request line is held on by hardware.
#define BOARD_HAS_P1_TRIGGER 0
#define BOARD_HAS_LED 0
#define BOARD_HAS_ETHERNET 1

#define ETH_SPI_MOSI_PIN 11
#define ETH_SPI_MISO_PIN 13
#define ETH_SPI_SCK_PIN 12
#define ETH_SPI_CS_PIN 10
#define ETH_INT_PIN 14
#define ETH_RST_PIN 15
#define ETH_SPI_CLOCK_HZ (10 * 1000 * 1000)

#else
// M5Stack Atom (ESP32), pin-compatible with the plan-d-io P1-dongle.
#define P1_RX_PIN 21
#define P1_TX_PIN 22
#define P1_TRIGGER_PIN 25
#define BOARD_HAS_P1_TRIGGER 1
#define LED_PIN 27
#define BOARD_HAS_LED 1
#define BOARD_HAS_ETHERNET 0
#endif

#endif
