#include "config.h"  // ENABLE_P1_READER - must be set before p1_reader.h
#include "p1_reader.h"
#include "p1_dispatch.h"
#include "serial_console.h"
#include "debug_logger.h"
#include "dlms_decrypt.h"
#include <HardwareSerial.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <atomic>
#include <cmath>
#include <cstdlib>

// Plan-d-io P1-dongle hardware uses Serial1 on GPIO 21/22
#define P1_UART_NUM      1
#define P1_RX_PIN        21
#define P1_TX_PIN        22
#define P1_TRIGGER_PIN   25
#define P1_BAUD_RATE     115200
#define P1_BUFFER_SIZE   2048   // telegram buffer (task stack)

// Feature flag is defined in p1_reader.h

static std::atomic<unsigned long> lastValidTelegramMs{0};
static std::atomic<bool> meterHasRecentData{false};
static StaticSemaphore_t rawTelegramMutexStorage;
static std::atomic<SemaphoreHandle_t> rawTelegramMutex{nullptr};

static void reportValidTelegram() {
  lastValidTelegramMs.store(millis());
  meterHasRecentData.store(true);
}

unsigned long P1Reader::bytesReceived = 0;
String P1Reader::lastRawTelegram = "";
unsigned long P1Reader::telegramCount = 0;
RawDebugCheckCallback P1Reader::rawDebugCallback = nullptr;
static bool p1SerialInitDone = false;

static float extractFloatValue(const String& line) {
  int startIdx = line.indexOf('(');
  int endIdx = line.indexOf('*');  // Try to find unit separator first

  // If no unit separator, look for closing parenthesis
  if (endIdx == -1) {
    endIdx = line.indexOf(')');
  }

  if (startIdx == -1 || endIdx == -1 || endIdx <= startIdx) {
    return 0.0;
  }

  String valueStr = line.substring(startIdx + 1, endIdx);
  return valueStr.toFloat();
}

// A negative result denotes a missing or malformed nonnegative measurement.
static float extractMeasurement(const String& line, const char* unitSuffix) {
  const int start = line.indexOf('(');
  const int end = line.indexOf('*');
  if (start < 0 || end <= start + 1 || !line.substring(end).equals(unitSuffix)) {
    return -1.0f;
  }

  const String value = line.substring(start + 1, end);
  const char* begin = value.c_str();
  char* next = nullptr;
  const float measurement = std::strtof(begin, &next);
  if (next == begin || next != begin + value.length() || !std::isfinite(measurement) || measurement < 0) {
    return -1.0f;
  }
  return measurement;
}

static String extractStringValue(const String& line) {
  int startIdx = line.indexOf('(');
  int endIdx = line.indexOf(')');

  if (startIdx == -1 || endIdx == -1) {
    return "";
  }

  return line.substring(startIdx + 1, endIdx);
}

static int extractIntValue(const String& line) {
  int startIdx = line.indexOf('(');
  int endIdx = line.indexOf(')');

  if (startIdx == -1 || endIdx == -1) {
    return 0;
  }

  String valueStr = line.substring(startIdx + 1, endIdx);
  return valueStr.toInt();
}

