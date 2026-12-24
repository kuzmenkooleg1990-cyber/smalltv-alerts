#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_netif.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "cJSON.h"

#define TAG "SMALLTV"

// Піни дисплея ST7789 SmallTV
#define PIN_NUM_SCLK   6
#define PIN_NUM_MOSI   7
#define PIN_NUM_CS     5
#define PIN_NUM_DC     4
#define PIN_NUM_RST    3
#define PIN_NUM_BK_LIGHT 2

#define LCD_H_RES 240
#define LCD_V_RES 240

// Кольори RGB565
#define COLOR_RED   0xF800
#define COLOR_GREEN 0x07E0
#define COLOR_BLUE  0x001F
#define COLOR_BLACK 0x0000

#define ALERT_URL "http://ubilling.net.ua/aerialalerts/"
#define REGION_NAME "Дніпропетровська область"

static esp_lcd_panel_handle_t panel_handle = NULL;
static uint16_t line_buf[LCD_H_RES];
static EventGroupHandle_t wifi_event_group;
const int WIFI_CONNECTED_BIT = BIT0;
const int WIFI_FAIL_BIT      = BIT1;
static int retry_num = 0;

static char http_response_buf[8192];
static int http_response_len = 0;

// Заливка всього екрана одним кольором
static void fill_screen(uint16_t color) {
    // Swap bytes для SPI ST7789
    uint16_t swapped = (color >> 8) | (color << 8);
    for (int i = 0; i < LCD_H_RES; i++) {
        line_buf[i] = swapped;
    }
    for (int y = 0; y < LCD_V_RES; y++) {
        esp_lcd_panel_draw_bitmap(panel_handle, 0, y, LCD_H_RES, y + 1, line_buf);
    }
}

static void init_display(void) {
    gpio_config_t bk_gpio_config = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << PIN_NUM_BK_LIGHT
    };
    gpio_config(&bk_gpio_config);
    gpio_set_level(PIN_NUM_BK_LIGHT, 1);

    spi_bus_config_t buscfg = {
        .sclk_io_num = PIN_NUM_SCLK,
        .mosi_io_num = PIN_NUM_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * 2 * 10
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = PIN_NUM_DC,
        .cs_gpio_num = PIN_NUM_CS,
        .pclk_hz = 20 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config, &io_handle));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_NUM_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));
}

// Збереження / читання Wi-Fi з NVS
static bool load_wifi_creds(char *ssid, size_t ssid_len, char *pass, size_t pass_len) {
    nvs_handle_t handle;
    if (nvs_open("wifi_cfg", NVS_READONLY, &handle) != ESP_OK) return false;
    bool ok = (nvs_get_str(handle, "ssid", ssid, &ssid_len) == ESP_OK) &&
              (nvs_get_str(handle, "pass", pass, &pass_len) == ESP_OK);
    nvs_close(handle);
    return ok && strlen(ssid) > 0;
}

