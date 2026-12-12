/*
 * UPnP/DLNA MediaRenderer 服务端
 *  - 设备描述 / SCPD
 *  - AVTransport, RenderingControl, ConnectionManager 的 SOAP 控制
 *  - GENA 事件订阅与 LastChange 推送
 *  - 浏览器兜底入口：/ 与 /play?url=
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_http_server.h"

#include "app_cfg.h"
#include "net_wifi.h"
#include "upnp_desc.h"
#include "upnp_srv.h"
#include "source_arbiter.h"
#include "audio_pipe.h"

static const char *TAG = "upnp";

/* ---------------- 动态字符串 ---------------- */

typedef struct {
    char  *p;
    size_t len;
    size_t cap;
    bool   failed;
} sb_t;

static bool sb_reserve(sb_t *sb, size_t extra)
{
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) {
        return true;
    }
    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < need) {
        cap *= 2;
    }
    char *np = realloc(sb->p, cap);
    if (!np) {
        sb->failed = true;
        return false;
    }
    sb->p = np;
    sb->cap = cap;
    return true;
}

static void sb_puts(sb_t *sb, const char *s)
{
    size_t n = strlen(s);
    if (!sb_reserve(sb, n)) {
        return;
    }
    memcpy(sb->p + sb->len, s, n + 1);
    sb->len += n;
}

static void sb_printf(sb_t *sb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char tmp[512];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n < sizeof(tmp)) {
        sb_puts(sb, tmp);
        return;
    }
    if (!sb_reserve(sb, (size_t)n)) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(sb->p + sb->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
}

static void sb_escape(sb_t *sb, const char *s)
{
    if (!s) {
        return;
    }
    for (const char *p = s; *p; p++) {
        switch (*p) {
        case '&':  sb_puts(sb, "&amp;");  break;
        case '<':  sb_puts(sb, "&lt;");   break;
        case '>':  sb_puts(sb, "&gt;");   break;
        case '"':  sb_puts(sb, "&quot;"); break;
        case '\'': sb_puts(sb, "&apos;"); break;
        default: {
            char c[2] = { *p, 0 };
            sb_puts(sb, c);
        }
        }
    }
}

static void sb_free(sb_t *sb)
{
    free(sb->p);
    sb->p = NULL;
    sb->len = sb->cap = 0;
}

/* ---------------- 小工具 ---------------- */

static const char *transport_state_str(void)
{
    switch (ap_state()) {
    case AP_PLAYING:      return "PLAYING";
    case AP_PAUSED:       return "PAUSED_PLAYBACK";
    case AP_TRANSITIONING:return "TRANSITIONING";
    default:              return "STOPPED";
    }
}

static const char *transport_actions(void)
{
    static const char *k_play =
        "Play,Stop,Seek,X_DLNA_SeekTime,X_DLNA_PS=1/2,4/5,9/10,11/10,6/5,3/2,7/4,2";
    static const char *k_pause =
        "Pause,Stop,Seek,X_DLNA_SeekTime,X_DLNA_PS=1/2,4/5,9/10,11/10,6/5,3/2,7/4,2";
    return (ap_state() == AP_PLAYING) ? k_pause : k_play;
}

static void format_time(uint32_t ms, char *out, size_t len)
{
    uint32_t secs = ms / 1000;
    snprintf(out, len, "%02u:%02u:%02u", (unsigned)(secs / 3600),
             (unsigned)((secs % 3600) / 60), (unsigned)(secs % 60));
}

static bool parse_time_ms(const char *t, uint32_t *result)
{
    if (!t) return false;
    while (isspace((unsigned char)*t)) t++;
    uint64_t seconds = 0;
    for (int field = 0; ; field++) {
        if (field > 2 || !isdigit((unsigned char)*t)) return false;
        char *end;
        unsigned long part = strtoul(t, &end, 10);
        if (part > UINT32_MAX / 1000u || (field && part >= 60)) return false;
        seconds = seconds * 60 + part;
        t = end;
        if (*t != ':') break;
        t++;
    }
    uint64_t ms = seconds * 1000;
    if (*t == '.') {
        t++;
        if (!isdigit((unsigned char)*t)) return false;
        unsigned scale = 100;
        while (isdigit((unsigned char)*t)) {
            ms += (*t++ - '0') * scale;
            scale /= 10;
        }
    }
    while (isspace((unsigned char)*t)) t++;
    if (*t || ms > UINT32_MAX) return false;
    *result = (uint32_t)ms;
    return true;
}

/* 在 SOAP XML 中按本地名读取元素，兼容 <u:Tag> 这类命名空间前缀。
 * 这是面向受限 UPnP SOAP 的轻量解析，不处理任意混合内容/DTD。 */
static const char *xml_find_element(const char *from, const char *tag, bool closing)
{
    if (!from || !tag) return NULL;
    size_t tag_len = strlen(tag);
    const char *p = from;
    while ((p = strchr(p, '<')) != NULL) {
        const char *q = p + 1;
        if (closing) {
            if (*q != '/') { p++; continue; }
            q++;
        } else if (*q == '/' || *q == '!' || *q == '?') {
            p++;
            continue;
        }
        const char *name = q;
        const char *local = name;
        while (*q && *q != '>' && *q != '/' && !isspace((unsigned char)*q)) {
            if (*q == ':') local = q + 1;
            q++;
        }
        if ((size_t)(q - local) == tag_len && !memcmp(local, tag, tag_len) &&
            (q == name || q[-1] != ':')) return p;
        p++;
    }
    return NULL;
}