// DSMR 5.0.2 uses reflected CRC-16/ARC with initial value zero.
static uint16_t calculateCRC16(const char* data, size_t len) {
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= static_cast<uint8_t>(data[i]);
    for (int j = 0; j < 8; j++) {
      if (crc & 1) {
        crc = (crc >> 1) ^ 0xA001;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc;
}

// Validate CRC16 checksum at end of telegram
static bool validateCRC(const String& telegram) {
  int crcIdx = telegram.indexOf('!');
  if (crcIdx == -1) {
    return false;  // No CRC marker found
  }

  // Extract CRC from telegram (4 hex characters after '!')
  if (telegram.length() < crcIdx + 5) {
    return false;  // CRC not complete
  }

  String crcStr = telegram.substring(crcIdx + 1, crcIdx + 5);
  uint16_t receivedCRC = 0;

  // Parse hex CRC
  for (int i = 0; i < 4; i++) {
    char c = crcStr.charAt(i);
    uint8_t nibble = 0;
    if (c >= '0' && c <= '9') {
      nibble = c - '0';
    } else if (c >= 'A' && c <= 'F') {
      nibble = c - 'A' + 10;
    } else if (c >= 'a' && c <= 'f') {
      nibble = c - 'a' + 10;
    } else {
      return false;  // Invalid hex character
    }
    receivedCRC = (receivedCRC << 4) | nibble;
  }

  for (size_t i = crcIdx + 5; i < telegram.length(); ++i) {
    if (telegram[i] != '\r' && telegram[i] != '\n') {
      return false;
    }
  }
  return calculateCRC16(telegram.c_str(), crcIdx + 1) == receivedCRC;
}

P1Data P1Reader::parseTelegram(const String& telegram) {
  return parseTelegram(telegram, false);
}

P1Data P1Reader::parseTelegram(const String& telegram, bool authenticated) {
  P1Data data;

  // Validate telegram starts with '/'
  if (telegram.length() == 0 || telegram[0] != '/') {
    SerialConsole::println("Invalid telegram: doesn't start with '/'");
    return data;
  }

  // The encrypted DLMS path already authenticates the payload with AES-GCM.
  if (!authenticated && !validateCRC(telegram)) {
    SerialConsole::println("[P1] Telegram rejected: missing or invalid DSMR CRC");
    return data;
  }

  data.voltageL1 = data.voltageL2 = data.voltageL3 = -1.0f;
  data.currentL1 = data.currentL2 = data.currentL3 = -1.0f;
  data.powerConsumed = data.powerProduced = -1.0f;
  data.powerImportL1 = data.powerImportL2 = data.powerImportL3 = -1.0f;
  data.powerExportL1 = data.powerExportL2 = data.powerExportL3 = -1.0f;

  // Handle both \r\n and \n line endings
  String normalizedTelegram = telegram;
  normalizedTelegram.replace("\r\n", "\n");
  normalizedTelegram.replace("\r", "\n");

  int startIdx = 0;
  int endIdx = 0;
  int lineCount = 0;

  // Parse line by line
  while ((endIdx = normalizedTelegram.indexOf('\n', startIdx)) != -1 ||
         (startIdx < normalizedTelegram.length() && endIdx == -1)) {

    // Handle last line (might not end with \n)
    if (endIdx == -1) {
      endIdx = normalizedTelegram.length();
    }

    String line = normalizedTelegram.substring(startIdx, endIdx);
    line.trim();

    // Skip empty lines and CRC line
    if (line.length() == 0 || line[0] == '!') {
      startIdx = endIdx + 1;
      continue;
    }

    lineCount++;

    // Parse known OBIS codes (using indexOf for flexibility with unknown codes)
    // Verbose logging disabled - uncomment for debugging
    // SerialConsole::println("Parsing line [" + String(lineCount) + "]: " + line);

    if (line.indexOf("0-0:96.1.1(") != -1) {
      data.equipmentId = extractStringValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Equipment ID: " + data.equipmentId).c_str());
    }
    else if (line.indexOf("0-0:1.0.0(") != -1) {
      data.timestamp = extractStringValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Timestamp: " + data.timestamp).c_str());
    }
    else if (line.indexOf("0-0:96.14.0(") != -1) {
      data.tariffIndicator = extractStringValue(line).toInt();
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Tariff: " + String(data.tariffIndicator)).c_str());
    }
    else if (line.indexOf("1-0:1.8.1(") != -1 || line.indexOf("1-0:1.8.0(") != -1) {
      data.consumptionT1 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Consumption T1 (or Total): " + String(data.consumptionT1)).c_str());
    }
    else if (line.indexOf("1-0:2.8.1(") != -1 || line.indexOf("1-0:2.8.0(") != -1) {
      data.productionT1 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Production T1 (or Total): " + String(data.productionT1)).c_str());
    }
    else if (line.indexOf("1-0:1.8.2(") != -1) {
      data.consumptionT2 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Consumption T2: " + String(data.consumptionT2)).c_str());
    }
    else if (line.indexOf("1-0:1.8.3(") != -1) {
      data.consumptionT3 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Consumption T3: " + String(data.consumptionT3)).c_str());
    }
    else if (line.indexOf("1-0:1.8.4(") != -1) {
      data.consumptionT4 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Consumption T4: " + String(data.consumptionT4)).c_str());
    }
    else if (line.indexOf("1-0:1.8.5(") != -1) {
      data.consumptionT5 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Consumption T5: " + String(data.consumptionT5)).c_str());
    }
    else if (line.indexOf("1-0:2.8.2(") != -1) {
      data.productionT2 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Production T2: " + String(data.productionT2)).c_str());
    }
    else if (line.indexOf("1-0:2.8.3(") != -1) {
      data.productionT3 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Production T3: " + String(data.productionT3)).c_str());
    }
    else if (line.indexOf("1-0:2.8.4(") != -1) {
      data.productionT4 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Production T4: " + String(data.productionT4)).c_str());
    }
    else if (line.indexOf("1-0:2.8.5(") != -1) {
      data.productionT5 = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Production T5: " + String(data.productionT5)).c_str());
    }
    else if (line.indexOf("1-0:1.7.0(") != -1) {
      data.powerConsumed = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Consumed: " + String(data.powerConsumed)).c_str());
    }
    else if (line.indexOf("1-0:2.7.0(") != -1) {
      data.powerProduced = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Produced: " + String(data.powerProduced)).c_str());
    }
    else if (line.indexOf("1-0:1.4.0(") != -1) {
      data.avgDemand = extractFloatValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Avg Demand: " + String(data.avgDemand)).c_str());
    }
    else if (line.indexOf("0-0:98.1.0(") != -1) {
      data.maxDemand13M = extractFloatValue(line);
    }
    // Additional OBIS codes for complete Fluvius meter support
    else if (line.indexOf("0-0:96.1.4(") != -1) {
      data.meterModel = extractStringValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Meter Model: " + data.meterModel).c_str());
    }
    else if (line.indexOf("1-0:94.32.1(") != -1) {
      data.meterVersion = extractStringValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Meter Version: " + data.meterVersion).c_str());
    }
    else if (line.indexOf("0-0:96.1.2(") != -1) {
      data.secondId = extractStringValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Second ID: " + data.secondId).c_str());
    }
    else if (line.indexOf("0-0:96.13.0(") != -1) {
      data.textMessage = extractStringValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Text Message: " + data.textMessage).c_str());
    }
    // Voltage readings (3 phases)
    else if (line.indexOf("1-0:32.7.0(") != -1) {
      data.voltageL1 = extractMeasurement(line, "*V)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Voltage L1: " + String(data.voltageL1) + " V").c_str());
    }
    else if (line.indexOf("1-0:52.7.0(") != -1) {
      data.voltageL2 = extractMeasurement(line, "*V)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Voltage L2: " + String(data.voltageL2) + " V").c_str());
    }
    else if (line.indexOf("1-0:72.7.0(") != -1) {
      data.voltageL3 = extractMeasurement(line, "*V)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Voltage L3: " + String(data.voltageL3) + " V").c_str());
    }
    // Current readings (3 phases)
    else if (line.indexOf("1-0:31.7.0(") != -1) {
      data.currentL1 = extractMeasurement(line, "*A)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Current L1: " + String(data.currentL1) + " A").c_str());
    }
    else if (line.indexOf("1-0:51.7.0(") != -1) {
      data.currentL2 = extractMeasurement(line, "*A)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Current L2: " + String(data.currentL2) + " A").c_str());
    }
    else if (line.indexOf("1-0:71.7.0(") != -1) {
      data.currentL3 = extractMeasurement(line, "*A)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Current L3: " + String(data.currentL3) + " A").c_str());
    }
    // Power readings (3 phases) - ISk5/Fluvius specific
    else if (line.indexOf("1-0:61.7.0(") != -1) {
      data.powerImportL3 = extractMeasurement(line, "*kW)");  // L3 import
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Import L3: " + String(data.powerImportL3) + " kW").c_str());
    }
    // Power import per phase (kW)
    else if (line.indexOf("1-0:21.7.0(") != -1) {
      data.powerImportL1 = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Import L1: " + String(data.powerImportL1) + " kW").c_str());
    }
    else if (line.indexOf("1-0:41.7.0(") != -1) {
      data.powerImportL2 = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Import L2: " + String(data.powerImportL2) + " kW").c_str());
    }
    // Power export per phase (kW) - for solar production
    else if (line.indexOf("1-0:22.7.0(") != -1) {
      data.powerExportL1 = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Export L1: " + String(data.powerExportL1) + " kW").c_str());
    }
    else if (line.indexOf("1-0:42.7.0(") != -1) {
      data.powerExportL2 = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Export L2: " + String(data.powerExportL2) + " kW").c_str());
    }
    else if (line.indexOf("1-0:62.7.0(") != -1) {
      data.powerExportL3 = extractMeasurement(line, "*kW)");
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Power Export L3: " + String(data.powerExportL3) + " kW").c_str());
    }
    // Switch position
    else if (line.indexOf("0-0:96.3.10(") != -1) {
      data.switchPosition = extractIntValue(line);
      LOG_DEBUG(MODULE_P1, "%s", ("  -> Switch Position: " + String(data.switchPosition)).c_str());
    }
    // Extended Data (Luxembourg/Smarty)
    else if (line.indexOf("1-0:3.8.0(") != -1) {
      data.reactiveImportQ1 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:4.8.0(") != -1) {
      data.reactiveExportQ4 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:3.7.0(") != -1) {
      data.reactivePowerQ1 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:4.7.0(") != -1) {
      data.reactivePowerQ4 = extractFloatValue(line);
    }
    else if (line.indexOf("0-0:17.0.0(") != -1) {
      data.apparentPowerLimit = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:9.7.0(") != -1) {
      data.apparentPowerImport = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:10.7.0(") != -1) {
      data.apparentPowerExport = extractFloatValue(line);
    }
    else if (line.indexOf("1-1:31.4.0(") != -1 || line.indexOf("1-0:31.4.0(") != -1) {
      data.currentLimit = extractFloatValue(line);
    }
    else if (line.indexOf("0-0:96.7.21(") != -1) {
      data.powerFailureCount = extractIntValue(line);
    }
    else if (line.indexOf("1-0:32.32.0(") != -1) {
      data.voltageSagsL1 = extractIntValue(line);
    }
    else if (line.indexOf("1-0:52.32.0(") != -1) {
      data.voltageSagsL2 = extractIntValue(line);
    }
    else if (line.indexOf("1-0:72.32.0(") != -1) {
      data.voltageSagsL3 = extractIntValue(line);
    }
    else if (line.indexOf("1-0:32.36.0(") != -1) {
      data.voltageSwellsL1 = extractIntValue(line);
    }
    else if (line.indexOf("1-0:52.36.0(") != -1) {
      data.voltageSwellsL2 = extractIntValue(line);
    }
    else if (line.indexOf("1-0:72.36.0(") != -1) {
      data.voltageSwellsL3 = extractIntValue(line);
    }
    else if (line.indexOf("1-0:23.7.0(") != -1) {
      data.reactivePowerQ1L1 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:43.7.0(") != -1) {
      data.reactivePowerQ1L2 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:63.7.0(") != -1) {
      data.reactivePowerQ1L3 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:24.7.0(") != -1) {
      data.reactivePowerQ4L1 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:44.7.0(") != -1) {
      data.reactivePowerQ4L2 = extractFloatValue(line);
    }
    else if (line.indexOf("1-0:64.7.0(") != -1) {
      data.reactivePowerQ4L3 = extractFloatValue(line);
    }
    // Max demand with timestamp (format: 1-0:1.6.0(timestamp)(value*kW))
    else if (line.indexOf("1-0:1.6.0(") != -1) {
      // Extract timestamp: between first '(' and first ')'
      int firstParen = line.indexOf('(');
      int firstClose = line.indexOf(')', firstParen);
      // Extract value: between second '(' and '*' before 'kW'
      int secondParen = line.indexOf('(', firstClose);
      int starIdx = line.indexOf('*', secondParen);

      if (firstParen != -1 && firstClose != -1) {
        data.maxDemandTimestamp = line.substring(firstParen + 1, firstClose);
        LOG_DEBUG(MODULE_P1, "%s", ("  -> Max Demand Timestamp: " + data.maxDemandTimestamp).c_str());
      }
      if (secondParen != -1 && starIdx != -1) {
        String valueStr = line.substring(secondParen + 1, starIdx);
        data.maxDemandMonth = valueStr.toFloat();
        LOG_DEBUG(MODULE_P1, "%s", ("  -> Max Demand Value: " + String(data.maxDemandMonth) + " kW").c_str());
      }
    }
    // Unknown OBIS codes - log for debugging (max 20 unique codes per telegram to avoid spam)
    else if (line.length() > 0 && lineCount <= 20) {
      // Check if it looks like an OBIS code (contains ':' and '(')
      if (line.indexOf(':') != -1 && line.indexOf('(') != -1) {
        LOG_DEBUG(MODULE_P1, "%s", ("  -> UNPARSED: " + line).c_str());
      }
    }

    startIdx = endIdx + 1;

    // Safety check: prevent infinite loop
    if (lineCount > 100) {
      SerialConsole::println("Warning: Telegram has more than 100 lines, stopping parse");
      break;
    }
  }

  // Calculate total current from individual phases
  data.currentTotal = max(0.0f, data.currentL1) + max(0.0f, data.currentL2) + max(0.0f, data.currentL3);
  if (data.currentTotal > 0) {
    LOG_DEBUG(MODULE_P1, "%s", ("  -> Total Current: " + String(data.currentTotal) + " A").c_str());
  }

  // Meter identity and timestamp alone do not demonstrate usable measurements.
  bool hasAnyData = (data.consumptionT1 > 0 || data.consumptionT2 > 0 ||
                     data.productionT1 > 0 || data.productionT2 > 0 ||
                     data.voltageL1 >= 0 || data.voltageL2 >= 0 || data.voltageL3 >= 0 ||
                     data.currentL1 >= 0 || data.currentL2 >= 0 || data.currentL3 >= 0 ||
                     data.powerConsumed >= 0 || data.powerProduced >= 0 ||
                     data.powerImportL1 >= 0 || data.powerImportL2 >= 0 || data.powerImportL3 >= 0 ||
                     data.powerExportL1 >= 0 || data.powerExportL2 >= 0 || data.powerExportL3 >= 0);

  if (!hasAnyData) {
    SerialConsole::println("Warning: Telegram parsed but no data found");
  } else {
    LOG_DEBUG(MODULE_P1, "%s", ("Parsed - Equipment: " + data.equipmentId + " T1: " + String(data.consumptionT1) + " T2: " + String(data.consumptionT2)).c_str());
  }

  data.valid = hasAnyData;
  return data;
}

void P1Reader::p1ReaderTask(void* pvParameters) {
  SerialConsole::println("[P1 Task] Starting (waiting for Serial1 init from main loop)...");
  while (!p1SerialInitDone) {
    vTaskDelay(500 / portTICK_PERIOD_MS);
  }
  SerialConsole::println("P1 reader task started");

  static char telegram[P1_BUFFER_SIZE];
  int telegramLen = 0;
  bool receiving = false;
  unsigned long lastCharTime = 0;
  const unsigned long TELEGRAM_TIMEOUT = 5000;  // 5 second timeout

  while (true) {
    if (meterHasRecentData.load() && !isConnected()) {
      meterHasRecentData.store(false);
      SerialConsole::println("[P1] No valid meter data for more than 10 seconds");
    }

    // Feed watchdog frequently but check serial more aggressively
    yield();

    // BINARY SNIFFER MODE: If raw debug mode is active, capture all bytes as hex
    if (rawDebugCallback && rawDebugCallback()) {
      static uint8_t binaryBuffer[P1_BUFFER_SIZE];
      int snifferLen = 0;
      unsigned long snifferStartTime = millis();
      const unsigned long SNIFFER_TIMEOUT = 100;  // 100ms timeout to detect end of burst

      // Read initial burst
      while (Serial1.available() > 0 && snifferLen < P1_BUFFER_SIZE) {
        binaryBuffer[snifferLen++] = Serial1.read();
        bytesReceived++;
      }

      // If we captured something, wait for burst to complete
      if (snifferLen > 0) {
        bool burstComplete = false;
        while (!burstComplete && snifferLen < P1_BUFFER_SIZE) {
          if (Serial1.available() > 0) {
            binaryBuffer[snifferLen++] = Serial1.read();
            bytesReceived++;
            snifferStartTime = millis();  // Reset timeout on new data
          } else if (millis() - snifferStartTime > SNIFFER_TIMEOUT) {
            burstComplete = true;  // No data for 100ms, burst complete
          } else {
            vTaskDelay(5 / portTICK_PERIOD_MS);  // Small delay
            yield();
          }
        }

        // Convert binary buffer to hex string for logging/MQTT
        String hexString = "";
        hexString.reserve(snifferLen * 2 + 1);
        char hexByte[3];
        for (int i = 0; i < snifferLen; i++) {
          sprintf(hexByte, "%02X", binaryBuffer[i]);
          hexString += hexByte;
        }

        SerialConsole::println("[SNIFFER] Captured " + String(snifferLen) + " bytes");
        SerialConsole::println("[SNIFFER] Hex: " + hexString.substring(0, 64) + "...");

        // Always store and publish raw hex for raw debug mode
        storeRawTelegram(hexString);
        telegramCount++;

        // Check if this is an encrypted DLMS frame (starts with 0xDB)
        if (DLMSDecrypt::isEncrypted(binaryBuffer, snifferLen)) {
          SerialConsole::println("[DLMS] Encrypted frame detected (0xDB), attempting decryption...");

          // Load decryption key from NVS
          nvs_handle_t h;
          String decryptionKey = "";
          if (nvs_open("openwatt", NVS_READONLY, &h) == ESP_OK) {
            size_t keyLen = 0;
            if (nvs_get_str(h, NVS_KEY_CREOS_KEY, NULL, &keyLen) == ESP_OK && keyLen > 0) {
              char* keyBuf = (char*)malloc(keyLen);
              if (keyBuf && nvs_get_str(h, NVS_KEY_CREOS_KEY, keyBuf, &keyLen) == ESP_OK) {
                decryptionKey = String(keyBuf);
              }
              free(keyBuf);
            }
            nvs_close(h);
          }

          if (decryptionKey.length() == 0) {
            SerialConsole::println("[DLMS] Error: No decryption key configured. Use MQTT command: {\"cmd\":\"set_key\",\"key\":\"...\"}");
            // Still publish the raw hex even without key
            P1Data snifferData;
            snifferData.valid = false;
            snifferData.newTelegram = true;
            onP1DataReceived(snifferData);
          } else {
            // Decrypt the frame
            static uint8_t plaintextBuffer[P1_BUFFER_SIZE];
            size_t plaintextLen = 0;

            bool decryptOk = DLMSDecrypt::decrypt(
              binaryBuffer,
              snifferLen,
              decryptionKey,
              plaintextBuffer,
              P1_BUFFER_SIZE,
              &plaintextLen
            );

            if (decryptOk && plaintextLen > 0) {
              // Convert plaintext to String and parse as normal P1 telegram
              String decryptedTelegram = "";
              decryptedTelegram.reserve(plaintextLen + 1);
              for (size_t i = 0; i < plaintextLen; i++) {
                decryptedTelegram += (char)plaintextBuffer[i];
              }

              SerialConsole::println("[DLMS] Decrypted telegram length: " + String(plaintextLen));
              SerialConsole::println("[DLMS] First 100 chars: " + decryptedTelegram.substring(0, 100));

              // Parse the decrypted telegram
              P1Data data = parseTelegram(decryptedTelegram, true);

              if (data.valid) {
                reportValidTelegram();
                SerialConsole::println("[DLMS] ✅ Successfully parsed decrypted telegram!");
                // Publish both: raw hex via snifferData + parsed data via onP1DataReceived
                P1Data snifferData;
                snifferData.valid = false;
                snifferData.newTelegram = true;
                onP1DataReceived(snifferData);  // Publishes raw hex
                onP1DataReceived(data);          // Publishes parsed data
              } else {
                SerialConsole::println("[DLMS] Error: Decrypted telegram is not valid DSMR format");
                // Still publish raw hex even if parsing failed
                P1Data snifferData;
                snifferData.valid = false;
                snifferData.newTelegram = true;
                onP1DataReceived(snifferData);
              }
            } else {
              SerialConsole::println("[DLMS] Decryption failed - check if key is correct");
              // Still publish raw hex even if decryption failed
              P1Data snifferData;
              snifferData.valid = false;
              snifferData.newTelegram = true;
              onP1DataReceived(snifferData);
            }
          }
        } else {
          // Not encrypted, just publish the hex string (for raw debug mode)
          P1Data snifferData;
          snifferData.valid = false;  // Mark as invalid so it won't be parsed
          snifferData.newTelegram = true;
          onP1DataReceived(snifferData);
        }

        // Reset state
        receiving = false;
        telegramLen = 0;
      }

      // Small delay before next sniff
      vTaskDelay(50 / portTICK_PERIOD_MS);
      continue;  // Skip normal telegram parsing
    }

    // Read all available bytes in a tight loop (don't delay between bytes)
    while (Serial1.available() > 0) {
      const uint8_t c = Serial1.read();
      bytesReceived++;
      lastCharTime = millis();

      // Check for encrypted DLMS frame (0xDB) or plaintext DSMR frame ('/')
      if (c == 0xDB && !receiving) {
        // Encrypted Luxembourg meter detected!
        SerialConsole::println("[DLMS] Encrypted frame detected (0xDB), reading binary frame...");

        // Switch to binary mode - buffer the entire encrypted frame
        static uint8_t encryptedBuffer[P1_BUFFER_SIZE];
        encryptedBuffer[0] = 0xDB;
        int encryptedLen = 1;
        unsigned long binaryStartTime = millis();
        const unsigned long BINARY_TIMEOUT = 200;  // 200ms timeout for encrypted frame

        // Read the entire encrypted frame
        bool frameComplete = false;
        while (!frameComplete && encryptedLen < P1_BUFFER_SIZE) {
          if (Serial1.available() > 0) {
            encryptedBuffer[encryptedLen++] = Serial1.read();
            bytesReceived++;
            binaryStartTime = millis();  // Reset timeout on new data
          } else if (millis() - binaryStartTime > BINARY_TIMEOUT) {
            frameComplete = true;  // No data for 200ms, frame complete
          } else {
            vTaskDelay(5 / portTICK_PERIOD_MS);
            yield();
          }
        }

        SerialConsole::println("[DLMS] Captured encrypted frame: " + String(encryptedLen) + " bytes");

        // Load decryption key from NVS
        nvs_handle_t h;
        String decryptionKey = "";
        if (nvs_open("openwatt", NVS_READONLY, &h) == ESP_OK) {
          size_t keyLen = 0;
          if (nvs_get_str(h, NVS_KEY_CREOS_KEY, NULL, &keyLen) == ESP_OK && keyLen > 0) {
            char* keyBuf = (char*)malloc(keyLen);
            if (keyBuf && nvs_get_str(h, NVS_KEY_CREOS_KEY, keyBuf, &keyLen) == ESP_OK) {
              decryptionKey = String(keyBuf);
            }
            free(keyBuf);
          }
          nvs_close(h);
        }

        if (decryptionKey.length() == 0) {
          SerialConsole::println("[DLMS] Error: No decryption key configured. Use MQTT: {\"cmd\":\"set_key\",\"key\":\"...\"}");
        } else {
          // Log key status (first 8 chars + length for debugging)
          String keyPreview = decryptionKey.substring(0, 8) + "..." + " (length: " + String(decryptionKey.length()) + ")";
          SerialConsole::println("[DLMS] Using decryption key: " + keyPreview);

          // Decrypt the frame
          static uint8_t plaintextBuffer[P1_BUFFER_SIZE];
          size_t plaintextLen = 0;

          bool decryptOk = DLMSDecrypt::decrypt(
            encryptedBuffer,
            encryptedLen,
            decryptionKey,
            plaintextBuffer,
            P1_BUFFER_SIZE,
            &plaintextLen
          );

          if (decryptOk && plaintextLen > 0) {
            // Convert plaintext to String and parse
            String decryptedTelegram = "";
            decryptedTelegram.reserve(plaintextLen + 1);
            for (size_t i = 0; i < plaintextLen; i++) {
              decryptedTelegram += (char)plaintextBuffer[i];
            }

            telegramCount++;
            storeRawTelegram(decryptedTelegram);

            P1Data data = parseTelegram(decryptedTelegram, true);

            if (data.valid) {
              reportValidTelegram();
              if (telegramCount % 10 == 0) {
                SerialConsole::println("[DLMS] ✅ Telegram #" + String(telegramCount) + " decrypted and parsed successfully");
              }
              onP1DataReceived(data);
            } else {
              SerialConsole::println("[DLMS] Error: Decrypted telegram is not valid DSMR format");
            }
          } else {
            SerialConsole::println("[DLMS] Decryption failed - check if key is correct");
          }
        }

        receiving = false;
        telegramLen = 0;
        continue;  // Skip normal processing
      }
      else if (c == '/') {
        // Start of new plaintext telegram
        if (!receiving) {
          // Log timestamp when new telegram starts
          unsigned long now = millis();
          static unsigned long lastTelegramTime = 0;
          if (lastTelegramTime > 0) {
            unsigned long interval = now - lastTelegramTime;
            LOG_DEBUG(MODULE_P1, "%s", ("[P1] New telegram started. Interval since last: " + String(interval) + "ms").c_str());
          }
          lastTelegramTime = now;
        }
        receiving = true;
        telegramLen = 0;
        telegram[0] = '/';
        telegram[1] = '\0';
        telegramLen = 1;
      }
      else if (receiving && telegramLen < P1_BUFFER_SIZE - 2) {
        telegram[telegramLen++] = c;
        telegram[telegramLen] = '\0';

        if (c == '!') {
          // Read CRC (4 hex characters) - with timeout protection
          unsigned long crcStartTime = millis();
          const unsigned long CRC_TIMEOUT = 1000;  // 1 second timeout for CRC

          for (int i = 0; i < 4 && telegramLen < P1_BUFFER_SIZE - 2; i++) {
            // Wait for data with timeout
            while (!Serial1.available() && (millis() - crcStartTime < CRC_TIMEOUT)) {
              yield();
              vTaskDelay(10 / portTICK_PERIOD_MS);
            }

            if (Serial1.available()) {
              telegram[telegramLen++] = Serial1.read();
              telegram[telegramLen] = '\0';
            } else {
              // Timeout reading CRC
              SerialConsole::println("ERROR: Timeout reading CRC");
              receiving = false;
              telegramLen = 0;
              telegram[0] = '\0';
              break;
            }
          }

          if (receiving && telegramLen > 5) {
            // Complete telegram received, validate and parse
            telegramCount++;
            String telegramStr = String(telegram);
            storeRawTelegram(telegramStr);  // Keep rejected frames available for diagnosis.

            P1Data data = parseTelegram(telegramStr);

            if (data.valid) {
              reportValidTelegram();
              // Only log every 10th telegram to reduce spam (update ~10 seconds)
              if (telegramCount % 10 == 0) {
                SerialConsole::println("[P1] Telegram #" + String(telegramCount) + " received (" + String(telegramLen) + " bytes), data valid");
              }
              onP1DataReceived(data);
            } else {
              SerialConsole::println("[P1] Telegram #" + String(telegramCount) + " invalid");
            }
          }

          receiving = false;
          telegramLen = 0;
          telegram[0] = '\0';
        }
      } else if (receiving && telegramLen >= P1_BUFFER_SIZE - 2) {
        // Buffer overflow protection
        SerialConsole::println("ERROR: Telegram buffer overflow! Max size: " + String(P1_BUFFER_SIZE));
        receiving = false;
        telegramLen = 0;
        telegram[0] = '\0';
      }
    }

    // Small delay when no data available to prevent task spinning
    if (Serial1.available() == 0) {
      vTaskDelay(5 / portTICK_PERIOD_MS);  // Only 5ms delay when idle
    }

    // Timeout handling - if we're receiving but no data for 5 seconds, reset
    if (receiving && lastCharTime > 0) {
      unsigned long now = millis();
      unsigned long elapsed = now - lastCharTime;

      if (elapsed > TELEGRAM_TIMEOUT) {
        SerialConsole::println("ERROR: Telegram timeout (" + String(elapsed) + "ms) - resetting");
        receiving = false;
        telegramLen = 0;
        telegram[0] = '\0';
        lastCharTime = 0;
      }
    }

  }
}

void P1Reader::begin() {
  #if ENABLE_P1_READER
    rawTelegramMutex.store(xSemaphoreCreateMutexStatic(&rawTelegramMutexStorage));
    // Setup trigger pin for continuous meter reading (HIGH = continuous mode)
    pinMode(P1_TRIGGER_PIN, OUTPUT);
    digitalWrite(P1_TRIGGER_PIN, HIGH);
    SerialConsole::println("P1 trigger pin (GPIO 25) set to HIGH for continuous mode");
    delay(100);  // Give meter time to wake up

    // Deferred init: task does Serial1.setRxBufferSize/begin() after 4s to avoid WDT in setup()
    SerialConsole::println("Creating P1 reader task (Serial1 init deferred)...");
    BaseType_t taskResult = xTaskCreate(
      p1ReaderTask,
      "P1_Reader",
      8192,
      NULL,
      3,
      NULL
    );

    if (taskResult == pdPASS) {
      SerialConsole::println("P1 reader task created");
    } else {
      SerialConsole::println("Failed to create P1 reader task!");
    }
  #else
    SerialConsole::println("P1 UART disabled (ENABLE_P1_READER=0)");
  #endif
}

void P1Reader::loop() {
  #if ENABLE_P1_READER
    if (p1SerialInitDone) return;
    static unsigned long lastCheck = 0;
    if (lastCheck == 0) lastCheck = millis();
    if (millis() - lastCheck < 5000) return;
    lastCheck = millis();
    SerialConsole::println("[P1] Serial1 init from main loop (GPIO 21/22, 115200)...");
    // Initialize Serial1 with larger RX buffer to prevent overflow at 115200 baud
    Serial1.setRxBufferSize(2 * P1_BUFFER_SIZE);
    Serial1.begin(P1_BAUD_RATE, SERIAL_8N1, P1_RX_PIN, P1_TX_PIN);
    delay(100);
    p1SerialInitDone = true;
    SerialConsole::println("[P1] Serial1 ready.");
  #endif
}

bool P1Reader::isConnected() {
  if (!meterHasRecentData.load()) return false;
  const unsigned long lastValid = lastValidTelegramMs.load();
  return millis() - lastValid <= DATA_TIMEOUT_MS;
}

unsigned long P1Reader::getBytesReceived() {
  return bytesReceived;
}

String P1Reader::getLastRawTelegram() {
  const SemaphoreHandle_t mutex = rawTelegramMutex.load();
  if (!mutex) return String();
  xSemaphoreTake(mutex, portMAX_DELAY);
  const String telegram = lastRawTelegram;
  xSemaphoreGive(mutex);
  return telegram;
}

void P1Reader::storeRawTelegram(const String& telegram) {
  const SemaphoreHandle_t mutex = rawTelegramMutex.load();
  xSemaphoreTake(mutex, portMAX_DELAY);
  lastRawTelegram = telegram;
  xSemaphoreGive(mutex);
}

unsigned long P1Reader::getTelegramCount() {
  return telegramCount;
}

void P1Reader::setRawDebugCallback(RawDebugCheckCallback callback) {
  rawDebugCallback = callback;
}
