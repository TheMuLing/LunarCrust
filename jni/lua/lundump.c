/*
** $Id: lundump.c $
** load precompiled Lua chunks
** See Copyright Notice in lua.h
*/

#define lundump_c
#define LUA_CORE

#include "lprefix.h"
#if defined(L2C_KIDX_DIAG)
#include <stdio.h>   /* kidx 诊断输出（-DL2C_KIDX_DIAG，仅验证构建） */
#endif

#include <limits.h>
#include <string.h>
#include <stdio.h>

#include "lua.h"

#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lmem.h"
#include "lobject.h"
#include "lopcodes.h"
#include "lstring.h"
#include "lundump.h"
#include "lzio.h"
#include "fork_bvmp.h"

#if !defined(luai_verifycode)
#define luai_verifycode(L, f)  /* empty */
#endif

/* bvmp_isa（LunarCrust）：私有 ISA 逆映射表（stored -> 原 opcode）。
   app 侧 bvmp dispatch 在 luaL_loadbuffer 前指向 per-build 表；
   undump 后的 Proto 经 custom_flag bit0 命中时 fetch 处查表还原。
   NULL = 本产物未启用私有 ISA（行为与标准 VM 完全一致）。 */
const unsigned char *L2C_FS_MAP = NULL;

/* P0-2：种子密钥通路（生成头经 lundump.h 带入）。关闭态无 L2C_SEED_HDR，
   下面的历史默认值原样生效 → 产物逐字节一致。 */
#if defined(L2C_SEED_HDR)
#undef LUA_PROTECT_KEY   /* CMake 传入的历史值让位给生成头 */
#define LUA_PROTECT_KEY L2C_SEED_PROTECT_KEY
#endif

/* ============ 保护配置（与ldump.c相同） ============ */
#ifndef LUA_PROTECT_KEY
#define LUA_PROTECT_KEY 0x5A5A5A5A
#endif

#ifndef LUA_PROTECT_FLAGS
#define LUA_PROTECT_FLAGS 0x01
#endif

/* 构建期自检入口：把本 TU 实际生效的 PROTECT 参数暴露给 lua2c --version，
   供构建脚本断言「dump 端 lua2c 与 load 端 libmoonlua.a 同参数」。
   两者不一致会让运行端多解/少解一次 code，字节码静默损坏。 */
void lua2c_protect_info(unsigned *flags, unsigned *key) {
    *flags = (unsigned) LUA_PROTECT_FLAGS;
    *key = (unsigned) LUA_PROTECT_KEY;
}

/* P0-2/P1-11/P1-12：种子常量自检（lua2c --version 用；不参与运行期逻辑）。 */
void lua2c_seed_info(unsigned *key, unsigned *li, double *ln,
                     unsigned *mcc, unsigned *tag) {
#if defined(L2C_SEED_HDR)
    *key = (unsigned) L2C_SEED_PROTECT_KEY;
    *li  = (unsigned) L2C_SEED_LUAC_INT;
    *ln  = (double) L2C_SEED_LUAC_NUM;
    *mcc = (unsigned) L2C_SEED_MAXCCALLS;
    *tag = (unsigned) L2C_SEED_TAG;
#else
    *key = (unsigned) LUA_PROTECT_KEY;
    *li  = (unsigned) LUAC_INT;
    *ln  = (double) LUAC_NUM;
    *mcc = (unsigned) LUAI_MAXCCALLS;
    *tag = 0u;   /* 关闭态无生成头 → 无指纹（构建脚本据此判关闭） */
#endif
}

/* 还原函数 */
static lu_byte unprotect_byte(lu_byte b, int idx) {
    lu_byte key = (LUA_PROTECT_KEY >> (8 * (idx % 4))) & 0xFF;
    b ^= (idx & 0xFF);
    b = (b >> 3) | (b << 5);  /* 循环右移3位 */
    b ^= key;
    return b;
}

typedef struct {
    lua_State *L;
    ZIO *Z;
    const char *name;
    Table *h;  /* anchor table (list for anchoring objects) */
    lu_byte fixed;  /* dump is fixed in memory */
    int pendingSizeByte;  /* 已读出的 sizeof(Instruction) 字节；-1 表示未预读 */
} LoadState;

