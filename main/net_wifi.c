#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "app_cfg.h"
#include "net_wifi.h"

static const char *TAG = "wifi";
static EventGroupHandle_t s_eg;
static const int GOT_IP = BIT0;
static bool s_ap_mode;
static char s_ip[16] = "0.0.0.0";

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            if (!s_ap_mode) {
                ESP_LOGW(TAG, "STA disconnected, retry");
                esp_wifi_connect();
            }
        } else if (id == WIFI_EVENT_AP_START) {
            xEventGroupSetBits(s_eg, GOT_IP);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "got ip %s", s_ip);
        xEventGroupSetBits(s_eg, GOT_IP);
    }
}

static void load_creds(char *ssid, size_t slen, char *pass, size_t plen)
{
    strlcpy(ssid, DEFAULT_SSID, slen);
    strlcpy(pass, DEFAULT_PASSWORD, plen);

    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t n = slen;
        if (nvs_get_str(h, "ssid", ssid, &n) != ESP_OK) {
            strlcpy(ssid, DEFAULT_SSID, slen);
        }
        n = plen;
        if (nvs_get_str(h, "pass", pass, &n) != ESP_OK) {
            strlcpy(pass, DEFAULT_PASSWORD, plen);
        }
        nvs_close(h);
    }
}

esp_err_t wifi_save_creds(const char *ssid, const char *pass)
{
    if (!ssid || !pass || !ssid[0] || strlen(ssid) > 32 || strlen(pass) > 63) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open("wifi", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "pass", pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t wifi_start(void)
{
    s_eg = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        on_wifi_event, NULL, NULL));

    char ssid[33], pass[65];
    load_creds(ssid, sizeof(ssid), pass, sizeof(pass));

    wifi_config_t sta = { 0 };
    strlcpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, pass, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "connecting to \"%s\"", ssid);
    EventBits_t bits = xEventGroupWaitBits(s_eg, GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));
    if (bits & GOT_IP) {
        /* 关省电，降低流媒体抖动 */
        esp_wifi_set_ps(WIFI_PS_NONE);
        return ESP_OK;
    }

    ESP_LOGW(TAG, "STA failed, falling back to AP mode");
    s_ap_mode = true;
    esp_wifi_stop();
    esp_netif_create_default_wifi_ap();

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, AP_SSID, sizeof(ap.ap.ssid));
    strlcpy((char *)ap.ap.password, AP_PASSWORD, sizeof(ap.ap.password));
    ap.ap.ssid_len       = strlen(AP_SSID);
    ap.ap.max_connection = 4;
    ap.ap.authmode       = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    xEventGroupWaitBits(s_eg, GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
    strlcpy(s_ip, "192.168.4.1", sizeof(s_ip));
    ESP_LOGI(TAG, "AP mode: %s / %s", AP_SSID, AP_PASSWORD);
    return ESP_OK;
}

bool wifi_is_ap(void)
{
    return s_ap_mode;
}

const char *wifi_ip(void)
{
    return s_ip;
}