static void save_wifi_creds(const char *ssid, const char *pass) {
    nvs_handle_t handle;
    if (nvs_open("wifi_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_str(handle, "ssid", ssid);
        nvs_set_str(handle, "pass", pass);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

// Веб-сторінка налаштування Wi-Fi
static esp_err_t root_get_handler(httpd_req_t *req) {
    const char *html =
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>SmallTV Wi-Fi</title>"
        "<style>body{font-family:sans-serif;text-align:center;background:#111;color:#fff;padding:20px;}"
        "input,button{width:90%;max-width:300px;padding:12px;margin:8px;border-radius:8px;border:none;font-size:16px;}"
        "button{background:#28a745;color:#fff;font-weight:bold;}</style></head><body>"
        "<h2>SmallTV Alerts Wi-Fi</h2>"
        "<form action='/save' method='POST'>"
        "<input name='ssid' placeholder='Wi-Fi Name (SSID)' required><br>"
        "<input name='pass' type='password' placeholder='Wi-Fi Password'><br>"
        "<button type='submit'>Save & Restart</button></form></body></html>";
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void url_decode(char *dst, const char *src) {
    while (*src) {
        if (*src == '+') { *dst++ = ' '; src++; }
        else if (*src == '%' && src[1] && src[2]) {
            char hex[3] = { src[1], src[2], 0 };
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 3;
        } else { *dst++ = *src++; }
    }
    *dst = '\0';
}

static esp_err_t save_post_handler(httpd_req_t *req) {
    char buf[256] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) return ESP_FAIL;

    char ssid[64] = {0}, pass[64] = {0};
    char raw_ssid[128] = {0}, raw_pass[128] = {0};

    if (httpd_query_key_value(buf, "ssid", raw_ssid, sizeof(raw_ssid)) == ESP_OK) {
        url_decode(ssid, raw_ssid);
    }
    if (httpd_query_key_value(buf, "pass", raw_pass, sizeof(raw_pass)) == ESP_OK) {
        url_decode(pass, raw_pass);
    }

    save_wifi_creds(ssid, pass);
    httpd_resp_send(req, "<h2>Saved! Restarting...</h2>", HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static void start_ap_portal(void) {
    fill_screen(COLOR_BLUE);
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t ap_config = {
        .ap = {
            .ssid = "SmallTV-Alerts",
            .ssid_len = strlen("SmallTV-Alerts"),
            .max_connection = 4,
            .authmode = WIFI_AUTH_OPEN
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root_uri = { .uri = "/", .method = HTTP_GET, .handler = root_get_handler };
        httpd_uri_t save_uri = { .uri = "/save", .method = HTTP_POST, .handler = save_post_handler };
        httpd_register_uri_handler(server, &root_uri);
        httpd_register_uri_handler(server, &save_uri);
    }
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (retry_num < 10) {
            esp_wifi_connect();
            retry_num++;
        } else {
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        retry_num = 0;
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        int copy_len = evt->data_len;
        if (http_response_len + copy_len >= sizeof(http_response_buf) - 1) {
            copy_len = sizeof(http_response_buf) - 1 - http_response_len;
        }
        if (copy_len > 0) {
            memcpy(http_response_buf + http_response_len, evt->data, copy_len);
            http_response_len += copy_len;
            http_response_buf[http_response_len] = '\0';
        }
    }
    return ESP_OK;
}

static void check_alert_loop(void) {
    while (1) {
        http_response_len = 0;
        http_response_buf[0] = '\0';

        esp_http_client_config_t config = {
            .url = ALERT_URL,
            .event_handler = http_event_handler,
            .timeout_ms = 6000,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        esp_err_t err = esp_http_client_perform(client);

        if (err == ESP_OK && esp_http_client_get_status_code(client) == 200) {
            cJSON *root = cJSON_Parse(http_response_buf);
            if (root) {
                cJSON *states = cJSON_GetObjectItem(root, "states");
                cJSON *region = states ? cJSON_GetObjectItem(states, REGION_NAME) : NULL;
                cJSON *alertnow = region ? cJSON_GetObjectItem(region, "alertnow") : NULL;
                if (cJSON_IsBool(alertnow) && cJSON_IsTrue(alertnow)) {
                    fill_screen(COLOR_RED);
                } else {
                    fill_screen(COLOR_GREEN);
                }
                cJSON_Delete(root);
            }
        }
        esp_http_client_cleanup(client);
        vTaskDelay(pdMS_TO_TICKS(15000));
    }
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    init_display();
    fill_screen(COLOR_BLACK);

    char ssid[64] = {0}, pass[64] = {0};
    if (!load_wifi_creds(ssid, sizeof(ssid), pass, sizeof(pass))) {
        start_ap_portal();
        return;
    }

    wifi_event_group = xEventGroupCreate();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);

    wifi_config_t wifi_config = {0};
    strncpy((char*)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strncpy((char*)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & WIFI_CONNECTED_BIT) {
        check_alert_loop();
    } else {
        start_ap_portal();
    }
}
