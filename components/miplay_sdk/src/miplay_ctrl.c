#include "miplay.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include "esp_rom_md5.h"
#include "miplay_crypto.h"
#include "miplay_rtsp.h"
#include <ctype.h>

static const char *TAG = "miplay_ctrl";

/* ---- 最近一首歌的元数据（手机 cmd=0x12 推的 mediaInfoEx JSON）----
 * 单写（控制任务）单读（LCD 任务）：先写临时缓冲再整体 memcpy，读端拿到的是一致快照。 */
static char s_meta_title[96];
static char s_meta_artist[96];
static volatile bool s_meta_valid;

/* 从 JSON 里提取 "key":"value"，只做最基本的 \" 转义还原，够用于歌名/歌手。 */
static void json_get_str(const char *json, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    if (!json) return;
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) return;
    p = strchr(p, ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;                      /* 跳过反斜杠，取其后字符 */
            if (*p == 'n') *out = '\n';
            else if (*p == 't') *out = '\t';
            else *out = *p;
        } else {
            *out = *p;
        }
        out++; n++; p++;
    }
    *out = 0;
}

static void store_media_info(const char *json)
{
    if (!json || !strstr(json, "mTitle")) return;   /* 只认含 mTitle 的 mediaInfoEx */
    char t[sizeof(s_meta_title)], a[sizeof(s_meta_artist)];
    json_get_str(json, "mTitle",  t, sizeof(t));
    json_get_str(json, "mArtist", a, sizeof(a));
    if (!t[0]) return;
    memcpy(s_meta_title, t, sizeof(t));
    memcpy(s_meta_artist, a, sizeof(a));
    s_meta_valid = true;
    ESP_LOGI(TAG, "媒体信息: title=%s artist=%s", s_meta_title, s_meta_artist);
}

bool miplay_media_info(char *title, size_t title_cap, char *artist, size_t artist_cap)
{
    if (!s_meta_valid) return false;
    if (title && title_cap)  snprintf(title,  title_cap,  "%s", s_meta_title);
    if (artist && artist_cap) snprintf(artist, artist_cap, "%s", s_meta_artist);
    return true;
}

static bool send_frame(int fd, uint8_t type, uint8_t cmd, uint16_t seq,
                       const uint8_t *body, uint32_t len);

/* 帧头 9 字节（与 fusionplay-miplay-sdk 的 write_frame 一致）：
 *   0x24 | outer_type | command | seq(BE16) | len(BE32) | body
 */
#define HDR_LEN        9
#define MAX_BODY       8192
#define GET_VERSION    0x36
#define GET_VERSION_ACK 0x37
#define DEVICE_ID      0x28
#define AUTH_ACK       0x29
#define NOTIFY         0x22
#define SAFETY_INFO    0x00
#define SAFETY_INFO_ACK 0x01
#define SAFETY_AUTH    0x02
#define SAFETY_AUTH_ACK 0x03
#define GET_DEVICE_INFO 0x1E
#define GET_DEVICE_INFO_ACK 0x1F
#define SET_DEVICE_INFO 0x58
#define SET_DEVICE_INFO_ACK 0x59
#define SET_POSITION 0x56
#define SET_POSITION_ACK 0x57
#define CM_GET_VOLUME 0x0E
#define CM_GET_VOLUME_ACK 0x0F
#define CM_SET_VOLUME 0x0C
#define CM_SET_VOLUME_ACK 0x0D
#define CM_GET_MEDIA_INFO 0x14
#define CM_NOTIFY 0x22
#define CM_HEART_BEAT 0x1A
#define CM_HEART_BEAT_ACK 0x1B
#define OPEN 0x00
#define OPEN_ACK 0x01
static const char PROTOCOL_VERSION[] = "2.1.5071614";

