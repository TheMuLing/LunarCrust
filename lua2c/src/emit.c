/*
 * emit.c — opcode -> C 语句展开器
 *
 * 分工：codegen.c 负责遍历、常量表与查表，本文件只做单条指令的文本生成。
 * 未实现的 opcode 在表中留 NULL，由 codegen.c 报错退出——
 * 产物里不会出现「未实现 / TODO」这类残留。
 *
 * 常量：每个 Proto 对应一个静态 TValue 数组 K_<id>[]，在 luaopen_app 里
 * 一次性初始化；RK(i) 常量分支生成 &K_<id>[INDEXK(i)]，寄存器分支生成 R(i)。
 */
#include "fork_scrub.h"
#include "emit.h"


#include <stdlib.h>
#include <string.h>

#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "lopcodes.h"
#include "lstate.h"
#include "ltable.h"
#include "ltm.h"
#include "lvm.h"
#include "seedkdf.h"

/* Proto 的常量表字段名与下面 OP_* 操作数宏 k 同名，这里提供一个不含 k 的入口 */
static const TValue *proto_k(const Proto *p, int i) { return &p->k[i]; }

/* 每次输出前补一条 #line，让每一行 C 都映射回当前 Lua 行。
   l2c_line_hint 只是运行时写一行文本，不含预处理指令，
   因此放在宏体里（包括 ARITH_EMIT 等二级宏）是合法的。 */
#define EMIT(...)       do { lua2c_line_hint(ctx); fprintf(ctx->out, __VA_ARGS__); } while (0)

#define A               GETARG_A(ins)
#define B               GETARG_B(ins)
#define C               GETARG_C(ins)
#define k               GETARG_k(ins)
#define Bx              GETARG_Bx(ins)
#define sBx             GETARG_sBx(ins)
#define sC              GETARG_sC(ins)
#define sB              GETARG_sB(ins)
#define sJ              GETARG_sJ(ins)

int lua2c_skip_mmbin(Proto *p, int pc) {
    if (pc + 1 < p->sizecode) {
        OpCode nx = GET_OPCODE(p->code[pc + 1]);
        if (nx == OP_MMBIN || nx == OP_MMBINI || nx == OP_MMBINK) {
            return pc + 2;
        }
    }
    return pc + 1;
}

void lua2c_emit_cstring(FILE *out, const char *s, size_t len) {
    fputc('"', out);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  fputs("\\\"", out); break;
        case '\\': fputs("\\\\", out); break;
        case '\n': fputs("\\n", out); break;
        case '\r': fputs("\\r", out); break;
        case '\t': fputs("\\t", out); break;
        default:
            if (c >= 32 && c < 127) {
                fputc(c, out);
            } else {
                /* 用三位八进制：\xNN 会贪婪吞掉后续 hex 字符，
                   例如 "\xb62" 被解析成越界的 \xb62 */
                fprintf(out, "\\%03o", c);
            }
        }
    }
    fputc('"', out);
}

/* 生成 C 操作数的 TValue* 表达式（RKC 语义：k 位为 1 表示常量） */
static void rk_c(CodegenCtx *ctx, Instruction ins, char *buf, size_t sz) {
    if (TESTARG_k(ins)) {
        snprintf(buf, sz, "&K_%d[%d]", ctx->current_id, GETARG_C(ins));
    } else {
        snprintf(buf, sz, "R(%d)", GETARG_C(ins));
    }
}

/* ==================== emit 多形态（--emit-multiform，E3） ====================
 * 「1 opcode == 1 固定 C 语句形状」= 工具链指纹：攻击者可写 lua2c 专用
 * 反编译器、跨构建按 L_0..L_n 对齐函数。本节给高频 opcode 各备 2~3 种
 * **语义等价**的 C 发射形态（临时变量拆分 / do-while 包裹 / 结果临时量 /
 * keyed 空操作填充），per-build/per-site 由构建种子派生选形。
 * 纪律：
 *   - emit_multiform == 0 时走原发射文本，产物逐字节一致（关闭态零影响）；
 *   - form 0 恒等于原发射（任何站点不可多形态时自动退化为原样）；
 *   - 选形种子不复用其它 factor：l2c_subseed("emit.form.<OP>") ⊕
 *     0x9E37…*(id+1) ⊕ 0x85EB…*(pc+3)，同一 opcode 在不同 proto/pc 可选不同形态；
 *   - OP_TAILCALL 豁免（sibcall tramp 快路径对发射文本敏感，见 docs §13.20）。
 */

/* per-site 形态选择：种子派生 + proto id/pc 混入（同一 Butler——与
   reg_shuffle/flat 的 subseed⊕黄金比 同款混合模式，不引入新 KDF） */
static int fm_pick(CodegenCtx *ctx, int pc, const char *factor, int nforms) {
    unsigned long long s = l2c_subseed(ctx->obf_seed, factor);
    s ^= 0x9E3779B97F4A7C15ULL * (unsigned long long)(ctx->current_id + 1);
    s ^= 0x85EBCA77D1B2A4C3ULL * (unsigned long long)(pc + 3);
    return (int)(s % (unsigned)nforms);
}

/* keyed 空操作填充：种子派生的 volatile 表达式，编译器无法折叠成常量，
 * 运行期零副作用（^0 后丢弃）。只用于增加语句形状多样性，不改变语义。 */
static void fm_noise(CodegenCtx *ctx, int pc, const char *factor) {
    unsigned long long s = l2c_subseed(ctx->obf_seed, factor);
    s ^= 0xA5B1C2D3E4F50617ULL * (unsigned long long)(ctx->current_id + 2 * pc + 7);
    EMIT("    { volatile lua_Integer l2c_nz = (lua_Integer)0x%016llxULL;\n", s);
    EMIT("      l2c_nz ^= (lua_Integer)0; (void)l2c_nz; }\n");
}

/* ---------------- 数据搬运 ---------------- */

static void e_MOVE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    L2C_WR(%d, R(%d));\n", A, B);
}

static void e_LOADI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    setivalue(R(%d), %d);\n", A, sBx);
}

static void e_LOADF(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    setfltvalue(R(%d), (lua_Number)%d);\n", A, sBx);
}

static void e_LOADK(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    (void)p;
    if (!ctx->emit_multiform) {
        EMIT("    L2C_WR(%d, &K_%d[%d]);\n", A, ctx->current_id, Bx);
        return;
    }
    /* 形态 A：单调用（原样）；B：临时量拆分（t1 经局部中转）；C：do-while 包裹 + keyed 空操作填充 */
    switch (fm_pick(ctx, pc, "emit.form.LOADK", 3)) {
    case 1:
        EMIT("    { TValue *l2c_t1 = &K_%d[%d]; L2C_WR(%d, l2c_t1); }\n",
             ctx->current_id, Bx, A);
        break;
    case 2:
        fm_noise(ctx, pc, "emit.form.LOADK");
        EMIT("    do { const TValue *l2c_k1 = &K_%d[%d]; L2C_WR(%d, l2c_k1); } while (0);\n",
             ctx->current_id, Bx, A);
        break;
    default:
        EMIT("    L2C_WR(%d, &K_%d[%d]);\n", A, ctx->current_id, Bx);
    }
}

static void e_LOADKX(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ax = GETARG_Ax(p->code[pc + 1]);
    EMIT("    L2C_WR(%d, &K_%d[%d]);\n", A, ctx->current_id, ax);
}

static void e_LOADFALSE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    setbfvalue(R(%d));\n", A);
}

static void e_LFALSESKIP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    setbfvalue(R(%d)); goto L_%d;\n", A, pc + 2);
}

static void e_LOADTRUE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    setbtvalue(R(%d));\n", A);
}

static void e_LOADNIL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    { int j; for (j = 0; j <= %d; j++) setnilvalue(R(%d + j)); }\n", B, A);
}

/* ---------------- upvalue ---------------- */

static void e_GETUPVAL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /* 所有 upvalue 都是 cell 表（含 _ENV），取值必须解箱到 cell[1] */
    EMIT("    L2C_WR(%d, &hvalue(&cl->upvalue[%d])->array[0]);\n", A, B);
}

static void e_SETUPVAL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    l2c_cell_set(L, hvalue(&cl->upvalue[%d]), R(%d));\n", B, A);
}

/* ---------------- 表访问 ---------------- */

static void e_GETTABUP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    (void)p;
    if (!ctx->emit_multiform) {
        EMIT("    l2c_gettable(L, &hvalue(&cl->upvalue[%d])->array[0], &K_%d[%d], %d, L2C_CAP); L2C_TOUCH(%d);\n",
             B, ctx->current_id, C, A, A);
        return;
    }
    /* 形态 A：原样单调用；B：_ENV cell 指针拆临时量；C：do-while 包裹 + keyed 空操作填充 */
    switch (fm_pick(ctx, pc, "emit.form.GETTABUP", 3)) {
    case 1:
        EMIT("    { TValue *l2c_env = &hvalue(&cl->upvalue[%d])->array[0];\n", B);
        EMIT("      l2c_gettable(L, l2c_env, &K_%d[%d], %d, L2C_CAP); L2C_TOUCH(%d); }\n",
             ctx->current_id, C, A, A);
        break;
    case 2:
        fm_noise(ctx, pc, "emit.form.GETTABUP");
        EMIT("    do {\n");
        EMIT("      l2c_gettable(L, &hvalue(&cl->upvalue[%d])->array[0], &K_%d[%d], %d, L2C_CAP);\n",
             B, ctx->current_id, C, A);
        EMIT("      L2C_TOUCH(%d); } while (0);\n", A);
        break;
    default:
        EMIT("    l2c_gettable(L, &hvalue(&cl->upvalue[%d])->array[0], &K_%d[%d], %d, L2C_CAP); L2C_TOUCH(%d);\n",
             B, ctx->current_id, C, A, A);
    }
}

static void e_GETTABLE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    (void)p;
    if (!ctx->emit_multiform) {
        EMIT("    l2c_gettable(L, R(%d), R(%d), %d, L2C_CAP); L2C_TOUCH(%d);\n", B, C, A, A);
        return;
    }
    /* 形态 A：原样；B：表/键双双拆临时量；C：do-while 包裹 + keyed 空操作填充 */
    switch (fm_pick(ctx, pc, "emit.form.GETTABLE", 3)) {
    case 1:
        EMIT("    { TValue *l2c_t1 = R(%d); TValue *l2c_t2 = R(%d);\n", B, C);
        EMIT("      l2c_gettable(L, l2c_t1, l2c_t2, %d, L2C_CAP); L2C_TOUCH(%d); }\n", A, A);
        break;
    case 2:
        fm_noise(ctx, pc, "emit.form.GETTABLE");
        EMIT("    do { l2c_gettable(L, R(%d), R(%d), %d, L2C_CAP); L2C_TOUCH(%d); } while (0);\n",
             B, C, A, A);
        break;
    default:
        EMIT("    l2c_gettable(L, R(%d), R(%d), %d, L2C_CAP); L2C_TOUCH(%d);\n", B, C, A, A);
    }
}

