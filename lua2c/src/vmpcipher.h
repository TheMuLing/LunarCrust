#ifndef L2C_VMPCIPHER_H
#define L2C_VMPCIPHER_H

/*
 * LunarCrust T2（--cipher-pool）：VMP blob 解密算法池。
 *
 * 构建端（lua2c 工具）与运行端（产物内 VM）共用同一份实现，保证 enc/dec
 * 严格对偶。算法在构建期按种子随机选定（per-build 一种），运行期不出现
 * 算法标识明文：
 *   - 解密经函数指针表派发，表序随构建种子洗牌（表定义由 lua2c 落进 app.c）；
 *   - 算法槽位 ID 以双分量 XOR 藏进产物（P%d_VMP_AID ^ L2C_CP_AID_MASK）。
 *
 * blob 布局：明文 dump 先按 L2C_CP_ALIGN 对齐填充再整体加密；
 * 密钥材料 48 字节（P%d_VMP_K，由种子按 proto id 派生）：
 *   XTEA / Speck64-128 用 K[0..15]；ChaCha20-IETF 用 K[0..31] + nonce K[32..43]；
 *   XOR 用 K[0]。
 */

#include "fork_scrub.h"
#include <string.h>
#include <stdint.h>
#include "chacha20.h"

typedef void (*l2c_vmp_decfn)(unsigned char *buf, int len, const unsigned char *key);

#define L2C_CP_XOR    0
#define L2C_CP_XTEA   1
#define L2C_CP_SPECK  2
#define L2C_CP_CC20   3
#define L2C_CP_NALG   4
#define L2C_CP_KLEN   48
#define L2C_CP_ALIGN  8

static inline uint32_t l2c_cp_rotl32(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}
static inline uint32_t l2c_cp_rotr32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}
static inline uint32_t l2c_cp_le32(const unsigned char *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) |
           ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}
static inline void l2c_cp_stle32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char) v; p[1] = (unsigned char) (v >> 8);
    p[2] = (unsigned char) (v >> 16); p[3] = (unsigned char) (v >> 24);
}

/* ---- XOR（池内兼容档：单字节，与现行行为同型） ---- */
static inline void l2c_cp_enc_xor(unsigned char *buf, int len, const unsigned char *key) {
    int i;
    for (i = 0; i < len; i++) buf[i] = (unsigned char)(buf[i] ^ key[0]);
}
static inline void l2c_cp_dec_xor(unsigned char *buf, int len, const unsigned char *key) {
    l2c_cp_enc_xor(buf, len, key);
}

/* ---- XTEA（32 轮，8 字节块，LE 装载，enc/dec 自对偶） ---- */
static inline void l2c_cp_xtea_block(unsigned char *b, const uint32_t rk[4], int enc) {
    uint32_t v0 = l2c_cp_le32(b), v1 = l2c_cp_le32(b + 4);
    const uint32_t delta = 0x9E3779B9u;
    uint32_t sum = enc ? 0u : (delta * 32u);
    int i;
    for (i = 0; i < 32; i++) {
        if (enc) {
            v0 += (((v1 << 4) ^ (v1 >> 5)) + v1) ^ (sum + rk[sum & 3]);
            sum += delta;
            v1 += (((v0 << 4) ^ (v0 >> 5)) + v0) ^ (sum + rk[(sum >> 11) & 3]);
        } else {
            v1 -= (((v0 << 4) ^ (v0 >> 5)) + v0) ^ (sum + rk[(sum >> 11) & 3]);
            sum -= delta;
            v0 -= (((v1 << 4) ^ (v1 >> 5)) + v1) ^ (sum + rk[sum & 3]);
        }
    }
    l2c_cp_stle32(b, v0);
    l2c_cp_stle32(b + 4, v1);
}
static inline void l2c_cp_enc_xtea(unsigned char *buf, int len, const unsigned char *key) {
    uint32_t rk[4];
    int off, i;
    for (i = 0; i < 4; i++) rk[i] = l2c_cp_le32(key + i * 4);
    for (off = 0; off + 8 <= len; off += 8) l2c_cp_xtea_block(buf + off, rk, 1);
}
static inline void l2c_cp_dec_xtea(unsigned char *buf, int len, const unsigned char *key) {
    uint32_t rk[4];
    int off, i;
    for (i = 0; i < 4; i++) rk[i] = l2c_cp_le32(key + i * 4);
    for (off = 0; off + 8 <= len; off += 8) l2c_cp_xtea_block(buf + off, rk, 0);
}

