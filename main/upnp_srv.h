#pragma once

#include "esp_err.h"

esp_err_t upnp_srv_start(void);

/* 状态变化时置脏，由事件任务推送 LastChange */
void upnp_mark_av_changed(void);
void upnp_mark_rc_changed(void);
