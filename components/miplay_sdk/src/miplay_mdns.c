#include "miplay.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_rom_md5.h"
#include "mdns.h"
#include "mbedtls/base64.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "miplay_mdns";

/* 依据 fusionplay-miplay-sdk 的 build_mi_connect_txt()：
 *   version / apps / flags / name / idHash / dev / sec / appsData / mac
 * 其中 mac 是必填：HyperOS 的 BonjourGovernor 先读 TXT 的 mac，缺了会回落到
 * 邻居表查询，失败即丢弃端点（failed to get MAC address）。
 * idHash = Base64(3 字符短 ID)，不是明文。
 */
static void b64(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_cap - 1, &olen, in, in_len) != 0) {
        out[0] = 0;
        return;
    }
    out[olen] = 0;
}

esp_err_t miplay_mdns_start(const miplay_cfg_t *cfg)
{
    /* 1) 取 Wi-Fi STA 的真实 MAC（手机端会拿它跟邻居表/ARP 对照） */
    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK) {
        ESP_LOGW(TAG, "STA MAC 不可用，退回 base MAC");
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
    }
    char mac_b64[16] = {0};
    b64(mac, sizeof(mac), mac_b64, sizeof(mac_b64));

    /* 2) 实例名必须是 `名字(10位后缀)`；手机取后缀前 3 位做 idHash。
     *    PC 参考：myplay(bgY0ZUWb9w) / idHash=YmdZ=base64("bgY") */
    /* 后缀用 MD5(MAC) 的前 10 位十六进制：手机把前 8 位当 device_id(uint32)，
     * 全 0 会被当成无效设备（device_id=00000000）。 */
    static char suffix[11];
    {
        unsigned char dg[16];
        md5_context_t ctx;
        esp_rom_md5_init(&ctx);
        esp_rom_md5_update(&ctx, mac, sizeof(mac));
        esp_rom_md5_final(dg, &ctx);
        for (int i = 0; i < 5; i++) snprintf(suffix + i * 2, 3, "%02x", dg[i]);
        suffix[10] = 0;
    }
    static char instance[64];
    snprintf(instance, sizeof(instance), "%s(%s)", cfg->receiver_name, suffix);

    static char id_hash[8];
    b64((const uint8_t *)suffix, 3, id_hash, sizeof(id_hash));

    esp_err_t err = mdns_init();
    if (err != ESP_OK) return err;

    mdns_hostname_set("esp32-miplay");
    mdns_instance_name_set(instance);

    ESP_LOGI(TAG, "mac=%02x:%02x:%02x:%02x:%02x:%02x -> %s", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5], mac_b64);
    ESP_LOGI(TAG, "instance=%s idHash=%s", instance, id_hash);

    mdns_txt_item_t mi_txt[] = {
        { "version",  MIPLAY_TXT_VERSION },
        { "apps",     "[5]" },
        { "flags",    "CgE=" },
        { "name",     cfg->receiver_name },
        { "idHash",   id_hash },
        { "dev",      "4" },
        { "sec",      "2" },
        { "appsData", "gQAEBIMiww==" },
        { "mac",      mac_b64 },
    };
    err = mdns_service_add(instance, "_mi-connect", "_udp",
                           MIPLAY_DISCOVERY_PORT, mi_txt,
                           sizeof(mi_txt) / sizeof(mi_txt[0]));
    if (err != ESP_OK) { ESP_LOGE(TAG, "_mi-connect add failed: %s", esp_err_to_name(err)); return err; }

    mdns_txt_item_t lyra_txt[] = { { "version", MIPLAY_TXT_VERSION } };
    err = mdns_service_add(NULL, "_lyra-mdns", "_udp", 5353, lyra_txt,
                           sizeof(lyra_txt) / sizeof(lyra_txt[0]));
    if (err != ESP_OK) ESP_LOGW(TAG, "_lyra-mdns add failed: %s", esp_err_to_name(err));

    ESP_LOGI(TAG, "announcing _mi-connect._udp:%d", MIPLAY_DISCOVERY_PORT);
    return ESP_OK;
}

esp_err_t miplay_mdns_stop(void)
{
    mdns_service_remove("_mi-connect", "_udp");
    mdns_service_remove("_lyra-mdns", "_udp");
    mdns_free();
    return ESP_OK;
}
