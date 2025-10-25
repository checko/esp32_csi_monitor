#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include <errno.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "nvs_flash.h"

#include "esp_wifi.h"
#include "esp_mac.h"
#include "ping/ping_sock.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

#define CSI_QUEUE_DEPTH     16
#define CSI_DATA_MAX_LEN    1024
#define CSI_PAYLOAD_MAX_LEN 4096

#define TAG "wifi_csi_monitor"

typedef struct {
    uint64_t timestamp_us;
    wifi_pkt_rx_ctrl_t rx_ctrl;
    uint8_t mac[6];
    uint8_t dmac[6];
    bool first_word_invalid;
    uint16_t len;
    int8_t data[CSI_DATA_MAX_LEN];
} csi_sample_t;

typedef struct __attribute__((packed)) {
    uint64_t timestamp_us;
    int8_t rssi;
    int8_t noise_floor;
    uint8_t channel;
    uint8_t secondary_channel;
    uint8_t first_word_invalid;
    uint8_t reserved;
    uint16_t data_len;
    uint8_t src_mac[6];
    uint8_t dst_mac[6];
} csi_udp_header_t;

static EventGroupHandle_t s_wifi_event_group;
static QueueHandle_t s_csi_queue;
static int s_retry_num;
static uint32_t s_csi_dropped;
static int s_udp_socket = -1;
static struct sockaddr_in s_udp_dest;
static esp_ping_handle_t s_ping_handle;

static void close_udp_socket(void)
{
    if (s_udp_socket >= 0) {
        shutdown(s_udp_socket, 0);
        close(s_udp_socket);
        s_udp_socket = -1;
    }
}

static esp_err_t init_udp_socket(void)
{
    if (s_udp_socket >= 0) {
        return ESP_OK;
    }

    memset(&s_udp_dest, 0, sizeof(s_udp_dest));
    s_udp_dest.sin_family = AF_INET;
    s_udp_dest.sin_port = htons(CONFIG_WIFI_CSI_MONITOR_UDP_PORT);

    if (inet_pton(AF_INET, CONFIG_WIFI_CSI_MONITOR_UDP_HOST, &s_udp_dest.sin_addr) != 1) {
        ESP_LOGE(TAG, "Invalid UDP host IP: %s", CONFIG_WIFI_CSI_MONITOR_UDP_HOST);
        return ESP_FAIL;
    }

    s_udp_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_udp_socket < 0) {
        ESP_LOGE(TAG, "Unable to create UDP socket: errno=%d", errno);
        return ESP_FAIL;
    }

    const int opt = 1;
    setsockopt(s_udp_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    ESP_LOGI(TAG, "CSI UDP sink %s:%d", CONFIG_WIFI_CSI_MONITOR_UDP_HOST, CONFIG_WIFI_CSI_MONITOR_UDP_PORT);
    return ESP_OK;
}

static void stop_ping_session(void)
{
    if (s_ping_handle) {
        esp_ping_stop(s_ping_handle);
        esp_ping_delete_session(s_ping_handle);
        s_ping_handle = NULL;
    }
}

static void ping_on_success(esp_ping_handle_t hdl, void *args)
{
    uint32_t elapsed_time;
    uint32_t recv_len;
    uint16_t seqno;
    ip_addr_t target;

    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed_time, sizeof(elapsed_time));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &recv_len, sizeof(recv_len));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target, sizeof(target));

#ifdef CONFIG_LWIP_IPV4
    if (IP_IS_V4(&target)) {
        ESP_LOGI(TAG, "Ping reply: %s seq=%" PRIu16 " time=%" PRIu32 " ms len=%" PRIu32,
                 inet_ntoa(*ip_2_ip4(&target)), seqno, elapsed_time, recv_len);
    }
#endif
}

static void ping_on_timeout(esp_ping_handle_t hdl, void *args)
{
    uint16_t seqno;
    ip_addr_t target;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target, sizeof(target));