static void e_GETI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    { TValue kv; setivalue(&kv, %d); l2c_gettable(L, R(%d), &kv, %d, L2C_CAP); L2C_TOUCH(%d); }\n",
         C, B, A, A);
}

static void e_GETFIELD(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    l2c_gettable(L, R(%d), &K_%d[%d], %d, L2C_CAP); L2C_TOUCH(%d);\n",
         B, ctx->current_id, C, A, A);
}

static void e_SETTABUP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    char kc[48];
    rk_c(ctx, ins, kc, sizeof(kc));
    if (!ctx->emit_multiform) {
        EMIT("    l2c_settable(L, &hvalue(&cl->upvalue[%d])->array[0], &K_%d[%d], %s);\n",
             A, ctx->current_id, B, kc);
        return;
    }
    /* 形态 A：原样；B：_ENV cell 指针拆临时量；C：do-while 包裹 + keyed 空操作填充 */
    switch (fm_pick(ctx, pc, "emit.form.SETTABUP", 3)) {
    case 1:
        EMIT("    { TValue *l2c_env = &hvalue(&cl->upvalue[%d])->array[0];\n", A);
        EMIT("      l2c_settable(L, l2c_env, &K_%d[%d], %s); }\n", ctx->current_id, B, kc);
        break;
    case 2:
        fm_noise(ctx, pc, "emit.form.SETTABUP");
        EMIT("    do { l2c_settable(L, &hvalue(&cl->upvalue[%d])->array[0], &K_%d[%d], %s); } while (0);\n",
             A, ctx->current_id, B, kc);
        break;
    default:
        EMIT("    l2c_settable(L, &hvalue(&cl->upvalue[%d])->array[0], &K_%d[%d], %s);\n",
             A, ctx->current_id, B, kc);
    }
}

static void e_SETTABLE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    char kc[48];
    rk_c(ctx, ins, kc, sizeof(kc));
    if (!ctx->emit_multiform) {
        EMIT("    l2c_settable(L, R(%d), R(%d), %s);\n", A, B, kc);
        return;
    }
    /* 形态 A：原样；B：表/值拆临时量；C：do-while 包裹 + keyed 空操作填充 */
    switch (fm_pick(ctx, pc, "emit.form.SETTABLE", 3)) {
    case 1:
        EMIT("    { TValue *l2c_t1 = R(%d); TValue *l2c_v1 = %s;\n", A, kc);
        EMIT("      l2c_settable(L, l2c_t1, R(%d), l2c_v1); }\n", B);
        break;
    case 2:
        fm_noise(ctx, pc, "emit.form.SETTABLE");
        EMIT("    do { l2c_settable(L, R(%d), R(%d), %s); } while (0);\n", A, B, kc);
        break;
    default:
        EMIT("    l2c_settable(L, R(%d), R(%d), %s);\n", A, B, kc);
    }
}

static void e_SETI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    char kc[48];
    rk_c(ctx, ins, kc, sizeof(kc));
    EMIT("    { TValue kv; setivalue(&kv, %d); l2c_settable(L, R(%d), &kv, %s); }\n",
         B, A, kc);
}

static void e_SETFIELD(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    char kc[48];
    rk_c(ctx, ins, kc, sizeof(kc));
    EMIT("    l2c_settable(L, R(%d), &K_%d[%d], %s);\n",
         A, ctx->current_id, B, kc);
}

static void e_NEWTABLE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    unsigned hashsize = (B > 0) ? (1u << (B - 1)) : 0u;
    unsigned asize = (unsigned)C;
    if (TESTARG_k(ins)) {
        asize += (unsigned)GETARG_Ax(p->code[pc + 1]) * (MAXARG_C + 1);
    }
    /* 必须先经由 L2C_WR 写入（cell 需要 barrierback），再 resize；
       sethvalue 直接写 R(A) 会跳过写屏障，新表可能被提前回收。 */
    EMIT("    { Table *t = luaH_new(L); TValue tv; sethvalue(L, &tv, t); "
         "L2C_WR(%d, &tv); luaH_resize(L, t, %u, %u); }\n",
         A, asize, hashsize);
}

static void e_SELF(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    char kc[48];
    rk_c(ctx, ins, kc, sizeof(kc));
    EMIT("    L2C_WR(%d, R(%d)); l2c_gettable(L, R(%d), %s, %d, L2C_CAP); L2C_TOUCH(%d);\n",
         A + 1, B, B, kc, A, A);
}

static void e_SETLIST(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int extra = 0;
    if (TESTARG_k(ins)) {
        extra = GETARG_Ax(p->code[pc + 1]) * (MAXARG_C + 1);
    }
    EMIT("    { int n = %d; unsigned int last = %d + %d; Table *h = hvalue(R(%d));\n",
         B, C, extra, A);
    EMIT("      if (n == 0) n = cast_int(L->top.p - (L2C_BASE(L) + %d)) - 1;\n", A);
    EMIT("      last += n;\n");
    EMIT("      if (last > luaH_realasize(h)) luaH_resizearray(L, h, last);\n");
    /* 源槽位可能被装箱成 Cell，必须走 R() 解箱，否则会把 Cell 表
       当成值写进表数组（实测 table.concat 报 "invalid value (table)"） */
    EMIT("      for (; n > 0; n--) { TValue *val = R(%d + n); "
         "setobj2t(L, &h->array[last - 1], val); last--; "
         "luaC_barrierback(L, obj2gco(h), val); } }\n", A);
}

/* ---------------- 算术 ---------------- */

#define ARITH_EMIT(name, int_expr, flt_expr)                                    \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                     \
        if (!ctx->emit_multiform) {                                             \
            EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);             \
            EMIT("      if (ttisinteger(v1) && ttisinteger(v2)) { "             \
                 "setivalue(R(%d), " int_expr "); goto L_%d; }\n", A, next);    \
            EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "               \
                 "setfltvalue(R(%d), " flt_expr "); goto L_%d; } }\n", A, next);\
            return;                                                             \
        }                                                                       \
        /* 形态 A：原样（int/float 双分支直接内联）；B：谓词拆局部布尔 +        \
           结果拆临时量；C：do-while-break 包裹 + keyed 空操作填充。            \
           三者只差语句形状：分支次序（int 先于 float，int ⊂ number 不可换）    \
           与求值表达式逐字相同，语义等价。 */                                  \
        switch (fm_pick(ctx, pc, "emit.form." #name, 3)) {                      \
        case 1:                                                                 \
            EMIT("    { TValue *v1 = R(%d); TValue *v2 = R(%d);\n", B, C);      \
            EMIT("      int l2c_ii = ttisinteger(v1) && ttisinteger(v2);\n");   \
            EMIT("      if (l2c_ii) { lua_Integer l2c_r1 = " int_expr "; "      \
                 "setivalue(R(%d), l2c_r1); goto L_%d; }\n", A, next);          \
            EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "               \
                 "lua_Number l2c_r2 = " flt_expr "; "                           \
                 "setfltvalue(R(%d), l2c_r2); goto L_%d; } }\n", A, next);      \
            break;                                                              \
        case 2:                                                                 \
            /* 双谓词提前物化 + 单出口嵌套发射；数值路径 goto 跳过 MMBIN，       \
               非数值落到块尾（与原样同构）。谓词均无副作用，先物化等价。 */      \
            fm_noise(ctx, pc, "emit.form." #name);                              \
            EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);             \
            EMIT("      int l2c_iv = (ttisinteger(v1) && ttisinteger(v2));\n"); \
            EMIT("      int l2c_nv = (ttisnumber(v1) && ttisnumber(v2));\n");   \
            EMIT("      if (l2c_iv | l2c_nv) {\n");                             \
            EMIT("        if (l2c_iv) { setivalue(R(%d), " int_expr "); "       \
                 "goto L_%d; }\n", A, next);                                    \
            EMIT("        setfltvalue(R(%d), " flt_expr "); goto L_%d; } }\n",  \
                 A, next);                                                      \
            break;                                                              \
        default:                                                                \
            EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);             \
            EMIT("      if (ttisinteger(v1) && ttisinteger(v2)) { "             \
                 "setivalue(R(%d), " int_expr "); goto L_%d; }\n", A, next);    \
            EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "               \
                 "setfltvalue(R(%d), " flt_expr "); goto L_%d; } }\n", A, next);\
        }                                                                       \
    }

ARITH_EMIT(ADD, "ivalue(v1) + ivalue(v2)", "nvalue(v1) + nvalue(v2)")
ARITH_EMIT(SUB, "ivalue(v1) - ivalue(v2)", "nvalue(v1) - nvalue(v2)")
ARITH_EMIT(MUL, "ivalue(v1) * ivalue(v2)", "nvalue(v1) * nvalue(v2)")
static void e_DIV(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);
    EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "
         "setfltvalue(R(%d), nvalue(v1) / nvalue(v2)); goto L_%d; } }\n", A, next);
}

#define IDIV_MOD_EMIT(name, fn)                                                 \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);                \
        EMIT("      if (ttisinteger(v1) && ttisinteger(v2)) { "                 \
             "setivalue(R(%d), " fn "(L, ivalue(v1), ivalue(v2))); "           \
             "goto L_%d; }\n", A, next);                                       \
        EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "                  \
             "setfltvalue(R(%d), l_mathop(floor)(nvalue(v1) / nvalue(v2))); " \
             "goto L_%d; } }\n", A, next);                                    \
    }

IDIV_MOD_EMIT(IDIV, "luaV_idiv")

/*
 * 取模的浮点路径不能与整除共用：C 的 fmod 向零截断，Lua 的 % 向负无穷取整，
 * 异号时差一个 |n|（-7.5 % 2 应为 0.5，裸 fmod 给 -1.5，floor(a/b) 给 -4.0）。
 * 必须走 luaV_modf（内部就是 luai_nummod 的 fmod + 修正）。
 */
