#include "net_link.h"

#include <WiFi.h>

#include "board.h"
#include "serial_console.h"

#if BOARD_HAS_ETHERNET
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_eth.h>
#include <esp_event.h>
#include <esp_mac.h>
#include <esp_netif.h>

#include <atomic>

// Provided by the Arduino WiFi library; starts lwIP and the default event loop
// without turning the radio on.
extern bool tcpipInit();
#endif

namespace NetLink {

#if BOARD_HAS_ETHERNET
namespace {

// Above WiFi STA (100), so Ethernet owns the default route when both are up.
constexpr int ETH_ROUTE_PRIORITY = 150;

esp_netif_t* ethNetif = nullptr;
std::atomic<bool> linked{false};
std::atomic<uint32_t> ethIp{0u};
std::atomic<uint32_t> ethMask{0u};

void clearAddress() {
    ethIp.store(0u);
    ethMask.store(0u);
}

void onEthEvent(void*, esp_event_base_t, int32_t id, void*) {
    if (id == ETHERNET_EVENT_CONNECTED) {
        linked.store(true);
        SerialConsole::println("[ETH] Link up");
    } else if (id == ETHERNET_EVENT_DISCONNECTED || id == ETHERNET_EVENT_STOP) {
        // Do not wait for the DHCP client to report the lost address: that takes
        // up to two minutes, and traffic must move to WiFi before then.
        linked.store(false);
        clearAddress();
        SerialConsole::println("[ETH] Link down");
    }
}

void onIpEvent(void*, esp_event_base_t, int32_t id, void* data) {
    if (id == IP_EVENT_ETH_GOT_IP) {
        const auto* event = static_cast<ip_event_got_ip_t*>(data);
        ethMask.store(event->ip_info.netmask.addr);
        ethIp.store(event->ip_info.ip.addr);
        SerialConsole::println("[ETH] IP: " + IPAddress(event->ip_info.ip.addr).toString());
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        clearAddress();
        SerialConsole::println("[ETH] IP lost");
    }
}

bool check(esp_err_t err, const char* step) {
    if (err == ESP_OK) return true;
    SerialConsole::println("[ETH] " + String(step) + " failed: " + esp_err_to_name(err));
    return false;
}

void resetController() {
    pinMode(ETH_RST_PIN, OUTPUT);
    digitalWrite(ETH_RST_PIN, LOW);
    delay(2);
    digitalWrite(ETH_RST_PIN, HIGH);
    delay(50);
}

bool startEthernet(const String& hostname) {
    if (!tcpipInit()) {
        SerialConsole::println("[ETH] Network stack init failed");
        return false;
    }

    const esp_err_t isr = gpio_install_isr_service(0);
    if (isr != ESP_ERR_INVALID_STATE && !check(isr, "GPIO ISR service")) return false;

    spi_bus_config_t bus = {};
    bus.mosi_io_num = ETH_SPI_MOSI_PIN;
    bus.miso_io_num = ETH_SPI_MISO_PIN;
    bus.sclk_io_num = ETH_SPI_SCK_PIN;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    if (!check(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), "SPI bus")) {
        return false;
    }

    // W5500 frames: 16-bit address phase, then an 8-bit control phase.
    spi_device_interface_config_t device = {};
    device.command_bits = 16;
    device.address_bits = 8;
    device.mode = 0;
    device.clock_speed_hz = ETH_SPI_CLOCK_HZ;
    device.spics_io_num = ETH_SPI_CS_PIN;
    device.queue_size = 20;
    spi_device_handle_t spi = nullptr;
    if (!check(spi_bus_add_device(SPI2_HOST, &device, &spi), "SPI device")) return false;

    resetController();

    eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(spi);
    w5500.int_gpio_num = ETH_INT_PIN;
    eth_mac_config_t macConfig = ETH_MAC_DEFAULT_CONFIG();
    macConfig.rx_task_stack_size = 4096;
    eth_phy_config_t phyConfig = ETH_PHY_DEFAULT_CONFIG();
    phyConfig.reset_gpio_num = -1;  // Reset is done above.
    esp_eth_mac_t* mac = esp_eth_mac_new_w5500(&w5500, &macConfig);
    esp_eth_phy_t* phy = esp_eth_phy_new_w5500(&phyConfig);
    if (!mac || !phy) {
        SerialConsole::println("[ETH] W5500 driver allocation failed");
        return false;
    }

    esp_eth_config_t ethConfig = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t handle = nullptr;
    if (!check(esp_eth_driver_install(&ethConfig, &handle), "W5500 detection")) {
        return false;
    }

    // The W5500 has no MAC address of its own. This one is only the layer-2
    // address: the device identity always comes from the base (WiFi STA) MAC.
    uint8_t address[6];
    if (!check(esp_read_mac(address, ESP_MAC_ETH), "MAC address") ||
        !check(esp_eth_ioctl(handle, ETH_CMD_S_MAC_ADDR, address), "MAC setup")) {
        return false;
    }

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.route_prio = ETH_ROUTE_PRIORITY;
    esp_netif_config_t netifConfig = {};
    netifConfig.base = &base;
    netifConfig.stack = ESP_NETIF_NETSTACK_DEFAULT_ETH;
    ethNetif = esp_netif_new(&netifConfig);
    if (!ethNetif) {
        SerialConsole::println("[ETH] Network interface allocation failed");
        return false;
    }
    if (!check(esp_netif_attach(ethNetif, esp_eth_new_netif_glue(handle)), "Attach") ||
        !check(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, onEthEvent, nullptr),
               "Link events") ||
        !check(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, onIpEvent, nullptr),
               "IP events")) {
        return false;
    }
    esp_netif_set_hostname(ethNetif, hostname.c_str());
    return check(esp_eth_start(handle), "Start");
}

}  // namespace

void begin(const String& hostname) {
    SerialConsole::println("[ETH] Starting W5500...");
    if (startEthernet(hostname)) {
        SerialConsole::println("[ETH] W5500 ready");
    } else {
        SerialConsole::println("[ETH] Ethernet unavailable, using WiFi only");
    }
}

bool waitForEthernet(uint32_t linkTimeoutMs, uint32_t ipTimeoutMs) {
    if (!ethNetif) return false;
    const uint32_t start = millis();
    while (!ethernetUp()) {
        const uint32_t elapsed = millis() - start;
        if (elapsed >= ipTimeoutMs) return false;
        if (!ethernetLinked() && elapsed >= linkTimeoutMs) return false;
        delay(50);
    }
    return true;
}

bool ethernetLinked() {
    return linked.load();
}

bool ethernetUp() {
    return linked.load() && ethIp.load() != 0u;
}

#else  // !BOARD_HAS_ETHERNET

void begin(const String&) {}
bool waitForEthernet(uint32_t, uint32_t) { return false; }
bool ethernetLinked() { return false; }
bool ethernetUp() { return false; }

#endif

Path activePath() {
    if (ethernetUp()) return Path::Ethernet;
    if (WiFi.status() == WL_CONNECTED) return Path::Wifi;
    return Path::None;
}

const char* activeName() {
    switch (activePath()) {
        case Path::Ethernet: return "ethernet";
        case Path::Wifi: return "wifi";
        default: return "none";
    }
}

bool isUp() {
    return activePath() != Path::None;
}

IPAddress localIP() {
#if BOARD_HAS_ETHERNET
    if (ethernetUp()) return IPAddress(ethIp.load());
#endif
    return WiFi.status() == WL_CONNECTED ? WiFi.localIP() : IPAddress();
}

IPAddress subnetMask() {
#if BOARD_HAS_ETHERNET
    if (ethernetUp()) return IPAddress(ethMask.load());
#endif
    return WiFi.status() == WL_CONNECTED ? WiFi.subnetMask() : IPAddress();
}

}  // namespace NetLink