#ifdef CONFIG_LWIP_IPV4
    if (IP_IS_V4(&target)) {
        ESP_LOGW(TAG, "Ping timeout: %s seq=%" PRIu16, inet_ntoa(*ip_2_ip4(&target)), seqno);
    }
#endif
}

static void start_ping_session(void)
{
    if (s_ping_handle) {
        return;
    }

    ip_addr_t target_addr = { 0 };
    if (!ipaddr_aton(CONFIG_WIFI_CSI_MONITOR_PING_TARGET, &target_addr)) {
        ESP_LOGE(TAG, "Invalid ping target: %s", CONFIG_WIFI_CSI_MONITOR_PING_TARGET);
        return;
    }

    esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
    ping_config.count = ESP_PING_COUNT_INFINITE;
    ping_config.interval_ms = CONFIG_WIFI_CSI_MONITOR_PING_INTERVAL_MS;
    ping_config.timeout_ms = CONFIG_WIFI_CSI_MONITOR_PING_INTERVAL_MS;
    ping_config.target_addr = target_addr;

    esp_ping_callbacks_t cbs = {
        .cb_args = NULL,
        .on_ping_success = ping_on_success,
        .on_ping_timeout = ping_on_timeout,
        .on_ping_end = NULL,
    };

    esp_err_t err = esp_ping_new_session(&ping_config, &cbs, &s_ping_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create ping session: %s", esp_err_to_name(err));
        s_ping_handle = NULL;
        return;
    }

    err = esp_ping_start(s_ping_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start ping session: %s", esp_err_to_name(err));
        stop_ping_session();
        return;
    }

    ESP_LOGI(TAG, "Started continuous ping to %s every %" PRIu32 " ms",
             CONFIG_WIFI_CSI_MONITOR_PING_TARGET, (uint32_t)CONFIG_WIFI_CSI_MONITOR_PING_INTERVAL_MS);
}

static void wifi_csi_callback(void *ctx, wifi_csi_info_t *info)
{
    if (!info || info->len == 0) {
        return;
    }

    if (info->len > CSI_DATA_MAX_LEN) {
        ESP_LOGW(TAG, "CSI frame too large (%u > %u), dropping", info->len, CSI_DATA_MAX_LEN);
        return;
    }

    csi_sample_t sample = { 0 };
    sample.timestamp_us = esp_timer_get_time();
    sample.rx_ctrl = info->rx_ctrl;
    memcpy(sample.mac, info->mac, sizeof(sample.mac));
    memcpy(sample.dmac, info->dmac, sizeof(sample.dmac));
    sample.first_word_invalid = info->first_word_invalid;
    sample.len = info->len;
    memcpy(sample.data, info->buf, sample.len);

    if (xQueueSend(s_csi_queue, &sample, 0) != pdTRUE) {
        s_csi_dropped++;
        if ((s_csi_dropped % 100) == 0) {
            ESP_LOGW(TAG, "CSI queue full, dropped %" PRIu32 " samples", s_csi_dropped);
        }
    }
}

