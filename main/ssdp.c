#include <string.h>
#include <strings.h>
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

#define ST_UUID "uuid:" DEVICE_UUID
static const char *const targets[] = {
    "upnp:rootdevice", ST_UUID,
    "urn:schemas-upnp-org:device:MediaRenderer:1",
    "urn:schemas-upnp-org:service:AVTransport:1",
    "urn:schemas-upnp-org:service:RenderingControl:1",
    "urn:schemas-upnp-org:service:ConnectionManager:1",
};

static char *search_target(char *request)
{
    if (strncasecmp(request, "M-SEARCH ", 9)) return NULL;
    char *save = NULL;
    for (char *line = strtok_r(request, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (strncasecmp(line, "ST:", 3)) continue;
        char *st = line + 3;
        st += strspn(st, " \t");
        st[strcspn(st, " \t")] = '\0';
        return *st ? st : NULL;
    }
    return NULL;
}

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

static void send_targets(int sock, const struct sockaddr_in *dst, const char *search)
{
    bool all = !search || !strcasecmp(search, "ssdp:all");
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        const char *st = targets[i];
        if (!all && strcasecmp(search, st)) continue;
        char usn[128];
        snprintf(usn, sizeof(usn), ST_UUID "%s%s", !strcmp(st, ST_UUID) ? "" : "::",
                 !strcmp(st, ST_UUID) ? "" : st);
        if (search) reply_one(sock, dst, st, usn);
        else notify_one(sock, dst, st, usn);
    }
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
    unsigned rounds = 0;

    for (;;) {
        TickType_t now = xTaskGetTickCount();
        /* Reannounce after USB or MiPlay releases the renderer. */
        if (!arbiter_dlna_visible()) {
            rounds = 0;
        } else if (!rounds || now - last_notify >= pdMS_TO_TICKS(rounds < 3 ? 2000 : 30000)) {
            if (rounds < 3) ++rounds;
            last_notify = now;
            send_targets(sock, &mcast, NULL);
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
        const char *st = search_target(rx);
        if (!st) continue;
        ESP_LOGI(TAG, "M-SEARCH from %s ST=%.96s", inet_ntoa(from.sin_addr), st);
        send_targets(sock, &from, st);
    }
}

void ssdp_start(void)
{
    xTaskCreate(ssdp_task, "ssdp", 4096, NULL, 5, NULL);
}
