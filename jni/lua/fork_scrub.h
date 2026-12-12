/*
** fork_scrub.h — LunarCrust W2-b：fork 树标识符 per-build 随机化（槽位表）
**
** 关闭态（未定义 L2C_FORK_SCRUB）：每个槽位回退为历史名，预处理 token
** 流与改前逐字节相同 —— 生产构建零影响。
**
** 开启态（-DL2C_FORK_SCRUB + -I<构建目录>）：本头整块让位（include
** guard 不落定），由构建目录里的 fork_scrub_gen.h（forkscrub_emit 产物，
** 构建种子派生 splitmix64 → 随机名）负责全部槽位。引用者目录优先命中
** 本头是 C 标准行为，故用 __has_include 反向探测生成头，不依赖 -I 顺序。
**
** 两端必须同种子：lua2c（dump 侧）与 libmoonlua（load 侧）用同一个
** 16-hex key（--scrub-fork-prefix）重新编译；异种子 = 链接期符号缺失
** （显式失败，不静默降级）。
*/
#ifndef L2C_FORK_SCRUB_H
#ifdef L2C_FORK_SCRUB
/* 开启态：让位给生成头。__has_include 沿同一条 include 路径序列探测
   （引用者目录 → -I 顺序），因此生成头无论放哪个 -I 目录都能命中。 */
#if defined(__has_include)
#  if __has_include("fork_scrub_gen.h")
#    include "fork_scrub_gen.h"
#  else
#    error "W2-b: L2C_FORK_SCRUB 开启但找不到 fork_scrub_gen.h（forkscrub_emit 未运行或 -I 缺失）"
#  endif
#else
#  error "W2-b: 编译器不支持 __has_include，无法接生成头"
#endif
#else
#define L2C_FORK_SCRUB_H
/* ---- 关闭态：历史名（勿改，生产字节依赖） ---- */
#define L2C_FS_FPARS   l2c_fparser_c
#define L2C_FS_PMAG    l2c_pmag_data
#define L2C_FS_SWMM    l2c_priv_dump_on
#define L2C_FS_MAP     l2c_bvmp_map
#define L2C_FS_DECODE  l2c_decode_instr
#define L2C_FS_MIX     l2c_bvmp_mix
#define L2C_FS_AXA     l2c_bvmp_ksw
#define L2C_FS_OMASK   l2c_bvmp_omask
#define L2C_FS_JKEY    l2c_bvmp_jkey
#define L2C_FS_PERM    l2c_bvmp_perm
#define L2C_FS_KCST    l2c_bvmp_kcst
#define L2C_FS_JSK     l2c_bvmp_jsk
#define L2C_FS_KFLIPB  l2c_bvmp_kflipb

/* ---- 错误消息槽位（关闭态 = 原文） ---- */
#define L2C_FS_MSG_VER   "unsupported bvmp version (%d)"
#define L2C_FS_MSG_NOTAB "private ISA chunk without bvmp base table"
#define L2C_FS_MSG_TRAP  "bvmp dtab trap"
#define L2C_FS_MSG_DTBAD "bvmp dtab inconsistent (%d)"
#define L2C_FS_MSG_KIDX "bvmp kidx ent self-check failed (%d)"
#endif /* L2C_FORK_SCRUB */

#endif /* L2C_FORK_SCRUB_H */
