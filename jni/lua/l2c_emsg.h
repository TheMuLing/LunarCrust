/*
** l2c_emsg.h — P1-13 fork 错误消息白名单槽位（2026-12-08）
**
** 目的：Lua 官方错误串（attempt to ... / bad argument ...）是「这是 Lua
** 5.x」的免费指纹，且精确到版本。本头把**白名单子集**做成可覆盖宏：
**
**   关闭态（无 L2C_SEED_HDR / L2C_LIT_SEED）：宏 = 历史原文。
**          源的预处理 token 流不变，编译结果与改前逐字节一致。
**   开启态（种子态构建：-DL2C_SEED_HDR -I<seedemit 产物目录>）：
**          l2c_seed_gen.h 用 l2c_subseed(master,"err.msg") 派生词形覆盖，
**          **格式槽（%s/%d）的个数、类型与顺序原样保留**（printf 契约）。
**
** 保留（不换）：stack overflow / C stack overflow（MAXCCALLS 实测判据
** 依赖原文）、not enough memory、以及含复杂格式的其余串（替换风险高）。
** typeerror 的 op 串（"perform arithmetic on" 等）是格式串的 %s 实参，
** 一并派生——两者拼出的完整错误行不再含原文指纹。
*/
#ifndef LUA2C_EMSG_H
#define LUA2C_EMSG_H

#if defined(L2C_SEED_HDR) || defined(L2C_LIT_SEED)
#include "l2c_seed_gen.h"
#endif

/* ---- 主消息（白名单 10 条） ---- */
#ifndef L2C_EMSG_TYPERR
#define L2C_EMSG_TYPERR "attempt to %s a %s value%s"
#endif
#ifndef L2C_EMSG_TOINT
#define L2C_EMSG_TOINT "number%s has no integer representation"
#endif
#ifndef L2C_EMSG_CMP2
#define L2C_EMSG_CMP2 "attempt to compare two %s values"
#endif
#ifndef L2C_EMSG_CMPW
#define L2C_EMSG_CMPW "attempt to compare %s with %s"
#endif
#ifndef L2C_EMSG_DIV0
#define L2C_EMSG_DIV0 "attempt to divide by zero"
#endif
#ifndef L2C_EMSG_MOD0
#define L2C_EMSG_MOD0 "attempt to perform 'n%%0'"
#endif
#ifndef L2C_EMSG_YIELDC
#define L2C_EMSG_YIELDC "attempt to yield across a C-call boundary"
#endif
#ifndef L2C_EMSG_YIELDO
#define L2C_EMSG_YIELDO "attempt to yield from outside a coroutine"
#endif
#ifndef L2C_EMSG_LOADC
#define L2C_EMSG_LOADC "attempt to load a %s chunk (mode is '%s')"
#endif
#ifndef L2C_EMSG_BADARG
#define L2C_EMSG_BADARG "bad argument #%d (%s)"
#endif
#ifndef L2C_EMSG_ARG2
#define L2C_EMSG_ARG2 "bad %s #%d to '%s' (%s)"
#endif

/* ---- typeerror 的 op 串（%s 实参，参与同一条错误行） ---- */
#ifndef L2C_EMSG_OPARITH
#define L2C_EMSG_OPARITH "perform arithmetic on"
#endif
#ifndef L2C_EMSG_OPBITW
#define L2C_EMSG_OPBITW "perform bitwise operation on"
#endif
#ifndef L2C_EMSG_OPIDX
#define L2C_EMSG_OPIDX "index"
#endif
#ifndef L2C_EMSG_OPCALL
#define L2C_EMSG_OPCALL "call"
#endif
#ifndef L2C_EMSG_OPCAT
#define L2C_EMSG_OPCAT "concatenate"
#endif
#ifndef L2C_EMSG_OPLEN
#define L2C_EMSG_OPLEN "get length of"
#endif

/* ---- P2-B：dispatch 载入期 upvalue 数校验消息 ----
** 实测（grep 全树）：本消息**唯一抛出点**在 AOT 侧 inline_rt.h 的
** l2c_vmp_rebind（比对 dump 侧 p->sizeupvalues 与 dispatch 闭包 nupvalues，
** 不符即 lua_error）。fork 树内无此判定 —— 本槽位供 fork 侧后续补同款
** 校验时复用同一文案口径，关闭态默认 = 原文（预处理 token 流不变）。
** 开态（L2C_SEED_HDR 且生成头给出 L2C_EMSG_UPCNT）由生成端覆盖为
** 稳定前缀 + per-build 后缀：语义仍可定位「upvalue 数不匹配」。 */
#ifndef L2C_EMSG_UPCNT
#ifdef L2C_SEED_HDR
#ifdef L2C_SEED_EMSG_UPCNT
#define L2C_EMSG_UPCNT L2C_SEED_EMSG_UPCNT
#else
#define L2C_EMSG_UPCNT "vmp: upvalue count mismatch"
#endif
#else
#define L2C_EMSG_UPCNT "vmp: upvalue count mismatch"
#endif
#endif

#endif /* LUA2C_EMSG_H */