static int  s_listen = -1;
static int  s_client = -1;
static volatile bool s_run = false;
static const char *g_device_id = "esp32s3miplay";
static void (*s_session_cb)(bool);
static miplay_get_vol_t s_get_vol;
static miplay_set_vol_t s_set_vol;
static int s_client_fd = -1;
static volatile miplay_conn_state_t s_conn_state = MIPLAY_CONN_IDLE;
/* 进入紫色（STREAM_ENDED）的时刻，用于 60s 无重连则断开 TCP。0 表示未计时。 */
static TickType_t s_stream_end_tick = 0;
#define STREAM_END_TIMEOUT_MS 60000

miplay_conn_state_t miplay_conn_state(void) { return s_conn_state; }

void miplay_conn_stream_ended(void)
{
    /* 只在推流中降级：RTSP 流结束时 TCP 控制通道通常还在，UI 显示紫色 */
    if (s_conn_state == MIPLAY_CONN_CONNECTED) {
        s_conn_state = MIPLAY_CONN_STREAM_ENDED;
        s_stream_end_tick = xTaskGetTickCount();   /* 启动 60s 无重连计时 */
        ESP_LOGI(TAG, "音频流结束，控制通道仍在 -> 紫色状态（60s 内无重连将断 TCP）");
    }
}

void miplay_set_session_cb(void (*cb)(bool active)) { s_session_cb = cb; }

void miplay_set_volume_hooks(miplay_get_vol_t getter, miplay_set_vol_t setter)
{
    s_get_vol = getter; s_set_vol = setter;
}

bool miplay_session_active(void) { return s_client_fd >= 0; }

/* 板子音量键：本地先调，再尝试通知手机（手机若不接受，上层可改为禁用按键） */
static miplay_cipher_t *vol_cipher;
static uint32_t s_notify_seq = 7;

static uint32_t next_notify_seq(void) { return ++s_notify_seq; }
bool miplay_volume_button(int delta)
{
    if (s_client_fd < 0 || !vol_cipher) return false;
    int cur = s_get_vol ? s_get_vol() : 40;
    int nv = cur + delta;          /* delta 已是百分比步进（±10） */
    if (nv < 0) nv = 0;
    if (nv > 100) nv = 100;
    if (s_set_vol) s_set_vol(nv);
    /* 用 NOTIFY + "volume" 字段（小米接收端上报音量的正式方式） */
    uint8_t body[12] = { 6, 'v','o','l','u','m','e', 7,
                         (uint8_t)(nv >> 24), (uint8_t)(nv >> 16), (uint8_t)(nv >> 8), (uint8_t)nv };
    uint8_t sealed[64];
    int sn = miplay_seal(vol_cipher, body, sizeof(body), sealed, sizeof(sealed));
    if (sn > 0) send_frame(s_client_fd, 0x00, CM_NOTIFY, (uint16_t)next_notify_seq(), sealed, (uint32_t)sn);
    ESP_LOGI(TAG, "按键 -> 手机音量 %d%%", nv);
    return true;
}
static uint16_t s_port = MIPLAY_TCP_PORT;

typedef struct {
    miplay_cipher_t c_out;   /* 发送方向的状态化 IV */
    miplay_cipher_t c_in;    /* 接收方向的状态化 IV */
    char auth_key[33];      /* md5 hex(32) */
    char own_auth[33];      /* 我方 challenge 的 32 hex */
    uint8_t md5raw[16];     /* md5 原始字节，作为备用密钥候选 */
    bool challenge_sent;
    uint8_t tails[8][16];   /* 最近 8 帧密文尾块，用于 IV 错位兜底 */
    int tail_n;
} miplay_session_t;

/* 密文尾块环形缓存 */
static void remember_tail(miplay_session_t *s, const uint8_t *ct, size_t len)
{
    if (len < 16) return;
    memcpy(s->tails[s->tail_n % 8], ct + len - 16, 16);
    s->tail_n++;
}

