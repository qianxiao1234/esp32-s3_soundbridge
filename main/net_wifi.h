#pragma once

#include <stdbool.h>
#include "esp_err.h"

esp_err_t wifi_start(void);
bool      wifi_is_ap(void);
const char *wifi_ip(void);
esp_err_t wifi_save_creds(const char *ssid, const char *pass);