#define MOD_EMIT(name, int_fn)                                                  \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);                \
        EMIT("      if (ttisinteger(v1) && ttisinteger(v2)) { "                 \
             "setivalue(R(%d), " int_fn "(L, ivalue(v1), ivalue(v2))); "       \
             "goto L_%d; }\n", A, next);                                       \
        EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "                  \
             "setfltvalue(R(%d), luaV_modf(L, nvalue(v1), nvalue(v2))); "      \
             "goto L_%d; } }\n", A, next);                                    \
    }

MOD_EMIT(MOD, "luaV_mod")

/* 常量形式的取模/整除/除法/幂：整数走内部函数，浮点走数学库 */
#define ARITHK_FLOAT_EMIT(name, int_fn, flt_expr)                               \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    { TValue *v1 = R(%d), *k = &K_%d[%d];\n", B, ctx->current_id, C); \
        EMIT("      if (ttisinteger(v1) && ttisinteger(k)) { "                  \
             "setivalue(R(%d), " int_fn "(L, ivalue(v1), ivalue(k))); goto L_%d; }\n", A, next); \
        EMIT("      if (ttisnumber(v1) && ttisnumber(k)) { "                    \
             "setfltvalue(R(%d), " flt_expr "); goto L_%d; } }\n", A, next);   \
    }

ARITHK_FLOAT_EMIT(IDIVK, "luaV_idiv", "l_mathop(floor)(nvalue(v1) / nvalue(k))")

/* 同 MOD_EMIT：常量形式的浮点取模也必须走 luaV_modf */
#define MODK_EMIT(name, int_fn)                                                 \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    { TValue *v1 = R(%d), *k = &K_%d[%d];\n", B, ctx->current_id, C); \
        EMIT("      if (ttisinteger(v1) && ttisinteger(k)) { "                  \
             "setivalue(R(%d), " int_fn "(L, ivalue(v1), ivalue(k))); goto L_%d; }\n", A, next); \
        EMIT("      if (ttisnumber(v1) && ttisnumber(k)) { "                    \
             "setfltvalue(R(%d), luaV_modf(L, nvalue(v1), nvalue(k))); goto L_%d; } }\n", A, next); \
    }

MODK_EMIT(MODK, "luaV_mod")
/* 除法与幂恒为浮点，整数分支也必须 setfltvalue */
static void e_DIVK(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    EMIT("    { TValue *v1 = R(%d), *k = &K_%d[%d];\n", B, ctx->current_id, C);
    EMIT("      if (ttisinteger(v1) && ttisinteger(k)) { "
         "setfltvalue(R(%d), (lua_Number)ivalue(v1) / (lua_Number)ivalue(k)); goto L_%d; }\n", A, next);
    EMIT("      if (ttisnumber(v1) && ttisnumber(k)) { "
         "setfltvalue(R(%d), nvalue(v1) / nvalue(k)); goto L_%d; } }\n", A, next);
}

static void e_POWK(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    EMIT("    { TValue *v1 = R(%d), *k = &K_%d[%d];\n", B, ctx->current_id, C);
    EMIT("      if (ttisnumber(v1) && ttisnumber(k)) { "
         "setfltvalue(R(%d), l_mathop(pow)(nvalue(v1), nvalue(k))); goto L_%d; } }\n", A, next);
}

static void e_POW(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);
    EMIT("      if (ttisnumber(v1) && ttisnumber(v2)) { "
         "setfltvalue(R(%d), l_mathop(pow)(nvalue(v1), nvalue(v2))); goto L_%d; } }\n",
         A, next);
}

#define BITWISE_EMIT(name, expr)                                                \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    { TValue *v1 = R(%d), *v2 = R(%d);\n", B, C);                \
        EMIT("      if (ttisinteger(v1) && ttisinteger(v2)) { "                 \
             "setivalue(R(%d), " expr "); goto L_%d; } }\n", A, next);         \
    }

BITWISE_EMIT(BAND, "(lua_Integer)((lua_Unsigned)ivalue(v1) & (lua_Unsigned)ivalue(v2))")
BITWISE_EMIT(BOR, "(lua_Integer)((lua_Unsigned)ivalue(v1) | (lua_Unsigned)ivalue(v2))")
BITWISE_EMIT(BXOR, "(lua_Integer)((lua_Unsigned)ivalue(v1) ^ (lua_Unsigned)ivalue(v2))")
BITWISE_EMIT(SHL, "luaV_shiftl(ivalue(v1), ivalue(v2))")
BITWISE_EMIT(SHR, "luaV_shiftl(ivalue(v1), -ivalue(v2))")

static void e_ADDI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    EMIT("    if (ttisinteger(R(%d))) { setivalue(R(%d), L2C_INTADD(ivalue(R(%d)), %d)); goto L_%d; }\n",
         B, A, B, sC, next);
    EMIT("    else if (ttisfloat(R(%d))) { setfltvalue(R(%d), fltvalue(R(%d)) + (lua_Number)%d); goto L_%d; }\n",
         B, A, B, sC, next);
}

#define ARITHK_EMIT(name, fn, ffn)                                              \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    { TValue *v1 = R(%d), *k = &K_%d[%d];\n", B, ctx->current_id, C); \
        EMIT("      if (ttisinteger(v1) && ttisinteger(k)) { "                  \
             "setivalue(R(%d), " fn "(ivalue(v1), ivalue(k))); goto L_%d; }\n", A, next); \
        EMIT("      if (ttisnumber(v1) && ttisnumber(k)) { "                    \
             "setfltvalue(R(%d), nvalue(v1) " ffn " nvalue(k)); goto L_%d; } }\n", A, next); \
    }

ARITHK_EMIT(ADDK, "L2C_INTADD", "+")
ARITHK_EMIT(SUBK, "L2C_INTSUB", "-")
ARITHK_EMIT(MULK, "L2C_INTMUL", "*")

/* 位运算常量形式：只支持整数，浮点按 Lua 语义落到 MMBINK 报错 */
#define BITWISEK_EMIT(name, fn)                                                 \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        int next = lua2c_skip_mmbin(p, pc);                                    \
        EMIT("    if (ttisinteger(R(%d)) && ttisinteger(&K_%d[%d])) { "         \
             "setivalue(R(%d), " fn "(ivalue(R(%d)), ivalue(&K_%d[%d]))); "     \
             "goto L_%d; }\n", B, ctx->current_id, C, A, B, ctx->current_id, C, next); \
    }

BITWISEK_EMIT(BANDK, "L2C_INTAND")
BITWISEK_EMIT(BORK, "L2C_INTOR")
BITWISEK_EMIT(BXORK, "L2C_INTXOR")

static void e_SHLI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    /* lvm.c: OP_SHLI 是 luaV_shiftl(sC, R(B)) —— 立即数在左、寄存器在右 */
    EMIT("    if (ttisinteger(R(%d))) { setivalue(R(%d), luaV_shiftl((lua_Integer)(%d), ivalue(R(%d)))); goto L_%d; }\n",
         B, A, sC, B, next);
}

/* ---- 数值 for 循环（PoC 仅支持整数；浮点循环显式拒绝，不静默降级） ---- */

/* FORPREP A Bx: 把 limit 换算成剩余迭代次数存到 R(A+1)；
   若首轮即不满足条件，跳到循环之后 (pc + Bx + 1)。 */
static void e_FORPREP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ra = A;                       /* A 是宏，不能作变量名 */
    int exit_pc = pc + Bx + 2;  /* 解释器 pc 取指后已自增 */
    /* 控制槽位可能被闭包捕获（此时槽位存的是 cell 而非值），
       统一经 l2c_rd/L2C_WR 读写；本指令不触发 luaD_call，base 稳定。 */
    EMIT("    { StkId ra = L2C_BASE(L) + %d;\n", ra);
    EMIT("      const TValue *pinit = l2c_rd(L2C_BASE(L), %d, L2C_CAP);\n", ra);
    EMIT("      const TValue *plimit = l2c_rd(L2C_BASE(L), %d, L2C_CAP);\n", ra + 1);
    EMIT("      const TValue *pstep = l2c_rd(L2C_BASE(L), %d, L2C_CAP);\n", ra + 2);
    /* 判据只看 init/step（对齐 lvm.c:205 forprep）——limit 允许是浮点，
       由 forlimit 按步长方向取整。全部都是整数才走快路径。 */
    EMIT("      if (ttisinteger(pinit) && ttisinteger(pstep)) {\n");
    EMIT("        lua_Integer init = ivalue(pinit);\n");
    EMIT("        lua_Integer step = ivalue(pstep);\n");
    EMIT("        lua_Integer limit;\n");
    EMIT("        if (step == 0) { fprintf(stderr, \"lua2c: 'for' step is zero\\n\"); exit(1); }\n");
    EMIT("        { TValue tv; setivalue(&tv, init); L2C_WR(%d, &tv); }\n", ra + 3);
    /* forlimit(lvm.c:176)：limit 是浮点或数字字符串时折成整数，越界按方向钳位 */
    EMIT("        if (!luaV_tointeger(plimit, &limit, (step < 0 ? F2Iceil : F2Ifloor))) {\n");
    EMIT("          lua_Number flim;\n");
    EMIT("          if (!tonumber(plimit, &flim))\n");
    EMIT("            { fprintf(stderr, \"lua2c: 'for' limit must be a number (pc=%d)\\n\"); exit(1); }\n", pc);
    EMIT("          if (0 < flim) { if (step < 0) goto L_%d; limit = LUA_MAXINTEGER; }\n", exit_pc);
    EMIT("          else { if (step > 0) goto L_%d; limit = LUA_MININTEGER; } }\n", exit_pc);
    EMIT("        if (step > 0 ? init > limit : init < limit) goto L_%d;\n", exit_pc);
    EMIT("        { lua_Unsigned count;\n");
    EMIT("          if (step > 0) { count = l_castS2U(limit) - l_castS2U(init);\n");
    EMIT("                           if (step != 1) count /= l_castS2U(step); }\n");
    EMIT("          else { count = l_castS2U(init) - l_castS2U(limit);\n");
    EMIT("                 count /= l_castS2U(-(step + 1)) + 1u; }\n");
    EMIT("          { TValue tv; setivalue(&tv, l_castU2S(count)); L2C_WR(%d, &tv); } } }\n", ra + 1);
    /* 浮点分支：与 lvm.c:forprep else 分支同构。limit/step/init 一律经
       tonumber 转换（兼容数字字符串），全部写成 float 后回存；
       R(A+1) 保持 limit（只有整数分支才改写成剩余计数）。 */
    EMIT("      else {\n");
    EMIT("        lua_Number init, limit, step;\n");
    EMIT("        if (!tonumber(plimit, &limit))\n");
    EMIT("          { fprintf(stderr, \"lua2c: 'for' limit must be a number (pc=%d)\\n\"); exit(1); }\n", pc);
    EMIT("        if (!tonumber(pstep, &step))\n");
    EMIT("          { fprintf(stderr, \"lua2c: 'for' step must be a number (pc=%d)\\n\"); exit(1); }\n", pc);
    EMIT("        if (!tonumber(pinit, &init))\n");
    EMIT("          { fprintf(stderr, \"lua2c: 'for' initial value must be a number (pc=%d)\\n\"); exit(1); }\n", pc);
    EMIT("        if (step == 0) { fprintf(stderr, \"lua2c: 'for' step is zero\\n\"); exit(1); }\n");
    EMIT("        if (0 < step ? limit < init : init < limit) goto L_%d;\n", exit_pc);
    EMIT("        { TValue tv; setfltvalue(&tv, limit); L2C_WR(%d, &tv); }\n", ra + 1);
    EMIT("        { TValue tv; setfltvalue(&tv, step); L2C_WR(%d, &tv); }\n", ra + 2);
    EMIT("        { TValue tv; setfltvalue(&tv, init); L2C_WR(%d, &tv); }\n", ra);
    EMIT("        { TValue tv; setfltvalue(&tv, init); L2C_WR(%d, &tv); } } }\n", ra + 3);
    (void)ins;
}

