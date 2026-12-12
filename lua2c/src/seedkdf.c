/*
 * seedkdf.c — 构建种子熵源 + 每因素独立子种子派生
 * 见 seedkdf.h 的设计说明。依赖：libc only（Linux 走 syscall(getrandom)）。
 */
#include "seedkdf.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#  include <unistd.h>
#  if defined(__has_include)
#    if __has_include(<sys/syscall.h>)
#      include <sys/syscall.h>
#    endif
#  else
#    include <sys/syscall.h>
#  endif
#  include <errno.h>
#endif

/* ============================ SHA-256 (FIPS 180-4) ============================ */

static const uint32_t l2c_sha_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define L2C_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void l2c_sha_block(uint32_t h[8], const unsigned char p[64]) {
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, hh;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t) p[i * 4] << 24) | ((uint32_t) p[i * 4 + 1] << 16) |
               ((uint32_t) p[i * 4 + 2] << 8) | (uint32_t) p[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = L2C_ROTR(w[i - 15], 7) ^ L2C_ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = L2C_ROTR(w[i - 2], 17) ^ L2C_ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = L2C_ROTR(e, 6) ^ L2C_ROTR(e, 11) ^ L2C_ROTR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + l2c_sha_k[i] + w[i];
        uint32_t S0 = L2C_ROTR(a, 2) ^ L2C_ROTR(a, 13) ^ L2C_ROTR(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void l2c_sha256(const void *data, size_t len, unsigned char out[32]) {
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    const unsigned char *p = (const unsigned char *) data;
    unsigned char tail[128];
    size_t full = len / 64;
    size_t rem = len % 64;
    size_t tlen;
    uint64_t bits = (uint64_t) len * 8u;
    size_t i;

    for (i = 0; i < full; i++) {
        l2c_sha_block(h, p + i * 64);
    }
    memset(tail, 0, sizeof tail);
    if (rem) memcpy(tail, p + full * 64, rem);
    tail[rem] = 0x80;
    tlen = (rem < 56) ? 64 : 128;
    for (i = 0; i < 8; i++) {
        tail[tlen - 1 - i] = (unsigned char) ((bits >> (8 * i)) & 0xFF);
    }
    l2c_sha_block(h, tail);
    if (tlen == 128) l2c_sha_block(h, tail + 64);

    for (i = 0; i < 8; i++) {
        out[i * 4]     = (unsigned char) ((h[i] >> 24) & 0xFF);
        out[i * 4 + 1] = (unsigned char) ((h[i] >> 16) & 0xFF);
        out[i * 4 + 2] = (unsigned char) ((h[i] >> 8) & 0xFF);
        out[i * 4 + 3] = (unsigned char) (h[i] & 0xFF);
    }
}

/* ============================ 真随机熵源 ============================ */

static int l2c_urandom_fill(void *buf, size_t n) {
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got;
    if (f == NULL) return -1;
    got = fread(buf, 1, n, f);
    fclose(f);
    return (got == n) ? 0 : -1;
}

#if defined(__linux__) && defined(SYS_getrandom)
static int l2c_getrandom_fill(void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        long r = syscall(SYS_getrandom, (char *) buf + off, n - off, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        off += (size_t) r;
    }
    return 0;
}
#endif

unsigned long long l2c_random_u64(void) {
    unsigned long long v = 0;
#if defined(__linux__) && defined(SYS_getrandom)
    if (l2c_getrandom_fill(&v, sizeof v) == 0) return v;
#endif
    if (l2c_urandom_fill(&v, sizeof v) == 0) return v;
    fprintf(stderr,
            "lua2c: FATAL: 64 位真随机源不可用（getrandom 与 /dev/urandom 均失败）。"
            "构建种子是产物全部随机场的根，不做时间/地址降级，构建中止。\n");
    abort();
}

/* ============================ 子种子派生 ============================ */

unsigned long long l2c_subseed(unsigned long long master, const char *factor) {
    unsigned char msg[8 + 96];
    unsigned char d[32];
    size_t flen = (factor != NULL) ? strlen(factor) : 0;
    unsigned long long out = 0;
    int i;

    if (flen > sizeof msg - 8) flen = sizeof msg - 8;
    for (i = 0; i < 8; i++) {
        msg[i] = (unsigned char) ((master >> (8 * i)) & 0xFFULL);   /* 小端 */
    }
    if (flen) memcpy(msg + 8, factor, flen);
    l2c_sha256(msg, 8 + flen, d);
    for (i = 0; i < 8; i++) {
        out |= (unsigned long long) d[i] << (8 * i);                /* 小端 */
    }
    return out;
}