static l_noret error(LoadState *S, const char *why) {
    luaO_pushfstring(S->L, "%s: bad binary format (%s)", S->name, why);
    luaD_throw(S->L, LUA_ERRSYNTAX);
}

#define loadVector(S, b, n)    loadBlock(S,b,(n)*sizeof((b)[0]))

static void loadBlock(LoadState *S, void *b, size_t size) {
    if (luaZ_read(S->Z, b, size) != 0)
        error(S, "truncated chunk");
}

#define loadVar(S, x)        loadVector(S,&x,1)

static lu_byte loadByte(LoadState *S) {
    int b = zgetc(S->Z);
    if (b == EOZ)
        error(S, "truncated chunk");
    return cast_byte(b);
}

static size_t loadUnsigned(LoadState *S, size_t limit) {
    size_t x = 0;
    int b;
    limit >>= 7;
    do {
        b = loadByte(S);
        if (x >= limit)
            error(S, "integer overflow");
        x = (x << 7) | (b & 0x7f);
    } while ((b & 0x80) == 0);
    return x;
}

static size_t loadSize(LoadState *S) {
    return loadUnsigned(S, MAX_SIZET);
}

static int loadInt(LoadState *S) {
    return cast_int(loadUnsigned(S, INT_MAX));
}

static lua_Number loadNumber(LoadState *S) {
    lua_Number x;
    loadVar(S, x);
    return x;
}

static lua_Integer loadInteger(LoadState *S) {
    lua_Integer x;
    loadVar(S, x);
    return x;
}

static TString *loadStringN(LoadState *S, Proto *p) {
    lua_State *L = S->L;
    TString *ts;
    size_t size = loadSize(S);
    if (size == 0)
        return NULL;
    else if (--size <= LUAI_MAXSHORTLEN) {
        char buff[LUAI_MAXSHORTLEN];
        lu_byte b;

        /* 逐字节加载并还原 */
        if (LUA_PROTECT_FLAGS & 0x01) {
            for (size_t i = 0; i < size; i++) {
                b = loadByte(S);
                buff[i] = unprotect_byte(b, i);
            }
        } else {
            loadVector(S, buff, size);
        }

        ts = luaS_newlstr(L, buff, size);
    } else {
        ts = luaS_createlngstrobj(L, size);
        setsvalue2s(L, L->top.p, ts);
        luaD_inctop(L);

        char *str = getlngstr(ts);
        lu_byte b;

        /* 逐字节加载并还原 */
        if (LUA_PROTECT_FLAGS & 0x01) {
            for (size_t i = 0; i < size; i++) {
                b = loadByte(S);
                str[i] = unprotect_byte(b, i);
            }
        } else {
            loadVector(S, str, size);
        }

        L->top.p--;
    }
    luaC_objbarrier(L, p, ts);
    return ts;
}

static TString *loadString(LoadState *S, Proto *p) {
    TString *st = loadStringN(S, p);
    if (st == NULL)
        error(S, "bad format for constant string");
    return st;
}

static void loadCode(LoadState *S, Proto *f) {
    int orig_size = loadInt(S);

    f->code = luaM_newvectorchecked(S->L, orig_size, Instruction);
    f->sizecode = orig_size;

    lu_byte *code_bytes = (lu_byte *) f->code;
    size_t total_bytes = orig_size * sizeof(Instruction);
    lu_byte b;

    /* 逐字节加载并还原 */
    if (LUA_PROTECT_FLAGS & 0x02) {
        for (size_t i = 0; i < total_bytes; i++) {
            b = loadByte(S);
            code_bytes[i] = unprotect_byte(b, i);
        }
    } else {
        loadBlock(S, f->code, total_bytes);
    }
}

static void loadFunction(LoadState *S, Proto *f, TString *psource);

