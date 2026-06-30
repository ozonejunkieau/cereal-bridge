/**
 * @file main.c
 * @brief RFC2217 serial bridge for M5Stack PoESP32 (ESP32 + IP101G PHY).
 *
 * Bridges UART2 (G16=RX, G17=TX) to an RFC2217 TCP server on port 2217.
 * Accepts one client at a time; enforces an inactivity timeout.
 * Advertises itself via mDNS as _rfc2217._tcp.
 *
 * Hardware pinout (from M5Stack PoESP32 schematic):
 *   ETH RMII : TX_EN=21, TX0=19, TX1=22, RX0=25, RX1=26, CRS_DV=27
 *   ETH SMI  : MDC=23, MDIO=18  (ETH_ADDR=1)
 *   UART2    : RXD=16, TXD=17
 */

#include <string.h>
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_eth_mac.h"
#include "esp_eth_phy.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "mdns.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include <inttypes.h>
#include "driver/uart.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "rfc2217_server.h"

static const char *TAG = "rfc2217_bridge";

/* -------------------------------------------------------------------------- */
/* Configuration                                                               */
/* -------------------------------------------------------------------------- */

#define UART_RTS_PIN            UART_PIN_NO_CHANGE
#define UART_CTS_PIN            UART_PIN_NO_CHANGE
#define UART_DEFAULT_BAUD       9600
#define UART_BUF_SIZE           8192

#define BAUD_MIN                300
#define BAUD_MAX                921600

/** Seconds of TCP inactivity before the server forcibly closes the connection. */
#define INACTIVITY_TIMEOUT_SEC  60

/** Seconds to wait for an IP address before retrying. */
#define IP_WAIT_TIMEOUT_SEC     30

/* ETH pin config from Kconfig */
#define ETH_MDC_PIN             CONFIG_BRIDGE_ETH_MDC_PIN
#define ETH_MDIO_PIN            CONFIG_BRIDGE_ETH_MDIO_PIN
#define ETH_PHY_ADDR            CONFIG_BRIDGE_ETH_PHY_ADDR

/* -------------------------------------------------------------------------- */
/* Per-stream state struct                                                     */
/* -------------------------------------------------------------------------- */

#define MAX_STREAMS 5

typedef struct {
    int                uart_num;
    int                tcp_port;
    int                txd_pin;
    int                rxd_pin;
    rfc2217_server_t   server;
    volatile bool      server_running;
    volatile bool      client_active;
    SemaphoreHandle_t  client_connected;
    SemaphoreHandle_t  client_disconnected;
    volatile TickType_t last_activity;
    QueueHandle_t      uart_event_queue;
    volatile uint32_t  uart_frame_errors;
    volatile uint32_t  uart_parity_errors;
    volatile uint32_t  uart_overflows;
} bridge_stream_t;

static bridge_stream_t s_streams[MAX_STREAMS];
static int s_stream_count;

/* -------------------------------------------------------------------------- */
/* Globals                                                                     */
/* -------------------------------------------------------------------------- */

static EventGroupHandle_t s_eth_event_group;
#define ETH_CONNECTED_BIT       BIT0

static TickType_t s_boot_tick = 0;

static char s_hostname[24];

/* -------------------------------------------------------------------------- */
/* UART helpers                                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Reset UART to default configuration (9600 8N1, no flow control).
 *
 * Called between client sessions to ensure a clean state.
 */
static void uart_reset_defaults(bridge_stream_t *s)
{
    uart_config_t cfg = {
        .baud_rate  = UART_DEFAULT_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(s->uart_num, &cfg));
    uart_flush(s->uart_num);
    ESP_LOGI(TAG, "UART reset to %d 8N1", UART_DEFAULT_BAUD);
}

