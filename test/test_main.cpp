#include <unity.h>
#ifdef ARDUINO
#include <Arduino.h>
#endif

// LAN Gateway unit tests (pure C++, runnable on both ESP32 and native host)
extern void test_modbus_build_read_fc03_fc04(void);
extern void test_modbus_reject_write_and_unknown_fcs(void);
extern void test_modbus_mbap_and_pdu_parse_and_exceptions(void);
extern void test_modbus_contiguous_batching_gap0(void);
extern void test_decode_types_scaling_and_precision(void);
extern void test_decode_all_five_nan_sentinels(void);
extern void test_security_rfc1918_and_subnet_validator(void);
extern void test_security_port_allowlist_and_ipv4_helpers(void);
extern void test_speedwire_packet_and_reply_validation(void);
extern void test_config_parse_valid_and_crc_roundtrip(void);
extern void test_config_parse_validation_errors(void);
extern void test_telemetry_and_config_serialization(void);
extern void test_http_request_builder_and_security_validators(void);
extern void test_http_response_header_parser(void);
extern void test_http_filtered_extraction_tesla_soliseco_fronius(void);
extern void test_http_discovery_parsers_tesla_soliseco_fronius_and_noise(void);
extern void test_upsert_delete_8_slots_packed_nvs_and_legacy_v1_migration(void);
extern void test_nonblocking_connect_slow_econnrefused_triggers_http_probe(void);
extern void test_nonblocking_connect_timeout_and_unreachable_skip_http_probe(void);

static void runLanGatewayTests(void) {
  RUN_TEST(test_modbus_build_read_fc03_fc04);
  RUN_TEST(test_modbus_reject_write_and_unknown_fcs);
  RUN_TEST(test_modbus_mbap_and_pdu_parse_and_exceptions);
  RUN_TEST(test_modbus_contiguous_batching_gap0);
  RUN_TEST(test_decode_types_scaling_and_precision);
  RUN_TEST(test_decode_all_five_nan_sentinels);
  RUN_TEST(test_security_rfc1918_and_subnet_validator);
  RUN_TEST(test_security_port_allowlist_and_ipv4_helpers);
  RUN_TEST(test_speedwire_packet_and_reply_validation);
  RUN_TEST(test_config_parse_valid_and_crc_roundtrip);
  RUN_TEST(test_config_parse_validation_errors);
  RUN_TEST(test_telemetry_and_config_serialization);
  RUN_TEST(test_http_request_builder_and_security_validators);
  RUN_TEST(test_http_response_header_parser);
  RUN_TEST(test_http_filtered_extraction_tesla_soliseco_fronius);
  RUN_TEST(test_http_discovery_parsers_tesla_soliseco_fronius_and_noise);
  RUN_TEST(test_upsert_delete_8_slots_packed_nvs_and_legacy_v1_migration);
  RUN_TEST(test_nonblocking_connect_slow_econnrefused_triggers_http_probe);
  RUN_TEST(test_nonblocking_connect_timeout_and_unreachable_skip_http_probe);
}

#ifdef ARDUINO
// Arduino framework requires setup() and loop()
void setup() {
  // Initialize serial for test output
  Serial.begin(115200);
  delay(2000);

  UNITY_BEGIN();

  // Run P1 parser tests
  extern void test_parse_valid_telegram(void);
  extern void test_parse_invalid_telegram_no_crc(void);
  extern void test_parse_rejects_bad_crc(void);
  extern void test_parse_distinguishes_zero_from_missing_measurements(void);
  extern void test_parse_keeps_energy_totals_separate_from_tariffs(void);
  extern void test_parse_invalid_telegram_wrong_start(void);
  extern void test_parse_empty_telegram(void);

  RUN_TEST(test_parse_valid_telegram);
  RUN_TEST(test_parse_invalid_telegram_no_crc);
  RUN_TEST(test_parse_rejects_bad_crc);
  RUN_TEST(test_parse_distinguishes_zero_from_missing_measurements);
  RUN_TEST(test_parse_keeps_energy_totals_separate_from_tariffs);
  RUN_TEST(test_parse_invalid_telegram_wrong_start);
  RUN_TEST(test_parse_empty_telegram);

  // Run MQTT auth tests
  extern void test_generate_password_basic(void);
  extern void test_generate_password_different_devices(void);
  extern void test_generate_password_different_secrets(void);
  extern void test_generate_password_empty_inputs(void);
  extern void test_generate_password_consistency(void);

  RUN_TEST(test_generate_password_basic);
  RUN_TEST(test_generate_password_different_devices);
  RUN_TEST(test_generate_password_different_secrets);
  RUN_TEST(test_generate_password_empty_inputs);
  RUN_TEST(test_generate_password_consistency);

  // Run LAN Gateway tests
  runLanGatewayTests();

  UNITY_END();
}

void loop() {
  // Tests run once in setup()
  delay(1000);
}
#else
int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  UNITY_BEGIN();
  runLanGatewayTests();
  return UNITY_END();
}
#endif
