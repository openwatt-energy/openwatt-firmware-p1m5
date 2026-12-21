#ifndef CONFIG_H
#define CONFIG_H

// Feature flags — native Espressif (PlatformIO) build is the main firmware
#ifndef ENABLE_P1_READER
#define ENABLE_P1_READER 1  // DSMR P1 reader enabled
#endif
#ifndef ENABLE_MQTT
#define ENABLE_MQTT 1       // MQTT client enabled
#endif
#ifndef ENABLE_OTA
#define ENABLE_OTA 1        // OTA updates enabled
#endif
#ifndef ENABLE_LAN_GATEWAY
#define ENABLE_LAN_GATEWAY 1  // Local LAN Edge Gateway (Modbus TCP + Speedwire)
#endif

// Include customer config first (if defined) for version suffix and settings
#ifdef CUSTOMER_CONFIG_H
  #include "customer_config.h"
#endif

// Firmware version (bump on release: minor = features, patch = fixes)
#define FIRMWARE_VERSION_BASE "v1.1.0-rc3"
#if ENABLE_MARSTEK_CT003
  #define FIRMWARE_FEATURE_SUFFIX "-ct003"
#else
  #define FIRMWARE_FEATURE_SUFFIX ""
#endif

#ifdef FIRMWARE_VERSION_SUFFIX
  #define FIRMWARE_VERSION FIRMWARE_VERSION_BASE FIRMWARE_FEATURE_SUFFIX FIRMWARE_VERSION_SUFFIX
#else
  #define FIRMWARE_VERSION FIRMWARE_VERSION_BASE FIRMWARE_FEATURE_SUFFIX "-ow"
#endif

// Customer settings - use defaults if not using customer config
#ifndef CUSTOMER_NAME
  // Default OpenWatt values
  #define CUSTOMER_NAME "openwatt"
  #define CUSTOMER_DISPLAY_NAME "OpenWatt"
  #define CUSTOMER_FINGERPRINT_DEFAULT ""
  #define AP_SSID_PREFIX "OpenWatt"
  #define SALT_STRING "CHANGE_ME_SALT"

  // MQTT Configuration
  #define MQTT_BROKER_HOST "mqtt.openwatt.eu"
  #define MQTT_BROKER_PORT 8883  // TLS port
  #define MQTT_BROKER_PORT_PLAIN 1883  // Plain port (for testing)
  #define MQTT_DEFAULT_TOPIC "P1M5/"
  #define MQTT_PUBLISH_INTERVAL_MS 5000

  // Feature defaults
  #define JSON_API_ENABLED 1
  #define MQTT_SETTINGS_UI_ENABLED 0

  // Theme defaults (OpenWatt blue)
  #define THEME_PRIMARY "#2563eb"
  #define THEME_BACKGROUND "#ffffff"
  #define THEME_TEXT "#111827"
  #define THEME_ACCENT "#1d4ed8"
#endif

// MQTT Configuration - Broker port (plain text fallback)
#define MQTT_BROKER_PORT_PLAIN 1883

// MQTT Publish interval (milliseconds) - default 5 seconds
#ifndef MQTT_PUBLISH_INTERVAL_MS
  #define MQTT_PUBLISH_INTERVAL_MS 5000
#endif

// MQTT Status publish interval (milliseconds) - default 60 seconds for firmware info
#define MQTT_STATUS_INTERVAL_MS 60000

// PubSubClient packet buffer size (must remain >= 2048 for LAN Gateway commands)
#ifndef MQTT_MAX_BUFFER_SIZE
  #define MQTT_MAX_BUFFER_SIZE 4096
#endif

// NVS Keys for runtime overrides
#define NVS_KEY_FINGERPRINT "customer_fingerprint"
#define NVS_KEY_MQTT_HOST "mqtt_host"
#define NVS_KEY_MQTT_INTERVAL "mqtt_interval"
#define NVS_KEY_REBOOT_COUNT "reboot_count"
#define NVS_KEY_CREOS_KEY "creos_key"
#define NVS_KEY_LAN_CONFIG "lan_cfg"
#define NVS_KEY_LAN_SLOT_PREFIX "lan_d"

// NVS namespace
#define NVS_NAMESPACE "openwatt"

#endif