static void uart_error_task(void *pvParameters)
{
    bridge_stream_t *s = (bridge_stream_t *)pvParameters;
    uart_event_t event;
    while (true) {
        if (xQueueReceive(s->uart_event_queue, &event, portMAX_DELAY)) {
            switch (event.type) {
                case UART_FRAME_ERR:
                    s->uart_frame_errors++;
                    ESP_LOGW(TAG, "UART frame error (total: %lu)", (unsigned long)s->uart_frame_errors);
                    break;
                case UART_PARITY_ERR:
                    s->uart_parity_errors++;
                    ESP_LOGW(TAG, "UART parity error (total: %lu)", (unsigned long)s->uart_parity_errors);
                    break;
                case UART_BUFFER_FULL:
                    s->uart_overflows++;
                    ESP_LOGW(TAG, "UART RX buffer full (total: %lu)", (unsigned long)s->uart_overflows);
                    break;
                case UART_FIFO_OVF:
                    s->uart_overflows++;
                    ESP_LOGW(TAG, "UART FIFO overflow (total: %lu)", (unsigned long)s->uart_overflows);
                    uart_flush_input(s->uart_num);
                    xQueueReset(s->uart_event_queue);
                    break;
                default:
                    break;
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Ethernet event handlers                                                     */
/* -------------------------------------------------------------------------- */

static void eth_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    if (base == ETH_EVENT) {
        switch (event_id) {
            case ETHERNET_EVENT_CONNECTED:
                ESP_LOGI(TAG, "ETH link up");
                break;
            case ETHERNET_EVENT_DISCONNECTED:
                ESP_LOGW(TAG, "ETH link down");
                xEventGroupClearBits(s_eth_event_group, ETH_CONNECTED_BIT);
                for (int i = 0; i < s_stream_count; i++) {
                    bridge_stream_t *s = &s_streams[i];
                    if (s->server_running && s->server) {
                        ESP_LOGI(TAG, "Stopping RFC2217 server %d (link lost)", i);
                        rfc2217_server_stop(s->server);
                        s->server_running = false;
                    }
                }
                break;
            default:
                break;
        }
    } else if (base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "IP obtained: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_eth_event_group, ETH_CONNECTED_BIT);
    }
}

/* -------------------------------------------------------------------------- */
/* Inactivity tracking                                                         */
/* -------------------------------------------------------------------------- */

static void reset_activity_timer(bridge_stream_t *s)
{
    s->last_activity = xTaskGetTickCount();
}

/* -------------------------------------------------------------------------- */
/* RFC2217 callbacks                                                           */
/* -------------------------------------------------------------------------- */

static unsigned on_baudrate(void *ctx, unsigned requested_baud)
{
    bridge_stream_t *s = (bridge_stream_t *)ctx;
    uint32_t current = 0;
    uart_get_baudrate(s->uart_num, &current);

    if (requested_baud < BAUD_MIN || requested_baud > BAUD_MAX) {
        ESP_LOGW(TAG, "Baud rate %u out of range [%d..%d], keeping %lu",
                 requested_baud, BAUD_MIN, BAUD_MAX, (unsigned long)current);
        reset_activity_timer(s);
        return (unsigned)current;
    }

    uart_flush(s->uart_num);
    uart_set_baudrate(s->uart_num, requested_baud);

    uint32_t actual = 0;
    uart_get_baudrate(s->uart_num, &actual);
    ESP_LOGI(TAG, "Baud rate change: %lu -> %u (hw: %lu)",
             (unsigned long)current, requested_baud, (unsigned long)actual);
    reset_activity_timer(s);
    /* Return the requested value if the hardware rate is within 2% tolerance.
     * ESP32 UART divisor can't hit all rates exactly (e.g. 115200 → 115201),
     * and RFC2217 clients reject mismatches. */
    if (actual > 0) {
        int diff = (int)actual - (int)requested_baud;
        if (diff < 0) diff = -diff;
        if ((unsigned)diff * 100 <= requested_baud * 2) {
            return requested_baud;
        }
    }
    return (unsigned)actual;
}

static rfc2217_control_t on_control(void *ctx, rfc2217_control_t ctrl)
{
    bridge_stream_t *s = (bridge_stream_t *)ctx;
    reset_activity_timer(s);

    switch (ctrl) {
        /* Flow control */
        case RFC2217_CONTROL_SET_NO_FLOW_CONTROL:
            uart_flush(s->uart_num);
            uart_set_hw_flow_ctrl(s->uart_num, UART_HW_FLOWCTRL_DISABLE, 0);
            ESP_LOGI(TAG, "Flow control: disabled");
            return RFC2217_CONTROL_SET_NO_FLOW_CONTROL;

        case RFC2217_CONTROL_SET_XON_XOFF_FLOW_CONTROL:
            ESP_LOGW(TAG, "XON/XOFF not supported, falling back to no flow control");
            return RFC2217_CONTROL_SET_NO_FLOW_CONTROL;

        case RFC2217_CONTROL_SET_HARDWARE_FLOW_CONTROL:
            ESP_LOGW(TAG, "HW flow control not wired on PoESP32, refusing");
            return RFC2217_CONTROL_SET_NO_FLOW_CONTROL;

        /* Break */
        case RFC2217_CONTROL_SET_BREAK:
            ESP_LOGI(TAG, "Break: set (best-effort)");
            return RFC2217_CONTROL_SET_BREAK;

        case RFC2217_CONTROL_CLEAR_BREAK:
            ESP_LOGI(TAG, "Break: cleared (best-effort)");
            return RFC2217_CONTROL_CLEAR_BREAK;

        /* DTR — not wired */
        case RFC2217_CONTROL_SET_DTR:
            ESP_LOGW(TAG, "DTR set requested (pin not wired)");
            return RFC2217_CONTROL_SET_DTR;

        case RFC2217_CONTROL_CLEAR_DTR:
            ESP_LOGW(TAG, "DTR clear requested (pin not wired)");
            return RFC2217_CONTROL_CLEAR_DTR;

        /* RTS — not wired */
        case RFC2217_CONTROL_SET_RTS:
            ESP_LOGW(TAG, "RTS set requested (pin not wired)");
            return RFC2217_CONTROL_SET_RTS;

        case RFC2217_CONTROL_CLEAR_RTS:
            ESP_LOGW(TAG, "RTS clear requested (pin not wired)");
            return RFC2217_CONTROL_CLEAR_RTS;

        default:
            ESP_LOGW(TAG, "Unknown control request: %d", ctrl);
            return ctrl;
    }
}

static void on_client_connected(void *ctx)
{
    bridge_stream_t *s = (bridge_stream_t *)ctx;
    ESP_LOGI(TAG, "Client connected");
    s->client_active = true;
    reset_activity_timer(s);
    xSemaphoreGive(s->client_connected);
}

static void on_client_disconnected(void *ctx)
{
    bridge_stream_t *s = (bridge_stream_t *)ctx;
    ESP_LOGI(TAG, "Client disconnected");
    s->client_active = false;
    xSemaphoreGive(s->client_disconnected);
}

static rfc2217_purge_t on_purge(void *ctx, rfc2217_purge_t requested_purge)
{
    bridge_stream_t *s = (bridge_stream_t *)ctx;

    switch (requested_purge) {
        case RFC2217_PURGE_RECEIVE:
            uart_flush_input(s->uart_num);
            ESP_LOGI(TAG, "Purge: RX buffer flushed");
            break;

        case RFC2217_PURGE_TRANSMIT:
            uart_wait_tx_done(s->uart_num, pdMS_TO_TICKS(100));
            ESP_LOGI(TAG, "Purge: TX drain complete");
            break;

        case RFC2217_PURGE_BOTH:
            uart_flush_input(s->uart_num);
            uart_wait_tx_done(s->uart_num, pdMS_TO_TICKS(100));
            ESP_LOGI(TAG, "Purge: RX flushed + TX drained");
            break;

        default:
            ESP_LOGW(TAG, "Unknown purge request: %d", requested_purge);
            break;
    }

    reset_activity_timer(s);
    return requested_purge;
}

static void on_data_received(void *ctx, const uint8_t *data, size_t len)
{
    bridge_stream_t *s = (bridge_stream_t *)ctx;
    reset_activity_timer(s);
    uart_write_bytes(s->uart_num, (const char *)data, len);
}

/* -------------------------------------------------------------------------- */
/* mDNS advertisement                                                          */
/* -------------------------------------------------------------------------- */

static void mdns_advertise(const esp_app_desc_t *app)
{
    char instance[sizeof(s_hostname) + 24];
    snprintf(instance, sizeof(instance), "%s RFC2217 Serial Bridge", s_hostname);

    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set(s_hostname));
    ESP_ERROR_CHECK(mdns_instance_name_set(instance));

    mdns_txt_item_t txt[] = {
        { "version", app->version },
        { "project", app->project_name },
        { "idf_ver", app->idf_ver },
    };

    for (int i = 0; i < s_stream_count; i++) {
        char svc_instance[sizeof(s_hostname) + 10];
        snprintf(svc_instance, sizeof(svc_instance), "%s UART%d", s_hostname, s_streams[i].uart_num);

        ESP_ERROR_CHECK(mdns_service_add(svc_instance, "_rfc2217", "_tcp",
                                         s_streams[i].tcp_port, txt,
                                         sizeof(txt) / sizeof(txt[0])));
        ESP_LOGI(TAG, "mDNS: %s on port %d", svc_instance, s_streams[i].tcp_port);
    }

    ESP_LOGI(TAG, "mDNS: %d service(s) registered", s_stream_count);
}

/* -------------------------------------------------------------------------- */
/* Ethernet initialisation                                                     */
/* -------------------------------------------------------------------------- */

static void eth_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);
    ESP_ERROR_CHECK(esp_netif_set_hostname(eth_netif, s_hostname));

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_mdc_gpio_num  = ETH_MDC_PIN;
    emac_cfg.smi_mdio_gpio_num = ETH_MDIO_PIN;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr       = ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num = -1;
#if CONFIG_BRIDGE_BOARD_POESP32
    esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_cfg);
