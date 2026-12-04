#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "esp_log.h"

#include "app_cfg.h"
#include "net_wifi.h"
#include "ssdp.h"
#include "source_arbiter.h"

static const char *TAG = "ssdp";
#define SSDP_ADDR "239.255.255.250"
#define SSDP_PORT 1900

static const char *ST_ROOT = "upnp:rootdevice";
static const char *ST_UUID = "uuid:" DEVICE_UUID;
static const char *ST_DMR  = "urn:schemas-upnp-org:device:MediaRenderer:1";

static int send_to(int sock, const struct sockaddr_in *dst, const char *msg, size_t len)
{
    return sendto(sock, msg, len, 0, (const struct sockaddr *)dst, sizeof(*dst));
}

static void reply_one(int sock, const struct sockaddr_in *dst, const char *st, const char *usn)
{
    char buf[768];
    int n = snprintf(buf, sizeof(buf),
        "HTTP/1.1 200 OK\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "EXT:\r\n"
        "LOCATION: http://%s:%d/dlna/description.xml\r\n"
        "SERVER: Linux/1.0 UPnP/1.0 DLNADOC/1.50 %s/1.0\r\n"
        "ST: %s\r\n"
        "USN: %s\r\n"
        "Content-Length: 0\r\n\r\n",
        wifi_ip(), HTTP_PORT, DEVICE_MODEL, st, usn);
    if (n > 0 && (size_t)n < sizeof(buf)) send_to(sock, dst, buf, (size_t)n);
}

static void notify_one(int sock, const struct sockaddr_in *dst, const char *nt, const char *usn)
{
    char buf[768];
    int n = snprintf(buf, sizeof(buf),
        "NOTIFY * HTTP/1.1\r\n"
        "HOST: " SSDP_ADDR ":%d\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "LOCATION: http://%s:%d/dlna/description.xml\r\n"
        "SERVER: Linux/1.0 UPnP/1.0 DLNADOC/1.50 %s/1.0\r\n"
        "NT: %s\r\n"
        "NTS: ssdp:alive\r\n"
        "USN: %s\r\n\r\n",
        SSDP_PORT, wifi_ip(), HTTP_PORT, DEVICE_MODEL, nt, usn);
    if (n > 0 && (size_t)n < sizeof(buf)) send_to(sock, dst, buf, (size_t)n);
}

static void ssdp_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed");
        vTaskDelete(NULL);
        return;
    }
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = { 0 };
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(SSDP_PORT);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    struct ip_mreq mreq = { 0 };
    mreq.imr_multiaddr.s_addr = inet_addr(SSDP_ADDR);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        ESP_LOGW(TAG, "join multicast failed");
    }
    int ttl = 4;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in mcast = { 0 };
    mcast.sin_family      = AF_INET;
    mcast.sin_addr.s_addr = inet_addr(SSDP_ADDR);
    mcast.sin_port        = htons(SSDP_PORT);

    char rx[1024];
    TickType_t last_notify = 0;
    char usn[128];

    for (;;) {
        TickType_t now = xTaskGetTickCount();
        /* max-age=1800；以 15 分钟周期刷新，避免每 15 秒重复组播。 */
        if (last_notify == 0 || (now - last_notify) > pdMS_TO_TICKS(900000)) {
            last_notify = now;
            snprintf(usn, sizeof(usn), "uuid:" DEVICE_UUID "::%s", ST_ROOT);
            notify_one(sock, &mcast, ST_ROOT, usn);
            snprintf(usn, sizeof(usn), "uuid:" DEVICE_UUID);
            notify_one(sock, &mcast, ST_UUID, usn);
            snprintf(usn, sizeof(usn), "uuid:" DEVICE_UUID "::%s", ST_DMR);
            notify_one(sock, &mcast, ST_DMR, usn);
        }

        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int len = recvfrom(sock, rx, sizeof(rx) - 1, 0, (struct sockaddr *)&from, &flen);
        if (len <= 0) {
            continue;
        }
        rx[len] = '\0';
        if (!arbiter_dlna_visible()) {
            continue;          /* 妙播/USB 接管中：不作为 DLNA 设备出现 */
        }
        if (!strstr(rx, "M-SEARCH")) {
            continue;
        }
        ESP_LOGI(TAG, "M-SEARCH from %s", inet_ntoa(from.sin_addr));

        bool want_all = strstr(rx, "ssdp:all") != NULL;
        if (want_all || strstr(rx, ST_ROOT)) {
            snprintf(usn, sizeof(usn), "uuid:" DEVICE_UUID "::%s", ST_ROOT);
            reply_one(sock, &from, ST_ROOT, usn);
        }
        if (want_all || strstr(rx, DEVICE_UUID)) {
            snprintf(usn, sizeof(usn), "uuid:" DEVICE_UUID);
            reply_one(sock, &from, ST_UUID, usn);
        }
        if (want_all || strstr(rx, "MediaRenderer")) {
            snprintf(usn, sizeof(usn), "uuid:" DEVICE_UUID "::%s", ST_DMR);
            reply_one(sock, &from, ST_DMR, usn);
        }
    }
}

void ssdp_start(void)
{
    xTaskCreate(ssdp_task, "ssdp", 4096, NULL, 5, NULL);
}