static void loadConstants(LoadState *S, Proto *f) {
    int i;
    /* kconst：数值常量在 undump（首次也是唯一一次访问）时就地解密——
       一次性解密进私有副本，避免运行期懒解密的锁/屏障复杂度。
       GC 安全：数值 TValue 不含 GC 指针，无写屏障问题；字符串常量
       不走此路径（字符串层由 PROTECT_FLAGS 0x01 的逐字节置换承担）。
       解密失败（bit 位不符）由 ~IMPL 版本闸门在载入期直接拒绝。 */
    int kcst = ((f->custom_flag & 1) &&
                (f->custom_version & L2C_BVMP_V_KCONST) != 0);
    int n = loadInt(S);
    f->k = luaM_newvectorchecked(S->L, n, TValue);
    f->sizek = n;
    for (i = 0; i < n; i++)
        setnilvalue(&f->k[i]);
    for (i = 0; i < n; i++) {
        TValue *o = &f->k[i];
        int t = loadByte(S);
        switch (t) {
            case LUA_VNIL:
                setnilvalue(o);
                break;
            case LUA_VFALSE:
                setbfvalue(o);
                break;
            case LUA_VTRUE:
                setbtvalue(o);
                break;
            case LUA_VNUMFLT: {
                lua_Number x = loadNumber(S);
                if (kcst)
                    L2C_FS_KFLIPB(&x, sizeof(x),
                                  L2C_FS_KCST(f->custom_data, (unsigned) i));
                setfltvalue(o, x);
                break;
            }
            case LUA_VNUMINT: {
                lua_Integer x = loadInteger(S);
                if (kcst)
                    L2C_FS_KFLIPB(&x, sizeof(x),
                                  L2C_FS_KCST(f->custom_data, (unsigned) i));
                setivalue(o, x);
                break;
            }
            case LUA_VSHRSTR:
            case LUA_VLNGSTR:
                setsvalue2n (S->L, o, loadString(S, f));
                break;
            default:
                lua_assert(0);
        }
    }
}

static void loadProtos(LoadState *S, Proto *f) {
    int i;
    int n = loadInt(S);
    f->p = luaM_newvectorchecked(S->L, n, Proto *);
    f->sizep = n;
    for (i = 0; i < n; i++)
        f->p[i] = NULL;
    for (i = 0; i < n; i++) {
        f->p[i] = luaF_newproto(S->L);
        luaC_objbarrier(S->L, f, f->p[i]);
        loadFunction(S, f->p[i], f->source);
    }
}

static void loadUpvalues(LoadState *S, Proto *f) {
    int i, n;
    n = loadInt(S);
    f->upvalues = luaM_newvectorchecked(S->L, n, Upvaldesc);
    f->sizeupvalues = n;
    for (i = 0; i < n; i++)
        f->upvalues[i].name = NULL;
    for (i = 0; i < n; i++) {
        f->upvalues[i].instack = loadByte(S);
        f->upvalues[i].idx = loadByte(S);
        f->upvalues[i].kind = loadByte(S);
    }
}

static void loadDebug(LoadState *S, Proto *f) {
    int i, n;
    n = loadInt(S);
    f->lineinfo = luaM_newvectorchecked(S->L, n, ls_byte);
    f->sizelineinfo = n;
    loadVector(S, f->lineinfo, n);
    n = loadInt(S);
    f->abslineinfo = luaM_newvectorchecked(S->L, n, AbsLineInfo);
    f->sizeabslineinfo = n;
    for (i = 0; i < n; i++) {
        f->abslineinfo[i].pc = loadInt(S);
        f->abslineinfo[i].line = loadInt(S);
    }
    n = loadInt(S);
    f->locvars = luaM_newvectorchecked(S->L, n, LocVar);
    f->sizelocvars = n;
    for (i = 0; i < n; i++)
        f->locvars[i].varname = NULL;
    for (i = 0; i < n; i++) {
        f->locvars[i].varname = loadStringN(S, f);
        f->locvars[i].startpc = loadInt(S);
        f->locvars[i].endpc = loadInt(S);
    }
    n = loadInt(S);
    if (n != 0)
        n = f->sizeupvalues;
    for (i = 0; i < n; i++)
        f->upvalues[i].name = loadStringN(S, f);
}