#elif CONFIG_BRIDGE_BOARD_OLIMEX_POE
    /* Olimex ESP32-PoE: some revisions use GPIO12 for PHY power enable.
     * If your board needs it, set CONFIG_BRIDGE_PHY_POWER_PIN in Kconfig. */
#ifdef CONFIG_BRIDGE_PHY_POWER_PIN
    if (CONFIG_BRIDGE_PHY_POWER_PIN >= 0) {
        gpio_reset_pin(CONFIG_BRIDGE_PHY_POWER_PIN);
        gpio_set_direction(CONFIG_BRIDGE_PHY_POWER_PIN, GPIO_MODE_OUTPUT);
        gpio_set_level(CONFIG_BRIDGE_PHY_POWER_PIN, 1);
        ESP_LOGI(TAG, "PHY power enabled (GPIO%d)", CONFIG_BRIDGE_PHY_POWER_PIN);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
#endif
    esp_eth_phy_t *phy = esp_eth_phy_new_lan87xx(&phy_cfg);
#elif CONFIG_BRIDGE_BOARD_ESP32P4
    /* TODO: ESP32-P4 EMAC/RMII initialisation.
     * The MAC uses esp_eth_mac_new_esp32() with ETH_ESP32_EMAC_DEFAULT_CONFIG(),
     * which on esp32p4 expands to an RMII config with GPIO-matrix pin assignments
     * (TX_EN=49, TXD0=34, TXD1=35, CRS_DV=28, RXD0=29, RXD1=30) and an external
     * 50 MHz RMII clock on GPIO50. MDC=31, MDIO=27 by default.
     * The PHY chip depends on your specific ESP32-P4 board — update emac_cfg
     * and the phy selection below, then remove this #error.
     * Refer to esp-idf/examples/ethernet/basic built for the esp32p4 target. */
    #error "ESP32-P4 eth_init not yet implemented — see TODO above"
    esp_eth_phy_t *phy = NULL; /* suppress unused-variable warnings during review */
#endif

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth_handle = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth_handle));
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, esp_eth_new_netif_glue(eth_handle)));

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                                eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                                eth_event_handler, NULL));

    ESP_ERROR_CHECK(esp_eth_start(eth_handle));
}