/* 取标签文本，返回 malloc 字符串（已反转义），失败返回 NULL */
static char *xml_value(const char *body, const char *tag)
{
    const char *s = xml_find_element(body, tag, false);
    if (!s) return NULL;
    const char *gt = strchr(s, '>');
    if (!gt) return NULL;
    const char *e = xml_find_element(gt + 1, tag, true);
    if (!e || e < gt + 1) return NULL;
    size_t n = (size_t)(e - (gt + 1));
    char *raw = malloc(n + 1);
    if (!raw) {
        return NULL;
    }
    memcpy(raw, gt + 1, n);
    raw[n] = 0;

    /* 反转义（就地） */
    char *src = raw, *dst = raw;
    while (*src) {
        if (*src == '&') {
            if (!strncmp(src, "&amp;", 5))       { *dst++ = '&';  src += 5; continue; }
            if (!strncmp(src, "&lt;", 4))        { *dst++ = '<';  src += 4; continue; }
            if (!strncmp(src, "&gt;", 4))        { *dst++ = '>';  src += 4; continue; }
            if (!strncmp(src, "&quot;", 6))      { *dst++ = '"';  src += 6; continue; }
            if (!strncmp(src, "&apos;", 6))      { *dst++ = '\''; src += 6; continue; }
        }
        *dst++ = *src++;
    }
    *dst = 0;
    return raw;
}

/* ---------------- SOAP 响应 ---------------- */

static char *soap_envelope(const char *action, const char *service, const char *inner)
{
    sb_t sb = { 0 };
    sb_printf(&sb,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">",
        action, service);
    if (inner) {
        sb_puts(&sb, inner);
    }
    sb_printf(&sb, "</u:%sResponse></s:Body></s:Envelope>", action);
    if (!sb.p || sb.failed || sb.cap <= sb.len) {
        sb_free(&sb);
        return NULL;
    }
    return sb.p;
}

/* ---------------- GENA ---------------- */

typedef struct {
    bool     active;
    uint32_t ip;          /* network order */
    uint16_t port;
    char     path[128];
    char     sid[80];
    uint32_t seq;
    TickType_t renewed;
} sub_t;

static sub_t s_av, s_rc, s_cm;
static volatile bool s_av_dirty, s_rc_dirty;
static TaskHandle_t s_event_task;
static SemaphoreHandle_t s_sub_lock;

/* 在订阅锁内检查，避免持续向过期地址推送。 */
static bool sub_active(sub_t *s)
{
    if (s->active && xTaskGetTickCount() - s->renewed >= pdMS_TO_TICKS(1800000)) {
        s->active = false;
    }
    return s->active;
}

static void subscribe_parse(sub_t *s, const char *callback, const char *sid)
{
    if (!callback || !strstr(callback, "http://")) {
        return;
    }
    const char *p = strstr(callback, "http://") + 7;
    const char *end = strchr(p, '>');
    if (!end) {
        end = p + strlen(p);
    }
    const char *slash = memchr(p, '/', (size_t)(end - p));
    size_t host_len = slash ? (size_t)(slash - p) : (size_t)(end - p);

    char host[64] = { 0 };
    if (host_len >= sizeof(host)) {
        return;
    }
    memcpy(host, p, host_len);

    char *colon = strchr(host, ':');
    if (!colon) {
        return;
    }
    *colon = 0;
    s->ip   = inet_addr(host);
    s->port = (uint16_t)atoi(colon + 1);

    if (slash) {
        size_t n = (size_t)(end - slash);
        if (n >= sizeof(s->path)) {
            n = sizeof(s->path) - 1;
        }
        memcpy(s->path, slash, n);
        s->path[n] = 0;
    } else {
        strlcpy(s->path, "/", sizeof(s->path));
    }

    if (sid && sid[0]) {
        strlcpy(s->sid, sid, sizeof(s->sid));
    } else {
        snprintf(s->sid, sizeof(s->sid), "uuid:" DEVICE_UUID "-%lu",
                 (unsigned long)(xTaskGetTickCount() & 0xffff));
    }
    s->seq    = 0;
    s->renewed = xTaskGetTickCount();
    s->active = true;
    ESP_LOGI(TAG, "订阅 %s", s->sid);
}