/* 解密；必要时用历史尾块做 IV 兜底（命中 wfd:// 或 { 即采用） */
static int decrypt_with_fallback(miplay_session_t *s, const uint8_t *body, size_t len,
                                 uint8_t *out, size_t cap, bool *recovered)
{
    miplay_cipher_t try_in = s->c_in;
    int n = miplay_open(&try_in, body, len, out, cap);
    bool ok = n > 0 && (out[0] <= 8 || out[0] == '{' || out[0] == 'w');
    if (ok) { s->c_in = try_in; remember_tail(s, body + 9, len - 9); if (recovered) *recovered = false; return n; }

    int tries = s->tail_n < 8 ? s->tail_n : 8;
    for (int i = 1; i <= tries; i++) {
        int idx = (s->tail_n - i) % 8;
        miplay_cipher_t c = s->c_in;
        memcpy(c.iv, s->tails[idx], 16);
        int n2 = miplay_open(&c, body, len, out, cap);
        if (n2 > 0 && (out[0] == 'w' || out[0] == '{' || out[0] <= 8)) {
            s->c_in = c;
            remember_tail(s, body + 9, len - 9);
            if (recovered) *recovered = true;
            ESP_LOGW(TAG, "IV 兜底命中（候选 %d）", i);
            return n2;
        }
    }
    s->c_in = try_in;
    if (recovered) *recovered = false;
    return n;
}

/* DEVICE_ID 载荷：MD5(device_id) 前 8 字节按 BE 取 u64，%1e14 后格式化成 14 位(与 Rust 一致) */
static void build_numeric_device_id(const char *device_id, char out[15])
{
    unsigned char digest[16];
    md5_context_t ctx;
    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, (const unsigned char *)device_id, strlen(device_id));
    esp_rom_md5_final(digest, &ctx);

    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | digest[i];
    snprintf(out, 15, "%014llu", (unsigned long long)(v % 100000000000000ULL));
}


/* 设备信息 TLV：前导 00 01 55，随后 key/0x0C/len(BE16)/value */
static int build_device_info(uint8_t *out, size_t cap)
{
    static const char *kv[][2] = {
        { "alonePlayCapacity", "0" }, { "canAlonePlayCtrl", "0" },
        { "canHeadsetCtrl", "0" },    { "canRevCtrl", "1" },
        { "channel", "" },            { "deviceId", "esp" },
        { "deviceType", "4" },        { "model", "ESP32-S3 Music Player" },
        { "needAblum", "1" },         { "needLrc", "1" },
        { "needPos", "1" },           { "romVersion", "" },
        { "support", "audio" },
    };
    size_t n = 0;
    if (cap < 3) return -1;
    out[n++] = 0x00; out[n++] = 0x01; out[n++] = 0x55;
    for (size_t i = 0; i < sizeof(kv) / sizeof(kv[0]); i++) {
        size_t kl = strlen(kv[i][0]), vl = strlen(kv[i][1]);
        if (n + 1 + kl + 1 + 2 + vl > cap) return -1;
        out[n++] = (uint8_t)kl;
        memcpy(out + n, kv[i][0], kl); n += kl;
        out[n++] = 0x0C;
        out[n++] = (uint8_t)(vl >> 8); out[n++] = (uint8_t)vl;
        memcpy(out + n, kv[i][1], vl); n += vl;
    }
    return (int)n;
}
static void hexdump(const char *tag, const uint8_t *p, int n)
{
    char line[3 * 16 + 1];
    for (int i = 0; i < n && i < 64; i += 16) {
        int k = 0, m = (n - i > 16) ? 16 : n - i;
        for (int j = 0; j < m; j++) k += snprintf(line + k, sizeof(line) - k, "%02x ", p[i + j]);
        line[k] = 0;
        ESP_LOGI(tag, "%s", line);
    }
}

/* 返回值：>=0 收到的字节数；-1 对端关闭/错误；-2 接收超时（非致命，看门狗自行判定） */
static int recv_all(int fd, uint8_t *buf, int want)
{
    int got = 0;
    while (got < want) {
        int r = recv(fd, buf + got, want - got, 0);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return got > 0 ? got : -2;   /* 超时：已收到部分则返回部分，否则 -2 */
        }
        if (r <= 0) return r == 0 ? got : -1;
        got += r;
    }
    return got;
}

