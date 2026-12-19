/* See office_sign.h. Small rather than fast (about 0.9 KB, under a millisecond a block). One caller at a time:
 * the work areas are static, for the main task's stack. Host test: tests/office_sign_test.c */
#include "office_sign.h"
#include <stdint.h>
#include <string.h>
#ifndef SEC_OFFICE_CMD
#if __has_include("office_key.h")
#include "office_key.h"     /* Written by build.sh */
#else
#define SEC_OFFICE_CMD ""
#endif
#endif

static const uint32_t s_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
static const uint32_t s_start[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
static uint32_t s_h[8], s_w[64], s_len;
static uint8_t s_block[64];

static uint32_t ror(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32U - n));
}

static void sha_block(void)
{
    uint32_t s[8];
    for (int i = 0; i < 16; i++) {
        const uint8_t *b = &s_block[4 * i];
        s_w[i] = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    }
    for (int i = 16; i < 64; i++) {
        const uint32_t a = s_w[i - 15], b = s_w[i - 2];
        s_w[i] = s_w[i - 16] + s_w[i - 7] + (ror(a, 7) ^ ror(a, 18) ^ (a >> 3)) + (ror(b, 17) ^ ror(b, 19) ^ (b >> 10));
    }
    memcpy(s, s_h, sizeof(s));
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + s_k[i] + s_w[i];
        const uint32_t t2 = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(&s[1], &s[0], 7 * sizeof(s[0]));
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) {
        s_h[i] += s[i];
    }
}

static void sha_byte(uint8_t b)
{
    s_block[s_len++ % 64U] = b;
    if (s_len % 64U == 0) {
        sha_block();
    }
}

bool office_sign(const char *text, char out[65])
{
    static const char key[] = SEC_OFFICE_CMD;
    static const char hex[] = "0123456789abcdef";
    uint8_t mac[32];
    out[0] = '\0';
    if (sizeof(key) - 1 < 32 || sizeof(key) - 1 > 64) {
        return false;
    }
    for (int pass = 0; pass < 2; pass++) {      /* The inner hash, then the outer one over it */
        memcpy(s_h, s_start, sizeof(s_h));
        s_len = 0;
        for (unsigned i = 0; i < 64; i++) {
            sha_byte((uint8_t)((i < sizeof(key) - 1 ? key[i] : 0) ^ (pass ? 0x5C : 0x36)));
        }
        if (pass) {
            for (int i = 0; i < 32; i++) {
                sha_byte(mac[i]);
            }
        } else {
            for (const char *p = text; *p; p++) {
                sha_byte((uint8_t)*p);
            }
        }
        const uint32_t bits = s_len * 8U;
        sha_byte(0x80);
        while (s_len % 64U != 56U) {
            sha_byte(0);
        }
        for (int i = 7; i >= 0; i--) {          /* The length, 8 bytes: the upper 4 are 0 */
            sha_byte(i > 3 ? 0 : (uint8_t)(bits >> (8 * i)));
        }
        for (int i = 0; i < 32; i++) {
            mac[i] = (uint8_t)(s_h[i / 4] >> (24 - 8 * (i % 4)));
        }
    }
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hex[mac[i] >> 4];
        out[2 * i + 1] = hex[mac[i] & 15];
    }
    out[64] = '\0';
    return true;
}
