/*
 * ChaCha20 (RFC 8439) —— IETF 变体（96 位 nonce + 32 位初始计数器）。
 *
 * 用途：AOT 产物中的字符串常量加密（lua2c --encrypt-strings）。
 *
 * 来源：D. J. Bernstein 的 chacha-merged.c (20080118, public domain)，
 *       经 libsodium 的 crypto_stream/chacha20/ref/chacha20_ref.c 转写。
 *       本文件去掉 libsodium 的内部依赖（core.h / utils.h / 实现表 /
 *       SODIUM_C99 / COMPILER_ASSERT），只保留 IETF XOR 核心，
 *       可直接被生成的 app.c 包含。
 *
 * 为什么是流密码而不是 AES-GCM：
 *   - 静态数据场景下认证标签无意义（攻击者能改二进制就能改标签）；
 *   - ARM64 无 __ARM_FEATURE_CRYPTO 时，纯软件 AES 比 ChaCha20 慢 5~10 倍；
 *   - 每字符串独立 nonce，拿到一个已知明文对也无法还原其他字符串的 keystream。
 *
 * 只被生成的 app.c 包含一次（各 TU 不包含），因此 static inline 在
 * 最终产物里只产生一份副本。
 */
#ifndef L2C_CHACHA20_H
#define L2C_CHACHA20_H

#include <stdint.h>
#include <string.h>

#define L2C_CC20_KEYBYTES   32
#define L2C_CC20_NONCEBYTES 12

struct l2c_cc20_ctx {
    uint32_t input[16];
};

#define L2C_CC20_U32C(v)     (v##U)
#define L2C_CC20_U32V(v)     ((uint32_t) (v) & L2C_CC20_U32C(0xFFFFFFFF))
#define L2C_CC20_ROTL(v, c)  (((v) << (c)) | ((v) >> (32 - (c))))
#define L2C_CC20_XOR(v, w)   ((v) ^ (w))
#define L2C_CC20_PLUS(v, w)  L2C_CC20_U32V((v) + (w))
#define L2C_CC20_PLUSONE(v)  L2C_CC20_PLUS((v), 1)

#define L2C_CC20_QUARTERROUND(a, b, c, d)          \
    a = L2C_CC20_PLUS(a, b);                       \
    d = L2C_CC20_ROTL(L2C_CC20_XOR(d, a), 16);     \
    c = L2C_CC20_PLUS(c, d);                       \
    b = L2C_CC20_ROTL(L2C_CC20_XOR(b, c), 12);     \
    a = L2C_CC20_PLUS(a, b);                       \
    d = L2C_CC20_ROTL(L2C_CC20_XOR(d, a), 8);      \
    c = L2C_CC20_PLUS(c, d);                       \
    b = L2C_CC20_ROTL(L2C_CC20_XOR(b, c), 7);

static inline uint32_t l2c_cc20_load32_le(const unsigned char *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) |
           ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static inline void l2c_cc20_store32_le(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char) (v);
    p[1] = (unsigned char) (v >> 8);
    p[2] = (unsigned char) (v >> 16);
    p[3] = (unsigned char) (v >> 24);
}

static inline void l2c_cc20_keysetup(struct l2c_cc20_ctx *ctx, const unsigned char *k) {
    ctx->input[0]  = L2C_CC20_U32C(0x61707865);
    ctx->input[1]  = L2C_CC20_U32C(0x3320646e);
    ctx->input[2]  = L2C_CC20_U32C(0x79622d32);
    ctx->input[3]  = L2C_CC20_U32C(0x6b206574);
    ctx->input[4]  = l2c_cc20_load32_le(k + 0);
    ctx->input[5]  = l2c_cc20_load32_le(k + 4);
    ctx->input[6]  = l2c_cc20_load32_le(k + 8);
    ctx->input[7]  = l2c_cc20_load32_le(k + 12);
    ctx->input[8]  = l2c_cc20_load32_le(k + 16);
    ctx->input[9]  = l2c_cc20_load32_le(k + 20);
    ctx->input[10] = l2c_cc20_load32_le(k + 24);
    ctx->input[11] = l2c_cc20_load32_le(k + 28);
}