/* FORLOOP A Bx: R(A+1) 是剩余迭代数；>0 则自增并跳回循环体 (pc - Bx)。 */
static void e_FORLOOP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ra = A;
    int back = pc - Bx + 1;
    EMIT("    { StkId ra = L2C_BASE(L) + %d;\n", ra);
    EMIT("      const TValue *pidx = l2c_rd(L2C_BASE(L), %d, L2C_CAP);\n", ra);
    EMIT("      const TValue *plimit = l2c_rd(L2C_BASE(L), %d, L2C_CAP);\n", ra + 1);
    EMIT("      const TValue *pstep = l2c_rd(L2C_BASE(L), %d, L2C_CAP);\n", ra + 2);
    EMIT("      if (ttisinteger(pstep)) {\n");
    EMIT("        lua_Unsigned count = l_castS2U(ivalue(plimit));\n");
    EMIT("        if (count > 0) {\n");
    EMIT("          lua_Integer step = ivalue(pstep);\n");
    EMIT("          lua_Integer idx = ivalue(pidx);\n");
    EMIT("          { TValue tv; setivalue(&tv, l_castU2S(count - 1)); L2C_WR(%d, &tv); }\n", ra + 1);
    EMIT("          idx = L2C_INTADD(idx, step);\n");
    EMIT("          { TValue tv; setivalue(&tv, idx); L2C_WR(%d, &tv); }\n", ra);
    EMIT("          { TValue tv; setivalue(&tv, idx); L2C_WR(%d, &tv); }\n", ra + 3);
    EMIT("          goto L_%d; } }\n", back);
    /* 浮点分支：lvm.c floatforloop。step 为浮点即走这条路。 */
    EMIT("      else {\n");
    EMIT("        lua_Number step = fltvalue(pstep);\n");
    EMIT("        lua_Number limit = fltvalue(plimit);\n");
    EMIT("        lua_Number idx = fltvalue(pidx);\n");
    EMIT("        idx = (lua_Number)(idx + step);\n");
    EMIT("        if (0 < step ? idx <= limit : limit <= idx) {\n");
    EMIT("          { TValue tv; setfltvalue(&tv, idx); L2C_WR(%d, &tv); }\n", ra);
    EMIT("          { TValue tv; setfltvalue(&tv, idx); L2C_WR(%d, &tv); }\n", ra + 3);
    EMIT("          goto L_%d; } } }\n", back);
    (void)ins;
}

static void e_SHRI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int next = lua2c_skip_mmbin(p, pc);
    /* sC 可能为负（`r1 << I` 被编译成 `OP_SHRI r1 -I`），必须加括号，否则 `--8` 被 C 当注释 */
    EMIT("    if (ttisinteger(R(%d))) { setivalue(R(%d), luaV_shiftl(ivalue(R(%d)), -(lua_Integer)(%d))); goto L_%d; }\n",
         B, A, B, sC, next);
}

/* ---------------- 一元 ---------------- */

static void emit_mmbin(CodegenCtx *ctx, int res, const char *p1,
                         const char *p2, int tm);

static void e_UNM(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /* setivalue/setfltvalue 是 { } 宏，分支必须自己带花括号，
       否则 "if (c) {...};" 的空语句会让后续 else 悬空 */
    EMIT("    if (ttisinteger(R(%d))) { setivalue(R(%d), L2C_INTSUB(0, ivalue(R(%d)))); }\n", B, A, B);
    EMIT("    else if (ttisnumber(R(%d))) { setfltvalue(R(%d), -fltvalue(R(%d))); }\n", B, A, B);
    EMIT("    else {\n");
    {
        char b[32];
        snprintf(b, sizeof(b), "R(%d)", B);
        emit_mmbin(ctx, A, b, b, (int)TM_UNM);
    }
    EMIT("    }\n");
}

static void e_BNOT(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    if (ttisinteger(R(%d))) { setivalue(R(%d), ~ivalue(R(%d))); }\n", B, A, B);
    EMIT("    else {\n");
    {
        char b[32];
        snprintf(b, sizeof(b), "R(%d)", B);
        emit_mmbin(ctx, A, b, b, (int)TM_BNOT);
    }
    EMIT("    }\n");
}

static void e_NOT(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /* NOT 的语义是 l_isfalse（nil/false 为假），不是 ttistrue（只认布尔 true）。
       ttistrue 会把 table/函数/字符串都当假，导致 not x 全反。 */
    EMIT("    if (l_isfalse(R(%d))) setbtvalue(R(%d)); else setbfvalue(R(%d));\n", B, A, A);
}