static bool send_frame(int fd, uint8_t type, uint8_t cmd, uint16_t seq,
                       const uint8_t *body, uint32_t len)
{
    uint8_t hdr[HDR_LEN] = {
        0x24, type, cmd,
        (uint8_t)(seq >> 8), (uint8_t)(seq & 0xff),
        (uint8_t)(len >> 24), (uint8_t)(len >> 16),
        (uint8_t)(len >> 8), (uint8_t)len,
    };
    if (send(fd, hdr, sizeof(hdr), 0) != sizeof(hdr)) return false;
    if (len && send(fd, body, len, 0) != (int)len) return false;
    return true;
}


/* 明文封装：外层 0x14，body = wrap(key, json) */
static bool send_wrapped(int fd, uint8_t cmd, uint16_t seq, const char *wkey,
                         const char *json)
{
    uint8_t body[384];
    int n = miplay_wrap(wkey, (const uint8_t *)json, strlen(json), body, sizeof(body));
    if (n < 0) return false;
    return send_frame(fd, 0x14, cmd, seq, body, (uint32_t)n);
}

/* 加密封装：外层 0x14，body = seal(wrap(wkey, json)) */
static bool send_sealed(int fd, miplay_cipher_t *c, uint8_t cmd, uint16_t seq,
                        const char *wkey, const char *json)
{
    uint8_t wrapped[384], sealed[512];
    int wn = miplay_wrap(wkey, (const uint8_t *)json, strlen(json), wrapped, sizeof(wrapped));
    if (wn < 0) return false;
    int sn = miplay_seal(c, wrapped, (size_t)wn, sealed, sizeof(sealed));
    if (sn < 0) return false;
    return send_frame(fd, 0x14, cmd, seq, sealed, (uint32_t)sn);
}