static void http_notify(sub_t *s, const char *body)
{
    sub_t snap;
    if (!s_sub_lock) return;
    xSemaphoreTake(s_sub_lock, portMAX_DELAY);
    if (!sub_active(s)) {
        xSemaphoreGive(s_sub_lock);
        return;
    }
    snap = *s;
    s->seq++;
    xSemaphoreGive(s_sub_lock);
    /* 使用一致快照，避免订阅/退订与事件发送并发修改字段。 */
    s = &snap;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return;
    }
    struct sockaddr_in dst = { 0 };
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = s->ip;
    dst.sin_port = htons(s->port);

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    int rc = connect(fd, (struct sockaddr *)&dst, sizeof(dst));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return;
    }
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 120000 };
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) {
            ESP_LOGW(TAG, "NOTIFY 连不上 %s:%u（App 收不到事件，只能靠轮询）",
                     inet_ntoa(dst.sin_addr), (unsigned)s->port);
            close(fd);
            return;
        }
        int so_error = 0;
        socklen_t so_len = sizeof(so_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &so_len) < 0 || so_error) {
            close(fd);
            return;
        }
    }
    if (fcntl(fd, F_SETFL, flags) < 0) {
        close(fd);
        return;
    }
    struct timeval io_timeout = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io_timeout, sizeof(io_timeout));

    sb_t req = { 0 };
    sb_printf(&req,
        "NOTIFY %s HTTP/1.1\r\n"
        "HOST: %s:%u\r\n"
        "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
        "NT: upnp:event\r\n"
        "NTS: upnp:propchange\r\n"
        "SID: %s\r\n"
        "SEQ: %lu\r\n"
        "CONTENT-LENGTH: %u\r\n"
        "CONNECTION: close\r\n\r\n",
        s->path, inet_ntoa(dst.sin_addr), (unsigned)s->port,
        s->sid, (unsigned long)s->seq, (unsigned)strlen(body));
    sb_puts(&req, body);

    size_t sent = 0;
    while (sent < req.len) {
        int n = send(fd, req.p + sent, req.len - sent, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += (size_t)n;
    }
    close(fd);
    if (sent < req.len) {
        ESP_LOGW(TAG, "NOTIFY 发送不全 %u/%u -> %s:%u", (unsigned)sent,
                 (unsigned)req.len, inet_ntoa(dst.sin_addr), (unsigned)s->port);
    }
    sb_free(&req);
}

static void send_av_event(bool full, uint32_t pos_ms)
{
    /* events 任务栈只有几 KB，metadata 必须放堆上 */
    char *uri = NULL, *metadata = NULL;
    if (full && !ap_media_snapshot(&uri, &metadata)) {
        ESP_LOGW(TAG, "事件快照内存不足，跳过本次推送");
        return;
    }
    sb_t state = { 0 };
    sb_puts(&state,
        "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">");
    if (full) {
        sb_printf(&state, "<TransportState val=\"%s\"/>", transport_state_str());
        sb_puts(&state, "<TransportStatus val=\"OK\"/>");
        sb_puts(&state, "<CurrentTrack val=\"1\"/>");
        sb_puts(&state, "<CurrentTrackURI val=\"");
        sb_escape(&state, uri);
        sb_puts(&state, "\"/>");
        sb_puts(&state, "<CurrentTrackMetaData val=\"");
        sb_escape(&state, metadata);
        sb_puts(&state, "\"/>");
        sb_puts(&state, "<AVTransportURI val=\"");
        sb_escape(&state, uri);
        sb_puts(&state, "\"/>");
        sb_puts(&state, "<AVTransportURIMetaData val=\"");
        sb_escape(&state, metadata);
        sb_puts(&state, "\"/>");
        sb_printf(&state, "<CurrentTransportActions val=\"%s\"/>", transport_actions());
    }
    char pos[16], duration[16];
    format_time(pos_ms, pos, sizeof(pos));
    format_time(ap_dur_ms(), duration, sizeof(duration));
    sb_printf(&state, "<RelativeTimePosition val=\"%s\"/>"
                      "<AbsoluteTimePosition val=\"%s\"/>"
                      "<CurrentTrackDuration val=\"%s\"/>", pos, pos, duration);
    sb_puts(&state, "</InstanceID></Event>");

    sb_t body = { 0 };
    sb_puts(&body, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                   "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
                   "<e:property><LastChange>");
    sb_escape(&body, state.p);
    sb_puts(&body, "</LastChange></e:property></e:propertyset>\r\n");

    if (!state.failed && !body.failed) http_notify(&s_av, body.p);
    sb_free(&body);
    sb_free(&state);
    free(uri);
    free(metadata);
}

static void send_rc_event(void)
{
    sb_t state = { 0 };
    sb_puts(&state,
        "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\">");
    sb_printf(&state, "<Volume channel=\"Master\" val=\"%d\"/>", ap_volume());
    sb_printf(&state, "<Mute channel=\"Master\" val=\"%d\"/>", ap_muted() ? 1 : 0);
    sb_puts(&state, "<PresetNameList val=\"FactoryDefaults\"/>");
    sb_puts(&state, "</InstanceID></Event>");

    sb_t body = { 0 };
    sb_puts(&body, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                   "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
                   "<e:property><LastChange>");
    sb_escape(&body, state.p);
    sb_puts(&body, "</LastChange></e:property></e:propertyset>\r\n");

    http_notify(&s_rc, body.p);
    sb_free(&body);
    sb_free(&state);
}

static void event_task(void *arg)
{
    uint32_t last_sec = UINT32_MAX;
    TickType_t wait = pdMS_TO_TICKS(1000);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, wait);
        bool full = s_av_dirty;
        if (full) s_av_dirty = false;
        xSemaphoreTake(s_sub_lock, portMAX_DELAY);
        bool subscribed = sub_active(&s_av);
        xSemaphoreGive(s_sub_lock);
        uint32_t pos = ap_pos_ms();
        if (subscribed && (full || (ap_state() == AP_PLAYING && pos / 1000 != last_sec))) {
            send_av_event(full, pos);
            last_sec = pos / 1000;
        }
        if (s_rc_dirty) {
            s_rc_dirty = false;
            send_rc_event();
        }
        /* 发送后按实际播放位置对齐下一整秒，避免网络耗时累积。 */
        wait = pdMS_TO_TICKS(1000);
        if (subscribed && ap_state() == AP_PLAYING) {
            pos = ap_pos_ms();
            uint32_t delay_ms = pos / 1000 == last_sec ? 1000 - pos % 1000 : 0;
            wait = pdMS_TO_TICKS(delay_ms < 40 ? 40 : delay_ms);
        }
    }
}

