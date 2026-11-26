/*
 * SPDX-FileCopyrightText: 2022-2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/ip4_addr.h"
#include "nvs_flash.h"
#include "onewire_bus.h"
#include "ds18b20.h"

#define HISTORY_SIZE 144

static const char *TAG = "example";

typedef struct {
    int64_t time_ms;
    float temperatures[CONFIG_FRIDGE_MAX_SENSORS];
    bool valid[CONFIG_FRIDGE_MAX_SENSORS];
} history_entry_t;

static ds18b20_device_handle_t s_sensors[CONFIG_FRIDGE_MAX_SENSORS];
static int s_sensor_count;
static history_entry_t s_history[HISTORY_SIZE];
static size_t s_history_count;
static size_t s_history_write_index;
static SemaphoreHandle_t s_state_mutex;
static char s_wifi_mode[4] = "STA";
static char s_ip_address[16];
static int s_wifi_retry_count;
static bool s_ap_mode;
static bool s_ap_fallback_started;
static esp_netif_t *s_ap_netif;

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static void set_network_state(const char *mode, const char *ip_address)
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    snprintf(s_wifi_mode, sizeof(s_wifi_mode), "%s", mode);
    snprintf(s_ip_address, sizeof(s_ip_address), "%s", ip_address);
    xSemaphoreGive(s_state_mutex);
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start);
}

static esp_err_t send_json_chunk(httpd_req_t *req, const char *chunk)
{
    return httpd_resp_sendstr_chunk(req, chunk);
}

static esp_err_t temperature_get_handler(httpd_req_t *req)
{
    char buffer[512];
    char wifi_mode[sizeof(s_wifi_mode)];
    char ip_address[sizeof(s_ip_address)];
    int sensor_count;
    size_t history_count;
    size_t first_record;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    sensor_count = s_sensor_count;
    history_count = s_history_count;
    first_record = history_count < HISTORY_SIZE ? 0 : s_history_write_index;
    snprintf(wifi_mode, sizeof(wifi_mode), "%s", s_wifi_mode);
    snprintf(ip_address, sizeof(ip_address), "%s", s_ip_address);
    xSemaphoreGive(s_state_mutex);

    int length = snprintf(buffer, sizeof(buffer),
                          "{\"uptime_ms\":%lld,\"sample_interval_s\":%d,"
                          "\"sensor_count\":%d,\"history_limit\":%d,"
                          "\"wifi_mode\":\"%s\",\"ip\":\"%s\",\"history\":[",
                          (long long)(esp_timer_get_time() / 1000),
                          CONFIG_FRIDGE_SAMPLE_INTERVAL_SECONDS, sensor_count,
                          HISTORY_SIZE, wifi_mode, ip_address);
    if (length < 0 || length >= sizeof(buffer)) {
        return ESP_FAIL;
    }
    ESP_RETURN_ON_ERROR(send_json_chunk(req, buffer), TAG, "Failed to send JSON header");

    for (size_t i = 0; i < history_count; i++) {
        history_entry_t entry;
        size_t index = (first_record + i) % HISTORY_SIZE;

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        memcpy(&entry, &s_history[index], sizeof(entry));
        xSemaphoreGive(s_state_mutex);

        length = snprintf(buffer, sizeof(buffer), "%s{\"time_ms\":%lld,\"temperatures\":[",
                          i == 0 ? "" : ",", (long long)entry.time_ms);
        if (length < 0 || length >= sizeof(buffer)) {
            return ESP_FAIL;
        }
        ESP_RETURN_ON_ERROR(send_json_chunk(req, buffer), TAG, "Failed to send history entry");

        for (int sensor = 0; sensor < sensor_count; sensor++) {
            if (entry.valid[sensor]) {
                length = snprintf(buffer, sizeof(buffer), "%s%.2f", sensor == 0 ? "" : ",",
                                  entry.temperatures[sensor]);
            } else {
                length = snprintf(buffer, sizeof(buffer), "%snull", sensor == 0 ? "" : ",");
            }
            if (length < 0 || length >= sizeof(buffer)) {
                return ESP_FAIL;
            }
            ESP_RETURN_ON_ERROR(send_json_chunk(req, buffer), TAG, "Failed to send temperature");
        }
        ESP_RETURN_ON_ERROR(send_json_chunk(req, "]}"), TAG, "Failed to finish history entry");
    }

    ESP_RETURN_ON_ERROR(send_json_chunk(req, "]}"), TAG, "Failed to finish JSON response");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t start_web_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 2;
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "Failed to start HTTP server");

    const httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get_handler,
    };
    const httpd_uri_t temperature = {
        .uri = "/api/temperature",
        .method = HTTP_GET,
        .handler = temperature_get_handler,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &root), TAG, "Failed to register root URI");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &temperature), TAG, "Failed to register temperature URI");
    ESP_LOGI(TAG, "HTTP server started");
    return ESP_OK;
}

static void start_ap_mode(void)
{
    wifi_config_t ap_config = {
        .ap = {
            .channel = 1,
            .max_connection = 4,
            .authmode = strlen(CONFIG_FRIDGE_AP_PASSWORD) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
        },
    };
    snprintf((char *)ap_config.ap.ssid, sizeof(ap_config.ap.ssid), "%s", CONFIG_FRIDGE_AP_SSID);
    ap_config.ap.ssid_len = strlen(CONFIG_FRIDGE_AP_SSID);
    snprintf((char *)ap_config.ap.password, sizeof(ap_config.ap.password), "%s", CONFIG_FRIDGE_AP_PASSWORD);

    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (s_ap_netif == NULL) {
            ESP_LOGE(TAG, "Failed to create access point network interface");
            return;
        }
    }

    s_ap_mode = true;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    set_network_state("AP", "192.168.4.1");
    ESP_LOGI(TAG, "Access point '%s' started, open http://192.168.4.1/", CONFIG_FRIDGE_AP_SSID);
}

static void ap_fallback_task(void *argument)
{
    s_ap_mode = true;
    ESP_ERROR_CHECK(esp_wifi_stop());
    start_ap_mode();
    vTaskDelete(NULL);
}

static void wifi_event_handler(void *argument, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED && !s_ap_mode) {
        set_network_state("STA", "");
        s_wifi_retry_count++;
        if (s_wifi_retry_count <= CONFIG_FRIDGE_WIFI_MAX_RETRY) {
            ESP_LOGW(TAG, "Wi-Fi disconnected, attempt %d/%d",
                     s_wifi_retry_count, CONFIG_FRIDGE_WIFI_MAX_RETRY);
            esp_wifi_connect();
        } else if (!s_ap_fallback_started) {
            s_ap_fallback_started = true;
            ESP_LOGW(TAG, "Home Wi-Fi unavailable, starting fallback access point");
            xTaskCreate(ap_fallback_task, "ap_fallback", 4096, NULL, 5, NULL);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = event_data;
        s_wifi_retry_count = 0;
        char ip_address[16];
        snprintf(ip_address, sizeof(ip_address), IPSTR, IP2STR(&event->ip_info.ip));
        set_network_state("STA", ip_address);
        ESP_LOGI(TAG, "Connected to home Wi-Fi, open http://" IPSTR "/", IP2STR(&event->ip_info.ip));
    }
}

static void initialise_wifi(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    if (strlen(CONFIG_FRIDGE_WIFI_SSID) == 0) {
        start_ap_mode();
        return;
    }

    wifi_config_t sta_config = {
        .sta = {
            .threshold.authmode = strlen(CONFIG_FRIDGE_WIFI_PASSWORD) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
        },
    };
    snprintf((char *)sta_config.sta.ssid, sizeof(sta_config.sta.ssid), "%s", CONFIG_FRIDGE_WIFI_SSID);
    snprintf((char *)sta_config.sta.password, sizeof(sta_config.sta.password), "%s", CONFIG_FRIDGE_WIFI_PASSWORD);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Connecting to Wi-Fi network '%s'", CONFIG_FRIDGE_WIFI_SSID);
}

static void save_measurement(const history_entry_t *entry)
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    memcpy(&s_history[s_history_write_index], entry, sizeof(*entry));
    s_history_write_index = (s_history_write_index + 1) % HISTORY_SIZE;
    if (s_history_count < HISTORY_SIZE) {
        s_history_count++;
    }
    xSemaphoreGive(s_state_mutex);
}

static void temperature_task(void *argument)
{
    TickType_t last_wake_time = xTaskGetTickCount();

    while (true) {
        history_entry_t entry = {
            .time_ms = esp_timer_get_time() / 1000,
        };

        for (int i = 0; i < s_sensor_count; i++) {
            esp_err_t result = ds18b20_trigger_temperature_conversion(s_sensors[i]);
            if (result == ESP_OK) {
                result = ds18b20_get_temperature(s_sensors[i], &entry.temperatures[i]);
            }
            entry.valid[i] = result == ESP_OK;
            if (entry.valid[i]) {
                ESP_LOGI(TAG, "Temperature from DS18B20[%d]: %.2f C", i, entry.temperatures[i]);
            } else {
                ESP_LOGE(TAG, "Failed to read DS18B20[%d]: %s", i, esp_err_to_name(result));
            }
        }
        save_measurement(&entry);
        xTaskDelayUntil(&last_wake_time, pdMS_TO_TICKS(CONFIG_FRIDGE_SAMPLE_INTERVAL_SECONDS * 1000));
    }
}

static void initialise_sensors(void)
{
    onewire_bus_handle_t bus;
    onewire_bus_config_t bus_config = {
        .bus_gpio_num = CONFIG_FRIDGE_ONEWIRE_GPIO,
        .flags = {
            .en_pull_up = true,
        },
    };
    onewire_bus_rmt_config_t rmt_config = {
        .max_rx_bytes = 10,
    };
    ESP_ERROR_CHECK(onewire_new_bus_rmt(&bus_config, &rmt_config, &bus));
    ESP_LOGI(TAG, "1-Wire bus installed on GPIO%d", CONFIG_FRIDGE_ONEWIRE_GPIO);

    onewire_device_iter_handle_t iter = NULL;
    onewire_device_t next_onewire_device;
    esp_err_t search_result = ESP_OK;

    ESP_ERROR_CHECK(onewire_new_device_iter(bus, &iter));
    ESP_LOGI(TAG, "Device iterator created, start searching...");
    do {
        search_result = onewire_device_iter_get_next(iter, &next_onewire_device);
        if (search_result == ESP_OK) {
            ds18b20_config_t ds_config = {};
            if (ds18b20_new_device(&next_onewire_device, &ds_config, &s_sensors[s_sensor_count]) == ESP_OK) {
                ESP_LOGI(TAG, "Found DS18B20[%d], address: %016llX", s_sensor_count,
                         next_onewire_device.address);
                s_sensor_count++;
                if (s_sensor_count >= CONFIG_FRIDGE_MAX_SENSORS) {
                    ESP_LOGI(TAG, "Maximum DS18B20 count reached, stopping search");
                    break;
                }
            } else {
                ESP_LOGI(TAG, "Found unknown device, address: %016llX", next_onewire_device.address);
            }
        }
    } while (search_result != ESP_ERR_NOT_FOUND);
    ESP_ERROR_CHECK(onewire_del_device_iter(iter));
    ESP_LOGI(TAG, "Searching done, %d DS18B20 device(s) found", s_sensor_count);

    for (int i = 0; i < s_sensor_count; i++) {
        ESP_ERROR_CHECK(ds18b20_set_resolution(s_sensors[i], DS18B20_RESOLUTION_12B));
    }
}

void app_main(void)
{
    s_state_mutex = xSemaphoreCreateMutex();
    if (s_state_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create state mutex");
        return;
    }

    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES || nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_result);

    initialise_sensors();
    initialise_wifi();
    ESP_ERROR_CHECK(start_web_server());
    xTaskCreate(temperature_task, "temperature", 4096, NULL, 5, NULL);
}