static void e_LEN(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    { L->top.p = L->ci->top.p;\n");
    EMIT("      luaD_checkstack(L, 2);\n");
    EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
    EMIT("      luaV_objlen(L, restorestack(L, o), R(%d));\n", B);
    EMIT("      L2C_WR(%d, s2v(restorestack(L, o))); L->top.p = L->ci->top.p; }\n", A);
}

static void e_CONCAT(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    if (l2c_any_cap(ctx, A, B)) {
        EMIT("    { StkId v = l2c_unbox(L, L2C_BASE(L), %d, %d, L2C_CAP);\n", A, B);
        EMIT("      L->top.p = v + %d; luaV_concat(L, %d);\n", B, B);
        EMIT("      L2C_WR(%d, s2v(L->top.p - 1)); L->top.p = L->ci->top.p; }\n", A);
    } else {
        EMIT("    L->top.p = RES(%d) + %d; luaV_concat(L, %d);\n", A, B, B);
        EMIT("    L2C_WR(%d, s2v(L->top.p - 1)); L->top.p = L->ci->top.p;\n", A);
    }
}

/* ---------------- 元方法 ---------------- */

/* MMBIN 系列的中转：luaT_trybinTM 内部对 res 做 savestack/restorestack，
   要求 res 是栈内地址。res 槽位被闭包捕获时 RES(res) 是 cell.array[0]
   （堆），偏移计算全废，必须改写到 ci->top 之上的临时槽再搬回。 */
static void emit_mmbin(CodegenCtx *ctx, int res, const char *p1, const char *p2, int tm) {
    if (l2c_any_cap(ctx, res, 1)) {
        EMIT("    { L->top.p = L->ci->top.p;\n");
        EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
        EMIT("      L->top.p = restorestack(L, o) + 1;\n");
        EMIT("      luaT_trybinTM(L, %s, %s, restorestack(L, o), (TMS)%d);\n", p1, p2, tm);
        EMIT("      L2C_WR(%d, s2v(restorestack(L, o)));\n", res);
        EMIT("      L->top.p = L->ci->top.p; }\n");
    } else {
        /* luaT_callTMres 从 L->top 往上推参数，必须先归位到 ci->top */
        EMIT("    { L->top.p = L->ci->top.p;\n");
        EMIT("      luaT_trybinTM(L, %s, %s, RES(%d), (TMS)%d); L2C_TOUCH(%d);\n",
             p1, p2, res, tm, res);
        EMIT("      L->top.p = L->ci->top.p; }\n");
    }
}

static void e_MMBIN(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int origA = (pc >= 1) ? GETARG_A(p->code[pc - 1]) : A;
    char b1[32], b2[32];
    snprintf(b1, sizeof(b1), "R(%d)", A);
    snprintf(b2, sizeof(b2), "R(%d)", B);
    emit_mmbin(ctx, origA, b1, b2, C);
}

static void e_MMBINI(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int origA = (pc >= 1) ? GETARG_A(p->code[pc - 1]) : A;
    /* 立即数要先落成局部 TValue，无法用 emit_mmbin 的字符串拼装 */
    EMIT("    { TValue kv; setivalue(&kv, %d);\n", sB);
    if (l2c_any_cap(ctx, origA, 1)) {
        EMIT("      L->top.p = L->ci->top.p;\n");
        EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
        EMIT("      L->top.p = restorestack(L, o) + 1;\n");
        EMIT("      luaT_trybinTM(L, R(%d), &kv, restorestack(L, o), (TMS)%d);\n", A, C);
        EMIT("      L2C_WR(%d, s2v(restorestack(L, o)));\n", origA);
        EMIT("      L->top.p = L->ci->top.p; }\n");
    } else {
        EMIT("      L->top.p = L->ci->top.p;\n");
        EMIT("      luaT_trybinTM(L, R(%d), &kv, RES(%d), (TMS)%d); L2C_TOUCH(%d);\n",
             A, origA, C, origA);
        EMIT("      L->top.p = L->ci->top.p; }\n");
    }
}

static void e_MMBINK(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int origA = (pc >= 1) ? GETARG_A(p->code[pc - 1]) : A;
    char b1[32], b2[48];
    snprintf(b1, sizeof(b1), "R(%d)", A);
    snprintf(b2, sizeof(b2), "&K_%d[%d]", ctx->current_id, B);
    emit_mmbin(ctx, origA, b1, b2, C);
}

/* ---------------- 比较与跳转 ---------------- */

/*
 * 条件指令的 k 位语义（lvm.c docondjump）：
 *   cond != k  -> pc++（跳过紧随其后的 OP_JMP，落到 pc+2）
 *   cond == k  -> donextjump（执行 OP_JMP，跳到它的目标）
 * 因此只能生成「!= k 时 goto L_(pc+2)」，另一支靠 fallthrough 走进 JMP。
 */
static void emit_cond_jump(CodegenCtx *ctx, Proto *p, int pc, const char *cond) {
    /*
     * 比较可能落到 __eq / __lt / __le 元方法（luaT_callTMres 会在 L->top
     * 之上推 func + 2 个参数）。上一条 OP_CALL 把 top 留在了寄存器区内
     * （RES(A) + nres），不归位就会覆盖仍存活的槽位 / Cell 引用。
     */
    EMIT("    { L->top.p = L->ci->top.p;\n");
    EMIT("      if ((%s) != %d) goto L_%d; }\n", cond, GETARG_k(p->code[pc]), pc + 2);
}

#define CMP_EMIT(name, fn)                                                      \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        char buf[128];                                                          \
        snprintf(buf, sizeof(buf), fn "(L, R(%d), R(%d))", A, B);               \
        if (!ctx->emit_multiform) {                                             \
            emit_cond_jump(ctx, p, pc, buf);                                    \
            return;                                                             \
        }                                                                       \
        {                                                                       \
            int kk = GETARG_k(p->code[pc]);                                     \
            /* 形态 A：原样（谓词内联进 if）；B：谓词先落局部量再比较；          \
               C：do-while-break 包裹（==k 时 break 落入后随 JMP，等价            \
               !=k 时 goto 跳过 JMP 的 docondjump 语义）+ keyed 空操作填充。 */   \
            switch (fm_pick(ctx, pc, "emit.form." #name, 3)) {                  \
            case 1:                                                             \
                EMIT("    { L->top.p = L->ci->top.p;\n");                       \
                EMIT("      int l2c_c1 = (%s);\n", buf);                        \
                EMIT("      if (l2c_c1 != %d) goto L_%d; }\n", kk, pc + 2);     \
                break;                                                          \
            case 2:                                                             \
                /* 形态 C：keyed 空操作填充 + 声明/求值分离的反形。变体内含 goto  \
                   时禁用 do-while 包裹：emit_flat 对块内 goto L_n; 文本替换为    \
                   { st=T; continue; }，continue 落在 do-while 内会把转移误绑到   \
                   该循环（实测破坏状态机语义）→ 含 goto 变体一律纯复合语句。 */   \
                fm_noise(ctx, pc, "emit.form." #name);                          \
                EMIT("    { int l2c_c1;\n");                                    \
                EMIT("      L->top.p = L->ci->top.p;\n");                       \
                EMIT("      l2c_c1 = (%s);\n", buf);                            \
                EMIT("      if (l2c_c1 != %d) goto L_%d; }\n", kk, pc + 2);     \
                break;                                                          \
            default:                                                            \
                emit_cond_jump(ctx, p, pc, buf);                                \
            }                                                                   \
        }                                                                       \
    }

CMP_EMIT(EQ, "luaV_equalobj")
CMP_EMIT(LT, "luaV_lessthan")
CMP_EMIT(LE, "luaV_lessequal")

static void e_EQK(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    char buf[128];
    snprintf(buf, sizeof(buf), "luaV_equalobj(L, R(%d), &K_%d[%d])",
             A, ctx->current_id, B);
    emit_cond_jump(ctx, p, pc, buf);
}

#define CMPI_EMIT(name, fn)                                                     \
    static void e_##name(CodegenCtx *ctx, Proto *p, int pc) {                   \
        Instruction ins = p->code[pc];                                          \
        char buf[128];                                                          \
        snprintf(buf, sizeof(buf), fn "(L, R(%d), (lua_Integer)%d)", A, sB);    \
        emit_cond_jump(ctx, p, pc, buf);                                        \
    }

CMPI_EMIT(EQI, "l2c_eqi")
CMPI_EMIT(LTI, "l2c_lti")
CMPI_EMIT(LEI, "l2c_lei")
CMPI_EMIT(GTI, "l2c_gti")
CMPI_EMIT(GEI, "l2c_gei")

static void e_TEST(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /* cond = !l_isfalse(R(A))；cond != k 时执行 pc+2（跳过 JMP）。
       不能用 ttistrue：它只对布尔 true 成立，table/函数/字符串都会被当成假。 */
    EMIT("    if ((!l_isfalse(R(%d))) != %d) goto L_%d;\n", A, k, pc + 2);
}

static void e_TESTSET(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /* lvm.c: if (l_isfalse(rb) == k) pc++; else { setobj2s(ra, rb); donextjump; }
       即 cond(!l_isfalse) != k 时直接落到 pc+2（不赋值）；
       否则先赋值，再执行 pc+1 的 JMP。 */
    EMIT("    if ((!l_isfalse(R(%d))) != %d) goto L_%d;\n", B, k, pc + 2);
    EMIT("    L2C_WR(%d, R(%d));\n", A, B);
}

static void e_JMP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    (void)p;
    if (!ctx->emit_multiform) {
        EMIT("    goto L_%d;\n", pc + sJ + 1);
        return;
    }
    /* 形态 A：裸 goto；B：恒真 if 包裹；C：do-while 包裹 + keyed 空操作填充。
       目标计算（pc+sJ+1）三形态逐字相同，纯文本形状差异。 */
    switch (fm_pick(ctx, pc, "emit.form.JMP", 3)) {
    case 1:
        EMIT("    { if (1) goto L_%d; }\n", pc + sJ + 1);
        break;
    case 2:
        /* keyed 空操作填充 + 显式空块包裹（goto 不得落进 do-while/循环体：
           emit_flat 的 `{ st=T; continue; }` 文本替换会误绑 continue，见上方） */
        fm_noise(ctx, pc, "emit.form.JMP");
        EMIT("    { (void)0; goto L_%d; }\n", pc + sJ + 1);
        break;
    default:
        EMIT("    goto L_%d;\n", pc + sJ + 1);
    }
}

/* ---------------- 调用与返回 ---------------- */

static void e_CALL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int nres = C - 1;
    /* B != 0：栈顶 = 函数 + 参数 = R(A) + B；
       B == 0：参数延伸到当前栈顶（多返回值调用）。
       函数槽 A 若是 cell，luaD_call 会从 cell.array[1] 读参数（越界），
       因此只要 A 被捕获就必须解箱；B == 0 时个数运行期才知道。
       此外 luaD_call 内部把 ci->top 设为 func + 1 + fsize，被调用函数的
       寄存器区 R(A+1)..R(A+fsize) 会覆盖 proto 的槽位，而 fsize 静态未知，
       所以只要 A 之后 LUA2C_MAX_STACK 范围内存在 captured 槽位也必须解箱。 */
    /* 检查范围必须覆盖 A 之后整个寄存器区：luaD_call 内部把 ci->top 设为
       func + 1 + fsize，被调用函数的 frame 直接复用 R(A+1)..R(A+fsize)，
       会冲掉这些槽位里存放的 cell 引用。fsize 静态未知，用 MAX_STACK 兜底。 */
    if (l2c_any_cap(ctx, A, LUA2C_MAX_STACK - A)) {
        /* 临时区必须先归位到 ci->top：若沿用上一条指令留下的 L->top，
           它可能落在寄存器区内，unbox 的拷贝和随后的子函数帧就会覆盖
           R(A) 之后的 captured 槽位（cell 引用被冲掉）。B == 0 时参数
           个数依赖旧 top，因此先算 n 再归位。 */
        if (B != 0) {
            EMIT("    { L->top.p = L->ci->top.p;\n");
            EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
            EMIT("      StkId f = l2c_unbox(L, L2C_BASE(L), %d, %d, L2C_CAP);\n", A, B);
            EMIT("      int nr;\n");
            EMIT("      lua_callk(L, %d, %d, o, proto%d_sc%d);\n",
                 B - 1, nres, ctx->current_id, pc);
        } else {
            EMIT("    { int n = cast_int(L->top.p - (L2C_BASE(L) + %d));\n", A);
            EMIT("      L->top.p = L->ci->top.p;\n");
            EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
            EMIT("      StkId f = l2c_unbox(L, L2C_BASE(L), %d, n, L2C_CAP);\n", A);
            EMIT("      int nr;\n");
            EMIT("      lua_callk(L, cast_int(L->top.p - (f + 1)), %d, o, proto%d_sc%d);\n",
                 nres, ctx->current_id, pc);
        }
        EMIT("      f = restorestack(L, o);\n");
        EMIT("      nr = (%d == LUA_MULTRET) ? cast_int(L->top.p - f) : %d;\n", nres, nres);
        EMIT("      { int k; for (k = 0; k < nr; k++) L2C_WR(%d + k, s2v(f + k)); }\n", A);
        /* 结果已搬回 R(A)..R(A+nr-1)，top 必须停在 R(A)+nr：
           B==0 的下一条 OP_CALL 靠 top 算参数个数，若重置成 ci->top 会读越界。 */
        EMIT("      L->top.p = L2C_BASE(L) + %d + nr;\n", A);
        EMIT("      L->ci->top.p = L2C_BASE(L) + %d; }\n", (int)p->maxstacksize);
    } else {
        /* 形态派生只对无 cap 的静态参数路径（B != 0）生效；
           B == 0 / cap 慢路径保留原发射（top 依赖协议，多形态收益低、风险高）。 */
        int call_fm = (ctx->emit_multiform && B != 0)
                          ? fm_pick(ctx, pc, "emit.form.CALL", 3)
                          : 0;
        if (B != 0 && call_fm == 1) {
            /* 形态 B：顶层 RES(A) 拆 StkId 局部量，callk 参数与结果归位逐字同原样 */
            EMIT("    { StkId l2c_f1 = RES(%d); L->top.p = l2c_f1 + %d;\n", A, B);
            EMIT("      lua_callk(L, %d, %d, %d, proto%d_k);\n",
                 B - 1, nres, pc + 1, ctx->current_id);
            if (nres == LUA_MULTRET) {
                /* lua_callk 末尾的 adjustresults 会把 ci->top 抬到结果末尾。
                   循环里每次都会再抬，必须复位，否则单调增长直至栈溢出。 */
                EMIT("      L->ci->top.p = L2C_BASE(L) + %d;\n", (int)p->maxstacksize);
            }
            EMIT("    }\n");
        } else if (B != 0 && call_fm == 2) {
            /* 形态 C：do-while 包裹 + keyed 空操作填充 */
            fm_noise(ctx, pc, "emit.form.CALL");
            EMIT("    do {\n");
            EMIT("      L->top.p = RES(%d) + %d;\n", A, B);
            EMIT("      lua_callk(L, %d, %d, %d, proto%d_k);\n",
                 B - 1, nres, pc + 1, ctx->current_id);
            if (nres == LUA_MULTRET) {
                EMIT("      L->ci->top.p = L2C_BASE(L) + %d;\n", (int)p->maxstacksize);
            }
            EMIT("    } while (0);\n");
        } else if (B != 0) {
            /* 形态 A：原样发射 */
            EMIT("    L->top.p = RES(%d) + %d;\n", A, B);
            EMIT("    lua_callk(L, %d, %d, %d, proto%d_k);\n",
                 B - 1, nres, pc + 1, ctx->current_id);
            if (nres == LUA_MULTRET) {
                /* lua_callk 末尾的 adjustresults 会把 ci->top 抬到结果末尾。
                   循环里每次都会再抬，必须复位，否则单调增长直至栈溢出。 */
                EMIT("    L->ci->top.p = L2C_BASE(L) + %d;\n", (int)p->maxstacksize);
            }
        } else {
            EMIT("    lua_callk(L, cast_int(L->top.p - (RES(%d) + 1)), %d, %d, proto%d_k);\n",
                 A, nres, pc + 1, ctx->current_id);
        }
        if (C != 0) {
            EMIT("    L->top.p = RES(%d) + %d;\n", A, nres);
        } else {
            /* B == 0 且 C == 0（`f(g())`）：adjustresults 同样会让 ci->top 单调增长 */
            EMIT("    L->ci->top.p = L2C_BASE(L) + %d;\n", (int)p->maxstacksize);
        }
    }
}

