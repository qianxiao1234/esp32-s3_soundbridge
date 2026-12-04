#pragma once

/* 设备描述，返回 malloc 字符串，调用方负责 free */
char *upnp_device_desc(void);

/* 三个服务的 SCPD */
const char *upnp_avt_scpd(void);
const char *upnp_rcs_scpd(void);
const char *upnp_cm_scpd(void);

/* ConnectionManager 的 Sink 协议表（与 Windows DMR 对齐，网易云靠它放行） */
const char *upnp_sink_protocol_info(void);
