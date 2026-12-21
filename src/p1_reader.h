#ifndef P1_READER_H
#define P1_READER_H

#include <Arduino.h>

// Feature flag - define before including this header if needed
#ifndef ENABLE_P1_READER
#define ENABLE_P1_READER 0
#endif

struct P1Data {
  // Identification
  String equipmentId;
  String meterModel;        // 0-0:96.1.4
  String meterVersion;      // 1-0:94.32.1
  String secondId;         // 0-0:96.1.2
  String textMessage;      // 0-0:96.13.0

  // Timestamp and tariff
  String timestamp;
  uint8_t tariffIndicator = 0;

  // Energy consumption/production (kWh) - 5 tariff periods supported
  double consumptionT1 = 0.0;  // 1-0:1.8.1
  double consumptionT2 = 0.0;  // 1-0:1.8.2
  double consumptionT3 = 0.0;  // 1-0:1.8.3
  double consumptionT4 = 0.0;  // 1-0:1.8.4
  double consumptionT5 = 0.0;  // 1-0:1.8.5
  double productionT1 = 0.0;   // 1-0:2.8.1
  double productionT2 = 0.0;   // 1-0:2.8.2
  double productionT3 = 0.0;   // 1-0:2.8.3
  double productionT4 = 0.0;   // 1-0:2.8.4
  double productionT5 = 0.0;   // 1-0:2.8.5

  double consumptionTotalKWh = 0.0;
  bool hasConsumptionTotal = false;
  double productionTotalKWh = 0.0;
  bool hasProductionTotal = false;

  uint16_t energyTariffMask = 0;

  void mergeEnergyFrom(const P1Data& incoming) {
    if (incoming.hasConsumptionTotal) {
      consumptionTotalKWh = incoming.consumptionTotalKWh;
      hasConsumptionTotal = true;
    }
    if (incoming.hasProductionTotal) {
      productionTotalKWh = incoming.productionTotalKWh;
      hasProductionTotal = true;
    }
    if (incoming.energyTariffMask & (1u << 0)) consumptionT1 = incoming.consumptionT1;
    if (incoming.energyTariffMask & (1u << 1)) consumptionT2 = incoming.consumptionT2;
    if (incoming.energyTariffMask & (1u << 2)) consumptionT3 = incoming.consumptionT3;
    if (incoming.energyTariffMask & (1u << 3)) consumptionT4 = incoming.consumptionT4;
    if (incoming.energyTariffMask & (1u << 4)) consumptionT5 = incoming.consumptionT5;
    if (incoming.energyTariffMask & (1u << 5)) productionT1 = incoming.productionT1;
    if (incoming.energyTariffMask & (1u << 6)) productionT2 = incoming.productionT2;
    if (incoming.energyTariffMask & (1u << 7)) productionT3 = incoming.productionT3;
    if (incoming.energyTariffMask & (1u << 8)) productionT4 = incoming.productionT4;
    if (incoming.energyTariffMask & (1u << 9)) productionT5 = incoming.productionT5;
    energyTariffMask |= incoming.energyTariffMask;
  }

  double totalImportedKWh() const {
    return hasConsumptionTotal ? consumptionTotalKWh :
           consumptionT1 + consumptionT2 + consumptionT3 + consumptionT4 + consumptionT5;
  }

  double totalExportedKWh() const {
    return hasProductionTotal ? productionTotalKWh :
           productionT1 + productionT2 + productionT3 + productionT4 + productionT5;
  }

  // Instantaneous power (kW)
  float powerConsumed = 0.0;  // 1-0:1.7.0 - total import
  float powerProduced = 0.0;  // 1-0:2.7.0 - total export
  float powerTotal = 0.0;     // 1-0:61.7.0 - total across all phases
  float avgDemand = 0.0;      // 1-0:1.4.0

  // Power import per phase (kW) - ISk5 specific
  float powerImportL1 = 0.0;  // 1-0:21.7.0
  float powerImportL2 = 0.0;  // 1-0:41.7.0
  float powerImportL3 = 0.0;  // 1-0:61.7.0

