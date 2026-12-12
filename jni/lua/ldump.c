/*
** $Id: ldump.c $
** save precompiled Lua chunks
** See Copyright Notice in lua.h
*/

#define ldump_c
#define LUA_CORE

#include "lprefix.h"

#include <limits.h>
#include <stddef.h>

#include "lua.h"

#include "lobject.h"
#include "lstate.h"
#include "lundump.h"

/* P0-2：种子密钥通路（ldump.c 也 include lundump.h，生成头经其带入）。
   关闭态无 L2C_SEED_HDR → 历史默认值生效，产物逐字节一致。 */
#if defined(L2C_SEED_HDR)
#undef LUA_PROTECT_KEY   /* CMake 传入的历史值让位给生成头 */
#define LUA_PROTECT_KEY L2C_SEED_PROTECT_KEY
#endif

/* ============ 保护配置（编译时确定） ============ */
#ifndef LUA_PROTECT_KEY
#define LUA_PROTECT_KEY 0x5A5A5A5A
#endif

#ifndef LUA_PROTECT_FLAGS
#define LUA_PROTECT_FLAGS 0x01  /* 默认启用基础保护 */
#endif

/* 简单混淆函数 - 内联实现，无性能影响 */
static lu_byte protect_byte(lu_byte b, int idx) {
    lu_byte key = (LUA_PROTECT_KEY >> (8 * (idx % 4))) & 0xFF;
    /* 简单XOR + 移位混淆 */
    b ^= key;
    b = (b << 3) | (b >> 5);  /* 循环左移3位 */
    b ^= (idx & 0xFF);
    return b;
}

typedef struct {
    lua_State *L;
    lua_Writer writer;
    void *data;
    int strip;
    int status;
} DumpState;

#define dumpVector(D, v, n)    dumpBlock(D,v,(n)*sizeof((v)[0]))
#define dumpLiteral(D, s)    dumpBlock(D,s,sizeof(s) - sizeof(char))

static void dumpBlock(DumpState *D, const void *b, size_t size) {
    if (D->status == 0 && size > 0) {
        lua_unlock(D->L);
        D->status = (*D->writer)(D->L, b, size, D->data);
        lua_lock(D->L);
    }
}

#define dumpVar(D, x)        dumpVector(D,&x,1)

static void dumpByte(DumpState *D, int y) {
    lu_byte x = (lu_byte) y;
    dumpVar(D, x);
}

#define DIBS    ((sizeof(size_t) * CHAR_BIT + 6) / 7)

static void dumpSize(DumpState *D, size_t x) {
    lu_byte buff[DIBS];
    int n = 0;
    do {
        buff[DIBS - (++n)] = x & 0x7f;
        x >>= 7;
    } while (x != 0);
    buff[DIBS - 1] |= 0x80;
    dumpVector(D, buff + DIBS - n, n);
}

static void dumpInt(DumpState *D, int x) {
    dumpSize(D, x);
}

static void dumpNumber(DumpState *D, lua_Number x) {
    dumpVar(D, x);
}

static void dumpInteger(DumpState *D, lua_Integer x) {
    dumpVar(D, x);
}

static void dumpString(DumpState *D, const TString *s) {
    if (s == NULL) {
        dumpSize(D, 0);
    } else {
        size_t size = tsslen(s);
        const char *str = getstr(s);
        char protected_char;

        dumpSize(D, size + 1);

        /* 逐字节保护并写入，避免内存分配 */
        if (LUA_PROTECT_FLAGS & 0x01) {
            for (size_t i = 0; i < size; i++) {
                protected_char = protect_byte(str[i], i);
                dumpBlock(D, &protected_char, 1);
            }
        } else {
            dumpBlock(D, str, size);
        }
    }
}