void upnp_mark_av_changed(void)
{
    s_av_dirty = true;
    if (s_event_task) {
        xTaskNotifyGive(s_event_task);
    }
}

void upnp_mark_rc_changed(void)
{
    s_rc_dirty = true;
    if (s_event_task) {
        xTaskNotifyGive(s_event_task);
    }
}

/* ---------------- HTTP 处理 ---------------- */

static esp_err_t h_desc(httpd_req_t *req)
{
    char *xml = upnp_device_desc();
    if (!xml) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    httpd_resp_send(req, xml, HTTPD_RESP_USE_STRLEN);
    free(xml);
    return ESP_OK;
}

static esp_err_t h_avt_scpd(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, upnp_avt_scpd(), HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_rcs_scpd(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, upnp_rcs_scpd(), HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_cm_scpd(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, upnp_cm_scpd(), HTTPD_RESP_USE_STRLEN);
}

static char *read_body(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 16384) {
        return NULL;
    }
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) {
        return NULL;
    }
    size_t got = 0;
    while (got < (size_t)req->content_len) {
        int n = httpd_req_recv(req, buf + got, (size_t)req->content_len - got);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            return NULL;
        }
        got += (size_t)n;
    }
    buf[got] = 0;
    return buf;
}

static void get_soap_action(httpd_req_t *req, const char *body, char *out, size_t len)
{
    out[0] = 0;
    char sa[160];
    if (httpd_req_get_hdr_value_str(req, "SOAPACTION", sa, sizeof(sa)) == ESP_OK) {
        char *hash = strrchr(sa, '#');
        if (hash) {
            strlcpy(out, hash + 1, len);
            char *q = strchr(out, '"');
            if (q) {
                *q = 0;
            }
            return;
        }
    }
    static const char *known[] = {
        "SetAVTransportURI", "SetNextAVTransportURI", "GetTransportInfo",
        "GetPositionInfo", "GetMediaInfo", "GetDeviceCapabilities",
        "GetCurrentTransportActions", "Seek", "Play", "Pause", "Stop",
        "GetVolume", "SetVolume", "GetMute", "SetMute",
        "GetProtocolInfo", "GetCurrentConnectionIDs", "PrepareForConnection",
        "ConnectionComplete", "GetCurrentConnectionInfo",
    };
    const char *p = body;
    while ((p = strchr(p, '<')) != NULL) {
        const char *name = p + 1;
        if (*name == '/' || *name == '!' || *name == '?') { p++; continue; }
        const char *local = name;
        const char *end = name;
        while (*end && *end != '>' && *end != '/' && !isspace((unsigned char)*end)) {
            if (*end == ':') local = end + 1;
            end++;
        }
        for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
            size_t n = strlen(known[i]);
            if ((size_t)(end - local) == n && !memcmp(local, known[i], n)) {
                strlcpy(out, known[i], len);
                return;
            }
        }
        p = end;
    }
}

/* 取本次 SOAP 请求的对端 IP（兼容 IPv4 / IPv6 / IPv4-mapped） */
static bool req_peer_ip(httpd_req_t *req, char *out, size_t len)
{
    out[0] = 0;
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &slen) != 0) {
        return false;
    }
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
        inet_ntop(AF_INET, &s4->sin_addr, out, len);
        return out[0] != 0;
    }
    if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
        const uint8_t *b = s6->sin6_addr.s6_addr;
        if (b[10] == 0xff && b[11] == 0xff) {          /* ::ffff:a.b.c.d */
            snprintf(out, len, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
            return true;
        }
        inet_ntop(AF_INET6, &s6->sin6_addr, out, len);
        return out[0] != 0 && strcmp(out, "::") != 0;
    }
    return false;
}

/* 控制器常把自己的 127.0.0.1 地址发过来；本机无法访问，改写为对端 IP */
static char *rewrite_localhost(httpd_req_t *req, char *uri)
{
    if (!uri) {
        return NULL;
    }
    bool local = (!strncmp(uri, "http://127.0.0.1", 16) ||
                  !strncmp(uri, "http://localhost", 16) ||
                  !strncmp(uri, "http://0.0.0.0", 14));
    if (!local) {
        return uri;
    }

    char ip[46];
    if (!req_peer_ip(req, ip, sizeof(ip))) {
        ESP_LOGW(TAG, "无法取到对端 IP，保持原 URI");
        return uri;
    }

    const char *p     = uri + 7;                 /* "http://" 之后 */
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    char port[8] = { 0 };

    /* 保留原端口 */
    const char *colon = memchr(p, ':', (size_t)(host_end - p));
    if (colon && (size_t)(host_end - colon - 1) < sizeof(port)) {
        size_t n = (size_t)(host_end - colon - 1);
        memcpy(port, colon + 1, n);
        port[n] = 0;
    }

    char *out = malloc(512);
    if (!out) {
        return uri;
    }
    if (port[0]) {
        snprintf(out, 512, "http://%s:%s%s", ip, port, slash ? slash : "/");
    } else {
        snprintf(out, 512, "http://%s%s", ip, slash ? slash : "/");
    }
    ESP_LOGI(TAG, "URI 127.0.0.1 → %s", ip);
    free(uri);
    return out;
}

static esp_err_t dlna_busy(httpd_req_t *req)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_sendstr(req, "audio output busy");
}