static void format_mac(const uint8_t *mac, char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void csi_consumer_task(void *arg)
{
    csi_sample_t sample;
    const size_t header_size = sizeof(csi_udp_header_t);
    uint8_t *payload = malloc(header_size + CSI_DATA_MAX_LEN);
    if (!payload) {
        ESP_LOGE(TAG, "Failed to allocate CSI payload buffer");
        vTaskDelete(NULL);
        return;
    }

    while (true) {
        if (xQueueReceive(s_csi_queue, &sample, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        char src_mac[18];
        char dst_mac[18];
        format_mac(sample.mac, src_mac, sizeof(src_mac));
        format_mac(sample.dmac, dst_mac, sizeof(dst_mac));

        if (s_udp_socket >= 0) {
            csi_udp_header_t header = {
                .timestamp_us = sample.timestamp_us,
                .rssi = sample.rx_ctrl.rssi,
                .noise_floor = sample.rx_ctrl.noise_floor,
                .channel = sample.rx_ctrl.channel,
                .secondary_channel = sample.rx_ctrl.secondary_channel,
                .first_word_invalid = sample.first_word_invalid ? 1 : 0,
                .reserved = 0,
                .data_len = sample.len,
            };
            memcpy(header.src_mac, sample.mac, sizeof(header.src_mac));
            memcpy(header.dst_mac, sample.dmac, sizeof(header.dst_mac));

            memcpy(payload, &header, header_size);
            memcpy(payload + header_size, sample.data, sample.len);

            ssize_t sent = sendto(s_udp_socket, payload, header_size + sample.len, 0,
                                  (struct sockaddr *)&s_udp_dest, sizeof(s_udp_dest));
            if (sent < 0) {
                ESP_LOGW(TAG, "Failed to send CSI payload over UDP: errno=%d", errno);
            } else if (sent != (ssize_t)(header_size + sample.len)) {
                ESP_LOGW(TAG, "Partial CSI payload sent (%d/%d bytes)", (int)sent, (int)(header_size + sample.len));
            }
        }

#if CONFIG_WIFI_CSI_MONITOR_LOG_RAW_DATA
        const int preview = sample.len < 16 ? sample.len : 16;
        char preview_buf[128];
        int w = snprintf(preview_buf, sizeof(preview_buf), "CSI len=%u rssi=%d data[0..%d]={",
                         sample.len, sample.rx_ctrl.rssi, preview - 1);
        for (int i = 0; i < preview && w < (int)sizeof(preview_buf) - 3; ++i) {
            w += snprintf(preview_buf + w, sizeof(preview_buf) - w, "%d%s",
                          (int)sample.data[i], (i + 1 == preview) ? "" : ",");
        }
        if (w < (int)sizeof(preview_buf) - 2) {
            preview_buf[w++] = '}';
            preview_buf[w] = '\0';
        } else {
            preview_buf[sizeof(preview_buf) - 2] = '}';
            preview_buf[sizeof(preview_buf) - 1] = '\0';
        }
        ESP_LOGI(TAG, "%s", preview_buf);
#endif
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < 5) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "Retry to connect to the AP");
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
        close_udp_socket();
        stop_ping_session();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        if (init_udp_socket() == ESP_OK) {
            start_ping_session();
        }
    }
}

static void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = CONFIG_WIFI_CSI_MONITOR_WIFI_SSID,
            .password = CONFIG_WIFI_CSI_MONITOR_WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
        },
    };

    if (strlen((const char *)wifi_config.sta.password) == 0) {
        wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_ERROR_CHECK(esp_wifi_start());

    wifi_csi_config_t csi_config = {
        .lltf_en = true,
        .htltf_en = true,
        .stbc_htltf2_en = true,
        .ltf_merge_en = true,
        .channel_filter_en = true,
        .manu_scale = false,
        .shift = 0,
        .dump_ack_en = false,
    };

    ESP_ERROR_CHECK(esp_wifi_set_csi_rx_cb(wifi_csi_callback, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_csi_config(&csi_config));
    ESP_ERROR_CHECK(esp_wifi_set_csi(true));

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to SSID:%s", CONFIG_WIFI_CSI_MONITOR_WIFI_SSID);
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGE(TAG, "Failed to connect to SSID:%s", CONFIG_WIFI_CSI_MONITOR_WIFI_SSID);
    } else {
        ESP_LOGE(TAG, "Unexpected event");
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(ret);
    }

    s_csi_queue = xQueueCreate(CSI_QUEUE_DEPTH, sizeof(csi_sample_t));
    if (!s_csi_queue) {
        ESP_LOGE(TAG, "Failed to create CSI queue");
        return;
    }

    BaseType_t task_ret = xTaskCreatePinnedToCore(
        csi_consumer_task, "csi_consumer", 8192, NULL, 5, NULL, 0);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to start CSI consumer task");
        return;
    }

    wifi_init_sta();
}