static void dumpCode(DumpState *D, const Proto *f) {
    int orig_size = f->sizecode;

    dumpInt(D, orig_size);

    if ((LUA_PROTECT_FLAGS & 0x02) && orig_size > 0) {
        /* 逐指令保护并写入 */
        lu_byte protected_byte;
        const lu_byte *code_bytes = (const lu_byte *) f->code;
        size_t total_bytes = orig_size * sizeof(Instruction);

        for (size_t i = 0; i < total_bytes; i++) {
            protected_byte = protect_byte(code_bytes[i], i);
            dumpBlock(D, &protected_byte, 1);
        }
    } else {
        dumpBlock(D, f->code, orig_size * sizeof(Instruction));
    }
}

static void dumpFunction(DumpState *D, const Proto *f, TString *psource);

static void dumpConstants(DumpState *D, const Proto *f) {
    int i;
    int n = f->sizek;
    dumpInt(D, n);
    for (i = 0; i < n; i++) {
        const TValue *o = &f->k[i];
        int tt = ttypetag(o);
        dumpByte(D, tt);
        switch (tt) {
            case LUA_VNUMFLT:
                dumpNumber(D, fltvalue(o));
                break;
            case LUA_VNUMINT:
                dumpInteger(D, ivalue(o));
                break;
            case LUA_VSHRSTR:
            case LUA_VLNGSTR:
                dumpString(D, tsvalue(o));
                break;
            default:
                lua_assert(tt == LUA_VNIL || tt == LUA_VFALSE || tt == LUA_VTRUE);
        }
    }
}

static void dumpProtos(DumpState *D, const Proto *f) {
    int i;
    int n = f->sizep;
    dumpInt(D, n);
    for (i = 0; i < n; i++)
        dumpFunction(D, f->p[i], f->source);
}

static void dumpUpvalues(DumpState *D, const Proto *f) {
    int i, n = f->sizeupvalues;
    dumpInt(D, n);
    for (i = 0; i < n; i++) {
        dumpByte(D, f->upvalues[i].instack);
        dumpByte(D, f->upvalues[i].idx);
        dumpByte(D, f->upvalues[i].kind);
    }
}

static void dumpDebug(DumpState *D, const Proto *f) {
    int i, n;
    n = (D->strip) ? 0 : f->sizelineinfo;
    dumpInt(D, n);
    dumpVector(D, f->lineinfo, n);
    n = (D->strip) ? 0 : f->sizeabslineinfo;
    dumpInt(D, n);
    for (i = 0; i < n; i++) {
        dumpInt(D, f->abslineinfo[i].pc);
        dumpInt(D, f->abslineinfo[i].line);
    }
    n = (D->strip) ? 0 : f->sizelocvars;
    dumpInt(D, n);
    for (i = 0; i < n; i++) {
        dumpString(D, f->locvars[i].varname);
        dumpInt(D, f->locvars[i].startpc);
        dumpInt(D, f->locvars[i].endpc);
    }
    n = (D->strip) ? 0 : f->sizeupvalues;
    dumpInt(D, n);
    for (i = 0; i < n; i++)
        dumpString(D, f->upvalues[i].name);
}

static void dumpFunction(DumpState *D, const Proto *f, TString *psource) {
    if (D->strip || f->source == psource)
        dumpString(D, NULL);
    else
        dumpString(D, f->source);
    dumpInt(D, f->linedefined);
    dumpInt(D, f->lastlinedefined);
    dumpByte(D, f->numparams);
    dumpByte(D, f->is_vararg);
    dumpByte(D, f->maxstacksize);
    dumpByte(D, f->custom_flag);
    dumpInt(D, f->custom_version);
    dumpVar(D, f->custom_data);
    dumpCode(D, f);
    dumpConstants(D, f);
    dumpUpvalues(D, f);
    dumpProtos(D, f);
    dumpDebug(D, f);
}