static void loadFunction(LoadState *S, Proto *f, TString *psource) {
    f->source = loadStringN(S, f);
    if (f->source == NULL)
        f->source = psource;
    f->linedefined = loadInt(S);
    f->lastlinedefined = loadInt(S);
    f->numparams = loadByte(S);
    f->is_vararg = loadByte(S);
    f->maxstacksize = loadByte(S);
    f->custom_flag = loadByte(S);
    f->custom_version = loadInt(S);
    /* 载入期版本闸门：私有标记 proto 只允许本解释器已实现的特性位，否则明确拒绝。 */
    if ((f->custom_flag & 1) &&
        (((unsigned) f->custom_version & ~(unsigned) L2C_BVMP_V_IMPL) != 0)) {
        char vbuf[64];
        snprintf(vbuf, sizeof(vbuf), L2C_FS_MSG_VER, (int) f->custom_version);
        error(S, vbuf);
    }
    loadVar(S, f->custom_data);
    /* bvmp：custom_flag bit0 → 按 per-proto salt 派生逆表（方案 B）。
       base 表 L2C_FS_MAP 必须已由 app 侧 wiring；没接线却带私有标记 = 非法产物，
       在这里明确拒绝（静默按原样执行只会产出垃圾或段错误）。 */
    if (f->custom_flag & 1) {
        unsigned char pi[L2C_BVMP_NSLOT], ipi[L2C_BVMP_NSLOT];
        unsigned char *tab;
        int si;
        if (L2C_FS_MAP == NULL)
            error(S, L2C_FS_MSG_NOTAB);
        L2C_FS_PERM(f->custom_data, pi, ipi);
        tab = luaM_newvectorchecked(S->L, L2C_BVMP_NSLOT, unsigned char);
        for (si = 0; si < L2C_BVMP_NSLOT; si++)
            tab[si] = L2C_FS_MAP[ipi[si]];   /* orig = base_s2o[π⁻¹(stored')] */
        f->bvmp_inv = tab;
    }
    loadCode(S, f);
    /* kstream：预计算 per-proto 密钥流表（fetch 只做一次查表 XOR）。 */
    /* kidx（P1-9）：pc 域置换表。ks 存储序由此置乱（见下）。仅 kstream
       开启时有效；构建期已保证 kidx ⇒ kstream（lua2c 硬失败）。 */
    if ((f->custom_flag & 1) && (f->custom_version & L2C_BVMP_V_KIDX) != 0) {
        uint32_t *kp = luaM_newvectorchecked(S->L, f->sizecode, uint32_t);
        L2C_FS_KPRM(f->custom_data, f->sizecode, kp);
        f->bvmp_kperm = kp;
    }
    if ((f->custom_flag & 1) && (f->custom_version & L2C_BVMP_V_KSTREAM) != 0) {
        uint32_t *ks = luaM_newvectorchecked(S->L, f->sizecode, uint32_t);
        int ki;
        {
            uint32_t om = 0;
            if ((f->custom_version & L2C_BVMP_V_OMASK) != 0)
                om = L2C_FS_OMASK(f->custom_data);
            if (f->bvmp_kperm != NULL) {
                /* kidx：存储槽 m[ki] 持有第 ki 条指令的密钥（存储序置乱） */
                for (ki = 0; ki < f->sizecode; ki++)
                    ks[f->bvmp_kperm[ki]] = L2C_FS_AXA(f->custom_data, (unsigned) ki) ^ om;
            }
            else
                for (ki = 0; ki < f->sizecode; ki++)
                    ks[ki] = L2C_FS_AXA(f->custom_data, (unsigned) ki) ^ om;
        }
        f->bvmp_ks = ks;
#if defined(L2C_KIDX_DIAG)
        {
            int di, dmis = 0;
            uint32_t d_om = ((f->custom_version & L2C_BVMP_V_OMASK) != 0)
                             ? L2C_FS_OMASK(f->custom_data) : 0;
            unsigned dheld = 0;
            for (di = 0; di < f->sizecode; di++) {
                uint32_t draw = L2C_FS_AXA(f->custom_data, (unsigned) di) ^ d_om;
                dheld += (ks[di] == draw) ? 1u : 0u;
                dmis += (ks[di] != draw) ? 1 : 0;
            }
            fprintf(stderr, "[kidx] sc=%d salt=%016llx perm=%s linear_hold=%u/%d\n",
                    f->sizecode, (unsigned long long) f->custom_data,
                    (f->bvmp_kperm != NULL) ? "on" : "off", dheld, f->sizecode);
            for (di = 0; di < f->sizecode && di < 6; di++) {
                uint32_t draw = L2C_FS_AXA(f->custom_data, (unsigned) di) ^ d_om;
                fprintf(stderr, "[kidx] pc=%d m=%u ks[m]=%08x raw=%08x %s\n", di,
                        (f->bvmp_kperm != NULL) ? (unsigned) f->bvmp_kperm[di] : 0u,
                        ks[(f->bvmp_kperm != NULL) ? (unsigned) f->bvmp_kperm[di] : (unsigned) di],
                        draw,
                        (ks[(f->bvmp_kperm != NULL) ? (unsigned) f->bvmp_kperm[di] : (unsigned) di] == draw)
                        ? "OK" : "MISMATCH");
            }
            (void) dmis;
        }
#endif
    }
    /* omask：per-proto 操作数掩码（只掩 bit7..31，opcode 位保持可读）。 */
    if ((f->custom_flag & 1) && (f->custom_version & L2C_BVMP_V_OMASK) != 0)
        f->bvmp_omask = L2C_FS_OMASK(f->custom_data);

    /* 合并解码表：每条指令一次 8 字节访问即可拿到 (ks^omask, 逆映射后的 opcode)。
       ----------------------------------------------------------------
       代价：sizecode*8 字节/每 proto；收益：fetch 少一次 inv 表访问。 */
    if (f->custom_flag & 1) {
        uint64_t *ent = luaM_newvectorchecked(S->L, f->sizecode, uint64_t);
        int ei;
        for (ei = 0; ei < f->sizecode; ei++) {
            uint32_t k = (f->bvmp_ks != NULL)
                         ? f->bvmp_ks[(f->bvmp_kperm != NULL)
                                      ? (unsigned) f->bvmp_kperm[ei] : (unsigned) ei]
                         : f->bvmp_omask;
            Instruction dec = cast(Instruction, (Instruction) f->code[ei] ^ k);
            unsigned op = GET_OPCODE(dec);
            if (f->bvmp_inv != NULL) op = f->bvmp_inv[op];
            ent[ei] = (uint64_t) k | ((uint64_t) op << 32);
        }
        f->bvmp_ent = ent;
        /* P1-9 kidx 载入期自证（防半改，与 dtab 的「编码→重建→比对」成对）：
           用**与 ent 构建无关的闭式**（AXA(salt,pc)^omask，不经 ks 存储表）重建
           每条指令的解码视角，与 ent 表逐条比对（低 32 密钥 + 高 32 逆映射 opcode）。
           任一条不一致 = ks 存储置乱 / m 反查 / ent 构建三处口径漂移 → 载入失败，
           绝不静默产出烂字节码。 */
        if ((f->custom_version & L2C_BVMP_V_KIDX) != 0) {
            uint32_t aom = ((f->custom_version & L2C_BVMP_V_OMASK) != 0)
                           ? L2C_FS_OMASK(f->custom_data) : 0;
            int ai;
            for (ai = 0; ai < f->sizecode; ai++) {
                uint32_t ek = L2C_FS_AXA(f->custom_data, (unsigned) ai) ^ aom;
                unsigned eop = GET_OPCODE(cast(Instruction,
                                               (Instruction) f->code[ai] ^ ek));
                if (f->bvmp_inv != NULL) eop = f->bvmp_inv[eop];
                if ((uint32_t) (f->bvmp_ent[ai] & 0xFFFFFFFFu) != ek ||
                    (unsigned) (f->bvmp_ent[ai] >> 32) != eop) {
                    char kbuf[64];
                    snprintf(kbuf, sizeof(kbuf), L2C_FS_MSG_KIDX, ai);
                    error(S, kbuf);
                }
            }
        }
    }
    /* dtab：undump 时把每条跳转指令的**绝对目标**算一次存表；fetch/控制流只查表。
       统一口径（2026-12-07 dtab 一致性修复，与 lvm.c dojump/donextjump 同一套）：
       **跳转指令自身槽位存自身绝对目标**——
         OP_JMP：sJ 位改存 (绝对目标 ^ L2C_FS_JSK) 的 25 位位型（dump 侧同键加密）；
         FORLOOP/TFORLOOP/FORPREP/TFORPREP：Bx 存 (绝对目标 ^ jkey)；
         其余指令 = 诱饵槽 -1 → 执行期 trap。
       载入期断言：非诱饵槽的绝对目标必须落在 [0, sizecode) 内。与 dump 侧
       构建期断言（lua2c bvmp_subtree_apply）成对——任一侧口径漂移都在
       载入/构建期明确失败，而不是运行期挂起/段错误。 */
    if ((f->custom_flag & 1) && (f->custom_version & L2C_BVMP_V_DTAB) != 0) {
        int32_t *dt = luaM_newvectorchecked(S->L, f->sizecode, int32_t);
        int di;
        for (di = 0; di < f->sizecode; di++) {
            Instruction dec = cast(Instruction, (Instruction) f->code[di] ^
                                (Instruction)(uint32_t) f->bvmp_ent[di]);
            OpCode op = cast(OpCode, (unsigned)(f->bvmp_ent[di] >> 32));
            int32_t tgt = -1;
            switch (op) {
                case OP_JMP:
                    /* GETARG_sJ 是带符号读（getarg - OFFSET_sJ）：+OFFSET_sJ
                       回到无符号 25 位位型 P，再 ^ JSK 得绝对目标 */
                    tgt = (int32_t)((((uint32_t) GETARG_sJ(dec) + (uint32_t) OFFSET_sJ)
                                     & 0x1FFFFFFu) ^
                                    L2C_FS_JSK(f->custom_data, (unsigned) di));
                    break;
                case OP_FORLOOP:
                case OP_TFORLOOP:
                case OP_FORPREP:
                case OP_TFORPREP:
                    tgt = (int32_t)((unsigned) GETARG_Bx(dec) ^
                                    L2C_FS_JKEY(f->custom_data, (unsigned) di, 0x1FFFFu));
                    break;
                default: break;
            }
            dt[di] = tgt;
        }
        for (di = 0; di < f->sizecode; di++)
            if (dt[di] != -1 && (unsigned) dt[di] >= (unsigned) f->sizecode)
                error(S, L2C_FS_MSG_DTBAD);
        f->bvmp_dtab = dt;
    }
    loadConstants(S, f);
    loadUpvalues(S, f);
    loadProtos(S, f);
    loadDebug(S, f);
}