/* IETF 变体：32 位计数器 + 96 位 nonce（RFC 8439 §2.3） */
static inline void l2c_cc20_ietf_ivsetup(struct l2c_cc20_ctx *ctx,
                                         const unsigned char *iv,
                                         const unsigned char *counter) {
    ctx->input[12] = counter == NULL ? 0 : l2c_cc20_load32_le(counter);
    ctx->input[13] = l2c_cc20_load32_le(iv + 0);
    ctx->input[14] = l2c_cc20_load32_le(iv + 4);
    ctx->input[15] = l2c_cc20_load32_le(iv + 8);
}

static inline void l2c_cc20_encrypt_bytes(struct l2c_cc20_ctx *ctx,
                                          const unsigned char *m,
                                          unsigned char *c,
                                          unsigned long long bytes) {
    uint32_t x0, x1, x2, x3, x4, x5, x6, x7, x8, x9, x10, x11, x12, x13, x14, x15;
    uint32_t j0, j1, j2, j3, j4, j5, j6, j7, j8, j9, j10, j11, j12, j13, j14, j15;
    unsigned char *ctarget = NULL;
    unsigned char  tmp[64];
    unsigned int   i;

    if (!bytes) {
        return;
    }
    j0  = ctx->input[0];
    j1  = ctx->input[1];
    j2  = ctx->input[2];
    j3  = ctx->input[3];
    j4  = ctx->input[4];
    j5  = ctx->input[5];
    j6  = ctx->input[6];
    j7  = ctx->input[7];
    j8  = ctx->input[8];
    j9  = ctx->input[9];
    j10 = ctx->input[10];
    j11 = ctx->input[11];
    j12 = ctx->input[12];
    j13 = ctx->input[13];
    j14 = ctx->input[14];
    j15 = ctx->input[15];

    for (;;) {
        if (bytes < 64) {
            memset(tmp, 0, 64);
            for (i = 0; i < bytes; ++i) {
                tmp[i] = m[i];
            }
            m       = tmp;
            ctarget = c;
            c       = tmp;
        }
        x0  = j0;
        x1  = j1;
        x2  = j2;
        x3  = j3;
        x4  = j4;
        x5  = j5;
        x6  = j6;
        x7  = j7;
        x8  = j8;
        x9  = j9;
        x10 = j10;
        x11 = j11;
        x12 = j12;
        x13 = j13;
        x14 = j14;
        x15 = j15;
        for (i = 20; i > 0; i -= 2) {
            L2C_CC20_QUARTERROUND(x0, x4, x8, x12)
            L2C_CC20_QUARTERROUND(x1, x5, x9, x13)
            L2C_CC20_QUARTERROUND(x2, x6, x10, x14)
            L2C_CC20_QUARTERROUND(x3, x7, x11, x15)
            L2C_CC20_QUARTERROUND(x0, x5, x10, x15)
            L2C_CC20_QUARTERROUND(x1, x6, x11, x12)
            L2C_CC20_QUARTERROUND(x2, x7, x8, x13)
            L2C_CC20_QUARTERROUND(x3, x4, x9, x14)
        }
        x0  = L2C_CC20_PLUS(x0, j0);
        x1  = L2C_CC20_PLUS(x1, j1);
        x2  = L2C_CC20_PLUS(x2, j2);
        x3  = L2C_CC20_PLUS(x3, j3);
        x4  = L2C_CC20_PLUS(x4, j4);
        x5  = L2C_CC20_PLUS(x5, j5);
        x6  = L2C_CC20_PLUS(x6, j6);
        x7  = L2C_CC20_PLUS(x7, j7);
        x8  = L2C_CC20_PLUS(x8, j8);
        x9  = L2C_CC20_PLUS(x9, j9);
        x10 = L2C_CC20_PLUS(x10, j10);
        x11 = L2C_CC20_PLUS(x11, j11);
        x12 = L2C_CC20_PLUS(x12, j12);
        x13 = L2C_CC20_PLUS(x13, j13);
        x14 = L2C_CC20_PLUS(x14, j14);
        x15 = L2C_CC20_PLUS(x15, j15);

        x0  = L2C_CC20_XOR(x0, l2c_cc20_load32_le(m + 0));
        x1  = L2C_CC20_XOR(x1, l2c_cc20_load32_le(m + 4));
        x2  = L2C_CC20_XOR(x2, l2c_cc20_load32_le(m + 8));
        x3  = L2C_CC20_XOR(x3, l2c_cc20_load32_le(m + 12));
        x4  = L2C_CC20_XOR(x4, l2c_cc20_load32_le(m + 16));
        x5  = L2C_CC20_XOR(x5, l2c_cc20_load32_le(m + 20));
        x6  = L2C_CC20_XOR(x6, l2c_cc20_load32_le(m + 24));
        x7  = L2C_CC20_XOR(x7, l2c_cc20_load32_le(m + 28));
        x8  = L2C_CC20_XOR(x8, l2c_cc20_load32_le(m + 32));
        x9  = L2C_CC20_XOR(x9, l2c_cc20_load32_le(m + 36));
        x10 = L2C_CC20_XOR(x10, l2c_cc20_load32_le(m + 40));
        x11 = L2C_CC20_XOR(x11, l2c_cc20_load32_le(m + 44));
        x12 = L2C_CC20_XOR(x12, l2c_cc20_load32_le(m + 48));
        x13 = L2C_CC20_XOR(x13, l2c_cc20_load32_le(m + 52));
        x14 = L2C_CC20_XOR(x14, l2c_cc20_load32_le(m + 56));
        x15 = L2C_CC20_XOR(x15, l2c_cc20_load32_le(m + 60));

        j12 = L2C_CC20_PLUSONE(j12);
        if (!j12) {
            j13 = L2C_CC20_PLUSONE(j13);
        }

        l2c_cc20_store32_le(c + 0, x0);
        l2c_cc20_store32_le(c + 4, x1);
        l2c_cc20_store32_le(c + 8, x2);
        l2c_cc20_store32_le(c + 12, x3);
        l2c_cc20_store32_le(c + 16, x4);
        l2c_cc20_store32_le(c + 20, x5);
        l2c_cc20_store32_le(c + 24, x6);
        l2c_cc20_store32_le(c + 28, x7);
        l2c_cc20_store32_le(c + 32, x8);
        l2c_cc20_store32_le(c + 36, x9);
        l2c_cc20_store32_le(c + 40, x10);
        l2c_cc20_store32_le(c + 44, x11);
        l2c_cc20_store32_le(c + 48, x12);
        l2c_cc20_store32_le(c + 52, x13);
        l2c_cc20_store32_le(c + 56, x14);
        l2c_cc20_store32_le(c + 60, x15);

        if (bytes <= 64) {
            if (bytes < 64) {
                for (i = 0; i < (unsigned int) bytes; ++i) {
                    ctarget[i] = c[i];
                }
            }
            ctx->input[12] = j12;
            ctx->input[13] = j13;

            return;
        }
        bytes -= 64;
        c += 64;
        m += 64;
    }
}

/*
 * c = m XOR keystream(k, n, ic)
 *
 * 与 libsodium 的 crypto_stream_chacha20_ietf_xor_ic 等价。
 * 加密与解密是同一操作；c 与 m 可以指向同一块内存。
 */
static inline void l2c_cc20_ietf_xor_ic(unsigned char *c, const unsigned char *m,
                                        unsigned long long mlen,
                                        const unsigned char *n, uint32_t ic,
                                        const unsigned char *k) {
    struct l2c_cc20_ctx ctx;
    unsigned char        ic_bytes[4];

    if (!mlen) {
        return;
    }
    l2c_cc20_store32_le(ic_bytes, ic);
    l2c_cc20_keysetup(&ctx, k);
    l2c_cc20_ietf_ivsetup(&ctx, n, ic_bytes);
    l2c_cc20_encrypt_bytes(&ctx, m, c, mlen);
    /* 清掉栈上的密钥扩展：生成的代码里这是启动期一次性开销 */
    memset(&ctx, 0, sizeof ctx);
}

#endif /* L2C_CHACHA20_H */
