#include "miplay_rtsp.h"
#include "miplay.h"          /* miplay_conn_stream_ended() */
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/select.h>

static const char *TAG = "miplay_rtsp";

static volatile bool s_run = false;
static char s_host[32];
static uint16_t s_port;
static volatile uint32_t s_rtp;
static miplay_sink_t s_sink;

void miplay_rtsp_set_sink(miplay_sink_t fn) { s_sink = fn; }

static const char *CAPS =
    "wfd_audio_codecs_v2: 15 3 3\r\n"
    "wfd_video_formats: none\r\n"
    "wfd_video_enctype: none\r\n"
    "wfd_video_gamuttype: none\r\n"
    "wfd_video_bitrate: none\r\n"
    "wfd_current_video_info: none\r\n"
    "wfd_client_rtp_ports: RTP/AVP/TCP;interleaved mode=play\r\n"
    "miplay_support_image: none\r\n"
    "wfd_standby_resume_capability: supported\r\n"
    "wfd_content_SP_protection: 4 1 256 3 1 1 0 0\r\n"
    "wfd_support_secure_win:enable\r\n"
    "device_info: -1 -1 -1 -1 -1 -1 -1\r\n";

/* 非阻塞 connect + select 超时：原来阻塞 connect 在手机端口已关闭时会卡住
 * （TCP SYN 重试可达数十秒甚至更久），任务卡死且 s_run 一直为 true，
 * 后续所有 OPEN 被 miplay_rtsp_start 的 `if (s_run) return` 跳过。 */
static int tcp_connect(const char *host, uint16_t port)
{
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        ESP_LOGE(TAG, "connect 非法地址 %s", host);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGE(TAG, "connect socket 失败 errno=%d", errno);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&a, sizeof(a));
    if (rc < 0 && errno != EINPROGRESS) {
        ESP_LOGE(TAG, "connect %s:%u 立即失败 errno=%d", host, port, errno);
        close(fd);
        return -1;
    }
    if (rc < 0) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        int n = select(fd + 1, NULL, &wset, NULL, &tv);
        if (n <= 0) {
            ESP_LOGE(TAG, "connect %s:%u 超时(3s)", host, port);
            close(fd);
            return -1;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len);
        if (so_err != 0) {
            ESP_LOGE(TAG, "connect %s:%u 被拒 so_err=%d", host, port, so_err);
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags);   /* 恢复阻塞模式，后续 recv 照常用 */
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ESP_LOGI(TAG, "connect %s:%u 成功", host, port);
    return fd;
}

static int send_all(int fd, const char *s) { return send(fd, s, strlen(s), 0); }