static void checkliteral(LoadState *S, const char *s, const char *msg) {
    char buff[sizeof(LUA_SIGNATURE) + sizeof(LUAC_DATA)];
    size_t len = strlen(s);
    loadVector(S, buff, len);
    if (memcmp(s, buff, len) != 0)
        error(S, msg);
}

static void fchecksize(LoadState *S, size_t size, const char *tname) {
    if (loadByte(S) != size)
        error(S, luaO_pushfstring(S->L, "%s size mismatch", tname));
}

#define checksize(S, t)    fchecksize(S,sizeof(t),#t)

/*
 * 兼容「双标准头」的老产物：lua2c 早期版本把 baked 分支与标准块叠加，
 * 头变成 12+12 字节（两段完全相同），checkHeader 读到第二段首字节 0x1B
 * 当成 sizeof(Instruction) → "Instruction size mismatch"，整个 chunk 报废。
 *
 * 这里在尺寸字段前先探一下：若下一个字节是签名首字节、且后续 3 字节与
 * "Lua" 相符，就再吞掉一整段 version/format/LUAC_DATA。产物侧已修（ldump.c
 * 只写一次头），此兼容仅用于让已分发的旧包能跑。
 */
static void skipDuplicateStandardHeader(LoadState *S) {
    int c = loadByte(S);
    if (c != (unsigned char)LUA_SIGNATURE[0]) {
        /* 正常产物：c 就是 sizeof(Instruction)，回填给调用方 */
        S->pendingSizeByte = c;
        return;
    }
    char tag[3];
    loadVector(S, tag, sizeof(tag));
    if (memcmp(tag, &LUA_SIGNATURE[1], sizeof(tag)) != 0)
        error(S, "not a binary chunk");
    if (loadByte(S) != LUAC_VERSION)
        error(S, "version mismatch");
    if (loadByte(S) != LUAC_FORMAT)
        error(S, "format mismatch");
    checkliteral(S, LUAC_DATA, "corrupted chunk");
    S->pendingSizeByte = loadByte(S);
}