/* 帧内是否挂有 to-be-closed 变量（OP_TBC 静态可判） */
static int proto_has_tbc(const Proto *p) {
    for (int i = 0; i < p->sizecode; i++) {
        if (GET_OPCODE(p->code[i]) == OP_TBC) return 1;
    }
    return 0;
}

/*
 * 注册 to-be-closed 变量。
 *
 * luaF_newtbcupval 要求 s2v(level) 就是 closable 对象本身，不能是 Cell 表：
 * 否则 checkclosemth 报 "non-closable value"，且 Table* 会被写进 tbclist
 * 破坏 GC 链表。
 *
 * 不能靠「把值物化进槽位」绕过——cap 位图对 l2c_rd/l2c_wr 是静态不变量，
 * 槽位一旦被标记为 Cell 就永远是「存表」，物化后后续任何赋值都会走
 * l2c_cell_set 把值当表解引用（实测 SEGV，ASan 打在 inline_rt.h:140）。
 *
 * 槽位被装箱时退化为运行时判值：nil/false 无需注册（泛型 for 的第 4 个
 * 返回值绝大多数属于此类），只有真值才硬失败。
 */
static void emit_tbc_register(CodegenCtx *ctx, int slot, int pc) {
    if (ctx->caps[ctx->current_id][slot]) {
        EMIT("    { const TValue *tbc = R(%d);\n", slot);
        EMIT("      if (!l_isfalse(tbc)) { fprintf(stderr, "
             "\"lua2c: <close> 变量同时被闭包捕获，暂不支持 (pc=%d)\\n\"); "
             "exit(1); } }\n", pc);
        return;
    }
    EMIT("    L->top.p = L->ci->top.p;\n");
    EMIT("    luaF_newtbcupval(L, L2C_BASE(L) + %d);\n", slot);
}