/* -------------------------------------------------------------------------- */
/* UART initialisation                                                         */
/* -------------------------------------------------------------------------- */

static void uart_init(bridge_stream_t *s)
{
    uart_config_t cfg = {
        .baud_rate  = UART_DEFAULT_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(s->uart_num,
                                        UART_BUF_SIZE * 2, UART_BUF_SIZE * 2,
                                        20, &s->uart_event_queue, 0));
    ESP_ERROR_CHECK(uart_param_config(s->uart_num, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(s->uart_num,
                                  s->txd_pin, s->rxd_pin,
                                  UART_RTS_PIN, UART_CTS_PIN));
}

/* -------------------------------------------------------------------------- */
/* Server lifecycle helpers                                                    */
/* -------------------------------------------------------------------------- */

static void server_start(bridge_stream_t *s)
{
    if (!s->server_running) {
        ESP_ERROR_CHECK(rfc2217_server_start(s->server));
        s->server_running = true;
        ESP_LOGI(TAG, "RFC2217 server started on port %d", s->tcp_port);
    }
}

static void server_stop(bridge_stream_t *s)
{
    if (s->server_running) {
        rfc2217_server_stop(s->server);
        s->server_running = false;
        ESP_LOGI(TAG, "RFC2217 server stopped");
    }
}

/* -------------------------------------------------------------------------- */
/* TCP status endpoint                                                         */
/* -------------------------------------------------------------------------- */

static const char *ota_state_str(void)
{
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL || esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return "undefined";
    }
    switch (state) {
        case ESP_OTA_IMG_NEW:            return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
        case ESP_OTA_IMG_VALID:          return "valid";
        case ESP_OTA_IMG_INVALID:        return "invalid";
        case ESP_OTA_IMG_ABORTED:        return "aborted";
        default:                         return "undefined";
    }
}

