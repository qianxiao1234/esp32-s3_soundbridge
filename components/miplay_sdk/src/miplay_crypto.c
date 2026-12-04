#include "miplay_crypto.h"
#include "esp_log.h"
#include "esp_random.h"
#include "psa/crypto.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "miplay_crypto";

void miplay_crc_init(void) { psa_crypto_init(); }

/* Xiaomi 的 integrity：MSB-first CRC32 表项查表后再 byte-swap */
static uint32_t table_entry(uint8_t index)
{
    uint32_t v = (uint32_t)index << 24;
    for (int i = 0; i < 8; i++)
        v = (v & 0x80000000u) ? ((v << 1) ^ 0x04c11db7u) : (v << 1);
    return ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) |
           ((v & 0x00ff0000u) >> 8) | ((v & 0xff000000u) >> 24);
}

uint32_t miplay_integrity(const uint8_t *data, size_t len)
{
    uint32_t v = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        uint8_t idx = (uint8_t)(v ^ data[i]);
        v = table_entry(idx) ^ (v >> 8);
    }
    return v;
}

/* AES-128-CBC（无填充），encrypt/decrypt 后把 iv 更新为最后一块 */
static bool aes_cbc(const uint8_t key[16], uint8_t iv[16], const uint8_t *in,
                    size_t len, uint8_t *out, bool encrypt)
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CBC_NO_PADDING);
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);

    mbedtls_svc_key_id_t key_id;
    if (psa_import_key(&attr, key, 16, &key_id) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_import_key failed");
        return false;
    }
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t olen = 0;
    psa_status_t st;
    if (encrypt) {
        st = psa_cipher_encrypt_setup(&op, key_id, PSA_ALG_CBC_NO_PADDING);
        if (st == PSA_SUCCESS) st = psa_cipher_set_iv(&op, iv, 16);
    } else {
        st = psa_cipher_decrypt_setup(&op, key_id, PSA_ALG_CBC_NO_PADDING);
        if (st == PSA_SUCCESS) st = psa_cipher_set_iv(&op, iv, 16);
    }
    if (st == PSA_SUCCESS) st = psa_cipher_update(&op, in, len, out, len + 16, &olen);
    if (st == PSA_SUCCESS) st = psa_cipher_finish(&op, out + olen, 32, &olen);
    psa_cipher_abort(&op);
    psa_destroy_key(key_id);
    if (st != PSA_SUCCESS) { ESP_LOGE(TAG, "aes cbc failed: %d", (int)st); return false; }
    /* 状态化 IV：最后 16 字节密文 */
    memcpy(iv, encrypt ? out + len - 16 : in + len - 16, 16);
    return true;
}

/* 加密：pad=16-(len%16)，尾部补 0；输出 [00 07 01 e0 pad][crc BE32][ciphertext] */
int miplay_seal(miplay_cipher_t *c, const uint8_t *plain, size_t len, uint8_t *out, size_t out_cap)
{
    size_t pad = 16 - (len % 16);
    size_t total = len + pad;
    if (out_cap < 9 + total) return -1;
    uint8_t tmp[512];
    if (total > sizeof(tmp)) return -1;
    memcpy(tmp, plain, len);
    memset(tmp + len, 0, pad);
    if (!aes_cbc(c->key, c->iv, tmp, total, out + 9, true)) return -1;
    out[0] = 0x00; out[1] = 0x07; out[2] = 0x01; out[3] = 0xe0; out[4] = (uint8_t)pad;
    uint32_t crc = miplay_integrity(out + 9, total);
    out[5] = (uint8_t)(crc >> 24); out[6] = (uint8_t)(crc >> 16);
    out[7] = (uint8_t)(crc >> 8);  out[8] = (uint8_t)crc;
    return (int)(9 + total);
}

/* 解密：校验 crc，去掉尾部 pad 个字节 */
int miplay_open(miplay_cipher_t *c, const uint8_t *body, size_t len, uint8_t *out, size_t out_cap)
{
    if (len < 25 || (len - 9) % 16) return -1;
    size_t pad = body[4];
    uint32_t want = ((uint32_t)body[5] << 24) | ((uint32_t)body[6] << 16) |
                    ((uint32_t)body[7] << 8) | body[8];
    uint32_t got = miplay_integrity(body + 9, len - 9);
    if (want != got) { ESP_LOGW(TAG, "integrity mismatch %08x != %08x", (unsigned)want, (unsigned)got); return -1; }
    size_t ct = len - 9;
    if (ct > out_cap) return -1;
    if (!aes_cbc(c->key, c->iv, body + 9, ct, out, false)) return -1;
    if (pad > ct) return -1;
    return (int)(ct - pad);
}

/* 封装：[keylen][key][30 u32 LE][datalen][data] */
int miplay_wrap(const char *key, const uint8_t *data, size_t len, uint8_t *out, size_t cap)
{
    size_t kl = strlen(key);
    if (cap < kl + len + 6) return -1;
    out[0] = (uint8_t)kl;
    memcpy(out + 1, key, kl);
    out[1 + kl] = 30; out[2 + kl] = 0; out[3 + kl] = 0; out[4 + kl] = 0;
    out[5 + kl] = (uint8_t)len;
    memcpy(out + 6 + kl, data, len);
    return (int)(kl + len + 6);
}

int miplay_unwrap(const uint8_t *body, size_t len, char *key_out, size_t key_cap,
                  const uint8_t **data, size_t *data_len)
{
    if (len < 6) return -1;
    size_t kl = body[0];
    if (kl + 6 > len) return -1;
    if (kl >= key_cap) return -1;
    memcpy(key_out, body + 1, kl); key_out[kl] = 0;
    size_t dl = body[5 + kl];
    if (6 + kl + dl > len) return -1;
    *data = body + 6 + kl;
    *data_len = dl;
    return 0;
}

void miplay_rand_hex32(char out[33])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", b[i]);
    out[32] = 0;
}

void miplay_hmac_sha256_hex(const char *key, const char *msg, char out[65])
{
    uint8_t digest[32];
    size_t dlen = 0;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    mbedtls_svc_key_id_t kid;
    if (psa_import_key(&attr, (const uint8_t *)key, strlen(key), &kid) != PSA_SUCCESS) { out[0] = 0; return; }
    if (psa_mac_compute(kid, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                        (const uint8_t *)msg, strlen(msg), digest, sizeof(digest), &dlen) != PSA_SUCCESS) {
        out[0] = 0; psa_destroy_key(kid); return;
    }
    psa_destroy_key(kid);
    for (size_t i = 0; i < dlen; i++) sprintf(out + i * 2, "%02x", digest[i]);
    out[dlen * 2] = 0;
}