static void dumpHeader(DumpState *D) {
#ifdef L2C_PRIV_DUMP
    /* T8 修复（2026-12-06）：私有头形态必须「只写一次 12 字节头」。
     * 旧实现让 baked 分支的 dumpBlock 与下方 `#if !(PRIV && RUNTIME)` 的
     * 标准块叠加 → 产物头 24 字节（PMAG12+标准12），checkHeader 的等长
     * 比对全错（症状：私有自加载 Instruction size mismatch / B 象限
     * 失明判据失真）。整段私有路径在此独立成篇，标准态（无 L2C_PRIV_DUMP）
     * 走下方 #else 的原始代码，与关闭态逐字节一致（T8 要求 4）。 */
#if defined(L2C_DUMP_RUNTIME_MAGIC)
    /* LunarCrust T7（工具形态）：运行期开关 + 运行期魔数（--priv-dump-head
     * / --dump-magic-hex），per-build 魔数无需重编工具。 */
    if (L2C_FS_SWMM) {
        dumpBlock(D, L2C_PMAG, sizeof(L2C_PMAG));   /* 12 字节数组，等长替换标准前 12B */
    } else {
        dumpLiteral(D, LUA_SIGNATURE);
        dumpByte(D, LUAC_VERSION);
        dumpByte(D, LUAC_FORMAT);
        dumpLiteral(D, LUAC_DATA);
    }
#else
    /* LunarCrust T7（产物形态）：月壳魔数烘焙常量（-DL2C_DUMP_MAGIC_HEX
     * 种子派生）。12 字节 = 标准 signature(4)+version(1)+format(1)+
     * LUAC_DATA(6) 等长替换，头长/后续尺寸与校验字段布局不变。
     * 只影响 AOT 产物内部 dump/load 对；标准 .luac 兼容性由 undump 侧
     * 双头识别保留（见 lundump.c checkHeader）。 */
    dumpBlock(D, L2C_PMAG, sizeof(L2C_PMAG));
#endif
    dumpByte(D, sizeof(Instruction));
    dumpByte(D, sizeof(lua_Integer));
    dumpByte(D, sizeof(lua_Number));
    dumpInteger(D, LUAC_INT);
    dumpNumber(D, LUAC_NUM);
#else
#if defined(L2C_SEED_HDR)
    /* ===== P0-2/P1-11 种子态：单头写（本头唯一，异头必拒） =====
     * 关闭态（无 L2C_SEED_HDR）走下方历史双头块，生产 .so 逐字节一致。
     * （fork 遗留：标准头路径写两遍头；种子态无兼容负担，直接单写。） */
    dumpLiteral(D, LUA_SIGNATURE);
    dumpByte(D, LUAC_VERSION);
    dumpByte(D, LUAC_FORMAT);
    dumpLiteral(D, LUAC_DATA);
#else
    /* ===== 关闭态原样（勿改）：无 L2C_PRIV_DUMP 的构建必须与旧版逐字节
     * 一致（生产 .so BYTE_SAME）。注意下方两块在当前 fork 里对同一头会写
     * 两遍——这是分叉遗留，改为单写会动关闭态字节，故此处保持原样，
     * 另立条目跟踪（与本轮 dump_priv 接线无关）。 ===== */
    dumpLiteral(D, LUA_SIGNATURE);
    dumpByte(D, LUAC_VERSION);
    dumpByte(D, LUAC_FORMAT);
    dumpLiteral(D, LUAC_DATA);
    dumpLiteral(D, LUA_SIGNATURE);
    dumpByte(D, LUAC_VERSION);
    dumpByte(D, LUAC_FORMAT);
    dumpLiteral(D, LUAC_DATA);
#endif
    dumpByte(D, sizeof(Instruction));
    dumpByte(D, sizeof(lua_Integer));
    dumpByte(D, sizeof(lua_Number));
    dumpInteger(D, LUAC_INT);
    dumpNumber(D, LUAC_NUM);
#endif
}

int luaU_dump(lua_State *L, const Proto *f, lua_Writer w, void *data,
              int strip) {
    DumpState D;
    D.L = L;
    D.writer = w;
    D.data = data;
    D.strip = strip;
    D.status = 0;
    dumpHeader(&D);
    dumpByte(&D, f->sizeupvalues);
    dumpFunction(&D, f, NULL);
    return D.status;
}