/* 优先用探测到的字节，没有则正常读一个 */
static void checkInstructionSize(LoadState *S) {
    int c = S->pendingSizeByte;
    S->pendingSizeByte = -1;
    if (c < 0) c = loadByte(S);
    if (c != (int)sizeof(Instruction))
        error(S, luaO_pushfstring(S->L, "%s size mismatch", "Instruction"));
}

static void checkHeader(LoadState *S) {
#ifdef L2C_PRIV_DUMP
    /* LunarCrust T7：双头识别。f_parser 的 zgetc 已消费首字节（不可撤销）。
     * 这里读下一字节判向：ESC(0x1b) → 标准头（buff 存第 2 字节，比对
     * LUA_SIGNATURE[1..3] 后继续标准路径）；否则按 PMAG[1] 处理，
     * 比对 PMAG[2..11]。两条路径共用尺寸+INT/NUM 校验尾段。 */
    extern int L2C_FS_FPARS;   /* f_parser 的 zgetc 首字节（ldo.c 写入） */
    if (L2C_FS_FPARS != LUA_SIGNATURE[0]) {
        /* 私有头路径：流在 PMAG[1] 起，比 PMAG[1..11] 11 字节 */
        char buff[16];
        loadVector(S, buff, sizeof(L2C_PMAG) - 1);
        if (memcmp(&L2C_PMAG[1], buff, sizeof(L2C_PMAG) - 1) != 0)
            error(S, "invalid binary chunk");
    } else {
        checkliteral(S, &LUA_SIGNATURE[1], "not a binary chunk");
        if (loadByte(S) != LUAC_VERSION)
            error(S, "version mismatch");
        if (loadByte(S) != LUAC_FORMAT)
            error(S, "format mismatch");
        checkliteral(S, LUAC_DATA, "corrupted chunk");
    }
#else
    checkliteral(S, &LUA_SIGNATURE[1], "not a binary chunk");
    if (loadByte(S) != LUAC_VERSION)
        error(S, "version mismatch");
    if (loadByte(S) != LUAC_FORMAT)
        error(S, "format mismatch");
    checkliteral(S, LUAC_DATA, "corrupted chunk");
#endif
    /* 兼容 lua2c 早期「双标准头」产物：先探一格再校验 Instruction 尺寸 */
    S->pendingSizeByte = -1;
    skipDuplicateStandardHeader(S);
    checkInstructionSize(S);
    checksize(S, lua_Integer);
    checksize(S, lua_Number);
    if (loadInteger(S) != LUAC_INT)
        error(S, "integer format mismatch");
    if (loadNumber(S) != LUAC_NUM)
        error(S, "float format mismatch");
}