static esp_err_t status_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    uint32_t uptime_s = (xTaskGetTickCount() - s_boot_tick) / configTICK_RATE_HZ;

    char buf[1600];
    int pos = 0;

    pos += snprintf(buf + pos, sizeof(buf) - pos,
        "{\"hostname\":\"%s\","
        "\"version\":\"2\","
        "\"idf\":\"%s\","
        "\"uptime_s\":%" PRIu32 ","
        "\"ota_state\":\"%s\","
        "\"streams\":[",
        s_hostname, app->idf_ver, uptime_s, ota_state_str());

    for (int i = 0; i < s_stream_count && pos < (int)sizeof(buf) - 2; i++) {
        bridge_stream_t *s = &s_streams[i];
        uint32_t baud = 0;
        uart_get_baudrate(s->uart_num, &baud);

        if (i > 0) {
            pos += snprintf(buf + pos, sizeof(buf) - pos, ",");
        }
        pos += snprintf(buf + pos, sizeof(buf) - pos,
            "{\"index\":%d,"
            "\"uart\":%d,"
            "\"port\":%d,"
            "\"baud\":%" PRIu32 ","
            "\"client_connected\":%s,"
            "\"uart_frame_errors\":%" PRIu32 ","
            "\"uart_parity_errors\":%" PRIu32 ","
            "\"uart_overflows\":%" PRIu32 "}",
            i, s->uart_num, s->tcp_port, baud,
            s->client_active ? "true" : "false",
            s->uart_frame_errors, s->uart_parity_errors, s->uart_overflows);
    }

    pos += snprintf(buf + pos, sizeof(buf) - pos, "]}");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, pos);
}

/* -------------------------------------------------------------------------- */
/* OTA firmware update endpoint                                                */
/* -------------------------------------------------------------------------- */

static esp_err_t ota_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "OTA update started, content length: %d", req->content_len);

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "OTA: no update partition found");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "No OTA partition available");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA: writing to partition '%s' at offset 0x%" PRIx32,
             update_partition->label, update_partition->address);

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "OTA begin failed");
        return ESP_FAIL;
    }

    char buf[1024];
    int total_read = 0;
    int remaining = req->content_len;

    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf, sizeof(buf));
        if (recv_len < 0) {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;  /* Retry on timeout */
            }
            ESP_LOGE(TAG, "OTA: receive error %d", recv_len);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Receive error during OTA");
            return ESP_FAIL;
        }

        err = esp_ota_write(ota_handle, buf, (size_t)recv_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "OTA write failed: %s", esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "OTA write failed");
            return ESP_FAIL;
        }

        total_read += recv_len;
        remaining -= recv_len;
    }

    ESP_LOGI(TAG, "OTA: received %d bytes, finalising", total_read);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA end failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "OTA validation failed");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA set boot partition failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "Failed to set boot partition");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\",\"message\":\"OTA successful, rebooting\"}");
    ESP_LOGI(TAG, "OTA complete, rebooting in 1s...");

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();

    return ESP_OK;  /* Unreachable */
}