static bool recv_exact(int fd, uint8_t *dst, size_t remaining)
{
    while (s_run && remaining) {
        int n = recv(fd, dst, remaining, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        dst += n;
        remaining -= (size_t)n;
    }
    return s_run && remaining == 0;
}

static void audio_reader(void *arg)
{
    int fd = (int)(intptr_t)arg;
    uint8_t hdr[4];
    static uint8_t payload[2048];
    uint32_t bytes = 0;
    while (s_run) {
        if (!recv_exact(fd, hdr, sizeof(hdr)) || hdr[0] != '$') break;
        uint16_t len = (uint16_t)((hdr[2] << 8) | hdr[3]);
        if (!len || len > sizeof(payload) || !recv_exact(fd, payload, len)) break;
        s_rtp++;
        bytes += (uint32_t)len;
        if (s_sink && len > 12) s_sink(payload + 12, (size_t)len - 12);
        if (s_rtp % 200 == 0) ESP_LOGI(TAG, "音频 RTP=%u 累计=%u B", (unsigned)s_rtp, (unsigned)bytes);
    }
    close(fd);
    ESP_LOGI(TAG, "音频流结束 RTP=%u", (unsigned)s_rtp);
    vTaskDelete(NULL);
}

static void rtsp_task(void *arg)
{
    ESP_LOGI(TAG, "rtsp_task 已启动 -> %s:%u (free=%u)", s_host, s_port,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    int ctl = tcp_connect(s_host, s_port);
    if (ctl < 0) { ESP_LOGE(TAG, "RTSP 连接失败"); s_run = false; vTaskDelete(NULL); return; }
    ESP_LOGI(TAG, "RTSP 已连接 %s:%u", s_host, s_port);
    /* 接收超时 2s：让下面的 20s 无数据判断能真正生效，避免 recv 永久阻塞 */
    struct timeval rtv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(ctl, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

    int img = -1, aud = -1;
    char img_port[8] = {0}, multi_port[8] = {0};
    char presentation[128];
    snprintf(presentation, sizeof(presentation), "rtsp://%s/wfd1.0/streamid=0", s_host);

    char req[1024];
    send_all(ctl, "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: stagefright/1.1 (Linux;Android 4.1)\r\n\r\n");

    static char buf[4096];
    size_t used = 0;
    uint32_t last_rx = xTaskGetTickCount();

    while (s_run) {
        int n = recv(ctl, buf + used, sizeof(buf) - used - 1, 0);
        if (n > 0) {
            used += n; last_rx = xTaskGetTickCount();
            buf[used] = 0;
            char *p = buf;
            while (1) {
                char *e = strstr(p, "\r\n\r\n");
                if (!e) break;
                size_t hlen = e - p + 4;
                /* Content-Length */
                int clen = 0;
                char *cl = strstr(p, "Content-Length:");
                if (cl && cl < e) clen = atoi(cl + 15);
                if ((size_t)(used - (p - buf)) < hlen + (size_t)clen) break;
                char *body = e + 4;
                char method[16] = {0};
                sscanf(p, "%15s", method);
                char *cseqp = strstr(p, "CSeq:");
                int cseq = cseqp ? atoi(cseqp + 5) : 0;

                if (!strncmp(method, "RTSP/", 5)) {
                    char *sess = strstr(p, "Session:");
                    ESP_LOGI(TAG, "<- %s (CSeq %d)", method, cseq);
                    if (cseq == 2 && sess) {
                        char sid[32] = {0};
                        sscanf(sess + 8, " %31[^;\r\n]", sid);
                        snprintf(req, sizeof(req),
                                 "PLAY %s RTSP/1.0\r\nCSeq: 3\r\nSession: %s\r\n\r\n",
                                 presentation, sid);
                        send_all(ctl, req);
                        ESP_LOGI(TAG, "-> PLAY (Session %s)", sid);
                    }
                } else if (!strcmp(method, "GET_PARAMETER")) {
                    if (strstr(body, "wfd_audio_codecs_v2") && aud < 0) {
                        img = tcp_connect(s_host, s_port);
                        aud = tcp_connect(s_host, s_port);
                        if (img >= 0 && aud >= 0) {
                            struct sockaddr_in la; socklen_t ll = sizeof(la);
                            getsockname(img, (struct sockaddr *)&la, &ll);
                            snprintf(img_port, sizeof(img_port), "%u", ntohs(la.sin_port));
                            getsockname(aud, (struct sockaddr *)&la, &ll);
                            snprintf(multi_port, sizeof(multi_port), "%u", ntohs(la.sin_port));
                            ESP_LOGI(TAG, "数据连接 image=%s audio=%s", img_port, multi_port);
                            BaseType_t arc = xTaskCreate(audio_reader, "miplay_audio", 3072,
                                        (void *)(intptr_t)aud, 5, NULL);
                            if (arc != pdPASS) ESP_LOGE(TAG, "audio_reader 任务创建失败 rc=%d", (int)arc);
                            aud = -1;   /* 所有权已交给 reader */
                        }
                    }
                    snprintf(req, sizeof(req),
                             "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Length: %u\r\n\r\n%s",
                             cseq, (unsigned)strlen(CAPS), CAPS);
                    send_all(ctl, req);
                    ESP_LOGI(TAG, "-> 200 GET_PARAMETER (caps)");
                } else if (!strcmp(method, "SET_PARAMETER")) {
                    snprintf(req, sizeof(req), "RTSP/1.0 200 OK\r\nCSeq: %d\r\n\r\n", cseq);
                    send_all(ctl, req);
                    ESP_LOGI(TAG, "-> 200 SET_PARAMETER");
                    if (strstr(body, "wfd_trigger_method: SETUP") && img_port[0]) {
                        snprintf(req, sizeof(req),
                                 "SETUP %s RTSP/1.0\r\nCSeq: 2\r\n"
                                 "Transport: RTP/AVP/TCP;interleaved=0-1\r\n"
                                 "MultiPort: image_port=%s;multi_port=%s\r\n\r\n",
                                 presentation, img_port, multi_port);
                        send_all(ctl, req);
                        ESP_LOGI(TAG, "-> SETUP (MultiPort %s/%s)", img_port, multi_port);
                    }
                } else {
                    snprintf(req, sizeof(req), "RTSP/1.0 200 OK\r\nCSeq: %d\r\n\r\n", cseq);
                    send_all(ctl, req);
                    ESP_LOGI(TAG, "-> 200 %s", method);
                }
                size_t adv = hlen + (size_t)clen;
                p += adv; used -= adv;
                memmove(buf, p, used + 1);
                p = buf;
            }
        } else if (n == 0) {
            ESP_LOGW(TAG, "RTSP 连接关闭");
            break;
        } else {
            if ((xTaskGetTickCount() - last_rx) > pdMS_TO_TICKS(20000)) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    close(ctl);
    if (img >= 0) close(img);
    s_run = false;
    ESP_LOGI(TAG, "RTSP 结束，共收 RTP %u", (unsigned)s_rtp);
    miplay_conn_stream_ended();   /* 流断但 TCP 控制通道仍在 -> UI 紫色 */
    vTaskDelete(NULL);
}

esp_err_t miplay_rtsp_start(const char *host, uint16_t port)
{
    if (s_run) {
        ESP_LOGW(TAG, "rtsp_start: s_run 仍为 true，跳过本次 OPEN (host=%s:%u)", host, port);
        return ESP_OK;
    }
    snprintf(s_host, sizeof(s_host), "%s", host);
    s_port = port;
    s_rtp = 0;
    s_run = true;
    ESP_LOGI(TAG, "rtsp_start: 内存 int_free=%u int_maxblk=%u dma_free=%u psram_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    /* 任务栈从内部 SRAM 分配；LCD 帧缓冲(fb+txfb 约 51KB)吃掉了内部 SRAM。
     * 8192 字节栈在内存紧张时无法分配，降到 4096（rtsp_task 的大缓冲均为 static，不占栈）。 */
    BaseType_t rc = xTaskCreate(rtsp_task, "miplay_rtsp", 4096, NULL, 5, NULL);
    if (rc != pdPASS) {
        s_run = false;
        ESP_LOGE(TAG, "rtsp_start: 任务创建失败 rc=%d int_free=%u int_maxblk=%u",
                 (int)rc, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "rtsp_start: 任务已创建 %s:%u", host, port);
    return ESP_OK;
}

void miplay_rtsp_stop(void) { s_run = false; }
bool miplay_rtsp_active(void) { return s_run; }
uint32_t miplay_rtsp_rtp_count(void) { return s_rtp; }