#if defined(L2C_PRIV_DUMP) && defined(L2C_DUMP_RUNTIME_MAGIC)
/* LunarCrust T7（工具形态）：符号定义在本 TU，lua2c 的 main 写入。 */
char L2C_FS_PMAG[12];
int L2C_FS_SWMM;
#endif
/* LunarCrust T7：f_parser 首字节记录（双头判向用，ldo.c 写入） */
int L2C_FS_FPARS;


LClosure *luaU_undump(lua_State *L, ZIO *Z, Table *anchor, const char *name,
                      int fixed) {
    LoadState S;
    LClosure *cl;
    if (*name == '@' || *name == '=')
        S.name = name + 1;
    else if (*name == LUA_SIGNATURE[0])
        S.name = "binary string";
    else
        S.name = name;
    S.L = L;
    S.Z = Z;
    S.h = anchor;
    S.fixed = cast_byte(fixed);
    checkHeader(&S);
    cl = luaF_newLclosure(L, loadByte(&S));
    luaD_anchorobj(L, anchor, obj2gco(cl));
    cl->p = luaF_newproto(L);
    luaC_objbarrier(L, cl, cl->p);
    loadFunction(&S, cl->p, NULL);
    lua_assert(cl->nupvalues == cl->p->sizeupvalues);
    luai_verifycode(L, cl->p);
    return cl;
}