static void status_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.stack_size = 8192;
    config.max_uri_handlers = 4;
    config.recv_wait_timeout = 30;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t status_uri = {
            .uri = "/status",
            .method = HTTP_GET,
            .handler = status_handler,
        };
        httpd_register_uri_handler(server, &status_uri);

        httpd_uri_t ota_uri = {
            .uri = "/ota",
            .method = HTTP_POST,
            .handler = ota_handler,
        };
        httpd_register_uri_handler(server, &ota_uri);

        ESP_LOGI(TAG, "HTTP server started on port 80 (/status, /ota)");
    }
}

/* -------------------------------------------------------------------------- */
/* Per-stream forwarding task                                                  */
/* -------------------------------------------------------------------------- */

static void stream_task(void *arg)
{
    bridge_stream_t *s = (bridge_stream_t *)arg;

    while (true) {
        /* If the server was stopped (e.g. link loss), wait for IP and restart */
        if (!s->server_running) {
            ESP_LOGI(TAG, "Waiting for ETH link to restart server...");
            xEventGroupWaitBits(s_eth_event_group, ETH_CONNECTED_BIT,
                                pdFALSE, pdTRUE, portMAX_DELAY);
            server_start(s);
        }

        if (xSemaphoreTake(s->client_connected, pdMS_TO_TICKS(1000)) != pdTRUE) {
            continue;  /* Re-check server state periodically */
        }
        reset_activity_timer(s);

        static uint8_t uart_buf[UART_BUF_SIZE];
        const TickType_t timeout_ticks = pdMS_TO_TICKS(INACTIVITY_TIMEOUT_SEC * 1000);

        while (xSemaphoreTake(s->client_disconnected, 0) != pdTRUE) {
            /* If server was stopped mid-session (link loss), bail out */
            if (!s->server_running) {
                ESP_LOGW(TAG, "Server stopped during active session");
                xSemaphoreTake(s->client_disconnected, pdMS_TO_TICKS(1000));
                break;
            }

            int len = uart_read_bytes(s->uart_num, uart_buf, sizeof(uart_buf),
                                      pdMS_TO_TICKS(20));
            if (len > 0 && s->server_running) {
                reset_activity_timer(s);
                int err = rfc2217_server_send_data(s->server, uart_buf, (size_t)len);
                if (err != 0) {
                    ESP_LOGW(TAG, "Send failed (%d), ending session", err);
                    break;
                }
            }

            /* Inactivity watchdog */
            if ((xTaskGetTickCount() - s->last_activity) > timeout_ticks) {
                ESP_LOGW(TAG, "Inactivity timeout (%ds), disconnecting client",
                         INACTIVITY_TIMEOUT_SEC);
                server_stop(s);
                /* Drain the disconnect semaphore if the stop triggered the callback */
                xSemaphoreTake(s->client_disconnected, pdMS_TO_TICKS(1000));
                uart_reset_defaults(s);
                server_start(s);
                break;
            }
        }

        /* Session ended — reset UART for next client */
        uart_reset_defaults(s);
    }
}

/* -------------------------------------------------------------------------- */
/* Entry point                                                                 */
/* -------------------------------------------------------------------------- */

void app_main(void)
{
    s_boot_tick = xTaskGetTickCount();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "Firmware: %s v%s (IDF %s)", app->project_name,
             app->version, app->idf_ver);

    uint8_t mac[6];
    esp_base_mac_addr_get(mac);
    snprintf(s_hostname, sizeof(s_hostname), "cereal-bridge-%02x%02x", mac[4], mac[5]);
    ESP_LOGI(TAG, "Hostname: %s", s_hostname);

    s_eth_event_group = xEventGroupCreate();

    /* Populate stream 0 from Kconfig */
    s_stream_count = CONFIG_BRIDGE_STREAM_COUNT;
    s_streams[0].uart_num = CONFIG_BRIDGE_STREAM0_UART_NUM;
    s_streams[0].tcp_port = CONFIG_BRIDGE_STREAM0_PORT;
    s_streams[0].txd_pin  = CONFIG_BRIDGE_STREAM0_TXD_PIN;
    s_streams[0].rxd_pin  = CONFIG_BRIDGE_STREAM0_RXD_PIN;

