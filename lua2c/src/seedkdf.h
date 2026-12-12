/*
 * seedkdf.h — 构建种子熵源 + 每因素独立子种子派生（LunarCrust 2026-12-06）
 *
 * 设计：
 *   master  = l2c_random_u64()            真随机 64 位（getrandom / /dev/urandom）
 *   sub[f]  = l2c_subseed(master, "f")    SHA-256(master_le64 || "f")[0..8]（小端）
 *
 * 为什么不再用 time(NULL) ^ &ctx：
 *   - 秒级时间 + 栈地址熵约 45~55 位，可离线枚举；
 *   - 且旧产物一个 master 驱动全部随机场，XOR 常量可逆 → 恢复任一因素派生值
 *     即反推 master → 离线重 derive 全部随机场（单点妥协）。
 *
 * 为什么子种子要过 SHA-256：
 *   - 攻击者拿到某因素的派生值只能反推 KDF 输出，反推 master 需破 SHA-256
 *     前像（2^256 域），单因素泄漏不再等于全因素泄漏。
 */
#ifndef LUA2C_SEEDKDF_H
#define LUA2C_SEEDKDF_H

#include <stddef.h>

/*
 * 取 64 位真随机。
 *   Linux：getrandom(2)（syscall 直连，不依赖 glibc 版本）；失败退 /dev/urandom；
 *          再失败 abort 并明示 —— 绝不退回时间/地址伪造熵。
 *   其他平台：/dev/urandom；失败同上 abort。
 */
unsigned long long l2c_random_u64(void);

/*
 * 子种子派生：SHA-256(master 的 8 字节小端 || factor 原样字节)，取前 8 字节小端。
 * 同输入必同输出；异 factor 必不同（SHA-256 抗碰撞/雪崩）；master 改 1 位
 * 全部子种子雪崩。
 */
unsigned long long l2c_subseed(unsigned long long master, const char *factor);

/*
 * 裸 SHA-256（自包含实现，无外部依赖）。生成器内部只用 l2c_subseed；
 * 该符号另供工装/自检使用（KDF 一致性检查），不影响产物。
 */
void l2c_sha256(const void *data, size_t len, unsigned char out[32]);

#endif /* LUA2C_SEEDKDF_H */
