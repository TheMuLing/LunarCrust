/*
** l2c_bvmp.h — LunarCrust 真 VMP：per-proto 私有 ISA 派生（dump/load 两侧共用）
**
** 方案 B（2026-12-06 裁决）：每个 bvmp proto 持有随机 64 位 salt（存
** Proto.custom_data，8 字节二进制，**不进任何符号/字符串表**，避免成为新检索锚）。
** 逆表不再全产物单表，而是 per-proto：stored' = π(base_o2s[orig])，
** orig = base_s2o[π⁻¹(stored')]，其中 π = π(salt) 是 0..127 的置换。
** 攻击者拿到任一 blob 解出该 proto 的表，对其它 proto 无用（跨构建亦不可比对：
** 同源码不同构建 salt 不同）。base 表仍是 per-build 全局单表（app.c 发射）。
**
** 本头文件必须被 lua2c（dump 侧）与 libmoonlua（load 侧）同一份包含，
** π 的算法两边逐位一致——改这里等于同时改两端。
*/
#ifndef l2c_bvmp_h
#define l2c_bvmp_h

#include "fork_scrub.h"

#include <stddef.h>
#include <stdint.h>

#define L2C_BVMP_NSLOT 128

/* splitmix64 终混（独立于 PROTECT 参数） */
static inline uint64_t L2C_FS_MIX(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31; return x;
}

/* 代码字密钥流：第 idx 条指令的 32 位掩码（dump/load 两侧逐位一致） */
static inline uint32_t L2C_FS_AXA(uint64_t salt, unsigned idx) {
    return (uint32_t) L2C_FS_MIX(salt ^ (0xD1B54A32D192ED03ULL * (uint64_t)(idx + 1)));
}

/* 操作数掩码：per-proto 32 位常量，只覆盖 bit7..31（opcode 位 0..6 必须保持可读）。
   A/B/C/k/Bx/sBx 等所有操作数位都在 7..31 内，故一次 XOR 即掩掉全部操作数。 */
static inline uint32_t L2C_FS_OMASK(uint64_t salt) {
    return (uint32_t)(L2C_FS_MIX(salt ^ 0x9E3779B97F4A7C15ULL) & 0xFFFFFF80u);
}

/* dtab：跳转目标键（dump/load 两侧逐位一致）。分成两个宽度：
   sJ 走 25 位（OP_JMP），Bx 走 17 位（FORLOOP/FORPREP/TFORLOOP/TFORPREP）。 */
static inline uint32_t L2C_FS_JKEY(uint64_t salt, unsigned idx, uint32_t mask) {
    return (uint32_t) L2C_FS_MIX(salt ^ (0x2545F4914F6CDD1DULL * (uint64_t)(idx + 1))) & mask;
}

/* 常量密钥流（kconst，dump/load 两侧逐位一致）：第 idx 个常量槽的 64 位掩码。
   数值常量按位型 XOR：整数 = 补码位型；浮点 = IEEE754 位型（位翻转）。
   与代码字密钥流（AXA）/跳转键（JKEY/JSK）用不同派生常数——三条流同
   idx 的掩码互不相关，破解一条不外推其余。 */
static inline uint64_t L2C_FS_KCST(uint64_t salt, unsigned idx) {
    return L2C_FS_MIX(salt ^ (0xC2B2AE3D27D4EB4FULL * (uint64_t)(idx + 1)));
}

/* OP_JMP 目标键（25 位 sJ 域，dump/load 两侧逐位一致）：dtab 开启时
   OP_JMP 的 sJ 位改存 (绝对目标 ^ 本键) 的 25 位位型，dtab 重建时同键
   解出。与循环跳转 Bx 用的 JKEY 不同常数 → 两个域的键不同源。 */
static inline uint32_t L2C_FS_JSK(uint64_t salt, unsigned idx) {
    return (uint32_t)(L2C_FS_MIX(salt ^ (0x7F4A7C159E3779B9ULL * (uint64_t)(idx + 1)))
                      & 0x1FFFFFFu);
}

/* kconst 数值位型翻转：n 字节按 key 逐字节 XOR（i%8 取 key 字节）。
   两端同一函数 → 整数/浮点逐位可逆，与端序无关（两端同构同格式）。 */
static inline void L2C_FS_KFLIPB(void *p, size_t n, uint64_t key) {
    unsigned char *b = (unsigned char *) p;
    size_t i;
    for (i = 0; i < n; i++)
        b[i] ^= (unsigned char)(key >> ((i % 8) * 8));
}

/* π(salt): 0..127 的置换及其逆。输出数组各 L2C_BVMP_NSLOT 字节。
   Fisher-Yates，key 只依赖 salt——dump/load 两侧算出同一 π。 */
static inline void L2C_FS_PERM(uint64_t salt,
                                  unsigned char *pi, unsigned char *ipi) {
    int i;
    for (i = 0; i < L2C_BVMP_NSLOT; i++) pi[i] = (unsigned char) i;
    for (i = L2C_BVMP_NSLOT - 1; i > 0; i--) {
        uint64_t r = L2C_FS_MIX(salt ^ (0x9E3779B97F4A7C15ULL * (uint64_t)(i + 1)));
        int j = (int)(r % (uint64_t)(i + 1));
        unsigned char t = pi[i]; pi[i] = pi[j]; pi[j] = t;
    }
    for (i = 0; i < L2C_BVMP_NSLOT; i++) ipi[pi[i]] = (unsigned char) i;
}

/* P1-9 kidx（kstream 索引置换，2026-12-08）：per-proto 的 pc 域置换表。
   ks 表不再按 pc 线性存放：存储槽 ks_stored[m[pc]] 持有第 pc 条指令的密钥，
   取用时反查（raw[pc] = ks_stored[m[pc]]），「表=pc 对齐」的线性指纹被切断。
   m 由 salt 派生 Fisher-Yates；**域分离常数独立于 PERM/AXA/JKEY/JSK/KCST**
   （同一 salt 也必得不同流——否则 opcode 置换与索引置换相关）。
   dump/load 两端同一函数，改这里等于同时改两端。 */
static inline void L2C_FS_KPRM(uint64_t salt, int n, uint32_t *m) {
    int i;
    for (i = 0; i < n; i++) m[i] = (uint32_t) i;
    for (i = n - 1; i > 0; i--) {
        uint64_t r = L2C_FS_MIX(salt ^ (0xB7E151628AED2A6BULL * (uint64_t)(i + 1)));
        int j = (int)(r % (uint64_t)(i + 1));
        uint32_t t = m[i]; m[i] = m[j]; m[j] = t;
    }
}

#endif