#if CONFIG_BRIDGE_STREAM_COUNT >= 2
    s_streams[1].uart_num = CONFIG_BRIDGE_STREAM1_UART_NUM;
    s_streams[1].tcp_port = CONFIG_BRIDGE_STREAM1_PORT;
    s_streams[1].txd_pin  = CONFIG_BRIDGE_STREAM1_TXD_PIN;
    s_streams[1].rxd_pin  = CONFIG_BRIDGE_STREAM1_RXD_PIN;
#endif
#if CONFIG_BRIDGE_STREAM_COUNT >= 3
    s_streams[2].uart_num = CONFIG_BRIDGE_STREAM2_UART_NUM;
    s_streams[2].tcp_port = CONFIG_BRIDGE_STREAM2_PORT;
    s_streams[2].txd_pin  = CONFIG_BRIDGE_STREAM2_TXD_PIN;
    s_streams[2].rxd_pin  = CONFIG_BRIDGE_STREAM2_RXD_PIN;
#endif
#if CONFIG_BRIDGE_STREAM_COUNT >= 4
    s_streams[3].uart_num = CONFIG_BRIDGE_STREAM3_UART_NUM;
    s_streams[3].tcp_port = CONFIG_BRIDGE_STREAM3_PORT;
    s_streams[3].txd_pin  = CONFIG_BRIDGE_STREAM3_TXD_PIN;
    s_streams[3].rxd_pin  = CONFIG_BRIDGE_STREAM3_RXD_PIN;
#endif

    /* Init semaphores */
    for (int i = 0; i < s_stream_count; i++) {
        s_streams[i].client_connected    = xSemaphoreCreateBinary();
        s_streams[i].client_disconnected = xSemaphoreCreateBinary();
    }

    /* UART init + error tasks */
    for (int i = 0; i < s_stream_count; i++) {
        uart_init(&s_streams[i]);
        xTaskCreate(uart_error_task, "uart_err", 2048, &s_streams[i], tskIDLE_PRIORITY + 1, NULL);
    }

    eth_init();

    /* Wait for an IP address with a finite timeout and retry loop */
    const TickType_t ip_wait = pdMS_TO_TICKS(IP_WAIT_TIMEOUT_SEC * 1000);
    while (true) {
        EventBits_t bits = xEventGroupWaitBits(s_eth_event_group,
                                                ETH_CONNECTED_BIT,
                                                pdFALSE, pdTRUE, ip_wait);
        if (bits & ETH_CONNECTED_BIT) {
            break;
        }
        ESP_LOGW(TAG, "No IP after %ds, retrying...", IP_WAIT_TIMEOUT_SEC);
    }

    /* Advertise via mDNS */
    mdns_advertise(app);

    /* Start HTTP status endpoint and OTA handler */
    status_server_start();

    /* Mark current firmware as valid to cancel any pending rollback.
     * This runs after ETH is up, IP obtained, mDNS advertised, and HTTP
     * server started — if we got here, the firmware is functional. */
    esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "OTA rollback validation: app marked valid");

    /* Create and start RFC2217 servers and stream tasks.
     *
     * Note: single-client enforcement is handled by the component internally.
     * A second client will TCP-connect (backlog=1) but hang without RFC2217
     * negotiation until the first client disconnects. */
    for (int i = 0; i < s_stream_count; i++) {
        rfc2217_server_config_t cfg = {
            .ctx                    = &s_streams[i],
            .on_client_connected    = on_client_connected,
            .on_client_disconnected = on_client_disconnected,
            .on_baudrate            = on_baudrate,
            .on_control             = on_control,
            .on_purge               = on_purge,
            .on_data_received       = on_data_received,
            .port                   = s_streams[i].tcp_port,
            .task_stack_size        = 4096,
            .task_priority          = tskIDLE_PRIORITY + 5,
            .task_core_id           = tskNO_AFFINITY,
        };
        ESP_ERROR_CHECK(rfc2217_server_create(&cfg, &s_streams[i].server));
        server_start(&s_streams[i]);
        xTaskCreate(stream_task, "stream", 4096, &s_streams[i], tskIDLE_PRIORITY + 3, NULL);
    }

    vTaskDelete(NULL);  /* app_main exits; stream tasks run forever */
}