  // Power export per phase (kW) - ISk5/Fluvius specific
  float powerExportL1 = 0.0;  // 1-0:22.7.0
  float powerExportL2 = 0.0;  // 1-0:42.7.0
  float powerExportL3 = 0.0;  // 1-0:62.7.0

  // Demand history
  float maxDemandMonth = 0.0;
  float maxDemand13M = 0.0;
  String maxDemandTimestamp;  // 1-0:1.6.0 timestamp

  // Voltage (V) - 3 phases
  float voltageL1 = 0.0;  // 1-0:32.7.0
  float voltageL2 = 0.0;  // 1-0:52.7.0
  float voltageL3 = 0.0;  // 1-0:72.7.0

  // Current (A) - 3 phases
  float currentL1 = 0.0;  // 1-0:31.7.0
  float currentL2 = 0.0;  // 1-0:51.7.0
  float currentL3 = 0.0;  // 1-0:71.7.0
  float currentTotal = 0.0;  // Sum of L1+L2+L3

  // Switch position
  int switchPosition = 0;  // 0-0:96.3.10

  // --- Extended Data (e.g. Luxembourg Smarty / additional Fluvius) ---

  // Reactive Energy (kvarh)
  float reactiveImportQ1 = -1.0;  // 1-0:3.8.0
  float reactiveExportQ4 = -1.0;  // 1-0:4.8.0

  // Total Reactive Power (kvar)
  float reactivePowerQ1 = -1.0;   // 1-0:3.7.0
  float reactivePowerQ4 = -1.0;   // 1-0:4.7.0

  // Apparent Power (kVA)
  float apparentPowerLimit = -1.0;  // 0-0:17.0.0
  float apparentPowerImport = -1.0; // 1-0:9.7.0
  float apparentPowerExport = -1.0; // 1-0:10.7.0

  // Current Limit (A)
  float currentLimit = -1.0;        // 1-1:31.4.0 or 1-0:31.4.0

  // Power Quality Counters
  int powerFailureCount = -1;       // 0-0:96.7.21
  int voltageSagsL1 = -1;           // 1-0:32.32.0
  int voltageSagsL2 = -1;           // 1-0:52.32.0
  int voltageSagsL3 = -1;           // 1-0:72.32.0
  int voltageSwellsL1 = -1;         // 1-0:32.36.0
  int voltageSwellsL2 = -1;         // 1-0:52.36.0
  int voltageSwellsL3 = -1;         // 1-0:72.36.0

  // Per-Phase Reactive Power (kvar)
  float reactivePowerQ1L1 = -1.0;   // 1-0:23.7.0
  float reactivePowerQ1L2 = -1.0;   // 1-0:43.7.0
  float reactivePowerQ1L3 = -1.0;   // 1-0:63.7.0
  float reactivePowerQ4L1 = -1.0;   // 1-0:24.7.0
  float reactivePowerQ4L2 = -1.0;   // 1-0:44.7.0
  float reactivePowerQ4L3 = -1.0;   // 1-0:64.7.0

  bool valid = false;
  bool newTelegram = false;  // Flag for thread-safe data handling
};

// Callback type for checking if raw debug mode is active
typedef bool (*RawDebugCheckCallback)();

class P1Reader {
public:
  static void begin();
  /** Call from main loop() to run Serial2 init after ~5s (avoids WDT in task). */
  static void loop();
  static P1Data parseTelegram(const String& telegram);
  static constexpr unsigned long DATA_TIMEOUT_MS = 10000;
  static bool isConnected();
  static unsigned long getBytesReceived();  // Debug: total bytes received on Serial1
  static String getLastRawTelegram();  // Debug: get last raw telegram received
  static unsigned long getTelegramCount();  // Debug: number of telegrams received
  static void setRawDebugCallback(RawDebugCheckCallback callback);  // Set callback for raw debug mode check

private:
  static void p1ReaderTask(void* pvParameters);
  static P1Data parseTelegram(const String& telegram, bool authenticated);
  static void storeRawTelegram(const String& telegram);
  static unsigned long bytesReceived;  // Debug counter
  static String lastRawTelegram;  // Debug: store last raw telegram
  static unsigned long telegramCount;  // Debug: count telegrams
  static RawDebugCheckCallback rawDebugCallback;  // Callback to check raw debug state
};

#endif