/* ---- Speck64/128（32 轮，8 字节块，LE 装载） ---- */
static inline void l2c_cp_speck_round(uint32_t *x, uint32_t *y, uint32_t k) {
    *x = l2c_cp_rotr32(*x, 8); *x += *y; *x ^= k;
    *y = l2c_cp_rotl32(*y, 3); *y ^= *x;
}
static inline void l2c_cp_speck_block(unsigned char *b, const uint32_t rk[32], int enc) {
    uint32_t x = l2c_cp_le32(b), y = l2c_cp_le32(b + 4);
    int i;
    if (enc) {
        for (i = 0; i < 32; i++) l2c_cp_speck_round(&x, &y, rk[i]);
    } else {
        for (i = 31; i >= 0; i--) {
            y ^= x; y = l2c_cp_rotr32(y, 3);
            x ^= rk[i]; x -= y; x = l2c_cp_rotl32(x, 8);
        }
    }
    l2c_cp_stle32(b, x);
    l2c_cp_stle32(b + 4, y);
}
static inline void l2c_cp_speck_ks(uint32_t rk[32], const unsigned char *key) {
    uint32_t kk[32], ll[34];
    int i;
    kk[0] = l2c_cp_le32(key);
    ll[0] = l2c_cp_le32(key + 4);
    ll[1] = l2c_cp_le32(key + 8);
    ll[2] = l2c_cp_le32(key + 12);
    for (i = 0; i < 31; i++) {
        ll[i + 3] = (kk[i] + l2c_cp_rotr32(ll[i], 8)) ^ (uint32_t) i;
        kk[i + 1] = ll[i + 3];
    }
    for (i = 0; i < 32; i++) rk[i] = kk[i];
}
static inline void l2c_cp_enc_speck(unsigned char *buf, int len, const unsigned char *key) {
    uint32_t rk[32];
    int off;
    l2c_cp_speck_ks(rk, key);
    for (off = 0; off + 8 <= len; off += 8) l2c_cp_speck_block(buf + off, rk, 1);
}
static inline void l2c_cp_dec_speck(unsigned char *buf, int len, const unsigned char *key) {
    uint32_t rk[32];
    int off;
    l2c_cp_speck_ks(rk, key);
    for (off = 0; off + 8 <= len; off += 8) l2c_cp_speck_block(buf + off, rk, 0);
}

/* ---- ChaCha20-IETF（流密码，原语来自管线既有 chacha20.h） ---- */
static inline void l2c_cp_enc_cc20(unsigned char *buf, int len, const unsigned char *key) {
    l2c_cc20_ietf_xor_ic(buf, buf, (unsigned long long) len, key + 32, 0, key);
}
static inline void l2c_cp_dec_cc20(unsigned char *buf, int len, const unsigned char *key) {
    l2c_cc20_ietf_xor_ic(buf, buf, (unsigned long long) len, key + 32, 0, key);
}

typedef void (*l2c_vmp_encfn)(unsigned char *buf, int len, const unsigned char *key);

/* 基序（构建端洗牌前）：与任务书 {XTEA, Speck, ChaCha20-IETF, XOR} 对齐 */
static const l2c_vmp_encfn l2c_cp_enc_tab[L2C_CP_NALG] = {
    l2c_cp_enc_xtea, l2c_cp_enc_speck, l2c_cp_enc_cc20, l2c_cp_enc_xor
};
static const l2c_vmp_decfn l2c_cp_dec_tab[L2C_CP_NALG] = {
    l2c_cp_dec_xtea, l2c_cp_dec_speck, l2c_cp_dec_cc20, l2c_cp_dec_xor
};

#endif /* L2C_VMPCIPHER_H */