static void e_RETURN(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int nret = B - 1;
    /* 帧内挂有 TBC 时必须先跑 __close（lvm.c OP_RETURN 的 k 位语义）。
       先把 top 抬到 ci->top，避免关闭方法覆盖待返回的 R(A)..R(A+n-1)。 */
    if (proto_has_tbc(p)) {
        EMIT("    if (L->top.p < L->ci->top.p) L->top.p = L->ci->top.p;\n");
        EMIT("    luaF_close(L, L2C_BASE(L), CLOSEKTOP, 0);\n");
    }
    /*
     * C != 0 表示变参函数（luaK_finish 把 C 设为 numparams + 1）。
     * l2c_adjustvarargs 把 ci->func.p 上移了 nextraargs + numparams + 1，
     * 而 luaD_poscall 用 ci->func.p 作为结果落点，因此返回前必须还原，
     * 否则结果落到「调整后」的位置，调用方在 R(A) 读到的是旧值
     * （真实 lvm.c 的 OP_RETURN 末尾同款 ci->func.p -= delta）。
     */
    if (B == 0) {
        /* 返回值延伸到栈顶（多返回值），个数由前一条 CALL 决定 */
        EMIT("    { int n = cast_int(L->top.p - (L2C_BASE(L) + %d));\n", A);
        EMIT("      L->top.p = L2C_BASE(L) + %d + n;\n", A);
        if (C != 0) {
            EMIT("      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
        }
        EMIT("      return n; }\n");
    } else if (l2c_any_cap(ctx, A, nret)) {
        EMIT("    { l2c_unbox(L, L2C_BASE(L), %d, %d, L2C_CAP);\n", A, nret);
        if (C != 0) {
            EMIT("      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
        }
        EMIT("      return %d; }\n", nret);
    } else {
        int ret_fm = ctx->emit_multiform
                         ? fm_pick(ctx, pc, "emit.form.RETURN", 3)
                         : 0;
        /* 形态 A：原样；B：结果顶拆 StkId 局部量；C：do-while 包裹 + keyed 空操作填充。
           变参归位（C != 0 的 func.p 回退）三形态逐字相同、位置不变。 */
        if (ret_fm == 1) {
            EMIT("    { StkId l2c_r1 = RES(%d); L->top.p = l2c_r1 + %d;\n", A, nret);
            if (C != 0) {
                EMIT("      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
            }
            EMIT("      return %d; }\n", nret);
        } else if (ret_fm == 2) {
            fm_noise(ctx, pc, "emit.form.RETURN");
            EMIT("    do {\n");
            EMIT("      L->top.p = RES(%d) + %d;\n", A, nret);
            if (C != 0) {
                EMIT("      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
            }
            EMIT("      return %d;\n", nret);
            EMIT("    } while (0);\n");
        } else {
            EMIT("    L->top.p = RES(%d) + %d;\n", A, nret);
            if (C != 0) {
                EMIT("    L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
            }
            EMIT("    return %d;\n", nret);
        }
    }
}

static void e_RETURN0(CodegenCtx *ctx, Proto *p, int pc) {
    (void)ctx;
    (void)pc;
    if (proto_has_tbc(p)) {
        EMIT("    if (L->top.p < L->ci->top.p) L->top.p = L->ci->top.p;\n");
        EMIT("    luaF_close(L, L2C_BASE(L), CLOSEKTOP, 0);\n");
    }
    EMIT("    return 0;\n");
}

static void e_RETURN1(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    if (proto_has_tbc(p)) {
        EMIT("    if (L->top.p < L->ci->top.p) L->top.p = L->ci->top.p;\n");
        EMIT("    luaF_close(L, L2C_BASE(L), CLOSEKTOP, 0);\n");
    }
    if (l2c_any_cap(ctx, A, 1)) {
        EMIT("    { l2c_unbox(L, L2C_BASE(L), %d, 1, L2C_CAP); return 1; }\n", A);
    } else {
        EMIT("    L->top.p = RES(%d) + 1; return 1;\n", A);
    }
}

/* ---------------- 尾调用与泛型 for ---------------- */

/*
 * TAILCALL A B C
 *
 * 解释器用 luaD_pretailcall 复用当前帧；AOT 生成的是普通 C 函数，
 * 无法跳回解释器主循环，因此退化为「调用 + 返回结果数」。
 * 语义等价，代价是多一层 C 栈帧（尾递归不再省栈）——2000 层尾调用
 * 即 C stack overflow（解释器真机 1000 万层都稳），记为已知限制。
 *
 * --tail-tramp（尾调用 trampoline，快路径 = 无 cap 槽位）修复：
 * 把被调函数搬进当前帧槽 0（ci->func.p 移到被调 func —— 等价
 * luaD_pretailcall 的「move down function and arguments」，CallInfo
 * 由此复用），然后 `return tf(L);` 直调被调 AOT proto 的 C 函数 ——
 * proper tail call（gcc -O2 sibcall → jmp），C 栈深与尾调用层数无关。
 * 分派：LUA_VCCL 且 f 在 l2c_aot_fns 登记表（本产物 protoN；VMP proto
 * 不入表）→ 直调；其余（LUA_VLCL / LUA_VLCF / __call / 跨产物）→
 * 原嵌套 lua_callk 回退，语义与旧版一致。
 * Yield 安全：直调前按 lua_callk 同款机制注册 protoN_tk{pc} 续体 ——
 * thread 挂起时 luaD_callnoyield 落下的 ci->u.c.k 由 finishCcall 在
 * resume 链里调用，续体按恢复后的 CallInfo 重算结果个数交回 poscall。
 * C ≠ 0（尾调用目标带 to-be-closed 变量）走旧嵌套路径；cap 慢路径
 * 同样保留旧发射（帧复用与装箱槽位协议冲突）。
 */
static void e_TAILCALL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ra = A;
    int b = B;
    if (ctx->tail_tramp && C == 0 && !ctx->reg_shuffle &&
        !l2c_any_cap(ctx, ra, LUA2C_MAX_STACK - ra)) {
        /* 尾调用 trampoline：帧复用直调（无 cap 槽位快路径）。
           func.p 移交后 L2C_BASE 失效 —— 恢复段用 ci->func.p + 1 + ra
           重算（reg_shuffle 平移布局未支持，命中即回退）。
           仅 LUA_VCCL（本产物 CClosure 包装的 protoN）走直调：AOT proto
           函数只以 CClosure 形态存在；LUA_VLCL（load/VMP/解释器闭包）与
           LUA_VLCF 目标必然回退嵌套路径。
           直调必须是 proper tail call（`return tf(L);`）：-O2 下 gcc
           做 sibling-call 优化（jmp），C 栈深与尾调用层数无关；
           写成 tf(L)+return 的普通调用仍是 C 递归（实测 2000 层爆栈）。
           返回协议：被调 proto 执行完后把结果留在移入帧槽（func.p+1 起），
           个数 = 其返回值 —— 与 precallC 后 poscall 前的栈状态一致，
           恰好是本帧应上报的 n（逐层 proper-tail-call 传递到真正调用方）。 */
        EMIT("    { StkId ra = L2C_BASE(L) + %d;\n", ra);
        if (b != 0) {
            EMIT("      L->top.p = ra + %d;\n", b);
        }
        EMIT("#ifdef L2C_TAIL_TRAMP\n");
        EMIT("    { StkId nf = ra;\n");
        EMIT("      lua_CFunction tf = NULL;\n");
        EMIT("      if (ttisCclosure(s2v(nf))) { lua_CFunction cf = clCvalue(s2v(nf))->f;\n");
        EMIT("        if (l2c_is_aot_fn(cf)) { tf = cf; } }\n");
        EMIT("      if (tf != NULL) {\n");
        EMIT("        int nmove = cast_int(L->top.p - nf);\n");
        EMIT("        int i2;\n");
        EMIT("        L->ci->u.c.k = proto%d_tk%d;\n", ctx->current_id, pc);
        EMIT("        L->ci->u.c.ctx = savestack(L, nf);\n");
        EMIT("        for (i2 = 0; i2 < nmove; i2++)\n");
        EMIT("          setobjs2s(L, L->ci->func.p + i2, nf + i2);\n");
        EMIT("        L->top.p = L->ci->func.p + nmove;\n");
        EMIT("        if (L->ci->top.p < L->top.p + 20) L->ci->top.p = L->top.p + 20;\n");
        EMIT("        lua_unlock(L);\n");
        EMIT("        return tf(L);\n");
        EMIT("      }\n");
        EMIT("    }\n");
        EMIT("#endif\n");
        /* 嵌套回退（非 AOT 目标 / L2C_TAIL_TRAMP 关闭）：与旧发射同构。
           本层同时闭合外层 ra 块。 */
        EMIT("    { L->top.p = ra;\n");
        if (b != 0) {
            EMIT("      L->top.p += %d;\n", b);
        }
        EMIT("      lua_callk(L, cast_int(L->top.p - (ra + 1)), LUA_MULTRET, %d, proto%d_k); } }\n",
             -(pc + 1), ctx->current_id);
        EMIT("L_%d_cf:\n", pc);
        /* 挂起恢复后 ra 已失效：按当前帧基址偏移重算（F1 平移时经 L2C_BASE） */
        EMIT("    { int n = cast_int(L->top.p - (L->ci->func.p + 1 + %d));\n", ra);
        EMIT("      return n; }\n");
        return;
    }
    if (l2c_any_cap(ctx, ra, LUA2C_MAX_STACK - ra)) {
        if (b != 0) {
            EMIT("    { L->top.p = L->ci->top.p;\n");
            EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
            EMIT("      StkId f = l2c_unbox(L, L2C_BASE(L), %d, %d, L2C_CAP);\n", ra, b);
        } else {
            EMIT("    { int n = cast_int(L->top.p - (L2C_BASE(L) + %d));\n", ra);
            EMIT("      L->top.p = L->ci->top.p;\n");
            EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
            EMIT("      StkId f = l2c_unbox(L, L2C_BASE(L), %d, n, L2C_CAP);\n", ra);
        }
        EMIT("      lua_callk(L, cast_int(L->top.p - (f + 1)), LUA_MULTRET, o, proto%d_sc%d);\n",
             ctx->current_id, pc);
        EMIT("      f = restorestack(L, o);\n");
        EMIT("      { int n = cast_int(L->top.p - f);\n");
        if (C != 0) {
            EMIT("        L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
        }
        EMIT("        return n; } }\n");
    } else {
        EMIT("    { StkId ra = RES(%d);\n", ra);
        if (b != 0) {
            EMIT("      L->top.p = ra + %d;\n", b);
            EMIT("      lua_callk(L, %d, LUA_MULTRET, %d, proto%d_k); }\n",
                 b - 1, -(pc + 1), ctx->current_id);
        } else {
            EMIT("      lua_callk(L, cast_int(L->top.p - (ra + 1)), LUA_MULTRET, %d, proto%d_k); }\n",
                 -(pc + 1), ctx->current_id);
        }
        EMIT("L_%d_cf:\n", pc);
        /* 挂起恢复后 ra 已失效：按当前帧基址偏移重算（F1 平移时经 L2C_BASE） */
        if (ctx->reg_shuffle) {
            EMIT("    { int n = cast_int(L->top.p - (L2C_BASE(L) + %d));\n", ra);
        } else {
            EMIT("    { int n = cast_int(L->top.p - (L->ci->func.p + 1 + %d));\n", ra);
        }
        if (C != 0) {
            EMIT("      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
        }
        EMIT("      return n; }\n");
    }
}

/*
 * TFORPREP A Bx
 *
 * 建立 to-be-closed 变量（ra + 3），随后跳到 TFORCALL。
 * 解释器里 pc 取指后已自增，故目标为 pc + 1 + Bx。
 */
static void e_TFORPREP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ra = A;
    int target = pc + 1 + Bx;
    /*
     * ra + 3 是 to-be-closed 变量。AOT 不实现 __close，也不维护 L->tbclist：
     *   - 值 为 false/nil（泛型 for 的正常情况）→ 什么都不做，与解释器一致
     *   - 其它值 → 必须硬失败。曾直接调 luaF_newtbcupval(pass RES(ra)+3)，
     *     但该槽位在部分 proto 里是被捕获的 Cell 表，会把 Table* 写进
     *     tbclist 破坏 GC 链表（实测报 "non-closable value"）。
     */
    emit_tbc_register(ctx, ra + 3, pc);
    EMIT("    goto L_%d;\n", target);
}

/*
 * TFORCALL A C
 *
 * ra        : 迭代器函数
 * ra + 1    : 状态
 * ra + 2    : 控制变量
 * ra + 3    : to-be-closed 变量
 * 调用结果写入 ra + 4 起（复用 TFORLOOP 的读槽）。
 */
static void e_TFORCALL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ra = A;
    int nres = C;
    /*
     * 解释器里是 memcpy(ra + 4, ra, 3) —— 直接把函数/状态/控制变量抄到
     * ra + 4..6，调完再用 ra + 4 读结果。AOT 里这些槽位可能被装箱成
     * Cell（寄存器复用，某个更早的局部变量被闭包捕获），裸写会抹掉
     * Cell 表。只有真正命中装箱时才走「临时区 + 解箱 + 写回」慢路径。
     */
    /*
     * 快速路径要同时满足：源 ra..ra+2、拷贝目标 ra+4..ra+6、结果回写
     * ra+4..ra+4+nres-1，以及被调函数帧 ra+5..ra+4+fsize 全部不是 Cell。
     * 前面几版依次漏掉 ra+6、漏掉 fsize —— luaD_call 内部把 ci->top 设为
     * func + 1 + fsize，fsize 静态未知，只能用 MAX_STACK 兜底
     * （与 e_CALL 同一套判据）。实测 MyApplication1 槽位 9 被裸写覆盖。
     */
    if (!l2c_any_cap(ctx, ra, 3) &&
        !l2c_any_cap(ctx, ra + 4, LUA2C_MAX_STACK - ra - 4)) {
        EMIT("    { StkId ra = L2C_BASE(L) + %d;\n", ra);
        EMIT("      setobj2s(L, ra + 4, s2v(ra));\n");
        EMIT("      setobj2s(L, ra + 5, s2v(ra + 1));\n");
        EMIT("      setobj2s(L, ra + 6, s2v(ra + 2)); }\n");
        EMIT("    L->top.p = L2C_BASE(L) + %d;\n", ra + 7);
        /* TFORCALL 推的是 func + state + control 共 3 槽 = func + 2 个实参 */
        EMIT("    lua_callk(L, 2, %d, %d, proto%d_k);\n",
             nres, -(pc + 1), ctx->current_id);
        EMIT("L_%d_cf:\n", pc);
        EMIT("    L->top.p = L->ci->top.p;\n");
        return;
    }
    EMIT("    { ptrdiff_t o;\n");
    EMIT("      L->top.p = L->ci->top.p;\n");
    EMIT("      luaD_checkstack(L, %d);\n", 3 + nres);
    EMIT("      o = savestack(L, L->top.p);\n");
    EMIT("      setobj2s(L, L->top.p, R(%d));\n", ra);
    EMIT("      setobj2s(L, L->top.p + 1, R(%d));\n", ra + 1);
    EMIT("      setobj2s(L, L->top.p + 2, R(%d));\n", ra + 2);
    EMIT("      L->top.p += 3;\n");
    EMIT("      lua_callk(L, 2, %d, o, proto%d_sc%d);\n", nres, ctx->current_id, pc);
    EMIT("      { StkId tfc = restorestack(L, o);\n");
    EMIT("        int k; for (k = 0; k < %d; k++) L2C_WR(%d + k, s2v(tfc + k)); }\n",
         nres, ra + 4);
    EMIT("      L->top.p = L->ci->top.p; }\n");
}

/*
 * TFORLOOP A Bx
 *
 * ra + 4 是本轮迭代结果；非 nil 则写回控制变量并跳回循环体。
 * 目标为 pc + 1 - Bx（解释器 pc 取指后已自增）。
 */
static void e_TFORLOOP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    int ra = A;
    int back = pc + 1 - Bx;
    /* ra + 4 也是普通寄存器槽位，可能被装箱 */
    if (l2c_any_cap(ctx, ra + 4, 1)) {
        EMIT("    { if (!ttisnil(R(%d))) { L2C_WR(%d, R(%d)); goto L_%d; } }\n",
             ra + 4, ra + 2, ra + 4, back);
    } else {
        EMIT("    { StkId ra = L2C_BASE(L) + %d;\n", ra);
        EMIT("      if (!ttisnil(s2v(ra + 4))) { L2C_WR(%d, s2v(ra + 4)); "
             "goto L_%d; } }\n", ra + 2, back);
    }
}

/* ---------------- 闭包与收尾 ---------------- */

static void e_CLOSURE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    Proto *child = (Bx >= 0 && Bx < p->sizep) ? p->p[Bx] : NULL;
    int cid = -1;
    if (child) {
        for (int i = 0; i < ctx->proto_count; i++) {
            if (ctx->protos[i] == child) {
                cid = i;
                break;
            }
        }
    }
    if (cid < 0) {
        fprintf(stderr, "lua2c: CLOSURE 找不到子 Proto (pc=%d, Bx=%d)\n", pc, Bx);
        exit(1);
    }
    /*
     * 按 Upvaldesc 逐条填充子闭包的 upvalue：
     *   instack == 1 → 捕获父函数的局部变量（栈槽 idx）
     *   instack == 0 → 捕获父函数自身的 upvalue（idx 是父的 upvalue 序号）
     *
     * CClosure 的 upvalue 是值语义（TValue 拷贝），因此「闭包写入 upvalue
     * 后父函数能否看到」取决于是否共享底层对象；标量会失去共享性，
     * 这是 C 闭包的固有限制，PoC 阶段记为已知限制。
     */
    {
        Proto *child = p->p[Bx];
        int nup = child->sizeupvalues;
        Upvaldesc *uv = child->upvalues;
        /* T4 发射端断言：CLOSURE 传给子 stub 的 upvalue 个数必须等于
           子 proto 声明数（构建期失败优于运行期 lua_error）。 */
        l2c_assert_stub_nup(ctx, cid, nup);
        /* 解释器每条指令前有 savestate(L, ci)：L->top.p = ci->top.p。
           AOT 没有主循环，临时区必须显式归位，否则 CLOSURE 会覆盖寄存器。 */
        EMIT("    L->top.p = L->ci->top.p;\n");
        EMIT("    luaD_checkstack(L, %d);\n", nup + 1);
        for (int i = 0; i < nup; i++) {
            if (uv[i].instack) {
                /* 传栈槽位本身：未捕获是值，捕获是 cell 表（共享引用） */
                EMIT("    setobj2s(L, L->top.p, s2v(L2C_BASE(L) + %d)); L->top.p++;\n", (int)uv[i].idx);
            } else {
                EMIT("    setobj2s(L, L->top.p, &cl->upvalue[%d]); L->top.p++;\n",
                     (int)uv[i].idx);
            }
        }
        EMIT("    lua_pushcclosure(L, proto%d, %d);\n", cid, nup);
        EMIT("    L2C_WR(%d, s2v(L->top.p - 1)); L->top.p--;\n", A);
    }
}

static void e_CLOSE(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    const unsigned char *cap = ctx->caps[ctx->current_id];
    int n = (int)p->maxstacksize;
    int emitted = 0;
    for (int j = A; j < n && j < LUA2C_MAX_STACK; j++) {
        if (!cap[j]) {
            continue;
        }
        EMIT("    l2c_close_slot(L, %d);\n", j);
        emitted = 1;
    }
    /* 上游 luaF_close 先关 upvalue 再关 TBC，顺序不能反：__close 可能读到被捕获变量。 */
    if (proto_has_tbc(p)) {
        EMIT("    luaF_close(L, L2C_BASE(L) + %d, LUA_OK, 0);\n", A);
        emitted = 1;
    }
    if (!emitted) {
        EMIT("    (void)0;\n");
    }
}

/* TBC A —— 同 TFORPREP 的 to-be-closed 处理：只接受 false/nil */
static void e_TBC(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];  /* 宏 A/B/C 依赖此名 */
    emit_tbc_register(ctx, A, pc);
}

static void e_VARARGPREP(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    EMIT("    l2c_adjustvarargs(L, %d, %d);\n", A, p->maxstacksize);
    /* base 已稳定，此时才能为被捕获槽位建 cell */
    emit_cell_box(ctx->out, ctx, ctx->current_id);
}

static void e_VARARG(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /*
     * luaT_getvarargs 把变参直接写进栈槽。槽位可能被装箱成 Cell，
     * 所以先写到 ci->top 之上的临时区，再逐个 L2C_WR 搬回。
     *
     * C - 1 == -1（C == 0）表示「全部变参」：此时 luaT_getvarargs 会把
     * L->top 设成 where + nextra，个数只能运行期取，不能再拿 ci->top 覆盖。
     */
    if (C == 0) {
        EMIT("    { int k, n; L->top.p = L->ci->top.p;\n");
        EMIT("      luaD_checkstack(L, 1);\n");
        EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
        EMIT("      l2c_getvarargs(L, %d, o, -1);\n", (int)p->numparams);
        EMIT("      n = cast_int(L->top.p - restorestack(L, o));\n");
        EMIT("      for (k = 0; k < n; k++) L2C_WR(%d + k, s2v(restorestack(L, o) + k));\n",
             A);
        EMIT("      L->top.p = L2C_BASE(L) + %d + n; }\n", A);
    } else {
        EMIT("    { int k; L->top.p = L->ci->top.p;\n");
        EMIT("      luaD_checkstack(L, %d + 1);\n", C - 1);
        EMIT("      ptrdiff_t o = savestack(L, L->top.p);\n");
        EMIT("      l2c_getvarargs(L, %d, o, %d);\n", (int)p->numparams, C - 1);
        EMIT("      for (k = 0; k < %d; k++) L2C_WR(%d + k, s2v(restorestack(L, o) + k));\n",
             C - 1, A);
        EMIT("      L->top.p = L->ci->top.p; }\n");
    }
}

static void e_GETVARG(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    /*
     * R[A] := vararg[R[C]]。R[A] 可能被装箱成 Cell，所以先取到局部
     * TValue 再 L2C_WR 落槽；R[C] 只读，直接传指针。
     */
    EMIT("    { TValue l2c_v; l2c_getvararg(L, %d, &l2c_v, R(%d)); L2C_WR(%d, &l2c_v); }\n",
         (int)p->numparams, C, A);
}

static void e_ERRNNIL(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    const char *name = "?";
    size_t namelen = 1;
    /*
     * 全局名在转换期解析：AOT 函数是 C 闭包，运行期没有 Proto 可以
     * 回查 K[Bx-1]。Bx == 0 表示名字不在常量表里，与 luaG_errnnil
     * 的默认值一致。
     */
    if (Bx > 0 && Bx - 1 < p->sizek) {
        const TValue *o = proto_k(p, Bx - 1);
        if (ttisstring(o)) {
            name = getstr(tsvalue(o));
            namelen = tsslen(tsvalue(o));
        }
    }
    lua2c_line_hint(ctx);
    fprintf(ctx->out, "    if (!ttisnil(R(%d))) l2c_errnnil(L, ", A);
    lua2c_emit_cstring(ctx->out, name, namelen);
    fprintf(ctx->out, ");\n");
}

static void e_EXTRAARG(CodegenCtx *ctx, Proto *p, int pc) {
    (void)ctx;
    (void)p;
    (void)pc;
}

/* ---------------- 分发表 ---------------- */

const Emitter lua2c_emitters[] = {
    [OP_MOVE] = e_MOVE,
    [OP_LOADI] = e_LOADI,
    [OP_LOADF] = e_LOADF,
    [OP_LOADK] = e_LOADK,
    [OP_LOADKX] = e_LOADKX,
    [OP_LOADFALSE] = e_LOADFALSE,
    [OP_LFALSESKIP] = e_LFALSESKIP,
    [OP_LOADTRUE] = e_LOADTRUE,
    [OP_LOADNIL] = e_LOADNIL,
    [OP_GETUPVAL] = e_GETUPVAL,
    [OP_SETUPVAL] = e_SETUPVAL,
    [OP_GETTABUP] = e_GETTABUP,
    [OP_GETTABLE] = e_GETTABLE,
    [OP_GETI] = e_GETI,
    [OP_GETFIELD] = e_GETFIELD,
    [OP_SETTABUP] = e_SETTABUP,
    [OP_SETTABLE] = e_SETTABLE,
    [OP_SETI] = e_SETI,
    [OP_SETFIELD] = e_SETFIELD,
    [OP_NEWTABLE] = e_NEWTABLE,
    [OP_SELF] = e_SELF,
    [OP_SETLIST] = e_SETLIST,

    [OP_ADDI] = e_ADDI,
    [OP_ADDK] = e_ADDK,
    [OP_SUBK] = e_SUBK,
    [OP_MULK] = e_MULK,
    [OP_BANDK] = e_BANDK,
    [OP_BORK] = e_BORK,
    [OP_BXORK] = e_BXORK,
    [OP_MODK] = e_MODK,
    [OP_IDIVK] = e_IDIVK,
    [OP_DIVK] = e_DIVK,
    [OP_POWK] = e_POWK,
    [OP_FORPREP] = e_FORPREP,
    [OP_FORLOOP] = e_FORLOOP,
    [OP_SHLI] = e_SHLI,
    [OP_SHRI] = e_SHRI,

    [OP_ADD] = e_ADD,
    [OP_SUB] = e_SUB,
    [OP_MUL] = e_MUL,
    [OP_MOD] = e_MOD,
    [OP_POW] = e_POW,
    [OP_DIV] = e_DIV,
    [OP_IDIV] = e_IDIV,
    [OP_BAND] = e_BAND,
    [OP_BOR] = e_BOR,
    [OP_BXOR] = e_BXOR,
    [OP_SHL] = e_SHL,
    [OP_SHR] = e_SHR,

    [OP_MMBIN] = e_MMBIN,
    [OP_MMBINI] = e_MMBINI,
    [OP_MMBINK] = e_MMBINK,

    [OP_UNM] = e_UNM,
    [OP_BNOT] = e_BNOT,
    [OP_NOT] = e_NOT,
    [OP_LEN] = e_LEN,
    [OP_CONCAT] = e_CONCAT,

    [OP_CLOSE] = e_CLOSE,
    [OP_TBC] = e_TBC,
    [OP_JMP] = e_JMP,
    [OP_EQ] = e_EQ,
    [OP_LT] = e_LT,
    [OP_LE] = e_LE,
    [OP_EQK] = e_EQK,
    [OP_EQI] = e_EQI,
    [OP_LTI] = e_LTI,
    [OP_LEI] = e_LEI,
    [OP_GTI] = e_GTI,
    [OP_GEI] = e_GEI,
    [OP_TEST] = e_TEST,
    [OP_TESTSET] = e_TESTSET,

    [OP_CALL] = e_CALL,
    [OP_TAILCALL] = e_TAILCALL,
    [OP_TFORPREP] = e_TFORPREP,
    [OP_TFORCALL] = e_TFORCALL,
    [OP_TFORLOOP] = e_TFORLOOP,
    [OP_RETURN] = e_RETURN,
    [OP_RETURN0] = e_RETURN0,
    [OP_RETURN1] = e_RETURN1,

    [OP_CLOSURE] = e_CLOSURE,
    [OP_VARARG] = e_VARARG,
    [OP_GETVARG] = e_GETVARG,
    [OP_ERRNNIL] = e_ERRNNIL,
    [OP_VARARGPREP] = e_VARARGPREP,
    [OP_EXTRAARG] = e_EXTRAARG,
};
