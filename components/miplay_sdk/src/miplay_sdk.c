#include "miplay.h"
#include "esp_log.h"
#include <string.h>
#include "miplay_crypto.h"

static const char *TAG = "miplay";
static bool s_running = false;
static miplay_cfg_t s_cfg;

esp_err_t miplay_mdns_start(const miplay_cfg_t *cfg);
esp_err_t miplay_mdns_stop(void);
esp_err_t miplay_ctrl_start(const miplay_cfg_t *cfg);
esp_err_t miplay_ctrl_stop(void);

esp_err_t miplay_start(const miplay_cfg_t *cfg)
{
    if (s_running) return ESP_OK;
    if (!cfg || !cfg->receiver_name || !cfg->device_id) return ESP_ERR_INVALID_ARG;

    miplay_crc_init();
    s_cfg = *cfg;
    if (s_cfg.tcp_port == 0) s_cfg.tcp_port = MIPLAY_TCP_PORT;

    ESP_LOGI(TAG, "starting: name=%s id=%s tcp=%u",
             s_cfg.receiver_name, s_cfg.device_id, s_cfg.tcp_port);

    esp_err_t err = miplay_mdns_start(&s_cfg);
    if (err != ESP_OK) { ESP_LOGE(TAG, "mdns: %s", esp_err_to_name(err)); return err; }

    err = miplay_ctrl_start(&s_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ctrl: %s", esp_err_to_name(err));
        miplay_mdns_stop();
        return err;
    }
    s_running = true;
    return ESP_OK;
}

esp_err_t miplay_stop(void)
{
    if (!s_running) return ESP_OK;
    miplay_ctrl_stop();
    miplay_mdns_stop();
    s_running = false;
    ESP_LOGI(TAG, "stopped");
    return ESP_OK;
}

bool miplay_is_running(void) { return s_running; }
