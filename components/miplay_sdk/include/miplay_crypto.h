#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct { uint8_t key[16]; uint8_t iv[16]; } miplay_cipher_t;

void miplay_crc_init(void);
uint32_t miplay_integrity(const uint8_t *data, size_t len);
int  miplay_seal(miplay_cipher_t *c, const uint8_t *plain, size_t len, uint8_t *out, size_t out_cap);
int  miplay_open(miplay_cipher_t *c, const uint8_t *body, size_t len, uint8_t *out, size_t out_cap);
int  miplay_wrap(const char *key, const uint8_t *data, size_t len, uint8_t *out, size_t cap);
int  miplay_unwrap(const uint8_t *body, size_t len, char *key_out, size_t key_cap,
                   const uint8_t **data, size_t *data_len);
void miplay_rand_hex32(char out[33]);
void miplay_hmac_sha256_hex(const char *key, const char *msg, char out[65]);