static void ctrl_task(void *arg)
{
    (void)arg;
    uint8_t hdr[HDR_LEN];
    while (s_run) {
        struct sockaddr_in peer; socklen_t plen = sizeof(peer);
        int fd = accept(s_listen, (struct sockaddr *)&peer, &plen);
        if (fd < 0) {
            if (!s_run) break;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ip[16]; inet_ntoa_r(peer.sin_addr, ip, sizeof(ip));
        ESP_LOGI(TAG, "control channel connected from %s", ip);
        /* 接收超时 15s：手机每 ~5s 发心跳，15s 无帧判定连接已死。
         * 否则手机关 WiFi 后 recv 永久阻塞，连接状态残留（UI 卡在绿/紫）。
         * 超时后直接 break 走清理逻辑，s_conn_state 会回 IDLE。 */
        struct timeval rcvtv = { .tv_sec = 15, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvtv, sizeof(rcvtv));
        s_client = fd;
        s_client_fd = fd;   /* 探测连接不算占用，收到 OPEN 才切换音源 */
        s_conn_state = MIPLAY_CONN_CONNECTING;   /* UI 显示黄色：连接中 */

        /* 会话密钥：md5(本地ip本地port远端ip远端port 逐位数字+0x31) */
        miplay_session_t sess;
        memset(&sess, 0, sizeof(sess));
        {
            struct sockaddr_in local; socklen_t llen = sizeof(local);
            getsockname(fd, (struct sockaddr *)&local, &llen);
            char raw[64];
            char lip[16], rip[16];
            /* inet_ntoa 返回静态缓冲区，必须各自拷出来再用 */
            snprintf(lip, sizeof(lip), "%s", inet_ntoa(local.sin_addr));
            snprintf(rip, sizeof(rip), "%s", inet_ntoa(peer.sin_addr));
            snprintf(raw, sizeof(raw), "%s%u%s%u", lip, (unsigned)ntohs(local.sin_port),
                     rip, (unsigned)ntohs(peer.sin_port));
            for (char *q = raw; *q; q++) if (isdigit((unsigned char)*q)) *q += 0x31;
            uint8_t dg[16]; md5_context_t m5;
            esp_rom_md5_init(&m5);
            esp_rom_md5_update(&m5, raw, strlen(raw));
            esp_rom_md5_final(dg, &m5);
            for (int i = 0; i < 16; i++) sprintf(sess.auth_key + i * 2, "%02x", dg[i]);
            memcpy(sess.md5raw, dg, 16);
            vol_cipher = &sess.c_out;
            s_notify_seq = 7;   /* 5/6/7 已用于开场通知，从这里接着递增 */
            memcpy(sess.c_out.key, sess.auth_key, 16);
            memcpy(sess.c_out.iv,  sess.c_out.key, 16);
            memcpy(sess.c_in.key,  sess.auth_key, 16);
            memcpy(sess.c_in.iv,   sess.c_in.key, 16);
            ESP_LOGI(TAG, "auth_key=%s", sess.auth_key);
        }

        /* 设备侧必须先发 DEVICE_ID(0x28)，否则手机等不到就断开重连 */
        {
            char numid[15];
            build_numeric_device_id(g_device_id, numid);
            if (send_frame(fd, 0x00, DEVICE_ID, 4, (const uint8_t *)numid, 14)) {
                ESP_LOGI(TAG, "-> DEVICE_ID %s", numid);
            }
        }

        while (s_run) {
            int n = recv_all(fd, hdr, HDR_LEN);
            if (n == -2) {
                ESP_LOGW(TAG, "*** 接收超时 15s，判定连接已断（状态回 IDLE） ***");
                break;
            }
            if (n <= 0) { ESP_LOGI(TAG, "peer closed"); break; }
            /* 紫色状态（流断 TCP 仍在）：60s 内没有重新 OPEN 就主动断开 TCP，
             * 让状态回 IDLE（暗灰），避免一直挂着无效连接。心跳帧不算重连。 */
            if (s_conn_state == MIPLAY_CONN_STREAM_ENDED && s_stream_end_tick &&
                (xTaskGetTickCount() - s_stream_end_tick) > pdMS_TO_TICKS(STREAM_END_TIMEOUT_MS)) {
                ESP_LOGW(TAG, "*** 紫色状态 60s 无重连，主动断开 TCP ***");
                break;
            }
            if (hdr[0] != 0x24) { ESP_LOGW(TAG, "bad magic 0x%02x", hdr[0]); break; }

            uint8_t type = hdr[1], cmd = hdr[2];
            uint16_t seq = (uint16_t)((hdr[3] << 8) | hdr[4]);
            uint32_t len = ((uint32_t)hdr[5] << 24) | ((uint32_t)hdr[6] << 16) |
                           ((uint32_t)hdr[7] << 8) | hdr[8];
            if (len > MAX_BODY) { ESP_LOGW(TAG, "body too large %u", len); break; }

            uint8_t *body = malloc(len ? len : 1);
            if (!body) break;
            if (len && recv_all(fd, body, (int)len) != (int)len) { free(body); break; }

            ESP_LOGI(TAG, "frame type=0x%02x cmd=0x%02x seq=%u len=%u", type, cmd, seq, len);

            /* 1) 解密 / 解封装 */
            static uint8_t plain[512];
            const uint8_t *payload = body; size_t plen = len;
            static char wrap_key[16];
            bool was_encrypted = (len >= 4 && body[0] == 0x00 && body[1] == 0x07 &&
                                  body[2] == 0x01 && body[3] == 0xe0);
            if (was_encrypted) {
                char hex[3 * 320 + 1]; int w = 0;
                for (uint32_t i = 0; i < len && i < 320; i++) w += snprintf(hex + w, 4, "%02x", body[i]);
                ESP_LOGW(TAG, "SEALED(seq=%u,len=%u) %s", seq, len, hex);
            }
            if (was_encrypted) {
                bool recovered = false;
                int n = decrypt_with_fallback(&sess, body, len, plain, sizeof(plain), &recovered);
                if (n < 0) { ESP_LOGW(TAG, "decrypt failed"); free(body); break; }
                ESP_LOGI(TAG, "decrypted %d bytes%s", n, recovered ? "（IV 兜底）" : "");
                payload = plain; plen = (size_t)n;
                was_encrypted = true;
            }
            if (plen && payload[0] <= 8) {
                const uint8_t *data = NULL; size_t dlen = 0;
                if (miplay_unwrap(payload, plen, wrap_key, sizeof(wrap_key), &data, &dlen) == 0) {
                    ESP_LOGI(TAG, "wrapper key='%s' data=%u", wrap_key, (unsigned)dlen);
                    payload = data; plen = dlen;
                }
            }
            if (plen) {
                char txt[256]; size_t c = plen < sizeof(txt) - 1 ? plen : sizeof(txt) - 1;
                memcpy(txt, payload, c); txt[c] = 0;
                ESP_LOGI(TAG, "payload: %s", txt);
                store_media_info(txt);
            }

            if (!was_encrypted && type == 0x00 && cmd == GET_VERSION) {
                char ver[32];
                snprintf(ver, sizeof(ver), "%s", PROTOCOL_VERSION);
                if (send_frame(fd, 0x00, GET_VERSION_ACK, seq, (const uint8_t *)ver,
                               (uint32_t)strlen(ver) + 1)) {
                    ESP_LOGI(TAG, "-> GET_VERSION_ACK %s", ver);
                }
            } else if (!was_encrypted && cmd == AUTH_ACK) {
                /* 认证通过后由接收端主动通告能力（MiPCAudio 顺序） */
                uint8_t mode[]  = { 4, 'm','o','d','e', 3, 2 };
                uint8_t media[] = { 0x0b,'m','e','d','i','a','I','n','f','o','E','x',
                                    0x16,0,0,0, 0x0c,0x06,'m','T','i','t','l','e',
                                    0x14,0,0,0,0 };
                uint8_t state[] = { 5, 's','t','a','t','e', 3, 0 };
                send_frame(fd, 0x00, NOTIFY, 5, mode, sizeof(mode));
                send_frame(fd, 0x00, NOTIFY, 6, media, sizeof(media));
                send_frame(fd, 0x00, NOTIFY, 7, state, sizeof(state));
                ESP_LOGI(TAG, "-> NOTIFY 5/6/7 (mode/mediaInfoEx/state)");
            } else if (!was_encrypted && cmd == SAFETY_INFO) {
                const char *info =
                    "{\n\t\"aesIvType\": \"2\",\n\t\"aesKeyType\": \"1\",\n"
                    "\t\"authAlgorithmType\": \"4\",\n\t\"authKeyType\": \"1\",\n"
                    "\t\"integrityType\": \"1\",\n\t\"result\": \"0\" \n} \n";
                send_wrapped(fd, SAFETY_INFO_ACK, seq, "ack", info);
                miplay_rand_hex32(sess.own_auth);
                char chal[80];
                snprintf(chal, sizeof(chal),
                         "{\n\t\"authMsg\": \"%s\" \n} \n", sess.own_auth);
                if (send_sealed(fd, &sess.c_out, SAFETY_AUTH, 0, "cmd", chal)) {
                    sess.challenge_sent = true;
                    ESP_LOGI(TAG, "-> SAFETY_INFO_ACK + SAFETY_AUTH(challenge=%s)", sess.own_auth);
                } else {
                    ESP_LOGW(TAG, "send challenge failed");
                }
            } else if (was_encrypted && cmd == SAFETY_AUTH) {
                /* 手机发来的挑战：取出 authMsg，回 HMAC-SHA256(auth_key, authMsg) */
                char peer_msg[64] = {0};
                char *k = strstr((const char *)payload, "\"authMsg\"");
                if (k) {
                    k = strchr(k, ':'); if (k) { k = strchr(k, '"'); }
                    if (k) { k++; char *e = strchr(k, '"'); if (e) { size_t n = e - k;
                             if (n < sizeof(peer_msg)) { memcpy(peer_msg, k, n); peer_msg[n] = 0; } } }
                }
                char ack[65];
                miplay_hmac_sha256_hex(sess.auth_key, peer_msg, ack);
                char resp[128];
                snprintf(resp, sizeof(resp),
                         "{\n\t\"authMsgAck\": \"%s\",\n\t\"result\": \"0\" \n} \n", ack);
                if (send_sealed(fd, &sess.c_out, SAFETY_AUTH_ACK, seq, "ack", resp)) {
                    ESP_LOGI(TAG, "-> SAFETY_AUTH_ACK for '%s' = %s", peer_msg, ack);
                }
            } else if (was_encrypted && cmd == GET_DEVICE_INFO) {
                uint8_t ti[512];
                int tn = build_device_info(ti, sizeof(ti));
                uint8_t sealed[600];
                int sn = tn > 0 ? miplay_seal(&sess.c_out, ti, (size_t)tn, sealed, sizeof(sealed)) : -1;
                if (sn > 0) {
                    send_frame(fd, 0x00, GET_DEVICE_INFO_ACK, seq, sealed, (uint32_t)sn);
                    ESP_LOGI(TAG, "-> DEVICE_INFO_ACK (%d B TLV)", tn);
                }
            } else if (was_encrypted && cmd == SET_DEVICE_INFO) {
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, (const uint8_t *)"", 0, sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, SET_DEVICE_INFO_ACK, seq, sealed, (uint32_t)sn);
            } else if (was_encrypted && cmd == SET_POSITION) {
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, (const uint8_t *)"", 0, sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, SET_POSITION_ACK, seq, sealed, (uint32_t)sn);
            } else if (was_encrypted && cmd == OPEN) {
                ESP_LOGW(TAG, "OPEN? plen=%u head=%.8s", (unsigned)plen, (const char *)payload);
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, (const uint8_t *)"\0\0\0\0\0", 5, sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, OPEN_ACK, seq, sealed, (uint32_t)sn);
                s_conn_state = MIPLAY_CONN_CONNECTED;   /* UI 显示绿色：已连上并推流 */
                s_stream_end_tick = 0;                  /* 重新推流：取消紫色 60s 计时 */
                if (s_session_cb) s_session_cb(true);   /* 只允许接收，首帧解码后才接管 */
                char url[96]; size_t ul = plen < sizeof(url) - 1 ? plen : sizeof(url) - 1;
                memcpy(url, payload, ul); url[ul] = 0;
                char host[32] = {0}; int port = 0;
                if (sscanf(url + 6, "%31[0-9.]:%d", host, &port) == 2) {
                    ESP_LOGI(TAG, "-> OPEN_ACK，反连 %s:%d", host, port);
                    esp_err_t rerr = miplay_rtsp_start(host, (uint16_t)port);
                    if (rerr != ESP_OK) {
                        ESP_LOGE(TAG, "*** RTSP 启动失败: %s (控制通道已回 ACK，但不会有流) ***",
                                 esp_err_to_name(rerr));
                        s_conn_state = MIPLAY_CONN_IDLE;   /* 连接失败：UI 还原为未选中 */
                    }
                }
            } else if (was_encrypted && cmd == SAFETY_AUTH_ACK) {
                ESP_LOGI(TAG, "*** 鉴权完成：手机确认了我方挑战 (authMsgAck 已回) ***");
            } else if (was_encrypted && cmd == CM_HEART_BEAT) {
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, (const uint8_t *)"", 0, sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, CM_HEART_BEAT_ACK, seq, sealed, (uint32_t)sn);
            } else if (was_encrypted && cmd == CM_SET_VOLUME) {
                uint32_t v = 100;
                if (plen >= 4) {
                    int32_t raw = (int32_t)(((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                                            ((uint32_t)payload[2] << 8) | payload[3]);
                    v = raw < 0 ? 0 : (raw > 100 ? 100 : (uint32_t)raw);
                }
                if (s_set_vol) s_set_vol((int)v);
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, (const uint8_t *)"", 0, sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, CM_SET_VOLUME_ACK, seq, sealed, (uint32_t)sn);
                /* 回显 volume 通知，手机才会把滑块停住 */
                uint8_t nb[12] = { 6, 'v','o','l','u','m','e', 7,
                                   (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
                sn = miplay_seal(&sess.c_out, nb, sizeof(nb), sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, CM_NOTIFY, (uint16_t)next_notify_seq(), sealed, (uint32_t)sn);
                ESP_LOGI(TAG, "手机设音量 -> %u%%", (unsigned)v);
            } else if (was_encrypted && cmd == CM_GET_VOLUME) {
                uint32_t cur = s_get_vol ? (uint32_t)s_get_vol() : 40;
                uint8_t body[5] = { 0, (uint8_t)(cur >> 24), (uint8_t)(cur >> 16),
                                    (uint8_t)(cur >> 8), (uint8_t)cur };
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, body, sizeof(body), sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, CM_GET_VOLUME_ACK, seq, sealed, (uint32_t)sn);
                ESP_LOGI(TAG, "-> GET_VOLUME_ACK %u%%", (unsigned)cur);
            } else if (was_encrypted && cmd == CM_GET_MEDIA_INFO) {
                /* 用 NOTIFY(0x22) 主动推 mediaInfoEx，手机据此安装反向控制并放行 OPEN */
                static const uint8_t media[] = { 0x0b,'m','e','d','i','a','I','n','f','o','E','x',
                                                 0x16,0,0,0, 0x0c,0x06,'m','T','i','t','l','e',
                                                 0x14,0,0,0,0 };
                uint8_t sealed[128];
                int sn = miplay_seal(&sess.c_out, media, sizeof(media), sealed, sizeof(sealed));
                if (sn > 0) send_frame(fd, 0x00, 0x22, 8, sealed, (uint32_t)sn);
                ESP_LOGI(TAG, "-> NOTIFY mediaInfoEx");
            } else if (was_encrypted) {
                /* 其它未知命令：回 cmd+1 空确认，避免手机等超时 */
                uint8_t sealed[64];
                int sn = miplay_seal(&sess.c_out, (const uint8_t *)"", 0, sealed, sizeof(sealed));
                if (sn > 0) {
                    send_frame(fd, 0x00, (uint8_t)(cmd + 1), seq, sealed, (uint32_t)sn);
                    ESP_LOGI(TAG, "-> ACK cmd=0x%02x (empty)", (unsigned)(cmd + 1));
                }
            } else {
                ESP_LOGW(TAG, "unhandled cmd=0x%02x (type=0x%02x, enc=%d)", cmd, type, was_encrypted);
            }
            free(body);
        }
        close(fd);
        s_client = -1;
        s_client_fd = -1;
        s_conn_state = MIPLAY_CONN_IDLE;   /* 断开：UI 还原为未选中 */
        s_stream_end_tick = 0;             /* 清零紫色计时 */
        vol_cipher = NULL;
        if (s_session_cb) s_session_cb(false);
    }

    vTaskDelete(NULL);
}

esp_err_t miplay_ctrl_start(const miplay_cfg_t *cfg)
{
    if (cfg->device_id) g_device_id = cfg->device_id;
    s_port = cfg->tcp_port ? cfg->tcp_port : MIPLAY_TCP_PORT;
    s_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listen < 0) return ESP_FAIL;

    int opt = 1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(s_port);
    if (bind(s_listen, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind %u failed: errno=%d", s_port, errno);
        close(s_listen); s_listen = -1; return ESP_FAIL;
    }
    if (listen(s_listen, 2) != 0) { close(s_listen); s_listen = -1; return ESP_FAIL; }

    s_run = true;
    if (xTaskCreate(ctrl_task, "miplay_ctrl", 6144, NULL, 4, NULL) != pdPASS) {
        s_run = false; close(s_listen); s_listen = -1; return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "listening on tcp/%u", s_port);
    return ESP_OK;
}

esp_err_t miplay_ctrl_stop(void)
{
    s_run = false;
    if (s_client >= 0) { shutdown(s_client, SHUT_RDWR); close(s_client); s_client = -1; }
    if (s_listen >= 0) { shutdown(s_listen, SHUT_RDWR); close(s_listen); s_listen = -1; }
    return ESP_OK;
}