static bool dlna_guard(httpd_req_t *req)
{
    if (arbiter_dlna_visible()) return true;
    dlna_busy(req);
    return false;
}

static esp_err_t h_avt_control(httpd_req_t *req)
{
    if (!dlna_guard(req)) return ESP_OK;
    char *body = read_body(req);
    if (!body) {
        return httpd_resp_send_500(req);
    }
    char action[64];
    get_soap_action(req, body, action, sizeof(action));
    ESP_LOGI(TAG, "AVT %s", action);

    sb_t inner = { 0 };
    char *resp = NULL;
    char tbuf[16];
    char *media_uri = NULL, *media_meta = NULL;
    bool need_media = !strcmp(action, "GetPositionInfo") || !strcmp(action, "GetMediaInfo");
    if (need_media && !ap_media_snapshot(&media_uri, &media_meta)) {
        sb_free(&inner);
        free(body);
        return httpd_resp_send_500(req);
    }

    if (!strcmp(action, "SetAVTransportURI") || !strcmp(action, "SetNextAVTransportURI")) {
        bool is_next = !strcmp(action, "SetNextAVTransportURI");
        char *uri  = xml_value(body, is_next ? "NextURI" : "CurrentURI");
        char *meta = xml_value(body, is_next ? "NextURIMetaData" : "CurrentURIMetaData");
        if (uri && uri[0]) {
            if (!arbiter_dlna_playing(true)) {
                free(uri);
                free(meta);
                free(body);
                return dlna_busy(req);
            }
            uri = rewrite_localhost(req, uri);
            ap_set_uri(uri, meta ? meta : "");
            ap_play();
            ESP_LOGI(TAG, "DLNA URI length=%u", (unsigned)strlen(uri));
        }
        free(uri);
        free(meta);
        resp = soap_envelope(action, "AVTransport", "");
    } else if (!strcmp(action, "Play")) {
        if (!arbiter_dlna_playing(true)) {
            free(body);
            return dlna_busy(req);
        }
        ap_play();
        resp = soap_envelope("Play", "AVTransport", "");
    } else if (!strcmp(action, "Pause")) {
        ap_pause();
        resp = soap_envelope("Pause", "AVTransport", "");
    } else if (!strcmp(action, "Stop")) {
        ap_stop();
        resp = soap_envelope("Stop", "AVTransport", "");
    } else if (!strcmp(action, "Seek")) {
        char *unit = xml_value(body, "Unit");
        char *target = xml_value(body, "Target");
        uint32_t ms = 0;
        bool time_unit = unit && (!strcmp(unit, "REL_TIME") || !strcmp(unit, "ABS_TIME"));
        bool valid = time_unit ? parse_time_ms(target, &ms) :
                     (unit && !strcmp(unit, "TRACK_NR") && target && !strcmp(target, "1"));
        bool ok = valid && ap_seek_ms(ms);
        ESP_LOGI(TAG, "Seek unit=%s target=%s -> %lums ok=%d",
                 unit ? unit : "", target ? target : "", (unsigned long)ms, (int)ok);
        free(unit);
        free(target);
        if (!ok) {
            free(body);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
            return httpd_resp_sendstr(req,
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
                "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring>"
                "<detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">"
                "<errorCode>711</errorCode><errorDescription>Illegal seek target</errorDescription>"
                "</UPnPError></detail></s:Fault></s:Body></s:Envelope>");
        }
        resp = soap_envelope("Seek", "AVTransport", "");
    } else if (!strcmp(action, "GetTransportInfo")) {
        sb_printf(&inner,
            "<CurrentTransportState>%s</CurrentTransportState>"
            "<CurrentTransportStatus>OK</CurrentTransportStatus>"
            "<CurrentSpeed>1</CurrentSpeed>", transport_state_str());
        resp = soap_envelope("GetTransportInfo", "AVTransport", inner.p);
    } else if (!strcmp(action, "GetPositionInfo")) {
        format_time(ap_dur_ms(), tbuf, sizeof(tbuf));
        sb_printf(&inner,
            "<Track>1</Track><TrackDuration>%s</TrackDuration><TrackMetaData>", tbuf);
        sb_escape(&inner, media_meta);
        sb_puts(&inner, "</TrackMetaData><TrackURI>");
        sb_escape(&inner, media_uri);
        format_time(ap_pos_ms(), tbuf, sizeof(tbuf));
        sb_printf(&inner,
            "</TrackURI><RelTime>%s</RelTime><AbsTime>%s</AbsTime>"
            "<RelCount>2147483647</RelCount><AbsCount>2147483647</AbsCount>", tbuf, tbuf);
        resp = soap_envelope("GetPositionInfo", "AVTransport", inner.p);
    } else if (!strcmp(action, "GetMediaInfo")) {
        format_time(ap_dur_ms(), tbuf, sizeof(tbuf));
        sb_printf(&inner, "<NrTracks>1</NrTracks><MediaDuration>%s</MediaDuration>"
                          "<CurrentURI>", tbuf);
        sb_escape(&inner, media_uri);
        sb_puts(&inner, "</CurrentURI><CurrentURIMetaData>");
        sb_escape(&inner, media_meta);
        sb_puts(&inner,
            "</CurrentURIMetaData><NextURI></NextURI><NextURIMetaData></NextURIMetaData>"
            "<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
            "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>");
        resp = soap_envelope("GetMediaInfo", "AVTransport", inner.p);
    } else if (!strcmp(action, "GetDeviceCapabilities")) {
        resp = soap_envelope("GetDeviceCapabilities", "AVTransport",
            "<PlayMedia>NETWORK</PlayMedia><RecMedia>NOT_IMPLEMENTED</RecMedia>"
            "<RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>");
    } else if (!strcmp(action, "GetCurrentTransportActions")) {
        sb_printf(&inner, "<Actions>%s</Actions>", transport_actions());
        resp = soap_envelope("GetCurrentTransportActions", "AVTransport", inner.p);
    } else {
        resp = soap_envelope("GetTransportInfo", "AVTransport",
            "<CurrentTransportState>NO_MEDIA_PRESENT</CurrentTransportState>"
            "<CurrentTransportStatus>OK</CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>");
    }

    if (!resp) {
        sb_free(&inner);
        free(media_uri);
        free(media_meta);
        free(body);
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    free(resp);
    free(media_uri);
    free(media_meta);
    sb_free(&inner);
    free(body);
    return ESP_OK;
}

static esp_err_t h_rcs_control(httpd_req_t *req)
{
    if (!dlna_guard(req)) return ESP_OK;
    char *body = read_body(req);
    if (!body) {
        return httpd_resp_send_500(req);
    }
    char action[64];
    get_soap_action(req, body, action, sizeof(action));
    ESP_LOGI(TAG, "RCS %s", action);

    sb_t inner = { 0 };
    char *resp = NULL;

    if (!strcmp(action, "SetVolume")) {
        char *v = xml_value(body, "DesiredVolume");
        if (v && v[0]) {
            int vol = atoi(v);
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            ap_set_volume(vol);
            upnp_mark_rc_changed();
            ESP_LOGI(TAG, "音量 -> %d%%", vol);
        } else {
            ESP_LOGW(TAG, "SetVolume 参数为空，已忽略");
        }
        free(v);
        resp = soap_envelope("SetVolume", "RenderingControl", "");
    } else if (!strcmp(action, "GetVolume")) {
        sb_printf(&inner, "<CurrentVolume>%d</CurrentVolume>", ap_volume());
        resp = soap_envelope("GetVolume", "RenderingControl", inner.p);
    } else if (!strcmp(action, "SetMute")) {
        char *m = xml_value(body, "DesiredMute");
        if (m && m[0]) {
            bool on = (m[0] == '1' || !strcasecmp(m, "true"));
            ap_set_mute(on);
            upnp_mark_rc_changed();
        }
        free(m);
        resp = soap_envelope("SetMute", "RenderingControl", "");
    } else if (!strcmp(action, "GetMute")) {
        sb_printf(&inner, "<CurrentMute>%d</CurrentMute>", ap_muted() ? 1 : 0);
        resp = soap_envelope("GetMute", "RenderingControl", inner.p);
    } else {
        sb_printf(&inner, "<CurrentVolume>%d</CurrentVolume>", ap_volume());
        resp = soap_envelope("GetVolume", "RenderingControl", inner.p);
    }

    if (!resp) {
        sb_free(&inner);
        free(body);
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    free(resp);
    sb_free(&inner);
    free(body);
    return ESP_OK;
}

static esp_err_t h_cm_control(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return httpd_resp_send_500(req);
    }
    char action[64];
    get_soap_action(req, body, action, sizeof(action));
    ESP_LOGI(TAG, "CM %s", action);

    const char *sink = upnp_sink_protocol_info();
    sb_t inner = { 0 };
    char *resp = NULL;

    if (!strcmp(action, "GetProtocolInfo")) {
        sb_puts(&inner, "<Source></Source><Sink>");
        sb_puts(&inner, sink);
        sb_puts(&inner, "</Sink>");
        resp = soap_envelope("GetProtocolInfo", "ConnectionManager", inner.p);
    } else if (!strcmp(action, "GetCurrentConnectionIDs")) {
        resp = soap_envelope("GetCurrentConnectionIDs", "ConnectionManager",
                             "<ConnectionIDs>0</ConnectionIDs>");
    } else if (!strcmp(action, "PrepareForConnection")) {
        resp = soap_envelope("PrepareForConnection", "ConnectionManager",
                             "<ConnectionID>0</ConnectionID><AVTransportID>0</AVTransportID>"
                             "<RcsID>0</RcsID>");
    } else if (!strcmp(action, "ConnectionComplete")) {
        resp = soap_envelope("ConnectionComplete", "ConnectionManager", "");
    } else {
        sb_puts(&inner, "<RcsID>0</RcsID><AVTransportID>0</AVTransportID><ProtocolInfo>");
        sb_puts(&inner, sink);
        sb_puts(&inner, "</ProtocolInfo><PeerConnectionManager></PeerConnectionManager>"
                        "<PeerConnectionID>-1</PeerConnectionID>"
                        "<Direction>Input</Direction><Status>Connected</Status>");
        resp = soap_envelope("GetCurrentConnectionInfo", "ConnectionManager", inner.p);
    }

    if (!resp) {
        sb_free(&inner);
        free(body);
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    free(resp);
    sb_free(&inner);
    free(body);
    return ESP_OK;
}

/* SUBSCRIBE / UNSUBSCRIBE */
static esp_err_t h_subscribe(httpd_req_t *req)
{
    sub_t *s = (sub_t *)req->user_ctx;
    char sid[80] = { 0 };
    char cb[256] = { 0 };
    httpd_req_get_hdr_value_str(req, "SID", sid, sizeof(sid));
    httpd_req_get_hdr_value_str(req, "CALLBACK", cb, sizeof(cb));

    if (req->method == HTTP_UNSUBSCRIBE) {
        if (s && s_sub_lock) {
            xSemaphoreTake(s_sub_lock, portMAX_DELAY);
            s->active = false;
            xSemaphoreGive(s_sub_lock);
        }
        httpd_resp_set_status(req, "200 OK");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    bool subscribed = false;
    if (s && sid[0] && !cb[0] && s_sub_lock) {
        xSemaphoreTake(s_sub_lock, portMAX_DELAY);
        bool valid = sub_active(s) && !strcmp(s->sid, sid);
        if (valid) s->renewed = xTaskGetTickCount();
        xSemaphoreGive(s_sub_lock);
        if (!valid) {
            httpd_resp_set_status(req, "412 Precondition Failed");
            return httpd_resp_send(req, NULL, 0);
        }
    } else if (s && cb[0] && s_sub_lock) {
        xSemaphoreTake(s_sub_lock, portMAX_DELAY);
        subscribe_parse(s, cb, sid);
        subscribed = s->active;
        xSemaphoreGive(s_sub_lock);
        /* 订阅后立即推一次初始状态，App 才会更新 UI */
        if (subscribed && s == &s_av) {
            upnp_mark_av_changed();
        } else if (subscribed && s == &s_rc) {
            upnp_mark_rc_changed();
        }
    }

    char out_sid[80];
    if (s && s_sub_lock) xSemaphoreTake(s_sub_lock, portMAX_DELAY);
    strlcpy(out_sid, (s && s->sid[0]) ? s->sid : ("uuid:" DEVICE_UUID "-0"), sizeof(out_sid));
    if (s && s_sub_lock) xSemaphoreGive(s_sub_lock);
    char hdr[128];
    snprintf(hdr, sizeof(hdr), "SID: %s", out_sid);
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_hdr(req, "SID", hdr + 5);
    httpd_resp_set_hdr(req, "TIMEOUT", "Second-1800");
    httpd_resp_set_hdr(req, "SERVER", "Linux/1.0 UPnP/1.0 DLNADOC/1.50");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* 浏览器兜底页 */
static esp_err_t h_index(httpd_req_t *req)
{
    char html[1400];
    snprintf(html, sizeof(html),
        "<!doctype html><html><head><meta charset='utf-8'><title>" DEVICE_NAME "</title>"
        "<style>body{font-family:sans-serif;margin:24px;max-width:640px}"
        "input[type=text]{width:100%%;padding:6px}</style></head><body>"
        "<h2>" DEVICE_NAME "</h2><p>IP: %s %s</p>"
        "<h3>直接播放音频 URL</h3>"
        "<form action='/play' method='get'>"
        "<input type='text' name='url' placeholder='http://.../song.mp3'><br><br>"
        "<button type='submit'>播放</button></form>"
        "<h3>Wi-Fi 配网</h3>"
        "<form action='/save' method='post'>"
        "<p>SSID<br><input type='text' name='ssid'></p>"
        "<p>密码<br><input type='text' name='password'></p>"
        "<button type='submit'>保存并重启</button></form>"
        "<p>状态: %s, 音量 %d%%</p></body></html>",
        wifi_ip(), wifi_is_ap() ? "(AP 模式)" : "(STA)",
        transport_state_str(), ap_volume());
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool url_decode(char *s)
{
    char *d = s;
    while (*s) {
        if (*s == '+') {
            *d++ = ' ';
            s++;
        } else if (*s == '%') {
            int hi = s[1] ? hex_value(s[1]) : -1;
            int lo = (s[1] && s[2]) ? hex_value(s[2]) : -1;
            if (hi < 0 || lo < 0) return false;
            *d++ = (char)((hi << 4) | lo);
            s += 3;
        } else {
            *d++ = *s++;
        }
    }
    *d = 0;
    return true;
}

static bool form_value(const char *body, const char *key, char *out, size_t out_size)
{
    size_t key_len = strlen(key);
    const char *p = body;
    while (*p) {
        const char *end = strchr(p, '&');
        if (!end) end = p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (eq && (size_t)(eq - p) == key_len && !memcmp(p, key, key_len)) {
            size_t n = (size_t)(end - eq - 1);
            if (n >= out_size) return false;
            memcpy(out, eq + 1, n);
            out[n] = 0;
            return url_decode(out);
        }
        p = (*end == '&') ? end + 1 : end;
    }
    return false;
}

/* RFC 3986 里可以直接出现在 URL 中的字符 */
static bool url_char_safe(unsigned char c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    return strchr("-._~:/?#[]@!$&'()*+,;=", (int)c) != NULL;
}

/* 把用户输入的 URL 转成可以直接交给 HTTP 客户端的 ASCII 形式：
 * 中文/空格等不安全字节做 percent-encode；已经合法的 %XX 原样保留，不重复编码。
 * 这样无论是粘贴 "http://.../胡66 - 假装快乐.flac" 还是已经编码过的地址都能播。 */
static bool url_normalize(const char *in, char *out, size_t outsz)
{
    static const char *HEX = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (*p == '%' && isxdigit((int)p[1]) && isxdigit((int)p[2])) {
            if (o + 3 >= outsz) {
                return false;
            }
            out[o++] = '%';
            out[o++] = (char)p[1];
            out[o++] = (char)p[2];
            p += 2;
            continue;
        }
        if (*p < 0x80 && url_char_safe(*p)) {
            if (o + 1 >= outsz) {
                return false;
            }
            out[o++] = (char)*p;
            continue;
        }
        if (o + 3 >= outsz) {
            return false;
        }
        out[o++] = '%';
        out[o++] = HEX[*p >> 4];
        out[o++] = HEX[*p & 0x0F];
    }
    out[o] = '\0';
    return true;
}

static esp_err_t h_play(httpd_req_t *req)
{
    if (!dlna_guard(req)) return ESP_OK;
    /* query 里装的是 percent-encoded 的 URL：中文一个字 9 字节，路径稍微长一点
     * 就会超过 512，之前会直接 400，浏览器看上去就是"点了没反应"。 */
    static char query[2048];
    static char raw[1400];
    static char url[1600];          /* HTTP server handler 串行执行，共享缓冲不会并发覆盖 */
    static char msg[1800];
    memset(query, 0, sizeof(query));
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "url", raw, sizeof(raw)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
        return ESP_FAIL;
    }

    if (!url_decode(raw)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid URL encoding");
        return ESP_FAIL;
    }
    if (!url_normalize(raw, url, sizeof(url))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "url too long");
        return ESP_FAIL;
    }

    /* 设备只能拉 HTTP(S)。粘本机文件系统路径时，如果照样回 "playing"，
     * 用户会以为在播、其实是打不开——这里明确拒绝并给提示。 */
    if (strncasecmp(url, "http://", 7) != 0 && strncasecmp(url, "https://", 8) != 0) {
        ESP_LOGW(TAG, "portal play 拒绝非 HTTP 地址: %s", url);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        snprintf(msg, sizeof(msg),
                 "这不是一个 HTTP 地址，设备无法访问：\n  %s\n\n"
                 "设备只能通过 HTTP 拉流。如果文件在电脑上，请先在该目录起一个"
                 "带 Range 的 HTTP 服务，例如：\n"
                 "  python3 -m http.server 8081\n"
                 "然后填 http://<电脑IP>:8081/文件名\n",
                 raw);
        return httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
    }

    if (!arbiter_dlna_playing(true)) return dlna_busy(req);
    ESP_LOGI(TAG, "portal play: %s", url);
    ap_set_uri(url, "");
    ap_play();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    snprintf(msg, sizeof(msg), "playing: %s", url);
    return httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_save(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body");
        return ESP_FAIL;
    }
    char ssid[64] = { 0 }, pass[80] = { 0 };
    bool ssid_ok = form_value(body, "ssid", ssid, sizeof(ssid));
    bool pass_ok = form_value(body, "password", pass, sizeof(pass));
    free(body);

    if (!ssid_ok || !ssid[0] || !pass_ok || strlen(ssid) > 32 || strlen(pass) > 63) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid Wi-Fi credentials");
        return ESP_FAIL;
    }
    esp_err_t err = wifi_save_creds(ssid, pass);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi 凭据保存失败: %s", esp_err_to_name(err));
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_send(req, "保存失败，请检查输入并重试。", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, "已保存，正在重启…", HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

/* ---------------- 启动 ---------------- */

esp_err_t upnp_srv_start(void)
{
    s_sub_lock = xSemaphoreCreateMutex();
    if (!s_sub_lock) return ESP_ERR_NO_MEM;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port      = HTTP_PORT;
    cfg.max_uri_handlers = 20;
    cfg.stack_size       = 8192;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    httpd_handle_t srv = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&srv, &cfg), TAG, "httpd_start");

    static const httpd_uri_t uris[] = {
        { .uri = "/",                          .method = HTTP_GET,         .handler = h_index },
        { .uri = "/play",                      .method = HTTP_GET,         .handler = h_play },
        { .uri = "/save",                      .method = HTTP_POST,        .handler = h_save },
        { .uri = "/dlna/description.xml",      .method = HTTP_GET,         .handler = h_desc },
        { .uri = "/dlna/AVTransport.xml",      .method = HTTP_GET,         .handler = h_avt_scpd },
        { .uri = "/dlna/RenderingControl.xml", .method = HTTP_GET,         .handler = h_rcs_scpd },
        { .uri = "/dlna/ConnectionManager.xml",.method = HTTP_GET,         .handler = h_cm_scpd },
        { .uri = "/dlna/AVTransport",          .method = HTTP_POST,        .handler = h_avt_control },
        { .uri = "/dlna/RenderingControl",     .method = HTTP_POST,        .handler = h_rcs_control },
        { .uri = "/dlna/ConnectionManager",    .method = HTTP_POST,        .handler = h_cm_control },
        { .uri = "/dlna/AVTransportEvent",     .method = HTTP_ANY,         .handler = h_subscribe, .user_ctx = &s_av },
        { .uri = "/dlna/RenderingControlEvent",.method = HTTP_ANY,         .handler = h_subscribe, .user_ctx = &s_rc },
        { .uri = "/dlna/ConnectionManagerEvent",.method = HTTP_ANY,        .handler = h_subscribe, .user_ctx = &s_cm },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(srv, &uris[i]), TAG, "register %s", uris[i].uri);
    }

    xTaskCreate(event_task, "events", 6144, NULL, 6, &s_event_task);
    ESP_LOGI(TAG, "HTTP 服务已启动 :%d", HTTP_PORT);
    return ESP_OK;
}
