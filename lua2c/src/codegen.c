/*
 * codegen.c — 字节码 -> C 骨架
 *
 * 职责边界：
 *   - 收集 Proto（先序）、分配稳定 id
 *   - 生成常量表 K_<id>[] 与初始化器
 *   - 逐条指令查 lua2c_emitters 表；未实现的 opcode 直接报错退出
 *
 * 具体的 opcode -> C 语句展开在 emit.c，本文件不含任何指令语义。
 */
#include "fork_scrub.h"
#include "codegen.h"
#include "fork_bvmp.h"   /* bvmp per-proto 派生：与 load 端同一份 π */
#include "seedkdf.h"    /* 构建种子：master + 每因素独立子种子（SHA-256 KDF） */

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

#include "lua.h"
#include "lauxlib.h"
#include "emit.h"
#include "ldebug.h"
#include "lgc.h"
#include "lopcodes.h"
#include "lobject.h"
#include "lstate.h"
#include "lstring.h"
#include "lundump.h"
#include "opnames.h"
#include "chacha20.h"
#include "vmpcipher.h"   /* T2 算法池：构建端加密用（与运行端同一份对偶实现） */
#if defined(__ANDROID__)
#include <android/log.h>
#endif

static const char *opname(OpCode op) {
    return lua2c_opnames[op];
}

static void collect(CodegenCtx *ctx, Proto *p) {
    if (!p || ctx->proto_count >= LUA2C_MAX_PROTOS) {
        return;
    }
    ctx->protos[ctx->proto_count++] = p;
    for (int i = 0; i < p->sizep; i++) {
        collect(ctx, p->p[i]);
    }
}

/*
 * 计算每个 Proto 里「被任意子闭包以 instack 方式捕获」的寄存器槽位。
 * 这些槽位在栈上改存 1 元素 table（cell），值在 cell[1]，
 * 这样 CClosure 才能共享引用（否则是值拷贝，递归局部函数必坏）。
 */
static void compute_caps(CodegenCtx *ctx) {
    for (int i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        memset(ctx->caps[i], 0, LUA2C_MAX_STACK);
        for (int pc = 0; pc < p->sizecode; pc++) {
            Instruction ins = p->code[pc];
            int bx;
            if (GET_OPCODE(ins) != OP_CLOSURE) {
                continue;
            }
            bx = GETARG_Bx(ins);
            if (bx < 0 || bx >= p->sizep) {
                continue;
            }
            Proto *child = p->p[bx];
            for (int j = 0; j < child->sizeupvalues; j++) {
                if (child->upvalues[j].instack) {
                    int idx = (int)child->upvalues[j].idx;
                    if (idx >= 0 && idx < LUA2C_MAX_STACK) {
                        ctx->caps[i][idx] = 1;
                    }
                }
            }
        }
    }
}

/* 被捕获槽位的 Cell 装箱：栈槽位存 table，值放 [1]。
   参数槽位保留入参，未初始化槽位置 nil（Lua 语义）。 */
void emit_cell_box(FILE *out, CodegenCtx *ctx, int id) {
    Proto *p = ctx->protos[id];
    int n = p->maxstacksize > 0 ? (int)p->maxstacksize : 1;
    int first = 1;
    for (int j = 0; j < n; j++) {
        if (!ctx->caps[id][j]) {
            continue;
        }
        if (first) {
            fprintf(out, "    { /* Cell 装箱 */\n");
            fprintf(out, "      int l2c_nargs_ = (int)(L->top.p - L2C_BASE(L));\n");
            /* 临时区必须在 ci->top 之上：停在 base 会覆盖寄存器槽位 */
            fprintf(out, "      L->top.p = L->ci->top.p;\n");
            first = 0;
        }
        fprintf(out, "      luaD_checkstack(L, 2);\n");
        fprintf(out, "      lua_createtable(L, 1, 0);\n");
        /* T1 cell_tag：fork Table.flags bit6 置位（rebind 判据读标志位） */
        if (ctx->cell_tag) {
            fprintf(out, "      l2c_mark_box(hvalue(s2v(L->top.p - 1)));\n");
        }
        /* setobj2s 的 o1 要 StkId（会被 s2v 解引用），不能传 TValue* */
        fprintf(out, "      if (%d < l2c_nargs_) { setobj2s(L, L->top.p, s2v(L2C_BASE(L) + %d)); }\n", j, j);
        fprintf(out, "      else { setnilvalue(s2v(L->top.p)); }\n");
        fprintf(out, "      L->top.p++;\n");
        fprintf(out, "      lua_rawseti(L, -2, 1);\n");
        fprintf(out, "      setobj2s(L, L2C_BASE(L) + %d, s2v(L->top.p - 1));\n", j);
        fprintf(out, "      L->top.p--;\n");
    }
    if (!first) {
        fprintf(out, "    }\n");
    }
}

/* T4 发射端断言：stub 实际接收的 upvalue 个数必须等于 proto 声明数。
   失配只可能来自异常产物/错误名单（如 VMP proto 被入口以 nup=1 直挂），
   构建期 exit(1) 优于运行期 lua_error。恒开，不影响正常产物字节。 */
void l2c_assert_stub_nup(CodegenCtx *ctx, int pid, int stub_nup) {
    Proto *p = (pid >= 0 && pid < ctx->proto_count) ? ctx->protos[pid] : NULL;
    if (p == NULL) {
        fprintf(stderr, "lua2c: stub_nup 断言失败：proto%d 不存在\n", pid);
        exit(1);
    }
    if (stub_nup != p->sizeupvalues) {
        fprintf(stderr, "lua2c: stub_nup 断言失败：proto%d stub=%d proto->sizeupvalues=%d\n",
                pid, stub_nup, p->sizeupvalues);
        exit(1);
    }
}

/* 把 p->source 转成 C 字符串字面量的内容（去掉 Lua 的 '@' / '=' 前缀）。
   '@' 表示文件名（luaL_loadfile 产生），'=' 或裸串是 chunk 名；
   两种情况都直接当文件名用——addr2line 找不到文件时仍会打印原串。 */
static void fmt_chunkname(const Proto *p, char *buf, size_t bufsz) {
    const char *src = (p->source != NULL) ? getstr(p->source) : "?";
    size_t n = 0;
    if (*src == '@' || *src == '=') {
        src++;
    }
    for (; *src != '\0' && n + 2 < bufsz; src++) {
        /* #line 的字符串字面量里反斜杠和双引号必须转义 */
        if (*src == '\\' || *src == '"') {
            buf[n++] = '\\';
        }
        buf[n++] = *src;
    }
    buf[n] = '\0';
}

/* 逐语句 #line：由 EMIT 宏在每次输出前调用。
   重复发同一行号是刻意的——它把「一条 Lua 指令展开的多行 C」全部
   压回同一个 lua 行，这样崩在任何一行都能定位到正确的语句。 */
void lua2c_line_hint(CodegenCtx *ctx) {
    if (!ctx->line_info || ctx->cur_line <= 0) {
        return;
    }
    fprintf(ctx->out, "#line %d \"%s\"\n", ctx->cur_line, ctx->cur_file);
}

/* 拆 TU 后每个 proto 独占一个文件，cap 表只能发它自己那一份。 */
static void emit_cap_decl_one(CodegenCtx *ctx, FILE *out, int i) {
    Proto *p = ctx->protos[i];
    int n = p->maxstacksize > 0 ? (int)p->maxstacksize : 1;
    int any = 0;
    for (int j = 0; j < n; j++) {
        if (ctx->caps[i][j]) { any = 1; break; }
    }
    if (!any) {
        /* 全部未捕获：喂 NULL 让 l2c_rd/l2c_wr 走无分支快路径 */
        fprintf(out, "static const unsigned char *const P%d_CAP = NULL;\n", i);
        return;
    }
    /* 长度统一 LUA2C_MAX_STACK：l2c_unbox 会按运行期个数索引
       cap[a + k]，用 maxstacksize 长度会越界读。 */
    fprintf(out, "static const unsigned char P%d_CAP[%d] = {", i, LUA2C_MAX_STACK);
    for (int j = 0; j < LUA2C_MAX_STACK; j++) {
        fprintf(out, "%s%d", j ? "," : "",
                (j < n && ctx->caps[i][j]) ? 1 : 0);
    }
    fprintf(out, "};\n");
}

/*
 * ==================== 常量混淆基础设施（medium/high 档）====================
 * 目标：产物里不出现明文常量、明文字符串，且不含任何「密钥」——保护来自
 *       结构随机，而非一把可被直接提取的钥匙。
 * 手段：把每个常量拆成一棵「随机算术/位运算」表达式树，叶子是随机字面量，
 *       每步运算经 volatile 屏障执行，编译期无法折叠，真实值只在运行期出现。
 * 随机源：洗牌算法（Fisher–Yates 打乱 64 位随机池后顺序取用）；种子由
 *       --seed 传入并记录在构建日志（保留 7 天），不写进产物。
 */
typedef struct {
    unsigned long long state;
    unsigned long long pool[23];
    int idx;
    int n;
} ObfRng;

static unsigned long long obf_mix(unsigned long long x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

/* ==================== P0-4：upvalue 调试名残渣（--rand-upnames） ====================
 * 问题：Proto.upvalues[i].name 保留源码变量名（self/MODULE/cfg/ctx/opts…），
 * 经 AOT 的 L2C_UPNAMES 名池与 dump（strip=0）落到二进制字符串表 —— strings
 * 直出「这个闭包捕获了什么」。
 * 做法：名字改写为 per-master KDF 派生词形（l2c_subseed(master,"lit.upname")
 * 再混入 proto id × 槽位，辅/元音交替小写标识符，5~9 字节）。AOT 名池与 dump
 * 路径同源派生；数量与顺序不变，"_ENV" 与空名恒保留（l2c_find_env 的
 * setfenv/getfenv 语义锚 + 通用无信息名）。派生名只做 debug 名称，不参与
 * 任何装载语义（undump 的 sizeupvalues 只跟数量走，与名字字节无关）。 */
static unsigned l2c_upname_is_env(const TString *nm) {
    return nm != NULL && tsslen(nm) == 4 && memcmp(getstr(nm), "_ENV", 4) == 0;
}

static void l2c_upname_gen(unsigned long long seed, int pid, int k, char *out, unsigned cap) {
    static const char up_cons[] = "bcdfghjklmnprstvwxz";
    static const char up_vow[] = "aeiou";
    unsigned long long h = l2c_subseed(seed, "lit.upname");
    unsigned len, i;
    if (cap < 12) { out[0] = '\0'; return; }
    h = obf_mix(h ^ (0x9E3779B97F4A7C15ULL * (unsigned long long)(pid + 1) +
                     0xC2B2AE3D27D4EB4FULL * (unsigned long long)(k + 1)));
    len = 5u + (unsigned)(h % 5u);            /* 5..9 字节 */
    for (i = 0; i < len; i++) {
        h = obf_mix(h + 0x9E3779B97F4A7C15ULL);
        if ((i & 1u) == 0u) {
            out[i] = up_cons[(h >>  0) % (sizeof(up_cons) - 1)];
        } else {
            out[i] = up_vow  [(h >> 11) % (sizeof(up_vow)   - 1)];
        }
    }
    out[len] = '\0';
}

static unsigned long long obf_raw(ObfRng *r) {
    r->state += 0x9E3779B97F4A7C15ULL;
    return obf_mix(r->state);
}

static void obf_refill(ObfRng *r) {
    int i;
    for (i = 0; i < 23; i++) {
        r->pool[i] = obf_raw(r);
    }
    for (i = 22; i > 0; i--) {  /* Fisher–Yates 洗牌 */
        int j = (int) (obf_raw(r) % (unsigned long long) (i + 1));
        unsigned long long t = r->pool[i];
        r->pool[i] = r->pool[j];
        r->pool[j] = t;
    }
    r->n = 23;
    r->idx = 0;
}

static unsigned long long obf_next(ObfRng *r) {
    if (r->idx >= r->n) {
        obf_refill(r);
    }
    return r->pool[r->idx++];
}

/* 奇数在 2^64 下的乘法逆元（Newton 迭代，6 轮收敛） */
static unsigned long long obf_inv_odd(unsigned long long a) {
    unsigned long long x = 1;
    int i;
    for (i = 0; i < 6; i++) {
        x *= (2ULL - a * x);
    }
    return x;
}

/* 生成一棵求值为 v 的表达式树（返回 malloc 的 C 字符串）。
   每层随机选算子（+ - ^ *）与叶子所在的一侧，另一侧递归求解，
   保证整棵树在 2^64 回绕下精确等于 v。 */
static char *obf_expr(ObfRng *r, unsigned long long v, int depth) {
    char *out, *leaf, *rest;
    unsigned long long lv, need, pick;
    int op, orient;
    const char *fn;

    if (depth <= 0) {
        out = (char *) malloc(32);
        if (!out) { fprintf(stderr, "lua2c: OOM obf\n"); exit(1); }
        snprintf(out, 32, "0x%016llxULL", v);
        return out;
    }

    pick = obf_next(r);
    op = (int) (pick % 4);
    orient = (int) ((pick >> 8) & 1);
    lv = obf_next(r);
    if (op == 3) {
        lv |= 1ULL;                 /* 乘法叶子取奇数，保证存在逆元 */
    }
    if (lv == 0) {
        lv = 0x9E3779B97F4A7C15ULL;
    }
    if (orient == 0) {              /* 叶子在左，求右侧 */
        switch (op) {
            case 0: need = v - lv; break;                    /* lv + R = v */
            case 1: need = lv - v; break;                    /* lv - R = v */
            case 2: need = lv ^ v; break;                    /* lv ^ R = v */
            default: need = v * obf_inv_odd(lv); break;      /* lv * R = v */
        }
    } else {                        /* 叶子在右，求左侧 */
        switch (op) {
            case 0: need = v - lv; break;                    /* L + lv = v */
            case 1: need = v + lv; break;                    /* L - lv = v */
            case 2: need = v ^ lv; break;                    /* L ^ lv = v */
            default: need = v * obf_inv_odd(lv); break;      /* L * lv = v */
        }
    }

    rest = obf_expr(r, need, depth - 1);
    leaf = (char *) malloc(32);
    if (!leaf) { fprintf(stderr, "lua2c: OOM obf\n"); exit(1); }
    snprintf(leaf, 32, "0x%016llxULL", lv);
    fn = (op == 0) ? "l2c_ba" : (op == 1) ? "l2c_bs" : (op == 2) ? "l2c_bx" : "l2c_bm";
    {
        size_t sz = strlen(rest) + strlen(leaf) + 48;
        out = (char *) malloc(sz);
        if (!out) { fprintf(stderr, "lua2c: OOM obf\n"); exit(1); }
        if (orient == 0) {
            snprintf(out, sz, "%s(%s, %s)", fn, leaf, rest);
        } else {
            snprintf(out, sz, "%s(%s, %s)", fn, rest, leaf);
        }
    }
    free(rest);
    free(leaf);
    return out;
}

/* MVP：把常量表达式包一层运行期派生常数（l2c_rk）。静态求值器无法离线还原。 */
static char *obf_keyed_const(CodegenCtx *ctx, char *e) {
    char *o;
    size_t sz;
    if (!ctx->keyed_const) {
        return e;
    }
    sz = strlen(e) + 96;
    o = (char *) malloc(sz);
    if (!o) { fprintf(stderr, "lua2c: OOM keyed\n"); exit(1); }
    /* T * rk * inv(rk|1) ≡ T (mod 2^64) 对所有 rk 成立；
       但静态求值器若把 rk 当 0 代入会得 0（垃圾），符号化简需先证明
       rk·inv(rk)=1 的模逆恒等式——通用还原器到不了这步。 */
    snprintf(o, sz, "l2c_bm(l2c_bm((%s), l2c_rk()), l2c_inv_odd(l2c_rk()|1))", e);
    free(e);
    return o;
}

/* 生成期用：模块路径的 FNV-1a 64（与运行期 lua2c_fnv 同算法） */
static unsigned long long fnv64(const char *s, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= (unsigned char) s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/*
 * K_<id>[] 是 static 数组，不在 Lua 的 GC 根集内。
 * 字符串常量若只被它引用，随时会被回收成乱码（真实项目跑几十秒后必现）。
 * 这里把每个字符串锚定进 registry 的锚表，生命周期与 state 一致；
 * 数值/布尔/nil 不是 GC 对象，无需锚定。
 */
static void emit_const_inits(CodegenCtx *ctx) {
    ObfRng rng;
    int obf = ctx->obf_const;
    int depth = (ctx->obf_depth > 0) ? ctx->obf_depth : 3;

    rng.state = l2c_subseed(ctx->obf_seed, "obf.const");
    rng.idx = 0;
    rng.n = 0;

    if (ctx->no_registry) {
        /* noreg 2.0：锚表仍在（GC 安全要求），但键名由 obf_seed 派生的
           16 字节随机串构造，挂在 globals 而非 registry 固定键。
           键名逐字节用算术树（keyed 同款）在运行期算出 —— .rodata 不留
           键名明文，hook 脚本无法按名字找到，逐构建随机。 */
        unsigned long long kn = l2c_subseed(ctx->obf_seed, "noreg.key") ^ 0xA5A5A5A5A5A5A5A5ULL;
        kn = kn * 0x9E3779B97F4A7C15ULL + 0x632BE59BD9B4E019ULL;
        fprintf(ctx->out, "    { int anchor_idx = 0;\n");
        fprintf(ctx->out, "      lua_newtable(L);  /* 常量锚表（随机键名） */\n");
        fprintf(ctx->out, "      { char _kbuf[17]; int _ki;\n");
        fprintf(ctx->out, "        for (_ki = 0; _ki < 16; _ki++) {\n");
        fprintf(ctx->out, "          unsigned long long _ks = 0x%016llxULL ^ (unsigned long long)(_ki * 0x9E3779B97F4A7C15ULL);\n", kn);
        fprintf(ctx->out, "          _ks = _ks * 0xD1B54A32D192ED03ULL + 0xABC9837FBADF59CDULL;\n");
        fprintf(ctx->out, "          _kbuf[_ki] = (char)('a' + (int)(_ks % 26));\n");
        fprintf(ctx->out, "        }\n");
        fprintf(ctx->out, "        _kbuf[16] = 0;\n");
        fprintf(ctx->out, "        lua_pushvalue(L, -1);\n");
        fprintf(ctx->out, "        lua_setglobal(L, _kbuf);\n");
        fprintf(ctx->out, "      }\n");
    } else {
        fprintf(ctx->out, "    { int anchor_idx = 0;\n");
        fprintf(ctx->out, "      lua_newtable(L);  /* 常量锚表 */\n");
    }

    for (int i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        for (int j = 0; j < p->sizek; j++) {
            const TValue *o = &p->k[j];
            if (ttisinteger(o)) {
                if (obf) {
                    char *e = obf_expr(&rng,
                                       (unsigned long long)(lua_Unsigned) ivalue(o), depth);
                    e = obf_keyed_const(ctx, e);
                    fprintf(ctx->out, "    setivalue(&K_%d[%d], (lua_Integer)(%s));\n",
                            i, j, e);
                    free(e);
                } else {
                    fprintf(ctx->out, "    setivalue(&K_%d[%d], %lldLL);\n",
                            i, j, (long long)ivalue(o));
                }
            } else if (ttisnumber(o)) {
                if (obf) {
                    double dv = (double) fltvalue(o);
                    unsigned long long bits;
                    char *e;
                    memcpy(&bits, &dv, 8);
                    e = obf_expr(&rng, bits, depth);
                    e = obf_keyed_const(ctx, e);
                    fprintf(ctx->out, "    setfltvalue(&K_%d[%d], l2c_u2d(%s));\n",
                            i, j, e);
                    free(e);
                } else {
                    fprintf(ctx->out, "    setfltvalue(&K_%d[%d], %a);\n",
                            i, j, (double)fltvalue(o));
                }
            } else if (ttisstring(o)) {
                const TString *ts = tsvalue(o);
                size_t slen = tsslen(ts);
                if (ctx->ksupp && ctx->ksupp[i] && ctx->ksupp[i][j]) {
                    /* 常量 load 已构建期转译：源串（与字面 chunkname）不再进产物 */
                    fprintf(ctx->out, "    setnilvalue(&K_%d[%d]);\n", i, j);
                } else if (obf && slen > 0) {
                    /* 字符串按 8 字节打包成 64 位字，每个字走同一棵随机算术树
                       在运行期算出，再逐字节拆回缓冲区 —— .rodata 里不留连续明文。 */
                    const char *s = getstr(ts);
                    size_t off = 0;
                    fprintf(ctx->out,
                            "    { unsigned char *_sb%d_%d = (unsigned char *) malloc(%d);\n",
                            i, j, (int) slen);
                    while (off < slen) {
                        size_t nb = slen - off;
                        unsigned long long w = 0;
                        size_t b;
                        char *e;
                        if (nb > 8) {
                            nb = 8;
                        }
                        for (b = 0; b < nb; b++) {
                            w |= ((unsigned long long)(unsigned char) s[off + b]) << (b * 8);
                        }
                        e = obf_expr(&rng, w, depth);
                        e = obf_keyed_const(ctx, e);
                        fprintf(ctx->out, "      { unsigned long long _w_%d_%d = %s;\n",
                                i, (int) off, e);
                        for (b = 0; b < nb; b++) {
                            fprintf(ctx->out,
                                    "        _sb%d_%d[%d] = (unsigned char)(_w_%d_%d >> %d);\n",
                                    i, j, (int)(off + b), i, (int) off, (int)(b * 8));
                        }
                        fprintf(ctx->out, "      }\n");
                        free(e);
                        off += nb;
                    }
                    fprintf(ctx->out,
                            "      setsvalue(L, &K_%d[%d], luaS_newlstr(L, (const char *)_sb%d_%d, %d));\n",
                            i, j, i, j, (int) slen);
                    fprintf(ctx->out, "      free(_sb%d_%d); }\n", i, j);
                } else if (ctx->encrypt_strings && slen > 0) {
                    /* 密文与 nonce 在 emit_enc_strings 里落盘，这里只负责解密 + intern。
                       用 malloc 而不是局部数组：15k 个字符串若各自开栈槽，
                       -O0 下不会复用，等于 300 KB 的 lua2c_init_state 栈帧。 */
                    fprintf(ctx->out, "    { char *_b%d_%d = (char *) malloc(%d);\n",
                            i, j, (int) slen);
                    fprintf(ctx->out,
                            "      l2c_cc20_ietf_xor_ic((unsigned char *) _b%d_%d, _e%d_%d, %d, _n%d_%d, 0, _L2C_KEY);\n",
                            i, j, i, j, (int) slen, i, j);
                    fprintf(ctx->out,
                            "      setsvalue(L, &K_%d[%d], luaS_newlstr(L, _b%d_%d, %d));\n",
                            i, j, i, j, (int) slen);
                    fprintf(ctx->out, "      free(_b%d_%d); }\n", i, j);
                } else {
                    fprintf(ctx->out, "    setsvalue(L, &K_%d[%d], luaS_newlstr(L, ", i, j);
                    lua2c_emit_cstring(ctx->out, getstr(ts), slen);
                    fprintf(ctx->out, ", %d));\n", (int)slen);
                }
                fprintf(ctx->out, "    setobj2s(L, L->top.p, &K_%d[%d]); L->top.p++;\n", i, j);
                fprintf(ctx->out, "    lua_rawseti(L, -2, ++anchor_idx);\n");
            } else if (ttisboolean(o)) {
                fprintf(ctx->out, "    %s(&K_%d[%d]);\n",
                        ttistrue(o) ? "setbtvalue" : "setbfvalue", i, j);
            } else if (ttisnil(o)) {
                fprintf(ctx->out, "    setnilvalue(&K_%d[%d]);\n", i, j);
            }
        }
    }

    if (ctx->no_registry) {
        /* noreg 2.0：锚表随机键名挂 globals；栈上的锚表引用弹出后由
           globals 键持有（GC 根），无需 registry 固定键。 */
        fprintf(ctx->out, "      lua_pop(L, 1); }\n");
    } else {
        fprintf(ctx->out, "      lua_setfield(L, LUA_REGISTRYINDEX, \"lua2c_consts\"); }\n");
    }
}

/*
 * 字符串密文：static const 数组落在 .rodata，但内容是密文。
 * nonce 由 (i, j) 用 LCG 派生 —— 必须确定性，否则每次构建 app.c 都变，
 * build_aot_apk.py 的内容哈希守卫永远不命中，而 app.c 单文件编译要 31 秒。
 */
static void emit_enc_strings(CodegenCtx *ctx) {
    int i, j, k;

    for (i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        for (j = 0; j < p->sizek; j++) {
            const TValue *o = &p->k[j];
            const TString *ts;
            size_t slen;
            unsigned char nonce[12];
            unsigned char *ct;
            uint32_t seed;

            if (!ttisstring(o)) {
                continue;
            }
            ts = tsvalue(o);
            slen = tsslen(ts);
            if (slen == 0) {
                continue; /* 空串不加密（ChaCha20 对 0 长度直接返回） */
            }

            seed = ((uint32_t) i * 2654435761U) ^ ((uint32_t) j * 40503U);
            for (k = 0; k < 12; k++) {
                seed = seed * 1664525U + 1013904223U;
                nonce[k] = (unsigned char) (seed >> 24);
            }

            ct = (unsigned char *) malloc(slen);
            if (ct == NULL) {
                fprintf(stderr, "lua2c: out of memory (enc string %d_%d)\n", i, j);
                exit(1);
            }
            l2c_cc20_ietf_xor_ic(ct, (const unsigned char *) getstr(ts), slen,
                                 nonce, 0, ctx->key);

            fprintf(ctx->out, "static const unsigned char _e%d_%d[%d] = {", i, j, (int) slen);
            for (k = 0; k < (int) slen; k++) {
                fprintf(ctx->out, "%s0x%02x", k ? "," : "", ct[k]);
            }
            fprintf(ctx->out, "};\n");

            fprintf(ctx->out, "static const unsigned char _n%d_%d[12] = {", i, j);
            for (k = 0; k < 12; k++) {
                fprintf(ctx->out, "%s0x%02x", k ? "," : "", nonce[k]);
            }
            fprintf(ctx->out, "};\n\n");

            free(ct);
        }
    }
}

static void emit_enc_key(CodegenCtx *ctx) {
    int i;
    fprintf(ctx->out, "/* ChaCha20 密钥：由输入内容派生（--key-seed 可覆盖） */\n");
    fprintf(ctx->out, "static const unsigned char _L2C_KEY[32] = {");
    for (i = 0; i < 32; i++) {
        fprintf(ctx->out, "%s0x%02x", i ? "," : "", ctx->key[i]);
    }
    fprintf(ctx->out, "};\n\n");
}

/*
 * 该 pc 的调用指令是否走「临时区 + 解箱」慢路径。
 * 必须与 emit.c 里 e_CALL / e_TAILCALL / e_TFORCALL 的判据完全一致：
 * switch 里的恢复入口码在指令展开之前就得定下来。
 */
static int call_is_slow(CodegenCtx *ctx, Proto *p, int pc) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    int a = GETARG_A(ins);
    if (op == OP_CALL || op == OP_TAILCALL) {
        return l2c_any_cap(ctx, a, LUA2C_MAX_STACK - a);
    }
    if (op == OP_TFORCALL) {
        return l2c_any_cap(ctx, a, 3) || l2c_any_cap(ctx, a + 4, LUA2C_MAX_STACK - a - 4);
    }
    return 0;
}

/* ==================== 常量 load 构建期转译（medium/high）====================
 * load("字面量串")：串在构建期已知 → 预编译成 Proto、按 AOT 正常转译；
 *   运行期不再出现该串、不再走 luaL_loadbuffer（无运行期编译点可 hook）。
 *   若可被其它指令复用则抑制失败，串照常以混淆形式落 K（安全侧）。
 * 静态无法预知的 load/dofile/动态 require：不拦截，运行期自动回退到
 *   产物内 Lua VM 解释（VM 因此保留在产物里）。
 * low 档不拦截：按用户口径「默认回退」——load 一律走运行期 VM。
 * 站点形状（编译器固定产出）：
 *   GETTABUP R(A) _ENV "load" ; LOADK R(A+1) "src" [ LOADK R(A+2) "name" ] ; CALL
 */

/* 指令引用的 K 下标：-1 无引用；-2 无法判定（保守禁止抑制） */
static int ins_k_operand(Instruction ins) {
    switch (GET_OPCODE(ins)) {
        case OP_LOADK:
            return GETARG_Bx(ins);
        case OP_GETTABUP: case OP_GETFIELD:
        case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_MODK:
        case OP_POWK: case OP_DIVK: case OP_IDIVK:
        case OP_BANDK: case OP_BORK: case OP_BXORK:
            return GETARG_C(ins);
        case OP_EQK: case OP_SETTABUP: case OP_SETFIELD: case OP_MMBINK:
            return GETARG_B(ins);
        case OP_SELF:
            return TESTARG_k(ins) ? GETARG_C(ins) : -1;
        case OP_GETTABLE: case OP_SETTABLE:
            return TESTARG_k(ins) ? GETARG_B(ins) : -1;
        default:
            return -1;   /* 绝大多数 opcode 不引用 K */
    }
}

/* kidx 在整个 proto 里是否只被引用一次（LOADKX 的 Ax 在下一条指令里） */
static int k_only_ref(Proto *p, int kidx) {
    int pc, cnt = 0;
    for (pc = 0; pc < p->sizecode; pc++) {
        int k;
        if (GET_OPCODE(p->code[pc]) == OP_LOADKX) {
            k = (pc + 1 < p->sizecode) ? GETARG_Ax(p->code[pc + 1]) : -1;
        } else {
            k = ins_k_operand(p->code[pc]);
        }
        if (k == -2) {
            return 0;   /* 出现无法判定的指令 → 不抑制，串照常（混淆）落盘 */
        }
        if (k == kidx) {
            cnt++;
        }
    }
    return cnt == 1;
}

/* upvalue idx 是否严格为 _ENV（名字缺失时保守判否） */
static int upv_is_env_strict(Proto *p, int idx) {
    TString *nm;
    if (idx < 0 || idx >= p->sizeupvalues) {
        return 0;
    }
    nm = p->upvalues[idx].name;
    if (nm == NULL) {
        return 0;
    }
    return tsslen(nm) == 4 && memcmp(getstr(nm), "_ENV", 4) == 0;
}

static void lc_add(CodegenCtx *ctx, int owner, int pc, int a, int b, int c, int chunk) {
    if (ctx->lc_count >= ctx->lc_cap) {
        ctx->lc_cap = ctx->lc_cap ? ctx->lc_cap * 2 : 16;
        ctx->lc_owner = (int *) realloc(ctx->lc_owner, (size_t) ctx->lc_cap * sizeof(int));
        ctx->lc_pc = (int *) realloc(ctx->lc_pc, (size_t) ctx->lc_cap * sizeof(int));
        ctx->lc_a = (int *) realloc(ctx->lc_a, (size_t) ctx->lc_cap * sizeof(int));
        ctx->lc_b = (int *) realloc(ctx->lc_b, (size_t) ctx->lc_cap * sizeof(int));
        ctx->lc_c = (int *) realloc(ctx->lc_c, (size_t) ctx->lc_cap * sizeof(int));
        ctx->lc_chunk = (int *) realloc(ctx->lc_chunk, (size_t) ctx->lc_cap * sizeof(int));
        if (!ctx->lc_owner || !ctx->lc_pc || !ctx->lc_a || !ctx->lc_b || !ctx->lc_c || !ctx->lc_chunk) {
            fprintf(stderr, "lua2c: OOM load-const\n");
            exit(1);
        }
    }
    ctx->lc_owner[ctx->lc_count] = owner;
    ctx->lc_pc[ctx->lc_count] = pc;
    ctx->lc_a[ctx->lc_count] = a;
    ctx->lc_b[ctx->lc_count] = b;
    ctx->lc_c[ctx->lc_count] = c;
    ctx->lc_chunk[ctx->lc_count] = chunk;
    ctx->lc_count++;
}

static int lc_find(CodegenCtx *ctx, int owner, int pc) {
    int k;
    for (k = 0; k < ctx->lc_count; k++) {
        if (ctx->lc_owner[k] == owner && ctx->lc_pc[k] == pc) {
            return k;
        }
    }
    return -1;
}

/* load 常量站点扫描 + 预编译。必须在 caps 计算与指令发射之前跑（会追加 Proto）。 */
static void scan_load_const(CodegenCtx *ctx) {
    int i;

    if (!ctx->obf_const || !ctx->L) {
        return;
    }
    ctx->ksupp = (unsigned char **) calloc(LUA2C_MAX_PROTOS, sizeof(unsigned char *));
    if (!ctx->ksupp) {
        fprintf(stderr, "lua2c: OOM ksupp\n");
        exit(1);
    }
    /* 扫描中新收集的 chunk proto 也会被顺带扫描（嵌套常量 load 同样转译） */
    for (i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        int pc;
        ctx->ksupp[i] = (unsigned char *) calloc((size_t)(p->sizek > 0 ? p->sizek : 1), 1);
        if (!ctx->ksupp[i]) {
            fprintf(stderr, "lua2c: OOM ksupp[%d]\n", i);
            exit(1);
        }
        for (pc = 0; pc < p->sizecode; pc++) {
            Instruction call = p->code[pc];
            int A, B, C, argc, j, reg, got, chunk_id;
            int regs[2];
            Instruction gu;
            TString *ssrc, *sfn;
            int ksrc, kfn, kname;
            const char *cname;
            Proto *cp;

            if (GET_OPCODE(call) != OP_CALL) {
                continue;
            }
            A = GETARG_A(call);
            B = GETARG_B(call);
            C = GETARG_C(call);
            argc = B - 1;                /* 实参个数（B==0 变参调用不拦截） */
            if (argc < 1 || argc > 2) {
                continue;                /* 只接 load(src) / load(src, name) */
            }
            /* 收紧邻 LOADK 实参（R(A+1)、可选 R(A+2)） */
            regs[0] = regs[1] = -1;
            j = pc - 1;
            reg = A + 1;
            got = 0;
            while (j >= 0 && got < argc) {
                Instruction ii = p->code[j];
                if (GET_OPCODE(ii) == OP_LOADK && GETARG_A(ii) == reg) {
                    regs[got++] = GETARG_Bx(ii);
                    reg++;
                    j--;
                    continue;
                }
                break;
            }
            if (got != argc) {
                continue;
            }
            ksrc = regs[0];
            if (ksrc < 0 || ksrc >= p->sizek || !ttisstring(&p->k[ksrc])) {
                continue;
            }
            /* callee 必须是 _ENV 的 load / loadstring */
            if (j < 0) {
                continue;
            }
            gu = p->code[j];
            if (GET_OPCODE(gu) != OP_GETTABUP || GETARG_A(gu) != A) {
                continue;
            }
            if (!upv_is_env_strict(p, GETARG_B(gu))) {
                continue;
            }
            kfn = GETARG_C(gu);
            if (kfn < 0 || kfn >= p->sizek || !ttisstring(&p->k[kfn])) {
                continue;
            }
            sfn = tsvalue(&p->k[kfn]);
            if (!((tsslen(sfn) == 4 && memcmp(getstr(sfn), "load", 4) == 0) ||
                  (tsslen(sfn) == 10 && memcmp(getstr(sfn), "loadstring", 10) == 0))) {
                continue;
            }
            /* chunkname 实参必须是常量串 */
            kname = (argc == 2) ? regs[1] : -1;
            if (argc == 2 && (kname < 0 || kname >= p->sizek || !ttisstring(&p->k[kname]))) {
                continue;
            }
            ssrc = tsvalue(&p->k[ksrc]);
            cname = (kname >= 0) ? getstr(tsvalue(&p->k[kname])) : "l2c_load";
            if (luaL_loadbuffer(ctx->L, getstr(ssrc), tsslen(ssrc), cname) != LUA_OK) {
                lua_pop(ctx->L, 1);   /* 语法错：回退运行期 load，行为与解释器一致 */
                continue;
            }
            cp = clLvalue(s2v(ctx->L->top.p - 1))->p;
            lua_pop(ctx->L, 1);
            if (cp->sizeupvalues != 1) {
                continue;              /* 非标准 chunk 形状：回退 */
            }
            if (ctx->proto_count >= LUA2C_MAX_PROTOS) {
                fprintf(stderr, "lua2c: Proto 数超限（load 预编译）\n");
                exit(1);
            }
            chunk_id = ctx->proto_count;
            collect(ctx, cp);
            lc_add(ctx, i, pc, A, B, C, chunk_id);
            if (k_only_ref(p, ksrc)) {
                ctx->ksupp[i][ksrc] = 1;   /* 源串仅此一处引用 → 不进产物 */
            }
            if (kname >= 0 && k_only_ref(p, kname)) {
                ctx->ksupp[i][kname] = 1;
            }
        }
    }
}

/* load(<常量>) 的替代展开：直接创建预编译好的 AOT 闭包。
   等价于 load 的成功路径（返回 1 个函数）；env 无实参时即全局表（load 缺省语义）。
   与 lua2c_mod opener 同一套 cell 约定：upvalue[0] = 包着 _ENV 的 1 元素表。 */
static void emit_loadconst(CodegenCtx *ctx, int s) {
    FILE *out = ctx->out;
    int a = ctx->lc_a[s], c = ctx->lc_c[s];
    int nres = (c == 0) ? 1 : c - 1;   /* 期望结果数（MULTRET 恒 1 个） */
    Proto *cp = ctx->protos[ctx->lc_chunk[s]];

    l2c_assert_stub_nup(ctx, ctx->lc_chunk[s], 1);   /* T4：loadconst chunk 恒 1 upvalue */
    fprintf(out, "    { /* load(<常量>) 构建期转译 */\n");
    fprintf(out, "      L->top.p = L->ci->top.p;\n");
    fprintf(out, "      luaD_checkstack(L, 4);\n");
    fprintf(out, "      lua_pushglobaltable(L);\n");
    fprintf(out, "      lua_createtable(L, 1, 0);\n");
    /* T1 cell_tag：_ENV cell 置位 */
    if (ctx->cell_tag) {
        fprintf(out, "      l2c_mark_box(hvalue(s2v(L->top.p - 1)));\n");
    }
    fprintf(out, "      lua_insert(L, -2);\n");
    fprintf(out, "      lua_rawseti(L, -2, 1);\n");
    fprintf(out, "      lua_pushcclosure(L, proto%d, 1);\n", ctx->lc_chunk[s]);
    (void) cp;
    if (nres >= 1) {
        fprintf(out, "      L2C_WR(%d, s2v(L->top.p - 1));\n", a);
        if (nres > 1) {
            /* load 成功只返回 1 个值：其余结果槽必须补 nil（与解释器一致） */
            fprintf(out, "      { int _k; for (_k = 1; _k < %d; _k++) "
                         "setnilvalue(s2v(L2C_BASE(L) + %d + _k)); }\n", nres, a);
        }
    }
    fprintf(out, "      L->top.p--;\n");
    if (c == 0) {
        /* MULTRET：top 停在唯一结果之上 */
        fprintf(out, "      L->top.p = L2C_BASE(L) + %d + 1;\n", a);
    } else {
        fprintf(out, "      L->top.p = L->ci->top.p;\n");
    }
    fprintf(out, "    }\n");
}

/* 生成「标签 + 指令体」块序列（不含入口 switch、不含函数收尾）。 */
static void emit_blocks(CodegenCtx *ctx, Proto *p, int id) {
    FILE *out = ctx->out;

    fmt_chunkname(p, ctx->cur_file, sizeof(ctx->cur_file));
    for (int i = 0; i < p->sizecode; i++) {
        OpCode op = GET_OPCODE(p->code[i]);
        ctx->cur_line = luaG_getfuncline(p, i);
        fprintf(out, "L_%d: /* %s */\n", i, opname(op));
        /* 定位运行时语义偏差用；正式产物不定义 LUA2C_TRACE */
        fprintf(out, "#ifdef LUA2C_TRACE\n");
        fprintf(out, "    fprintf(stderr, \"[pc=%%d] %s\\n\", %d);\n", opname(op), i);
        fprintf(out, "#endif\n");
        if (!lua2c_emitters[op]) {
            fprintf(stderr, "lua2c: 不支持的 opcode %s (proto=%d, pc=%d)\n", opname(op), id, i);
            exit(1);
        }
        if (ctx->obf_const && lc_find(ctx, id, i) >= 0) {
            emit_loadconst(ctx, lc_find(ctx, id, i));
        } else {
            lua2c_emitters[op](ctx, p, i);
        }
        fprintf(out, "#ifdef LUA2C_TRACE\n");
        fprintf(out, "    l2c_check_stack(L, L2C_BASE(L), %d, L2C_CAP);\n", p->maxstacksize);
        fprintf(out, "#endif\n");
    }
    fprintf(out, "L_%d: /* fallthrough */\n", p->sizecode);
    fprintf(out, "    return 0;\n");
}

/* ==================== 控制流平坦化（high 档）====================
 * 把 proto 的「标签 + goto」展开体改写成「基本块洗牌 + for(;;) switch 状态机」：
 *   - 每个基本块是一个 case，块间转移不再用 goto，而是给状态变量赋值后 continue；
 *   - case 值按「洗牌后的发射顺序」编号（0..n-1 稠密 → 编译器仍能生成跳转表，
 *     性能不因状态值离散而退化）；
 *   - 原物理顺序决定 fallthrough，洗牌只改发射顺序与 case 编号，语义不变。
 * 状态值不可预测：还原者必须逐 case 重建 CFG，而不能按地址线性阅读。
 */
typedef struct {
    int is_cf;      /* 1 = L_<pc>_cf 续体块 */
    int pc;
    size_t bstart;  /* 块体（标签行之后）起始偏移 */
    size_t bend;    /* 块体结束偏移（下一个标签起点） */
    int id;         /* 平坦化后的 case 值 */
} FlatBlock;

/* 把块体里的 `goto L_x;` / `goto L_x_cf;` 改写成状态赋值 + continue */
static void emit_flat_body(FILE *out, const char *buf, size_t s, size_t e,
                           const int *pcid, const int *cfid) {
    size_t i = s;

    while (i < e) {
        if (buf[i] == 'g' && i + 7 <= e && memcmp(buf + i, "goto L_", 7) == 0) {
            size_t q = i + 7;
            int pc = 0, is_cf = 0, tgt;
            while (q < e && buf[q] >= '0' && buf[q] <= '9') {
                pc = pc * 10 + (buf[q] - '0');
                q++;
            }
            if (q + 3 <= e && buf[q] == '_' && buf[q + 1] == 'c' && buf[q + 2] == 'f') {
                is_cf = 1;
                q += 3;
            }
            if (q < e && buf[q] == ';') {
                tgt = is_cf ? cfid[pc] : pcid[pc];
                if (tgt < 0) {
                    fprintf(stderr, "lua2c: flatten: 找不到标签 L_%d%s\n", pc, is_cf ? "_cf" : "");
                    exit(1);
                }
                /* 必须包成复合语句：原 goto 常作为无花括号 if 的子语句
                   （如 `if (step < 0) goto L_4;`），裸写 `st=..; continue;`
                   会让 continue 脱离 if 变成无条件执行 → 死循环。 */
                fprintf(out, "{ st = %d; continue; }", tgt);
                i = q + 1;
                continue;
            }
        }
        fputc(buf[i], out);
        i++;
    }
}

static void emit_flat(CodegenCtx *ctx, Proto *p, int id, const char *buf, size_t len) {
    FILE *out = ctx->out;
    FlatBlock *blk = NULL;
    int nblk = 0, cap = 0;
    int *pcid, *cfid, *order;
    ObfRng rng;
    size_t pos;
    int i, k;

    /* ---- 1. 解析块标签，建立「物理顺序」块表 ---- */
    for (pos = 0; pos < len; ) {
        int at_line_start = (pos == 0 || buf[pos - 1] == '\n');
        if (at_line_start && buf[pos] == 'L' && pos + 1 < len && buf[pos + 1] == '_') {
            size_t q = pos + 2;
            int is_cf = 0, pc = 0;
            while (q < len && buf[q] >= '0' && buf[q] <= '9') {
                pc = pc * 10 + (buf[q] - '0');
                q++;
            }
            if (q + 3 <= len && buf[q] == '_' && buf[q + 1] == 'c' && buf[q + 2] == 'f') {
                is_cf = 1;
                q += 3;
            }
            if (q < len && buf[q] == ':') {
                size_t e = q;
                while (e < len && buf[e] != '\n') {
                    e++;
                }
                if (e < len) {
                    e++;
                }
                if (nblk == cap) {
                    cap = cap ? cap * 2 : 32;
                    blk = (FlatBlock *) realloc(blk, (size_t) cap * sizeof(*blk));
                    if (!blk) { fprintf(stderr, "lua2c: OOM flatten\n"); exit(1); }
                }
                blk[nblk].is_cf = is_cf;
                blk[nblk].pc = pc;
                blk[nblk].bstart = e;
                blk[nblk].bend = len;
                blk[nblk].id = -1;
                if (nblk > 0) {
                    blk[nblk - 1].bend = pos;
                }
                nblk++;
                pos = e;
                continue;
            }
        }
        pos++;
    }
    if (nblk == 0) {
        fprintf(stderr, "lua2c: flatten: proto %d 没有块\n", id);
        exit(1);
    }

    pcid = (int *) malloc((size_t)(p->sizecode + 1) * sizeof(int));
    cfid = (int *) malloc((size_t)(p->sizecode + 1) * sizeof(int));
    order = (int *) malloc((size_t) nblk * sizeof(int));
    if (!pcid || !cfid || !order) { fprintf(stderr, "lua2c: OOM flatten\n"); exit(1); }
    for (i = 0; i <= p->sizecode; i++) {
        pcid[i] = -1;
        cfid[i] = -1;
    }
    for (i = 0; i < nblk; i++) {
        order[i] = i;
    }

    /* ---- 2. 洗牌决定发射顺序；case 值 = 发射位置（稠密）---- */
    rng.state = l2c_subseed(ctx->obf_seed, "flat.order") ^ (0x9E3779B97F4A7C15ULL * (unsigned long long) (id + 1));
    rng.idx = 0;
    rng.n = 0;
    for (i = nblk - 1; i > 0; i--) {
        int j = (int) (obf_next(&rng) % (unsigned long long) (i + 1));
        int t = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    for (i = 0; i < nblk; i++) {
        blk[order[i]].id = i;
    }
    for (i = 0; i < nblk; i++) {
        if (blk[i].pc < 0 || blk[i].pc > p->sizecode) {
            continue;
        }
        if (blk[i].is_cf) {
            cfid[blk[i].pc] = blk[i].id;
        } else {
            pcid[blk[i].pc] = blk[i].id;
        }
    }
    if (pcid[0] < 0) {
        fprintf(stderr, "lua2c: flatten: proto %d 缺少 L_0\n", id);
        exit(1);
    }

    /* ---- 3. 入口映射 + 状态机 ---- */
    fprintf(out, "    { unsigned st;\n");
    fprintf(out, "      switch (l2c_entry) {\n");
    fprintf(out, "        case 0: st = %d; break;\n", pcid[0]);
    for (i = 0; i < p->sizecode; i++) {
        OpCode op = GET_OPCODE(p->code[i]);
        if (op == OP_CALL) {
            fprintf(out, "        case %d: st = %d; break;\n", i + 1, pcid[i + 1]);
        } else if (op == OP_TAILCALL) {
            if (!call_is_slow(ctx, p, i)) {
                fprintf(out, "        case %d: st = %d; break;\n", -(i + 1), cfid[i]);
            }
        } else if (op == OP_TFORCALL) {
            if (call_is_slow(ctx, p, i)) {
                fprintf(out, "        case %d: st = %d; break;\n", i + 1, pcid[i + 1]);
            } else {
                fprintf(out, "        case %d: st = %d; break;\n", -(i + 1), cfid[i]);
            }
        }
    }
    fprintf(out, "        default: st = %d; break;\n", pcid[0]);
    fprintf(out, "      }\n");
    fprintf(out, "      for (;;) {\n        switch (st) {\n");
    for (k = 0; k < nblk; k++) {
        FlatBlock *b = &blk[order[k]];
        int nextid = (order[k] + 1 < nblk) ? blk[order[k] + 1].id : b->id;
        fprintf(out, "        case %d: {\n", b->id);
        emit_flat_body(out, buf, b->bstart, b->bend, pcid, cfid);
        fprintf(out, "\n          st = %d; continue;\n", nextid);
        fprintf(out, "        }\n");
    }
    fprintf(out, "        default: return 0;\n");
    fprintf(out, "        }\n      }\n    }\n");

    free(blk);
    free(pcid);
    free(cfid);
    free(order);
}

/* 是否有回边（循环）：FORLOOP / TFORLOOP / 向后 JMP。
   循环体是性能热点，状态机派发开销会随迭代次数放大，hybrid 模式下这类
   proto 只做「基本块洗牌」，不做 switch 平坦化。 */
static int proto_has_backedge(Proto *p) {
    int pc;
    for (pc = 0; pc < p->sizecode; pc++) {
        Instruction ins = p->code[pc];
        OpCode op = GET_OPCODE(ins);
        int tgt = -1;
        if (op == OP_JMP) {
            tgt = pc + GETARG_sJ(ins) + 1;
        } else if (op == OP_FORLOOP) {
            tgt = pc - GETARG_Bx(ins) + 1;
        } else if (op == OP_TFORLOOP) {
            tgt = pc + 1 - GETARG_Bx(ins);
        }
        if (tgt >= 0 && tgt <= pc) {
            return 1;
        }
    }
    return 0;
}

/* 只做基本块洗牌：保留标签与 goto，仅打乱物理顺序并补显式 fallthrough。
   开销约等于原版（多一条无条件跳转），用于循环体这类热点 proto；
   --block-shuffle 下作为独立万金油增量应用于全部 proto。
   注意：洗牌对 per-instruction 单块 proto（每条指令一个标签）语义安全——
   emit_blocks 的标签粒度是「每条指令」，块边界即指令边界，任意乱序后
   显式 goto 链仍按原指令序列执行。 */
static void emit_shuffled(CodegenCtx *ctx, Proto *p, int id, const char *buf, size_t len) {
    FILE *out = ctx->out;
    FlatBlock *blk = NULL;
    int nblk = 0, cap = 0;
    int *order;
    ObfRng rng;
    size_t pos;
    int i, k;

    for (pos = 0; pos < len; ) {
        int at_line_start = (pos == 0 || buf[pos - 1] == '\n');
        if (at_line_start && buf[pos] == 'L' && pos + 1 < len && buf[pos + 1] == '_') {
            size_t q = pos + 2;
            int is_cf = 0, pc = 0;
            while (q < len && buf[q] >= '0' && buf[q] <= '9') {
                pc = pc * 10 + (buf[q] - '0');
                q++;
            }
            if (q + 3 <= len && buf[q] == '_' && buf[q + 1] == 'c' && buf[q + 2] == 'f') {
                is_cf = 1;
                q += 3;
            }
            if (q < len && buf[q] == ':') {
                size_t e = q;
                while (e < len && buf[e] != '\n') {
                    e++;
                }
                if (e < len) {
                    e++;
                }
                if (nblk == cap) {
                    cap = cap ? cap * 2 : 32;
                    blk = (FlatBlock *) realloc(blk, (size_t) cap * sizeof(*blk));
                    if (!blk) { fprintf(stderr, "lua2c: OOM shuffle\n"); exit(1); }
                }
                blk[nblk].is_cf = is_cf;
                blk[nblk].pc = pc;
                blk[nblk].bstart = e;
                blk[nblk].bend = len;
                blk[nblk].id = -1;
                if (nblk > 0) {
                    blk[nblk - 1].bend = pos;
                }
                nblk++;
                pos = e;
                continue;
            }
        }
        pos++;
    }
    if (nblk == 0) {
        fprintf(stderr, "lua2c: shuffle: proto %d 没有块\n", id);
        exit(1);
    }
    order = (int *) malloc((size_t) nblk * sizeof(int));
    if (!order) { fprintf(stderr, "lua2c: OOM shuffle\n"); exit(1); }
    for (i = 0; i < nblk; i++) {
        order[i] = i;
    }
    rng.state = l2c_subseed(ctx->obf_seed, "block.shuffle") ^ (0x9E3779B97F4A7C15ULL * (unsigned long long) (id + 1));
    rng.idx = 0;
    rng.n = 0;
    for (i = nblk - 1; i > 0; i--) {
        int j = (int) (obf_next(&rng) % (unsigned long long) (i + 1));
        int t = order[i];
        order[i] = order[j];
        order[j] = t;
    }

    /* 入口必须显式 goto L_0：洗牌后物理首块不再是 L_0，不能再靠 fallthrough */
    fprintf(out, "    switch (l2c_entry) {\n");
    fprintf(out, "      case 0: goto L_0;\n");
    for (i = 0; i < p->sizecode; i++) {
        OpCode op = GET_OPCODE(p->code[i]);
        if (op == OP_CALL) {
            fprintf(out, "      case %d: goto L_%d;\n", i + 1, i + 1);
        } else if (op == OP_TAILCALL) {
            if (!call_is_slow(ctx, p, i)) {
                fprintf(out, "      case %d: goto L_%d_cf;\n", -(i + 1), i);
            }
        } else if (op == OP_TFORCALL) {
            if (call_is_slow(ctx, p, i)) {
                fprintf(out, "      case %d: goto L_%d;\n", i + 1, i + 1);
            } else {
                fprintf(out, "      case %d: goto L_%d_cf;\n", -(i + 1), i);
            }
        }
    }
    fprintf(out, "      default: goto L_0;\n    }\n");

    for (k = 0; k < nblk; k++) {
        FlatBlock *b = &blk[order[k]];
        int ni = order[k] + 1;
        if (b->is_cf) {
            fprintf(out, "L_%d_cf:\n", b->pc);
        } else {
            fprintf(out, "L_%d:\n", b->pc);
        }
        fwrite(buf + b->bstart, 1, b->bend - b->bstart, out);
        if (ni < nblk) {
            FlatBlock *nb = &blk[ni];
            if (nb->is_cf) {
                fprintf(out, "    goto L_%d_cf;\n", nb->pc);
            } else {
                fprintf(out, "    goto L_%d;\n", nb->pc);
            }
        }
    }
    free(blk);
    free(order);
}

/* 通用 proto id 名单解析：形如 "0,3,7"（proto id 逗号分隔）或空（空 = 全不选）。
   --vmp-cold 与 --flatten-cold 共用同一份解析（同一名单来源 profile.txt，
   同一语义），避免两套 id 列表语法漂移。 */
static int id_list_selected(const char *s, int id) {
    if (s[0] == '\0') return 0;
    while (*s) {
        int v = 0, any = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; any = 1; }
        if (any && v == id) return 1;
        if (*s == ',') { s++; continue; }
        if (*s) s++; else break;
    }
    return 0;
}

/* VMP-lite（LunarCrust）：--vmp-cold 名单门控（复用上面的通用解析）。 */
static int vmp_selected(const CodegenCtx *ctx, int id) {
    return id_list_selected(ctx->vmp_list, id);
}

/* E2 选择性平坦化（flatten == 3）：该 proto 是否走 emit_flat 状态机。
   返回 1 = 冷 proto（平坦化），0 = 热/过小 proto（emit_shuffled 块洗牌）。
   判据与 profile.txt / ir / vms selective pass 完全同源：
     冷 ⇔ 无回边（proto_has_backedge == 0）且 sizecode >= LC_COLD_MIN_CODES。
   显式 --flatten-cold 名单给了就以名单为准（名单本身即由同一判据从
   profile.txt 转译而来，两者一致；显式给名单是为了让构建日志/复现可审计）。 */
static int flatten_cold_selected(const CodegenCtx *ctx, Proto *p, int id) {
    if (ctx->flatten_cold[0] != '\0') {
        return id_list_selected(ctx->flatten_cold, id);
    }
    if (proto_has_backedge(p)) {
        return 0;   /* 热：循环体，状态机派发开销随迭代次数放大 */
    }
    return p->sizecode >= ctx->cold_min_codes;   /* 过小的冷叶子收益低、误伤面大 */
}

/* ===== bvmp_isa（真 VMP Phase 0）：per-build opcode 置换 =====
   128 槽池（指令 opcode 域 7 位），NUM_OPCODES 个合法 op 随机占槽；
   未占据槽为 trap（运行期解码落在未定义槽 = 立即异常，可检测）。
   l2c_bvmp_s2o 即运行端逆映射表，随产物发射（存储层加密由外层
   XOR/cipher_pool 承担；kstream/omask/dtab 在后续因素扩展）。 */
#define L2C_BVMP_BIT   0x01
static unsigned char l2c_bvmp_o2s[L2C_BVMP_NSLOT];  /* orig -> stored */
static unsigned char l2c_bvmp_s2o[L2C_BVMP_NSLOT];  /* stored -> orig（发射物） */
static int l2c_bvmp_ready;
static unsigned long long l2c_bvmp_seed;   /* 构建种子（派生 per-proto salt） */
static unsigned l2c_bvmp_seq;              /* 子树遍历序号（dump 顺序，决定 salt） */
static int l2c_bvmp_cur_id = -1;           /* 当前 dump 的 proto id（仅用于日志） */
static unsigned l2c_bvmp_feat_bits;   /* 本构建启用的扩展特性（写 custom_version） */

static void l2c_bvmp_setup(unsigned long long seed) {
    int i, j;
    unsigned char pool[L2C_BVMP_NSLOT];
    unsigned long long h;
    if (l2c_bvmp_ready) return;
    l2c_bvmp_ready = 1;
    l2c_bvmp_seed = seed;
    for (i = 0; i < L2C_BVMP_NSLOT; i++) pool[i] = (unsigned char) i;
    h = seed ^ 0x42564D50ULL;   /* "BVMP" */
    for (i = L2C_BVMP_NSLOT - 1; i > 0; i--) {
        h = obf_mix(h ^ (0x9E3779B97F4A7C15ULL * (unsigned long long)(i + 1)));
        j = (int)(h % (unsigned long long)(i + 1));
        { unsigned char t = pool[i]; pool[i] = pool[j]; pool[j] = t; }
    }
    for (i = 0; i < NUM_OPCODES; i++) {
        l2c_bvmp_o2s[i] = pool[i];
        l2c_bvmp_s2o[pool[i]] = (unsigned char) i;
    }
    for (; i < L2C_BVMP_NSLOT; i++) {
        l2c_bvmp_s2o[pool[i]] = (unsigned char) OP_ERRNNIL;  /* trap 槽 */
    }
}

/* kconst：数值常量按位型翻转（XOR 自反，dump 前翻转 / dump 后还原同函数）。
   TValue 写回保持 tt 不变（数值 tt 与 value 独立，value.i/value.n 的覆盖
   不触碰任何 GC 可达性）→ 无写屏障问题；字符串/布尔/nil 不动（字符串层
   由 PROTECT_FLAGS 0x01 的逐字节置换承担，见 ldump.c dumpString）。 */
static void bvmp_kconst_flip(Proto *p) {
    int i;
    for (i = 0; i < p->sizek; i++) {
        TValue *o = &p->k[i];
        if (ttisinteger(o)) {
            lua_Integer v = ivalue(o);
            L2C_FS_KFLIPB(&v, sizeof(v), L2C_FS_KCST(p->custom_data, (unsigned) i));
            setivalue(o, v);
        } else if (ttisfloat(o)) {
            lua_Number v = fltvalue(o);
            L2C_FS_KFLIPB(&v, sizeof(v), L2C_FS_KCST(p->custom_data, (unsigned) i));
            setfltvalue(o, v);
        }
    }
}

/* 整子树 opcode 重写（set=1 存储态 / set=0 还原态），**per-proto 表**：
     stored' = π_salt(base_o2s[orig])，orig = base_s2o[π_salt⁻¹(stored')]
   π 由 (obf_seed, dump 顺序序号, sizecode) 派生——同源码不同构建 salt 不同，
   跨构建不可比对；salt 以 8 字节二进制存 custom_data，**不进任何符号/字符串表**。
   dtab 开启时操作数改写：循环跳转 Bx = 绝对目标 ^ jkey；OP_JMP sJ 位 =
   绝对目标 ^ JSK（25 位位型，明文相对偏移不再落 dump）。opcode 置换本身
   不改变未加密部分的 sJ/Bx 语义。 */
static void bvmp_subtree_apply(Proto *p, int set) {
    int k;
    unsigned char pi[L2C_BVMP_NSLOT], ipi[L2C_BVMP_NSLOT];
    unsigned char o2s_p[L2C_BVMP_NSLOT], s2o_p[L2C_BVMP_NSLOT];
    /* salt 依赖 (seed, proto id, 子树序号, sizecode)：
       仅用 sizecode+序号会让同尺寸的 proto 撞同一 salt（已实测踩到），
       加入 proto id 保证 per-proto 唯一。 */
    unsigned long long salt = L2C_FS_MIX(l2c_bvmp_seed ^
                                           (0x9E3779B97F4A7C15ULL * (unsigned long long)(l2c_bvmp_seq + 1)) ^
                                           (0xA24BAED4963EE407ULL * (unsigned long long)(l2c_bvmp_cur_id + 1)) ^
                                           (unsigned long long) p->sizecode);
    unsigned seq = l2c_bvmp_seq++;
    /* P1-9 kidx：kidx 构建时 salt 再掺入构建级子种子
       （l2c_subseed(seed,"vmp.kidx")），使索引置换流随构建种子独立变化；
       关闭态（无 kidx 位）路径零影响。 */
    if (set && (l2c_bvmp_feat_bits & L2C_BVMP_V_KIDX) != 0)
        salt = L2C_FS_MIX(salt ^ l2c_subseed(l2c_bvmp_seed, "vmp.kidx"));
    int i;
    L2C_FS_PERM(salt, pi, ipi);
    for (i = 0; i < L2C_BVMP_NSLOT; i++) {
        o2s_p[i] = pi[l2c_bvmp_o2s[i]];      /* orig  -> stored' */
        s2o_p[i] = l2c_bvmp_s2o[ipi[i]];     /* stored' -> orig（含 trap 槽） */
    }
    /* 先写/清标志与 salt：kstream XOR 与 load 侧都需要它们已就位 */
    if (set) {
        p->custom_flag |= L2C_BVMP_BIT;
        p->custom_version |= (int) l2c_bvmp_feat_bits;
        p->custom_data = salt;
    }
    /* dtab 构建期断言（前半）：编码前按**原指令**捕获绝对目标表。
       与载入侧（lundump.c DTAB 重建）同一口径：OP_JMP=自身+1+sJ，
       FORLOOP/TFORLOOP=k+1-Bx，FORPREP=k+2+Bx，TFORPREP=k+1+Bx，
       其余 -1（诱饵槽）。 */
    {
        int32_t *expdt = NULL;
        int dt_on = (p->custom_version & L2C_BVMP_V_DTAB) != 0;
        if (set && dt_on && p->sizecode > 0) {
            expdt = (int32_t *) malloc((size_t) p->sizecode * sizeof(int32_t));
            if (!expdt) { fprintf(stderr, "lua2c: bvmp dtab assert OOM\n"); exit(3); }
            for (k = 0; k < p->sizecode; k++) {
                Instruction ins0 = p->code[k];
                int32_t tgt = -1;
                switch (GET_OPCODE(ins0)) {
                    case OP_JMP:      tgt = (int32_t)(k + 1 + (int32_t) GETARG_sJ(ins0)); break;
                    case OP_FORLOOP: case OP_TFORLOOP:
                                      tgt = (int32_t)(k + 1) - (int32_t) GETARG_Bx(ins0); break;
                    case OP_FORPREP:  tgt = (int32_t)(k + 2) + (int32_t) GETARG_Bx(ins0); break;
                    case OP_TFORPREP: tgt = (int32_t)(k + 1) + (int32_t) GETARG_Bx(ins0); break;
                    default: break;
                }
                expdt[k] = tgt;
            }
        }
    for (k = 0; k < p->sizecode; k++) {
        Instruction ins = p->code[k];
        OpCode op0 = GET_OPCODE(ins);
        int dt = (p->custom_version & L2C_BVMP_V_DTAB) != 0;
        if (set) {
            /* dtab：循环跳转操作数改存 (绝对目标 ^ jkey)；OP_JMP sJ 位改存
               (绝对目标 ^ JSK) 的 25 位位型（目标二次加密——dump 中不再有
               明文相对偏移；执行期只走 dtab，sJ 位型仅是 undump 重建表的密文） */
            if (dt) {
                uint32_t k17 = L2C_FS_JKEY(p->custom_data, (unsigned) k, 0x1FFFFu);
                int32_t tgt = -1;
                switch (op0) {
                    case OP_FORLOOP: case OP_TFORLOOP:
                        tgt = (int32_t)(k + 1) - (int32_t) GETARG_Bx(ins); break;
                    case OP_FORPREP:
                        tgt = (int32_t)(k + 2) + (int32_t) GETARG_Bx(ins); break;
                    case OP_TFORPREP:
                        tgt = (int32_t)(k + 1) + (int32_t) GETARG_Bx(ins); break;
                    default: break;
                }
                if (tgt >= 0) SETARG_Bx(ins, (unsigned)((uint32_t) tgt ^ k17));
                if (op0 == OP_JMP) {
                    uint32_t k25 = L2C_FS_JSK(p->custom_data, (unsigned) k);
                    uint32_t jt = (uint32_t)(k + 1 + (int32_t) GETARG_sJ(ins));
                    SETARG_sJ(ins, (int)((uint32_t) jt ^ k25) - (int) OFFSET_sJ);
                }
            }
            SET_OPCODE(ins, o2s_p[GET_OPCODE(ins)]);
            if (p->custom_version & L2C_BVMP_V_OMASK)
                ins ^= L2C_FS_OMASK(p->custom_data);
            if (p->custom_version & L2C_BVMP_V_KSTREAM)
                ins ^= L2C_FS_AXA(p->custom_data, (unsigned) k);
        } else {
            if (p->custom_version & L2C_BVMP_V_KSTREAM)
                ins ^= L2C_FS_AXA(p->custom_data, (unsigned) k);
            if (p->custom_version & L2C_BVMP_V_OMASK)
                ins ^= L2C_FS_OMASK(p->custom_data);
            SET_OPCODE(ins, s2o_p[GET_OPCODE(ins)]);
            if (dt) {
                uint32_t k17 = L2C_FS_JKEY(p->custom_data, (unsigned) k, 0x1FFFFu);
                int32_t tgt;
                switch (GET_OPCODE(ins)) {
                    case OP_FORLOOP: case OP_TFORLOOP:
                        tgt = (int32_t)((unsigned) GETARG_Bx(ins) ^ k17);
                        SETARG_Bx(ins, (unsigned)((int32_t)(k + 1) - tgt)); break;
                    case OP_FORPREP:
                        tgt = (int32_t)((unsigned) GETARG_Bx(ins) ^ k17);
                        SETARG_Bx(ins, (unsigned)(tgt - (int32_t)(k + 2))); break;
                    case OP_TFORPREP:
                        tgt = (int32_t)((unsigned) GETARG_Bx(ins) ^ k17);
                        SETARG_Bx(ins, (unsigned)(tgt - (int32_t)(k + 1))); break;
                    case OP_JMP: {
                        /* sJ 位型还原：GETARG_sJ 是带符号读，+OFFSET_sJ 回到
                           无符号 25 位位型（P），再 ^ JSK 得绝对目标 */
                        uint32_t k25 = L2C_FS_JSK(p->custom_data, (unsigned) k);
                        uint32_t pat = ((uint32_t) GETARG_sJ(ins) + (uint32_t) OFFSET_sJ) & 0x1FFFFFFu;
                        SETARG_sJ(ins, (int32_t)(pat ^ k25) - (int32_t)(k + 1));
                        break;
                    }
                    default: break;
                }
            }
        }
        p->code[k] = ins;
    }
    /* dtab 构建期断言（后半）：按**载入侧同一算法**（kstream/omask 解密 →
       per-proto 逆表还原 opcode → JSK/jkey 解目标）重建 dtab，与编码前
       捕获的期望表逐项比对。不一致 = dump/load 口径漂移 → 构建失败
       （exit 3），绝不静默发坏产物（生成侧与载入侧对同一 proto 的 dtab
       长度/编码必须一致）。 */
        if (expdt != NULL) {
            uint32_t om = (p->custom_version & L2C_BVMP_V_OMASK)
                          ? L2C_FS_OMASK(p->custom_data) : 0;
            int bad = 0;
            for (k = 0; k < p->sizecode && !bad; k++) {
                Instruction w = p->code[k];
                OpCode op;
                int32_t got = -1, exp = expdt[k];
                if (p->custom_version & L2C_BVMP_V_KSTREAM)
                    w ^= L2C_FS_AXA(p->custom_data, (unsigned) k);
                w ^= om;
                op = s2o_p[GET_OPCODE(w)];
                switch (op) {
                    case OP_JMP:
                        got = (int32_t)((((uint32_t) GETARG_sJ(w) + (uint32_t) OFFSET_sJ)
                                         & 0x1FFFFFFu) ^
                                        L2C_FS_JSK(p->custom_data, (unsigned) k));
                        break;
                    case OP_FORLOOP: case OP_TFORLOOP: case OP_FORPREP: case OP_TFORPREP:
                        got = (int32_t)((unsigned) GETARG_Bx(w) ^
                                        L2C_FS_JKEY(p->custom_data, (unsigned) k, 0x1FFFFu));
                        break;
                    default: break;
                }
                if (got != exp) {
                    fprintf(stderr, "lua2c: bvmp dtab assertion FAILED proto%d pc%d exp=%d got=%d"
                                    "（dump/load 口径漂移）\n", l2c_bvmp_cur_id, k,
                            (int) exp, (int) got);
                    bad = 1;
                }
            }
            free(expdt);
            if (bad) exit(3);
        }
    }
    if (set) {
        if (p->custom_version & L2C_BVMP_V_KCONST)
            bvmp_kconst_flip(p);   /* kconst：dump 前翻转数值常量 */
        /* 构建侧日志：proto# -> salt 映射**只进日志，不进产物**，供排障/复现 */
        fprintf(stderr, "[lua2c] bvmp salt proto%d sub#%u sc=%d salt=%016llx feat=0x%x\n",
                l2c_bvmp_cur_id, seq, p->sizecode, (unsigned long long) salt,
                (unsigned) p->custom_version);
    } else {
        if (p->custom_version & L2C_BVMP_V_KCONST)
            bvmp_kconst_flip(p);   /* kconst：dump 后还原（XOR 自反，custom_data 未清前执行） */
        p->custom_flag &= (lu_byte) ~L2C_BVMP_BIT;   /* bit0 仅本 pass 使用 */
        p->custom_version &= ~(int) l2c_bvmp_feat_bits;
        p->custom_data = 0;
    }
    for (k = 0; k < p->sizep; k++) bvmp_subtree_apply(p->p[k], set);
}

/* luaU_dump 的写入回调：累积进 malloc 缓冲（必要时扩容） */
typedef struct { unsigned char *buf; size_t len, cap; } VmpBuf;
static int vmp_writer(lua_State *L, const void *p, size_t sz, void *ud) {
    VmpBuf *b = (VmpBuf *)ud;
    (void)L;
    if (b->len + sz > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        unsigned char *nb;
        while (ncap < b->len + sz) ncap *= 2;
        nb = (unsigned char *) realloc(b->buf, ncap);
        if (!nb) return 1;
        b->buf = nb; b->cap = ncap;
    }
    memcpy(b->buf + b->len, p, sz);
    b->len += sz;
    return 0;
}

/* 对 proto（含整棵子树）做 luaU_dump，返回 malloc 的缓冲（调用方 free）。
   直接 dump Proto，无需闭包包装；strip 默认 0 保留调试信息以维持与
   解释器加载行为一致。T3 dump_strip（release 二元）时 strip=1：行号/变量名
   不进产物，行号映射另写 <out>.lmap 构建侧文件。 */
/* P0-4：dump 路径的 upvalue 名临时改写。--rand-upnames 且 strip=0 时，
 * luaU_dump 会把每个 upvalue 名落进 blob 字符串表 —— 先把整棵子树的
 * 非 _ENV/非空名换成 KDF 派生名（新 TString 挂在 Lua 栈上防 GC 回收），
 * dump 完成后原子还原原名。派生公式与 AOT 的 L2C_UPNAMES 名池同源
 * （同 proto id 同槽位必同名）。 */
#define L2C_UPN_TREE_MAX 8192    /* 单次 dump 的子树 proto 上限，超过则保留原名并告警 */
typedef struct { TString **slot; TString *orig; } L2cUpSlotRec;

static int l2c_upname_collect(Proto *p, Proto **tree, int *ntree, int cap) {
    int i;
    if (*ntree >= cap) return 0;
    tree[(*ntree)++] = p;
    for (i = 0; i < p->sizep; i++) {
        if (!l2c_upname_collect(p->p[i], tree, ntree, cap)) return 0;
    }
    return 1;
}

/* proto 的稳定 id（AOT 名池与 dump 派生同源的关键）；不在表内返回 -1，
   派生公式仍然确定（ -1 也是合法输入）。 */
static int l2c_proto_id_of(const CodegenCtx *ctx, const Proto *p) {
    int i;
    for (i = 0; i < ctx->proto_count; i++) {
        if (ctx->protos[i] == p) return i;
    }
    return -1;
}

static void l2c_upname_dump_swap(CodegenCtx *ctx, Proto *p, int on) {
    static Proto *tree[L2C_UPN_TREE_MAX];
    static L2cUpSlotRec *slots;
    static int scap, snavail;    /* dump 单线程：树缓存/槽表跨 swap 对复用 */
    int ntree = 0, i, j, ns, top;
    lua_State *L = ctx->L;
    if (!ctx->rand_upnames || ctx->dump_strip) return;   /* strip=1 时名字本来就不落盘 */
    if (L == NULL || p == NULL) return;
    if (on) {
        memset(tree, 0, sizeof tree);
        if (!l2c_upname_collect(p, tree, &ntree, L2C_UPN_TREE_MAX)) {
            fprintf(stderr, "lua2c: p0-4: proto 子树超过 %d，upvalue 名保留原名\n",
                    (int)L2C_UPN_TREE_MAX);
            return;
        }
        ns = 0;
        for (i = 0; i < ntree; i++) ns += tree[i]->sizeupvalues;
        if (ns <= 0) { snavail = 0; return; }
        if (scap < ns) {
            L2cUpSlotRec *nsl = (L2cUpSlotRec *) realloc(slots, (size_t)ns * sizeof(L2cUpSlotRec));
            if (!nsl) { fprintf(stderr, "lua2c: p0-4: 内存不足，upvalue 名保留原名\n"); return; }
            slots = nsl; scap = ns;
        }
        top = lua_gettop(L);
        ns = 0;
        for (i = 0; i < ntree; i++) {
            Proto *pp = tree[i];
            int pid = l2c_proto_id_of(ctx, pp);
            for (j = 0; j < pp->sizeupvalues; j++) {
                TString *nm = pp->upvalues[j].name;
                if (nm != NULL && !l2c_upname_is_env(nm)) {
                    char nb[16];
                    l2c_upname_gen(ctx->obf_seed, pid, j, nb, (unsigned)sizeof nb);
                    lua_pushstring(L, nb);       /* 栈上保活，防派生名被 GC */
                    slots[ns].slot = &pp->upvalues[j].name;
                    slots[ns].orig = nm;
                    pp->upvalues[j].name = tsvalue(s2v(L->top.p - 1));
                    ns++;
                }
            }
        }
        snavail = ns;
    } else {
        /* 还原：把 on 轮登记的原名放回，并弹掉 on 轮压栈的派生名 */
        int na = snavail;
        for (i = 0; i < snavail; i++) {
            if (slots[i].slot) *slots[i].slot = slots[i].orig;
            slots[i].slot = NULL; slots[i].orig = NULL;
        }
        snavail = 0;
        if (na > 0) lua_pop(L, na);
    }
}

static unsigned char *dump_proto_bytes(CodegenCtx *ctx, Proto *p, size_t *outlen) {
    VmpBuf b;
    lua_State *L = ctx->L;
    int strip;
    if (L == NULL || p == NULL) return NULL;
    strip = ctx->dump_strip ? 1 : 0;
    /* P0-4：dump 前换名（--rand-upnames，strip=0 才有名字落盘），dump 后还原 */
    l2c_upname_dump_swap(ctx, p, 1);
    b.buf = (unsigned char *) malloc(4096);
    if (!b.buf) { l2c_upname_dump_swap(ctx, p, 0); return NULL; }
    b.len = 0; b.cap = 4096;
    if (ctx->bvmp_isa) {
        /* bvmp_isa：写存储态（opcode 置换 + custom_flag bit0）→ dump → 还原
           原态。还原保证同一 Proto 的原生发射与后续 pass 不受影响。 */
        l2c_bvmp_setup(l2c_subseed(ctx->obf_seed, "vmp.isa"));
        l2c_bvmp_feat_bits = ctx->bvmp_feat;   /* 特性位（isa-only = 0） */
        l2c_bvmp_seq = 0;                      /* 序号从 0 起：dump 顺序决定 salt */
        bvmp_subtree_apply(p, 1);
    }
    if (luaU_dump(L, p, vmp_writer, &b, strip) != 0 || b.len == 0) {
        l2c_upname_dump_swap(ctx, p, 0);
        if (ctx->bvmp_isa) bvmp_subtree_apply(p, 0);
        free(b.buf);
        return NULL;
    }
    l2c_upname_dump_swap(ctx, p, 0);
    if (ctx->bvmp_isa) { l2c_bvmp_seq = 0; bvmp_subtree_apply(p, 0); }

    *outlen = b.len;
    return b.buf;
}

/* T3：VMP proto 行号映射（proto→行号表），随构建产物落构建侧文件
   （<out>.lmap，不进 .so）。供服务端/逆向支持侧把报错行号对回源码。 */
static void l2c_lmap_write(CodegenCtx *ctx, int id, Proto *p) {
    static FILE *lmap_fp;
    static int lmap_tried;
    if (!lmap_tried) {
        char pth[1500];
        lmap_tried = 1;
        snprintf(pth, sizeof(pth), "%s.lmap", ctx->out_path);
        lmap_fp = fopen(pth, "w");
        if (!lmap_fp) {
            fprintf(stderr, "lua2c: cannot write lmap: %s\n", pth);
        }
    }
    if (lmap_fp) {
        fprintf(lmap_fp, "proto%d %d %d\n", id, p->linedefined, p->lastlinedefined);
    }
}

/* T7：私有头标记（构建端 lua2c 自身以 -DL2C_PRIV_DUMP 编译时，
   dump_proto_bytes 的 luaU_dump 已产出月壳魔数 blob，这里只做日志/审计）。 */
static void l2c_vmp_privdump_note(CodegenCtx *ctx, int id) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "lua2c: vmp: 私有 dump 头已启用（L2C_PRIV_DUMP，月壳魔数种子注入）proto%d 起\n", id);
    }
}

/* F1：切换当前 proto 的帧基址。k=0 → 原生 func+1；k>0 → 整体平移 k 个槽。
   整帧统一平移保证多槽位区间（ra+1..ra+3、CALL 参数搬运）的邻接关系不变。
   reg_shuffle 关闭时不输出任何行（产物与旧版逐字节一致）。 */
static void emit_base_macro(CodegenCtx *ctx, FILE *out, int k) {
    if (!ctx->reg_shuffle) {
        return;
    }
    fprintf(out, "#undef L2C_BASE\n");
    if (k == 0) {
        fprintf(out, "#define L2C_BASE(L) ((L)->ci->func.p + 1)\n");
    } else {
        fprintf(out, "#define L2C_BASE(L) ((L)->ci->func.p + 1 + %d)\n", k);
    }
}

/* T2 cipher_pool：算法选择 / 表序洗牌 / 槽位掩码，由构建种子确定性派生。
   同种子可复现；异种子算法与表序同变。算法 ID 不落明文（双分量 XOR）。 */
static int l2c_cp_ready;
static int l2c_cp_alg;         /* 0..3 → l2c_cp_enc_tab 下标 */
static int l2c_cp_slot;        /* 洗牌后表内槽位（运行期经 AID^mask 还原） */
static unsigned int l2c_cp_mask;
static int l2c_cp_ord[4];      /* 洗牌后的运行端表序（基序元素下标） */

static void l2c_cp_setup(unsigned long long seed) {
    unsigned long long h;
    int i, j;
    if (l2c_cp_ready) return;
    l2c_cp_ready = 1;
    /* 基序 {XTEA, Speck, CC20, XOR} = 任务书算法池 */
    for (i = 0; i < 4; i++) l2c_cp_ord[i] = i;
    /* Fisher–Yates 洗牌（种子驱动） */
    h = obf_mix(seed ^ 0x434C5053ULL);   /* "CLPS" */
    for (i = 3; i > 0; i--) {
        h = obf_mix(h + 0x9E3779B97F4A7C15ULL);
        j = (int)(h % (unsigned long long)(i + 1));
        { int t = l2c_cp_ord[i]; l2c_cp_ord[i] = l2c_cp_ord[j]; l2c_cp_ord[j] = t; }
    }
    h = obf_mix(seed ^ 0x414C4753ULL);   /* "ALGS" */
    l2c_cp_alg = (int)(h % 4u);
    for (i = 0; i < 4; i++) {
        if (l2c_cp_ord[i] == l2c_cp_alg) { l2c_cp_slot = i; break; }
    }
    h = obf_mix(seed ^ 0x4149444DULL);   /* "AIDM" */
    l2c_cp_mask = (unsigned int)(h >> 32);
}

static void emit_proto(CodegenCtx *ctx, Proto *p, int id) {
    FILE *out = ctx->out;
    int l2c_is_vararg;
    ctx->current_id = id;
    l2c_is_vararg = (p->is_vararg != 0) ||
                    (p->sizecode > 0 && GET_OPCODE(p->code[0]) == OP_VARARGPREP);

    /* VMP-lite（LunarCrust）：选定 proto 不发原生码 —— 改发 XOR 混淆的
       lua dump + 运行期惰性加载委托。产物内无该 proto 的原生指令，
       静态反汇编无原型可逆向；dump 混淆挡 strings 的 lua 签名嗅探。
       dump 由构建期 Lua 状态对真实 Proto 做 lua_dump 得到（含完整
       子树与常量表），运行期走产物内 VM 解释执行。 */
    /* Plan D（upvalue 绑定修复）：Plan A 的 sizeupvalues>0 回退守卫已移除。
       带 upvalue 的 proto 同样发 dump + dispatch；运行期 l2c_vmp_rebind
       把加载闭包的 UpVal 逐一别名到父 AOT 闭包传入的共享 cell（值在
       cell->array[0]），与解释器/纯 AOT 基线的共享语义一致。 */
    if ((ctx->vmp || ctx->bvmp_isa) && vmp_selected(ctx, id)) {
        size_t dlen = 0;
        unsigned char *dump;
        l2c_bvmp_cur_id = id;   /* 日志用：proto id → salt 映射（dump_proto_bytes 无 id 参数） */
        dump = dump_proto_bytes(ctx, p, &dlen);
        if (dump == NULL) {
            fprintf(stderr, "lua2c: vmp: proto%d dump 失败，回退原生\n", id);
        } else {
            if (ctx->dump_priv) {
                /* T7：dump 头随机化只在 VMP dump 生成期生效（本工具链的
                   lua 状态编译时带 -DL2C_PRIV_DUMP）；luaU_undump 双头识别
                   保证标准 .luac 兼容。魔数由构建脚本按种子派生并同步注入
                   运行端 -D（两处 -DL2C_DUMP_MAGIC_HEX 必须一致）。 */
                l2c_vmp_privdump_note(ctx, id);
            }
            if (ctx->dump_strip) {
                /* T3：release 二元——行号映射外置构建侧文件（不进 .so） */
                l2c_lmap_write(ctx, id, p);
            }
            if (ctx->cipher_pool) {
                /* T2：算法池加密（XTEA/Speck/CC20/XOR 任选其一，per-build），
                   密钥材料 48 字节按种子×proto 派生；blob 对齐填充后整体加密。 */
                unsigned char km[L2C_CP_KLEN];
                int alg;
                int pad = (int)((dlen + L2C_CP_ALIGN - 1) & ~((size_t)(L2C_CP_ALIGN - 1)));
                unsigned char *enc = (unsigned char *) calloc((size_t) pad, 1);
                unsigned long long kh;
                int bi;
                if (!enc) { fprintf(stderr, "lua2c: OOM cipher_pool\n"); exit(1); }
                l2c_cp_setup(l2c_subseed(ctx->obf_seed, "vmp.cipher"));
                alg = l2c_cp_ord[l2c_cp_slot];       /* 洗牌序里的算法（与运行端表序一致） */
                kh = obf_mix(l2c_subseed(ctx->obf_seed, "vmp.keymat") ^ (0x4B1D5EEDULL * (unsigned long long)(id + 1)));
                for (bi = 0; bi < L2C_CP_KLEN; bi++) {
                    if ((bi & 7) == 0) kh = obf_mix(kh + (unsigned long long) bi);
                    km[bi] = (unsigned char)(kh >> (((bi & 7) * 8)));
                }
                memcpy(enc, dump, dlen);
                l2c_cp_enc_tab[alg](enc, pad, km);
                fprintf(out, "/* VMP-lite proto%d：%zu 字节算法池混淆 dump（alg=%d slot=%d，pad=%d）*/\n",
                        id, dlen, alg, l2c_cp_slot, pad);
                fprintf(out, "static const unsigned char P%d_VMP[] = {", id);
                for (bi = 0; bi < pad; bi++) {
                    fprintf(out, "%s0x%02x", (bi == 0) ? "\n    " : ", ", enc[bi]);
                }
                fprintf(out, "\n};\n");
                fprintf(out, "static const unsigned char P%d_VMP_K[%d] = {", id, L2C_CP_KLEN);
                for (bi = 0; bi < L2C_CP_KLEN; bi++) {
                    fprintf(out, "%s0x%02x", (bi == 0) ? "\n    " : ", ", km[bi]);
                }
                fprintf(out, "\n};\n");
                fprintf(out, "static int P%d_VMP_LEN = %d;\n", id, pad);
                fprintf(out, "static int P%d_VMP_OLEN = %d;\n", id, (int)dlen);
                /* 算法槽位 ID 双分量 XOR 藏匿：明文算法标识不落 .rodata */
                fprintf(out, "static const unsigned int P%d_VMP_AID = 0x%08xu;\n",
                        id, (unsigned) l2c_cp_slot ^ l2c_cp_mask);
                fprintf(out, "\nint proto%d(lua_State *L) {\n", id);
                if (ctx->reaction) {
                    fprintf(out, "    l2c_react_tick();\n");   /* R2 检查点：VMP dispatch_cp 入口 */
                }
                fprintf(out, "    return l2c_vmp_dispatch_cp(L, P%d_VMP, P%d_VMP_LEN, P%d_VMP_OLEN, "
                             "P%d_VMP_K, P%d_VMP_AID);\n", id, id, id, id, id);
                fprintf(out, "}\n\n");
                free(enc);
                free(dump);
                return;
            }
            {
                unsigned char sk = (unsigned char)((l2c_subseed(ctx->obf_seed, "vmp.dumpkey") ^ (0x6C2BULL * (unsigned long long)(id + 1))) | 1);
                int bi;
                fprintf(out, "/* VMP-lite proto%d：%zu 字节 XOR 混淆 dump（密钥 %02x）*/\n", id, dlen, sk);
                fprintf(out, "static const unsigned char P%d_VMP[] = {", id);
                for (bi = 0; bi < (int)dlen; bi++) {
                    fprintf(out, "%s0x%02x", (bi == 0) ? "\n    " : ", ",
                            (unsigned char)(dump[bi] ^ sk));
                }
                fprintf(out, "\n};\n");
                fprintf(out, "static int P%d_VMP_LEN = %d;\n", id, (int)dlen);
                fprintf(out, "static unsigned char P%d_VMP_KEY = 0x%02x;\n", id, sk);
                fprintf(out, "\nint proto%d(lua_State *L) {\n", id);
                if (ctx->reaction) {
                    fprintf(out, "    l2c_react_tick();\n");   /* R2 检查点：VMP dispatch 入口 */
                }
                if (ctx->bvmp_isa) {
        fprintf(out, "    return l2c_bvmp_dispatch(L, P%d_VMP, P%d_VMP_LEN, P%d_VMP_KEY);\n", id, id, id);
    } else {
        fprintf(out, "    return l2c_vmp_dispatch(L, P%d_VMP, P%d_VMP_LEN, P%d_VMP_KEY);\n", id, id, id);
    }
                fprintf(out, "}\n\n");
                free(dump);
                return;
            }
        }
    }

    /* 前向声明：快路径续体共用一份，慢路径每个站点一份（要把临时区偏移
       存进 ctx，而快路径的恢复入口码是常量，可以直接塞 ctx）。 */
    fprintf(out, "static int proto%d_impl(lua_State *L, int l2c_entry);\n", id);
    fprintf(out, "static int proto%d_k(lua_State *L, int status, lua_KContext ctx);\n", id);
    for (int i = 0; i < p->sizecode; i++) {
        OpCode op = GET_OPCODE(p->code[i]);
        if (op == OP_CALL || op == OP_TAILCALL || op == OP_TFORCALL) {
            if (call_is_slow(ctx, p, i)) {
                fprintf(out, "static int proto%d_sc%d(lua_State *L, int status, lua_KContext o);\n",
                        id, i);
            }
            if (op == OP_TAILCALL) {
                fprintf(out, "static int proto%d_tk%d(lua_State *L, int status, lua_KContext o);\n",
                        id, i);
            }
        }
    }

    /* F1：vararg 的 entry 在 VARARGPREP 之前仍是原生布局（identity 宏），
       非 vararg 从 entry 起就是平移后的布局。关闭 reg_shuffle 时不输出。 */
    emit_base_macro(ctx, out, l2c_is_vararg ? 0 : (int)ctx->reg_k[id]);

    fprintf(out, "int proto%d(lua_State *L) {\n", id);
    if (ctx->reaction) {
        fprintf(out, "    l2c_react_tick();\n");   /* R2 检查点：proto 入口（高频路径，栈与检测点无关联） */
    }
    fprintf(out, "    CClosure *cl = clCvalue(s2v(L->ci->func.p));\n");
    fprintf(out, "#undef L2C_CAP\n");
    fprintf(out, "#define L2C_CAP P%d_CAP\n", id);
    fprintf(out, "    (void)cl; (void)L;\n");

    /* precallC 只给 C 函数留 LUA_MINSTACK(20) 个槽，但本函数按
       maxstacksize 使用寄存器。超出 20 的部分会落在 ci->top 之上，
       e_CALL 的 unbox 临时区正好从那里开始，子函数帧就会冲掉
       R(A) 之后的 captured 槽位（cell 引用被覆盖成普通值）。
       这里把 ci->top 一次性撑到 maxstacksize，让临时区真正避开寄存器区。 */
    fprintf(out, "    if (L->ci->top.p < L2C_BASE(L) + %d) {\n", (int)p->maxstacksize);
    if (ctx->reg_shuffle && !l2c_is_vararg) {
        /* F1：帧整体上移 K 槽，栈空间与 ci->top 同步加大 */
        fprintf(out, "        luaD_checkstack(L, %d);\n", (int)p->maxstacksize + (int)ctx->reg_k[id]);
    } else {
        fprintf(out, "        luaD_checkstack(L, %d);\n", (int)p->maxstacksize);
    }
    fprintf(out, "        L->ci->top.p = L2C_BASE(L) + %d;\n", (int)p->maxstacksize);
    fprintf(out, "    }\n");

    /* F1：非 vararg 入口把入参整体上移到平移后的逻辑槽（降序拷贝，
       源区间严格低于目标区间，不会自覆）。vararg 的入口保持原生布局，
       平移由 OP_VARARGPREP → l2c_adjustvarargs 完成。 */
    if (ctx->reg_shuffle && !l2c_is_vararg) {
        int rk = (int)ctx->reg_k[id];
        if (rk > 0) {
            fprintf(out, "    { int l2c_na = cast_int(L->top.p - (L->ci->func.p + 1));\n");
            fprintf(out, "      if (l2c_na > 0) { int l2c_j;\n");
            fprintf(out, "        luaD_checkstack(L, %d);\n", rk);
            fprintf(out, "        for (l2c_j = l2c_na - 1; l2c_j >= 0; l2c_j--)\n");
            fprintf(out, "          setobj2s(L, L->ci->func.p + 1 + %d + l2c_j, s2v(L->ci->func.p + 1 + l2c_j)); }\n", rk);
            fprintf(out, "      L->top.p = L->ci->func.p + 1 + %d + l2c_na;\n", rk);
            fprintf(out, "      if (L->ci->top.p < L->top.p) L->ci->top.p = L->top.p; }\n");
        }
    }

    /* 补齐缺失的形参。luaD_precall 的 LUA_VLCL 分支会替 Lua 函数把
       narg 之后的形参槽 setnilvalue；AOT 的 protoN 是 C 闭包，走 precallC，
       那条补 nil 的循环不存在，缺失的形参槽留着上一条指令的残留值。
       后果不是崩溃而是静默错值：local function f(a, b) 里 b 读到调用方
       R(A+2) 位置的旧内容（实测 GlassAB2 的 loadCls 把 env 读成了上一个
       envO，于是所有 import 都往同一个表里绑，短名冲突才炸出来）。 */
    if (p->numparams > 0) {
        fprintf(out, "    { int n = cast_int(L->top.p - L2C_BASE(L));\n");
        fprintf(out, "      if (n < %d) {\n", (int)p->numparams);
        fprintf(out, "        for (; n < %d; n++) setnilvalue(s2v(L2C_BASE(L) + n));\n",
                (int)p->numparams);
        fprintf(out, "        L->top.p = L2C_BASE(L) + %d;\n", (int)p->numparams);
        fprintf(out, "      } }\n");
    }

    /* 主 chunk 的 OP_VARARGPREP 会移动 ci->func（base 变），
       装箱必须推迟到它之后由 e_VARARGPREP 生成，否则 cell 留在旧 base。 */
    if (p->sizecode == 0 || GET_OPCODE(p->code[0]) != OP_VARARGPREP) {
        emit_cell_box(out, ctx, id);
    }
    fprintf(out, "    return proto%d_impl(L, 0);\n", id);
    fprintf(out, "}\n\n");

    /* F1：vararg 的 entry 用 identity 宏，进入 impl（VARARGPREP 之后）切到平移布局。 */
    if (ctx->reg_shuffle && l2c_is_vararg) {
        emit_base_macro(ctx, out, (int)ctx->reg_k[id]);
    }

    /* ---------------- 指令体 ---------------- */
    fprintf(out, "static int proto%d_impl(lua_State *L, int l2c_entry) {\n", id);
    fprintf(out, "    CClosure *cl = clCvalue(s2v(L->ci->func.p));\n");
    fprintf(out, "#undef L2C_CAP\n");
    fprintf(out, "#define L2C_CAP P%d_CAP\n", id);
    fprintf(out, "    (void)cl; (void)L;\n");
    /* 每 proto 的发射形态（强度档由 flatten 取值 + 热侧策略决定）：
       0 = 原样（与 base 逐字节一致：只有 l2c_entry 恢复 switch + 原块序）
       1 = 状态机（emit_flat：基本块洗牌 + for(;;) switch 派发）
       2 = 块洗牌（emit_shuffled：保留标签/goto，只乱物理序 + 显式 fallthrough） */
    {
        int flat_mode;
        if (!ctx->flatten) {
            /* 无平坦化：仅 --block-shuffle 时全 proto 洗牌，否则原样（base） */
            flat_mode = ctx->block_shuffle ? 2 : 0;
        } else if (ctx->flatten == 1) {
            flat_mode = 1;                    /* --flatten：全量状态机（调试/极端场景） */
        } else if (ctx->flatten == 2) {
            flat_mode = proto_has_backedge(p) ? 2 : 1;   /* hybrid：热洗牌 / 冷平坦化 */
        } else {
            /* E2 selective：冷 proto 平坦化；热/过小 proto 走 --flatten-hot 策略
               （默认 shuffle = 与 hybrid 同强度，保证 full_cff ⊇ hybrid_cff；
                 asis = 原样发射，产物与 base 逐字节一致，用于证明热侧零改写） */
            flat_mode = flatten_cold_selected(ctx, p, id) ? 1
                        : (ctx->flatten_hot_asis ? 0 : 2);
        }
        if (flat_mode != 0) {
            FILE *tmp = tmpfile();
            long sz;
            char *buf;

            if (!tmp) { fprintf(stderr, "lua2c: flatten: tmpfile 失败\n"); exit(1); }
            ctx->out = tmp;
            emit_blocks(ctx, p, id);
            ctx->out = out;
            if (fflush(tmp) != 0 || fseek(tmp, 0, SEEK_END) != 0 || (sz = ftell(tmp)) <= 0 ||
                fseek(tmp, 0, SEEK_SET) != 0) {
                fprintf(stderr, "lua2c: flatten: 块序列回读失败\n");
                exit(1);
            }
            buf = (char *) malloc((size_t) sz + 1);
            if (!buf) { fprintf(stderr, "lua2c: OOM flatten\n"); exit(1); }
            if (fread(buf, 1, (size_t) sz, tmp) != (size_t) sz) {
                fprintf(stderr, "lua2c: flatten: 块序列读取不完整\n");
                exit(1);
            }
            buf[sz] = '\0';
            fclose(tmp);
            if (flat_mode == 1) {
                emit_flat(ctx, p, id, buf, (size_t) sz);
                ctx->flat_cold_n++;
            } else {
                emit_shuffled(ctx, p, id, buf, (size_t) sz);
                ctx->flat_shuf_n++;
            }
            free(buf);
        } else {
            /* flat_mode == 0：热 proto 原样发射（selective + --flatten-hot=asis）。
               与 base 同一代码路径：恢复 switch + 原块序，逐字节一致。 */
            ctx->flat_asis_n++;
            fprintf(out, "    switch (l2c_entry) {\n");
            for (int i = 0; i < p->sizecode; i++) {
                OpCode op = GET_OPCODE(p->code[i]);
                if (op == OP_CALL) {
                    fprintf(out, "      case %d: goto L_%d;\n", i + 1, i + 1);
                } else if (op == OP_TAILCALL) {
                    if (!call_is_slow(ctx, p, i)) {
                        fprintf(out, "      case %d: goto L_%d_cf;\n", -(i + 1), i);
                    }
                } else if (op == OP_TFORCALL) {
                    if (call_is_slow(ctx, p, i)) {
                        fprintf(out, "      case %d: goto L_%d;\n", i + 1, i + 1);
                    } else {
                        fprintf(out, "      case %d: goto L_%d_cf;\n", -(i + 1), i);
                    }
                }
            }
            fprintf(out, "      default: break;\n    }\n");
            emit_blocks(ctx, p, id);
        }
    }
    fprintf(out, "}\n\n");

    /* ---------------- 快路径共享续体 ---------------- */
    fprintf(out, "static int proto%d_k(lua_State *L, int status, lua_KContext ctx) {\n", id);
    fprintf(out, "    (void)status;\n");
    fprintf(out, "    return proto%d_impl(L, (int)ctx);\n", id);
    fprintf(out, "}\n\n");

    /* 尾调用 trampoline 的 yield 续体（--tail-tramp）：尾调用直调期间
       thread 被挂起时由 luaD_callnoyield→finishCcall 唤醒后从此续体恢复
       （lua_callk 同款机制）。作用：按当前 CallInfo 重算「被调函数结果
       个数」并原样交回 —— 正好完成 finishCcall 需要的 poscall 上报。
       status 原样透传（finishpcallk 依赖原状态做错误恢复）。 */
    for (int i = 0; i < p->sizecode; i++) {
        OpCode op2 = GET_OPCODE(p->code[i]);
        int c2;
        if (op2 != OP_TAILCALL || call_is_slow(ctx, p, i)) {
            continue;
        }
        c2 = GETARG_C(p->code[i]);
        fprintf(out, "static int proto%d_tk%d(lua_State *L, int status, lua_KContext o) {\n",
                id, i);
        fprintf(out, "#undef L2C_CAP\n");
        fprintf(out, "#define L2C_CAP P%d_CAP\n", id);
        fprintf(out, "    StkId f = restorestack(L, (ptrdiff_t)o);\n");
        fprintf(out, "    (void)status;\n");
        fprintf(out, "    { int n = cast_int(L->top.p - f);\n");
        if (c2 != 0) {
            fprintf(out, "      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
        }
        fprintf(out, "      return n; }\n");
        fprintf(out, "}\n\n");
    }

    /* ---------------- 慢路径专用续体 ---------------- */
    for (int i = 0; i < p->sizecode; i++) {
        Instruction ins = p->code[i];
        OpCode op = GET_OPCODE(ins);
        int a = GETARG_A(ins);
        int c = GETARG_C(ins);
        if ((op != OP_CALL && op != OP_TAILCALL && op != OP_TFORCALL) ||
            !call_is_slow(ctx, p, i)) {
            continue;
        }
        fprintf(out, "static int proto%d_sc%d(lua_State *L, int status, lua_KContext o) {\n",
                id, i);
        fprintf(out, "#undef L2C_CAP\n");
        fprintf(out, "#define L2C_CAP P%d_CAP\n", id);
        fprintf(out, "    StkId f = restorestack(L, (ptrdiff_t)o);\n");
        fprintf(out, "    (void)status;\n");
        if (op == OP_TAILCALL) {
            /* 尾调用：结果个数运行期才知道，直接交回去 */
            fprintf(out, "    { int n = cast_int(L->top.p - f);\n");
            if (c != 0) {
                fprintf(out, "      L->ci->func.p -= L->ci->u.c.old_errfunc;\n");
            }
            fprintf(out, "      return n; }\n");
        } else {
            int nres = (op == OP_CALL) ? (c - 1) : c;
            int dst = (op == OP_CALL) ? a : (a + 4);
            fprintf(out, "    int nr, k;\n");
            fprintf(out, "    nr = (%d == LUA_MULTRET) ? cast_int(L->top.p - f) : %d;\n",
                    nres, nres);
            fprintf(out, "    for (k = 0; k < nr; k++) L2C_WR(%d + k, s2v(f + k));\n", dst);
            if (op == OP_CALL) {
                /* 结果已搬到 R(A)..R(A+nr-1)：top 必须停在 R(A)+nr，
                   B==0 的下一条 OP_CALL 靠 top 算参数个数 */
                fprintf(out, "    L->top.p = L2C_BASE(L) + %d + nr;\n", a);
            } else {
                fprintf(out, "    L->top.p = L->ci->top.p;\n");
            }
            fprintf(out, "    return proto%d_impl(L, %d);\n", id, i + 1);
        }
        fprintf(out, "}\n\n");
    }
}

/* 每个 TU 都要同一套头；抽出来避免驱动器和 proto 文件漂移。 */
static void emit_includes2(FILE *out, int reaction);
/* W1/W2 include 发射开关：main 在 CLI 解析后、codegen_init 前经
   codegen_set_emit_flags 设置（codegen_init 会 memset ctx，不能走 ctx）。 */
static int l2c_emit_vault_inc;
static int l2c_emit_scrub_inc;
/* F-GD guard 检测多样化：同理在 codegen_init 前设好（include 在 codegen_init
   里发射，此时 ctx 尚未填充）。关闭态零发射 → 产物逐字节一致。 */
static int l2c_emit_gd_on;
static unsigned long long l2c_emit_gd_seed;
static int l2c_emit_gd_mask;
void codegen_set_guard_div(int on, unsigned long long seed, int mask) {
    l2c_emit_gd_on = on;
    l2c_emit_gd_seed = seed;
    l2c_emit_gd_mask = mask;
}
/* P0-6 --gs-ext：tracefs 扩展段进池的开态声明必须先于 inline_rt.h 发射
   （枚举含 EXT 段才与池尾追加条数一致）；关闭态零发射 → 产物逐字节一致。 */
static int l2c_emit_gsext_on;
void codegen_set_gs_ext(int on) {
    l2c_emit_gsext_on = on;
}
/* P2-B --scrub-vmp-str：per-build 编码池头必须先于 inline_rt.h 发射
   （宏覆盖默认字面量）；关闭态零发射 → 产物逐字节一致。 */
static int l2c_emit_vstr_inc;
void codegen_set_scrub_vmp_str(int on) {
    l2c_emit_vstr_inc = on;
}
void codegen_set_emit_flags(int vault, int scrub) {
    l2c_emit_vault_inc = vault;
    l2c_emit_scrub_inc = scrub;
}
/* 兼容包装：无 ctx 上下文的调用点（r0 无 reaction → 不需 extern 宏） */
static void emit_includes(FILE *out) { emit_includes2(out, 0); }
/* reaction 的 extern 化改由编译期 -DL2C_REACTION_EXTERN 控制（codegen_init 会
   memset ctx，CLI 传参必须在其后赋值，届时 include 已发射完毕）。 */
static void emit_includes2(FILE *out, int reaction) {
    (void)reaction;
    fprintf(out, "/* generated by lua2c poc - do not edit */\n");
    fprintf(out, "#define L2C_GS_EXTERNAL 1\n");
    /* P0-6：--gs-ext 时 tracefs 扩展段声明先于 inline_rt.h（x-macro 枚举并入
       EXT 段，与池尾追加条目数一致；TU 文件同发射保证多 CU 枚举一致）。
       关闭态不发射 → 产物文本与旧版逐字节一致。 */
    if (l2c_emit_gsext_on) {
        fprintf(out, "#ifndef L2C_GS_EXT\n#define L2C_GS_EXT 1\n#endif\n");
    }
    /* W2：scrub 开启时随机名定义必须先于 inline_rt.h（宏覆盖默认字面量）。
       关闭态不发射 → 产物文本与旧版逐字节一致。 */
    if (l2c_emit_scrub_inc) {
        fprintf(out, "#include \"l2c_scrubnames.h\"\n");
    }
    /* F-GD guard 检测多样化：per-build 子种子选形宏必须先于 inline_rt.h 发射
       （变体实现按宏选择编译）；关闭态零发射 → 产物逐字节一致。
       检查执行序也由这里派生（init/hook/frida/emu 的排列号），因此同项目
       不同种子的构建在 app.c 头部即呈现不同变体组合。 */
    if (l2c_emit_gd_on) {
        fprintf(out, "#ifndef L2C_GUARD_DIV\n#define L2C_GUARD_DIV 1\n#endif\n");
        if (l2c_emit_gd_mask & 1) {
            fprintf(out, "#define L2C_GD_DBG_SEL %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.debug") % 3u));
        }
        if (l2c_emit_gd_mask & 2) {
            fprintf(out, "#define L2C_GD_FRIDA_ORD %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.frida") % 6u));
        }
        if (l2c_emit_gd_mask & 4) {
            fprintf(out, "#define L2C_GD_SIG_SEL %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.sig") % 2u));
        }
        if (l2c_emit_gd_mask & 16) {
            fprintf(out, "#define L2C_GD_EMU_ORD %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.emu") % 6u));
            fprintf(out, "#define L2C_GD_EMU_VAR %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.emuv") % 2u));
        }
        if (l2c_emit_gd_mask & 32) {
            fprintf(out, "#define L2C_GD_HOOK_ORD %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.hook") % 2u));
        }
        if (l2c_emit_gd_mask & (1 | 2 | 16 | 32)) {
            fprintf(out, "#define L2C_GD_INIT_ORD %d\n",
                    (int)(l2c_subseed(l2c_emit_gd_seed, "guard.var.init") % 24u));
        }
    }
    fprintf(out, "#include <math.h>\n");
    fprintf(out, "#include <stdlib.h>\n");
    fprintf(out, "#include <string.h>\n");
    fprintf(out, "#include \"lua.h\"\n");
    fprintf(out, "#include \"lauxlib.h\"\n");
    fprintf(out, "#include \"lobject.h\"\n");
    fprintf(out, "#include \"lstate.h\"\n");
    fprintf(out, "#include \"ltm.h\"\n");
    fprintf(out, "#include \"lgc.h\"\n");
    fprintf(out, "#include \"lstring.h\"\n");
    fprintf(out, "#include \"ltable.h\"\n");
    fprintf(out, "#include \"ldo.h\"\n");
    fprintf(out, "#include \"lvm.h\"\n");
    fprintf(out, "#include \"lfunc.h\"\n");
    /* P2-B：--scrub-vmp-str 开态先 include 池头（宏覆盖 inline_rt.h 默认字面量；
       lua_pushstring 等依赖 lua.h，故排在标准头之后）。关闭态零发射。 */
    if (l2c_emit_vstr_inc) {
        fprintf(out, "#include \"l2c_vstr.h\"\n");
    }
    fprintf(out, "#include \"inline_rt.h\"\n\n");
    /* W1：vault 运行期实现（全 static；vault 关闭时不发射 → 产物逐字节不变）。
       必须在 inline_rt.h 之后：依赖 _l2c_traced / l2c_react_on_hit / l2c_fnv1a64 /
       l2c_guard_log。 */
    if (l2c_emit_vault_inc) {
        fprintf(out, "#include \"vault.h\"\n\n");
    }
}

int codegen_init(CodegenCtx *ctx, const char *path) {
    const char *slash;

    memset(ctx, 0, sizeof(*ctx));
    ctx->out = fopen(path, "w");
    if (!ctx->out) {
        return -1;
    }
    snprintf(ctx->out_path, sizeof(ctx->out_path), "%s", path);

    /* 拆出目录与基名：out_dir 用来生成 app_proto_<id>.c，
       out_base 做文件名前缀。两者都不进 CMake 哈希键（只有 -D 参数进），
       所以换项目不会触发全量重编。 */
    slash = strrchr(path, '/');
    if (slash == NULL) {
        snprintf(ctx->out_dir, sizeof(ctx->out_dir), ".");
        snprintf(ctx->out_base, sizeof(ctx->out_base), "%s", path);
    } else {
        size_t dirlen = (size_t)(slash - path);
        if (dirlen >= sizeof(ctx->out_dir)) {
            dirlen = sizeof(ctx->out_dir) - 1;
        }
        memcpy(ctx->out_dir, path, dirlen);
        ctx->out_dir[dirlen] = '\0';
        snprintf(ctx->out_base, sizeof(ctx->out_base), "%s", slash + 1);
    }
    {
        char *dot = strrchr(ctx->out_base, '.');
        if (dot != NULL) {
            *dot = '\0';
        }
    }

    emit_includes2(ctx->out, ctx->reaction);
    return 0;
}

void codegen_add_module(CodegenCtx *ctx, const char *name, const char *path, Proto *p) {
    L2CModule *m;

    if (!ctx->out || !p) {
        return;
    }
    if (ctx->module_count >= LUA2C_MAX_MODULES) {
        fprintf(stderr, "lua2c: 模块数超过上限 %d\n", LUA2C_MAX_MODULES);
        exit(1);
    }
    if (ctx->proto_count >= LUA2C_MAX_PROTOS) {
        fprintf(stderr, "lua2c: Proto 数超过上限 %d\n", LUA2C_MAX_PROTOS);
        exit(1);
    }

    /* 只收集，不生成：所有模块先登记完，常量的锚定才能在 luaopen_app 里
       一次性做完全部模块（否则后登记模块的字符串会没人钉住）。 */
    m = &ctx->modules[ctx->module_count];
    snprintf(m->name, sizeof(m->name), "%s", (name != NULL) ? name : "");
    snprintf(m->path, sizeof(m->path), "%s", (path != NULL) ? path : "");
    m->first = ctx->proto_count;
    collect(ctx, p);
    m->count = ctx->proto_count - m->first;
    ctx->module_count++;
}

/* ==================== 标识符重命名（--rename-idents，仅 high 档）==================== */

/* 框架约定标识符白名单：标准库全局 + androlua 框架 + loadlayout 属性名。
   这些名字是 AOT 模块与HOST_APP本体/loadlayout 的跨边界契约，重命名会破坏
   require/控件类型/布局属性查找。字符串字面量（LOADK 数据）不在白名单，
   但也不会被重命名——重命名只作用于表访问指令（GETTABUP/SETTABUP/
   GETFIELD/SETFIELD/SELF）引用的 key 常量。 */
static const char *ident_whitelist[] = {
"AlertDialog", "AndroidR", "AppCompatCheckBox", "AppCompatImageView", "AppCompatTextView",
    "BOLD_ITALIC", "Bitmap", "BitmapFactory", "Build", "Builder",
    "Bundle", "Button", "CLAMP", "CameraCharacteristics", "Canvas",
    "CardView", "CheckBox", "Chronometer", "Color", "ColorStateList",
    "ContentFrameLayout", "Context", "ContextThemeWrapper", "DARK", "DatePicker",
    "Dialog", "DiskCacheStrategy", "Drawable", "EditText", "FrameLayout",
    "GONE", "Glide", "GradientDrawable", "GridView", "HorizontalScrollView",
    "IME_ACTION_DONE", "IME_ACTION_GO", "IME_ACTION_NEXT", "IME_ACTION_NONE", "IME_ACTION_PREVIOUS",
    "IME_ACTION_SEARCH", "IME_ACTION_SEND", "IME_ACTION_UNSPECIFIED", "INVISIBLE", "ImageButton",
    "ImageView", "InsetPadding", "Intent", "LENGTH_LONG", "LENGTH_SHORT",
    "LIGHT", "LayoutHelperC", "LayoutParams", "LinearLayout", "LinearLayoutCompat",
    "ListView", "LoadingIndicator", "LuaActivity", "LuaBitmapDrawable", "MaterialButton",
    "MaterialCardView", "MaterialColors", "MaterialR", "MaterialSplitButton", "MaterialSwitch",
    "Menu", "MenuItem", "NO_PROXY", "NineBitmapDrawable", "NumberPicker",
    "Paint", "PopupWindow", "ProgressBar", "R", "RELATIVE_TO_PARENT",
    "RELATIVE_TO_SELF", "RELEASE", "RadioButton", "RadioGroup", "RatingBar",
    "RecyclerView", "RelativeLayout", "RequestOptions", "Resource", "Resources",
    "SDK_INT", "ScaleType", "ScrollView", "Secure", "SeekBar",
    "ShapeDrawable", "SharedPreferences", "Space", "Spinner", "StateListDrawable",
    "String", "SurfaceView", "Switch", "THIRD_PARTY_WIDGET_SUPPORT", "TYPE_CLASS_NUMBER",
    "TYPE_CLASS_PHONE", "TYPE_CLASS_TEXT", "TYPE_TEXT_VARIATION_EMAIL_ADDRESS", "TYPE_TEXT_VARIATION_PASSWORD", "TYPE_TEXT_VARIATION_VISIBLE_PASSWORD",
    "TabLayout", "TextInputEditText", "TextInputLayout", "TextView", "TextureView",
    "TimePicker", "Toast", "TooltipCompat", "TruncateAt", "Typeface",
    "VERSION", "VISIBLE", "VideoView", "View", "ViewGroup",
    "ViewPager", "WebView", "_G", "_VERSION", "__alynum__",
    "__class", "abc", "abs", "acos", "actionDone",
    "actionGo", "actionNext", "actionNone", "actionPrevious", "actionSearch",
    "actionSend", "actionUnspecified", "activity", "adapter", "addListener",
    "addRule", "addTextChangedListener", "addView", "afterTextChanged", "all",
    "android", "appbar_scrolling_view_behavior", "apply", "arg", "arshift",
    "asin", "assert", "astable", "atan", "attr",
    "auto", "autoLink", "axis_clip", "axis_pull_after", "axis_pull_before",
    "axis_specified", "axis_x_shift", "axis_y_shift", "backdrop", "background",
    "backgroundColor", "band", "behav", "bindClass", "bit32",
    "clear", "coding", "createArray", "createProxy", "itemView", "loadLib", "new", "override",
    "TYPE", "SIZE", "BYTES", "MIN_VALUE", "MAX_VALUE",
    "body", "bytes", "code", "header", "headers", "isSuccessful", "message",
    "bnot", "bor", "bottom", "bottomToBottom", "bottomToTop",
    "bottom_sheet_behavior", "boxBackgroundColor", "boxBackgroundMode", "boxCornerRadius", "boxStrokeColor",
    "boxStrokeWidth", "boxStrokeWidthFocused", "btest", "bxor", "byte",
    "cardBackgroundColor", "cardElevation", "ceil", "center", "centerCrop",
    "centerInside", "center_horizontal", "center_vertical", "cf", "cfield",
    "char", "charpattern", "checkSelfPermission", "class", "classes",
    "clip_horizontal", "clip_vertical", "clock", "close", "codepoint",
    "codes", "collectgarbage", "compareTo", "concat", "config",
    "coroutine", "cos", "cpath", "create", "createBlurEffect",
    "createFromFile", "createFromPath", "createNewFile", "date", "datetime",
    "dcache", "debug", "deg", "density", "difftime",
    "display_clip_horizontal", "display_clip_vertical", "dofile", "dp", "drawingCacheQuality",
    "dump", "elevation", "ellipsize", "email", "end",
    "endToEnd", "endToStart", "enterAlways", "enterAlwaysCollapsed", "enum",
    "equals", "error", "exclude", "execute", "exit",
    "exitUntilCollapsed", "exp", "extract", "fab_transformation_scrim_behavior", "fab_transformation_sheet_behavior",
    "false", "fill", "fill_horizontal", "fill_parent", "fill_vertical",
    "find", "finish", "fitCenter", "fitEnd", "fitStart",
    "fitXY", "fitsSystemWindows", "flagForceAscii", "flagNavigateNext", "flagNavigatePrevious",
    "flagNoAccessoryAction", "flagNoEnterAction", "flagNoExtractUi", "flagNoFullscreen", "floor",
    "flush", "fmod", "format", "generateViewId", "getActiveNetwork",
    "getApplication", "getApplicationInfo", "getBackground", "getCameraCharacteristics", "getCameraIdList",
    "getConfiguration", "getContentResolver", "getContext", "getCurrentWebViewPackage", "getDataDirectory",
    "getDecorView", "getDisplayMetrics", "getDrawable", "getError", "getExternalFilesDir",
    "getExternalStorageDirectory", "getHeight", "getHttpProxy", "getId", "getIdentifier",
    "getInstalledApplications", "getInstance", "getInterface", "getItemCount", "getLayoutParams",
    "getLinkProperties", "getLuaDir", "getNavBarH", "getNetworkCapabilities", "getPackageManager",
    "getPackageName", "getPaint", "getParent", "getPath", "getResourceId",
    "getResources", "getRoutes", "getString", "getStrokeColor", "getStrokeWidth",
    "getSystemService", "getTag", "getText", "getTotalBytes", "getWidth",
    "getWindow", "getenv", "getfenv", "gethook", "getinfo",
    "getlocal", "getmetatable", "getregistry", "getupvalue", "glassview",
    "gmatch", "gone", "grav", "gravity", "gsub",
    "h", "hardware", "hasSystemFeature", "hashCode", "heightPixels",
    "hide_bottom_view_on_scroll_behavior", "high", "hint", "hintTextColor", "horizontal",
    "horizontal_gravity_mask", "huge", "iconGravity", "iconTint", "id",
    "imeOptions", "import", "importantForAccessibility", "in", "inherit",
    "input", "inputType", "insert", "insideInset", "insideOverlay",
    "instanceof", "invisible", "io", "ipairs", "isAPPListCheat",
    "isActive", "isAllGranted", "isDark", "isDefaultRoute", "isDirectory",
    "isExternalStorageManager", "isFile", "isFinishing", "isFrame", "isHooked",
    "isOffline", "isOldAndroid", "isRooted", "isSupport", "isTablet",
    "isUsedGrabTool", "isVM", "isVersionChanged", "isyieldable", "layerType",
    "layout", "layoutDirection", "layout_", "layout_above", "layout_alignBaseline",
    "layout_alignBottom", "layout_alignEnd", "layout_alignLeft", "layout_alignParentBottom", "layout_alignParentEnd",
    "layout_alignParentLeft", "layout_alignParentRight", "layout_alignParentStart", "layout_alignParentTop", "layout_alignRight",
    "layout_alignStart", "layout_alignTop", "layout_alignWithParentIfMissing", "layout_anchor", "layout_behavior",
    "layout_below", "layout_centerHorizontal", "layout_centerInParent", "layout_centerVertical", "layout_collapseMode",
    "layout_collapseParallaxMultiplier", "layout_constraintBottom_toBottomOf", "layout_constraintBottom_toTopOf", "layout_constraintEnd_toEndOf", "layout_constraintEnd_toStartOf",
    "layout_constraintLeft_toLeftOf", "layout_constraintLeft_toRightOf", "layout_constraintRight_toLeftOf", "layout_constraintRight_toRightOf", "layout_constraintStart_toEndOf",
    "layout_constraintStart_toStartOf", "layout_constraintTop_toBottomOf", "layout_constraintTop_toTopOf", "layout_gravity", "layout_height",
    "layout_margin", "layout_marginBottom", "layout_marginEnd", "layout_marginHorizontal", "layout_marginLeft",
    "layout_marginRight", "layout_marginStart", "layout_marginTop", "layout_marginVertical", "layout_scrollFlags",
    "layout_toEndOf", "layout_toLeftOf", "layout_toRightOf", "layout_toStartOf", "layout_weight",
    "layout_width", "left", "leftToLeft", "leftToRight", "len",
    "lines", "liquidbottomnavigation", "liquidbottomtabs", "liquidcheckbox", "liquidglass",
    "liquidprogressindicator", "liquidradiobutton", "liquidslider", "liquidswitch", "lj",
    "load", "loadUrl", "loaded", "loadfile", "loadlayout",
    "loadlayout_native", "loadlib", "locale", "log", "low",
    "lower", "lp", "lrotate", "lshift", "ltr",
    "luadir", "luajava", "m", "makeText", "map",
    "match", "match_parent", "math", "matrix", "max",
    "maxinteger", "min", "minHeight", "minWidth", "mininteger",
    "mm", "modf", "module", "move", "newActivity",
    "newArray", "newBuilder", "newCall", "newInstance", "newproxy",
    "next", "nil", "no", "noScroll", "no_gravity",
    "none", "normal", "number", "numberDecimal", "numberPassword",
    "numberSigned", "obtainStyledAttributes", "offset", "onActivityResult", "onAnimationEnd",
    "onBackPressed", "onBindViewHolder", "onClick", "onCreate", "onCreateViewHolder",
    "onDestroy", "onDismiss", "onEnd", "onFailure", "onKeyDown",
    "onLongClick", "onNewIntent", "onPause", "onPrimary", "onResponse",
    "onRestart", "onResult", "onResume", "onStart", "onStop",
    "onSurface", "onSurface2", "onSurface3", "onTick", "onTouch",
    "onVersionChanged", "open", "orientation", "os", "output",
    "outsideInset", "outsideOverlay", "pack", "package", "padding",
    "paddingBottom", "paddingEnd", "paddingHorizontal", "paddingLeft", "paddingRight",
    "paddingStart", "paddingTop", "paddingVertical", "pairs", "parallax",
    "parent", "parse", "parseColor", "password", "path",
    "pcall", "phon", "phone", "pi", "pin",
    "popen", "preload", "print", "pt", "px",
    "rad", "radius", "random", "randomseed", "rawequal",
    "rawget", "rawlen", "rawset", "read", "relative_horizontal_gravity_mask",
    "relative_layout_direction", "remove", "removeAllViews", "rename", "rep",
    "replace", "requestFocus", "requestPermissions", "require", "resume",
    "reverse", "right", "rightToLeft", "rightToRight", "rippleColor",
    "rrotate", "rshift", "rtl", "rule", "runOnUiThread",
    "running", "scaleType", "scaledDensity", "scroll", "scrollbarStyle",
    "sd", "searchers", "searchpath", "select", "self",
    "setAdapter", "setAllCorners", "setAnchorId", "setAutoLinkMask", "setBackground",
    "setBackgroundColor", "setBackgroundDrawable", "setBackgroundResource", "setBackgroundTintList", "setBehavior",
    "setBoxBackgroundColor", "setBoxBackgroundMode", "setBoxCornerRadii", "setBoxStrokeColor", "setBoxStrokeWidth",
    "setBoxStrokeWidthFocused", "setButtonTintList", "setCardBackgroundColor", "setCardElevation", "setCollapseMode",
    "setColor", "setColorFilter", "setContentView", "setCornerRadii", "setCornerRadius",
    "setDrawingCacheQuality", "setElevation", "setEllipsize", "setEmojiCompatEnabled", "setError",
    "setErrorEnabled", "setFakeBoldText", "setFillColor", "setFilters", "setGravity",
    "setHighlightColor", "setHint", "setHintTextColor", "setIconGravity", "setIconTint",
    "setId", "setImageBitmap", "setImageDrawable", "setImageResource", "setImeOptions",
    "setImportantForAccessibility", "setIndicatorColor", "setInputType", "setInterpolator", "setLayerType",
    "setLayoutDirection", "setLayoutManager", "setLayoutParams", "setMarginEnd", "setMarginStart",
    "setMargins", "setMax", "setMinHeight", "setMinWidth", "setMovementMethod",
    "setOnDismissListener", "setOrientation", "setPadding", "setPaddingRelative", "setParallaxMultiplier",
    "setPrivateKey", "setProgress", "setPublicKey", "setRadius", "setRenderEffect",
    "setRippleColor", "setScaleType", "setScrollFlags", "setScrollbarStyle", "setSelection",
    "setShape", "setSpan", "setStroke", "setStrokeColor", "setStrokeWidth",
    "setSubtitle", "setSummary", "setTag", "setText", "setTextAlignment",
    "setTextAppearance", "setTextColor", "setTextIsSelectable", "setTextOff", "setTextOn",
    "setTextSize", "setTheme", "setThumbTintList", "setTintList", "setTitle",
    "setTrackColor", "setTrackTintList", "setTypeface", "setUnderlineText", "setView",
    "setVisibility", "setfenv", "sethook", "setlocal", "setlocale",
    "setmetatable", "setters", "setupvalue", "sin", "size",
    "snap", "snapMargins", "software", "sort", "sp",
    "sqrt", "src", "st", "start", "startActivityForResult",
    "startToEnd", "startToStart", "status", "string", "strokeColor",
    "strokeWidth", "style", "sub", "subtitle", "summary",
    "table", "tag", "tan", "text", "textAlignment",
    "textAppearance", "textAutoComplete", "textAutoCorrect", "textCapCharacters", "textCapSentences",
    "textCapWords", "textCenter", "textColor", "textEmailAddress", "textEmailSubject",
    "textEnd", "textFilter", "textImeMultiLine", "textLongMessage", "textMultiLine",
    "textNoSuggestions", "textPassword", "textPersonName", "textPhonetic", "textPostalAddress",
    "textShortMessage", "textSize", "textStart", "textStyle", "textTop",
    "textUri", "textVisiblePassword", "textWebEditText", "textWebEmailAddress", "textWebPassword",
    "theme", "this", "time", "title", "tmpfile",
    "tmpname", "toString", "tointeger", "tonumber", "tooltip",
    "top", "topToBottom", "topToTop", "tostring", "traceback",
    "true", "type", "ult", "unit", "unpack",
    "upper", "upvalueid", "upvaluejoin", "url", "utf8",
    "v", "valueOf", "values", "vc", "vertical",
    "vertical_gravity_mask", "viewEnd", "viewId", "viewStart", "visibility",
    "visible", "w", "web", "weight", "widthPixels",
    "wrap", "wrap_content", "write", "xdpi", "xpcall",
    "anim", "animator", "array", "bool", "color",
    "dimen", "drawable", "fade_in", "fade_out", "fraction",
    "integer", "interpolator", "menu", "mipmap", "plurals",
    "raw", "selectableItemBackground", "state_checked", "transition", "xml",
    "yes", "yield",
    NULL
};

static int ident_is_whitelisted(const char *name) {
    for (int i = 0; ident_whitelist[i] != NULL; i++) {
        if (strcmp(name, ident_whitelist[i]) == 0) return 1;
    }
    return 0;
}

/* 随机名映射：数组 + 线性查找（编译期一次，规模几百，可接受）。
   orig 指向 TString 内容（GC 已停，Proto 生命周期内有效）。 */
typedef struct {
    const char *orig;
    char renamed[48];
} IdentRename;

static IdentRename *g_renames = NULL;
static int g_rename_count = 0;
static int g_rename_cap = 0;

static const char *ident_lookup(const char *orig) {
    for (int i = 0; i < g_rename_count; i++) {
        if (strcmp(g_renames[i].orig, orig) == 0) return g_renames[i].renamed;
    }
    return NULL;
}

static const char *ident_ensure(const char *orig) {
    const char *r = ident_lookup(orig);
    if (r) return r;
    if (g_rename_count >= g_rename_cap) {
        g_rename_cap = g_rename_cap ? g_rename_cap * 2 : 256;
        g_renames = (IdentRename *) realloc(g_renames, (size_t) g_rename_cap * sizeof(IdentRename));
        if (!g_renames) { fprintf(stderr, "lua2c: OOM rename\n"); exit(1); }
    }
    /* l2c_ 前缀 + 递增：无意义、唯一、与用户标识符冲突概率极低 */
    snprintf(g_renames[g_rename_count].renamed, sizeof(g_renames[g_rename_count].renamed),
             "l2c_%d", g_rename_count);
    g_renames[g_rename_count].orig = orig;
    g_rename_count++;
    return g_renames[g_rename_count - 1].renamed;
}

/* Proto 下标 i 是否属于 .aly 布局模块：布局表里的 key 是 loadlayout 的
   动态扩展属性（behav/rule/cfield 机制，随项目变化），无法静态穷举，
   必须整模块白名单（不重命名）。 */
static int is_aly_proto(CodegenCtx *ctx, int i) {
    int m;
    for (m = 0; m < ctx->module_count; m++) {
        const L2CModule *mod = &ctx->modules[m];
        if (i >= mod->first && i < mod->first + mod->count) {
            size_t len = strlen(mod->path);
            return len >= 4 && strcmp(mod->path + len - 4, ".aly") == 0;
        }
    }
    return 0;
}


/* .aly 布局模块的字符串常量（视图 ID 等）收集：这些字符串在 .aly 里以
   id = "xxx" 等形式存在，运行时由 loadlayout 以原样字符串写入 view 表；
   .lua 侧通过 views.xxx 访问时必须保持原名，否则 loadlayout 注入的键对不上。 */
static char **g_aly_str = NULL;
static int g_aly_str_n = 0;
static int g_aly_str_cap = 0;

static void aly_str_add(const char *s) {
    int i;
    for (i = 0; i < g_aly_str_n; i++) {
        if (strcmp(g_aly_str[i], s) == 0) return;
    }
    if (g_aly_str_n >= g_aly_str_cap) {
        g_aly_str_cap = g_aly_str_cap ? g_aly_str_cap * 2 : 256;
        g_aly_str = (char **) realloc(g_aly_str, (size_t) g_aly_str_cap * sizeof(char *));
        if (!g_aly_str) { fprintf(stderr, "lua2c: OOM aly_str\n"); exit(1); }
    }
    g_aly_str[g_aly_str_n++] = strdup(s);
}

static int is_aly_string(const char *s) {
    int i;
    for (i = 0; i < g_aly_str_n; i++) {
        if (strcmp(g_aly_str[i], s) == 0) return 1;
    }
    return 0;
}

static void collect_aly_strings(CodegenCtx *ctx) {
    int i, j;
    for (i = 0; i < ctx->proto_count; i++) {
        if (!is_aly_proto(ctx, i)) continue;
        {
            Proto *p = ctx->protos[i];
            for (j = 0; j < p->sizek; j++) {
                if (ttisstring(&p->k[j])) {
                    TString *ts = tsvalue(&p->k[j]);
                    const char *s = getstr(ts);
                    if (tsslen(ts) > 0) aly_str_add(s);
                }
            }
        }
    }
}

/* ==================== Java 对象数据流追踪（全程序） ==================== */
/* 识别 luajava.bindClass 的别名、bindClass 调用产生的 JavaClass 对象，
   以及这些 Java 对象的字段/方法访问（含嵌套链式），从而在 --rename-idents
   重命名时跳过框架字段，避免误重命名。类型传播到不动点。 */

enum {
    JT_NONE = 0,
    JT_BINDCLASS = 1,   /* bindClass 函数（luajava.bindClass 或其别名） */
    JT_JAVA = 2         /* Java 对象（JavaClass / 实例 / 字段 / 方法结果） */
};

typedef struct {
    unsigned char *reg;   /* 寄存器槽位类型（流敏感，当前指令前状态） */
    unsigned char *up;    /* upvalue 槽位类型（按位或，不动点累积） */
    unsigned char *reg_at; /* 逐指令寄存器快照：reg_at[pc*nreg + r] = 指令 pc 执行前 r 的类型 */
    int nreg;
    int nup;
} ProtoFlow;

/* 全局变量类型表（跨 proto / 跨模块，_ENV 表的字段） */
typedef struct {
    char name[LUA2C_MODNAME_MAX];
    unsigned char type;
} GlobalFlow;

static ProtoFlow *g_flow = NULL;
static GlobalFlow *g_glob = NULL;
static int g_glob_n = 0;

static int jt_k_is(Proto *p, int kidx, const char *s) {
    if (kidx < 0 || kidx >= p->sizek) return 0;
    if (!ttisstring(&p->k[kidx])) return 0;
    TString *ts = tsvalue(&p->k[kidx]);
    return (int)tsslen(ts) == (int)strlen(s) && memcmp(getstr(ts), s, tsslen(ts)) == 0;
}

static int jt_upv_is_env(Proto *p, int idx) {
    if (idx < 0 || idx >= p->sizeupvalues) return 0;
    TString *nm = p->upvalues[idx].name;
    if (nm == NULL) return 0;
    return (int)tsslen(nm) == 4 && memcmp(getstr(nm), "_ENV", 4) == 0;
}

static int jt_glob_get(const char *name) {
    int i;
    for (i = 0; i < g_glob_n; i++) {
        if (strcmp(g_glob[i].name, name) == 0) return g_glob[i].type;
    }
    return JT_NONE;
}

static void jt_glob_set(const char *name, int type) {
    int i;
    for (i = 0; i < g_glob_n; i++) {
        if (strcmp(g_glob[i].name, name) == 0) { g_glob[i].type |= (unsigned char)type; return; }
    }
    if (g_glob_n >= LUA2C_MAX_PROTOS) return;
    snprintf(g_glob[g_glob_n].name, sizeof(g_glob[g_glob_n].name), "%s", name);
    g_glob[g_glob_n].type = (unsigned char)type;
    g_glob_n++;
}

static int jt_set_reg(ProtoFlow *fl, int r, int type, int *changed) {
    if (r < 0 || r >= fl->nreg) return 0;
    if ((fl->reg[r] & type) == type) return 0;
    fl->reg[r] |= (unsigned char)type;
    if (changed) *changed = 1;
    return 1;
}

static int jt_set_up(ProtoFlow *fl, int u, int type, int *changed) {
    if (u < 0 || u >= fl->nup) return 0;
    if ((fl->up[u] & type) == type) return 0;
    fl->up[u] |= (unsigned char)type;
    if (changed) *changed = 1;
    return 1;
}

/* Proto 指针 -> protos[] 下标（proto_count 很小，线性扫） */
static int jt_proto_index(CodegenCtx *ctx, const Proto *cp) {
    int i;
    for (i = 0; i < ctx->proto_count; i++) {
        if (ctx->protos[i] == cp) return i;
    }
    return -1;
}

/* 单遍传播，返回是否有变化（供不动点迭代） */
static void jt_clr_reg(ProtoFlow *fl, int r) {
    if (r >= 0 && r < fl->nreg) fl->reg[r] = JT_NONE;
}

static void jt_put_reg(ProtoFlow *fl, int r, int type) {
    if (r >= 0 && r < fl->nreg) fl->reg[r] = (unsigned char)type;
}

static int jt_flow_pass(CodegenCtx *ctx) {
    int i, pc, changed = 0;
    for (i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        ProtoFlow *fl = &g_flow[i];
        /* 流敏感：每轮重置寄存器状态。编译器寄存器分配器会在同一函数内复用
           同一寄存器槽给不同变量，若寄存器类型只增不减（不动点累积），复用后会
           误判「CONFIG.APP」这类 Lua 表访问为 Java 字段，导致键名漏重命名。
           upvalue/global 仍为不动点累积（跨 proto 传播）。 */
        memset(fl->reg, 0, (size_t)fl->nreg);
        for (pc = 0; pc < p->sizecode; pc++) {
            Instruction ins = p->code[pc];
            int op = GET_OPCODE(ins);
            int a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
            /* 快照：记录指令 pc 执行前的寄存器状态（供 rename pass 精确判定） */
            if (fl->reg_at) memcpy(fl->reg_at + (size_t)pc * fl->nreg, fl->reg, (size_t)fl->nreg);
            switch (op) {
                case OP_GETTABUP: {
                    /* R[a] = upvalue[b][K[c]]；_ENV 则读全局变量类型 */
                    int t;
                    if (jt_upv_is_env(p, b)) {
                        t = jt_glob_get(getstr(tsvalue(&p->k[c])));
                    } else {
                        t = fl->up[b];
                    }
                    jt_put_reg(fl, a, t);
                    break;
                }
                case OP_GETFIELD: {
                    /* R[a] = R[b][K[c]] */
                    int t = JT_NONE;
                    if (jt_k_is(p, c, "bindClass") && pc > 0) {
                        Instruction prev = p->code[pc - 1];
                        if (GET_OPCODE(prev) == OP_GETTABUP
                            && GETARG_A(prev) == b
                            && jt_k_is(p, GETARG_C(prev), "luajava")) {
                            t = JT_BINDCLASS;
                        }
                    }
                    if (t == JT_NONE && (fl->reg[b] & JT_JAVA)) t = JT_JAVA;
                    jt_put_reg(fl, a, t);
                    break;
                }
                case OP_GETTABLE: {
                    jt_put_reg(fl, a, fl->reg[b]);
                    break;
                }
                case OP_GETI: {
                    jt_put_reg(fl, a, fl->reg[b]);
                    break;
                }
                case OP_GETVARG: {
                    jt_put_reg(fl, a, fl->reg[b]);
                    break;
                }
                case OP_SELF: {
                    unsigned char t = fl->reg[b];
                    jt_put_reg(fl, a, t);
                    jt_put_reg(fl, a + 1, t);
                    break;
                }
                case OP_MOVE: {
                    jt_put_reg(fl, a, fl->reg[b]);
                    break;
                }
                case OP_GETUPVAL: {
                    jt_put_reg(fl, a, fl->up[b]);
                    break;
                }
                case OP_SETUPVAL: {
                    if (fl->reg[a] & JT_JAVA) jt_set_up(fl, b, JT_JAVA, &changed);
                    if (fl->reg[a] & JT_BINDCLASS) jt_set_up(fl, b, JT_BINDCLASS, &changed);
                    break;
                }
                case OP_CLOSURE: {
                    Proto *cp = p->p[GETARG_Bx(ins)];
                    int cidx = jt_proto_index(ctx, cp);
                    jt_clr_reg(fl, a);  /* closure 本身是 Lua 函数，非 Java */
                    if (cidx >= 0) {
                        int u;
                        for (u = 0; u < cp->sizeupvalues; u++) {
                            if (cp->upvalues[u].instack) {
                                int t = fl->reg[cp->upvalues[u].idx];
                                if (t & JT_JAVA) jt_set_up(&g_flow[cidx], u, JT_JAVA, &changed);
                                if (t & JT_BINDCLASS) jt_set_up(&g_flow[cidx], u, JT_BINDCLASS, &changed);
                            } else {
                                int t = fl->up[cp->upvalues[u].idx];
                                if (t & JT_JAVA) jt_set_up(&g_flow[cidx], u, JT_JAVA, &changed);
                                if (t & JT_BINDCLASS) jt_set_up(&g_flow[cidx], u, JT_BINDCLASS, &changed);
                            }
                        }
                    }
                    break;
                }
                case OP_CALL:
                case OP_TAILCALL: {
                    int rtype = ((fl->reg[a] & JT_BINDCLASS) || (fl->reg[a] & JT_JAVA))
                                ? JT_JAVA : JT_NONE;
                    int nres = (b >= 2) ? (b - 1) : 1;
                    int r;
                    for (r = a; r <= a + nres - 1; r++) jt_put_reg(fl, r, rtype);
                    break;
                }
                case OP_SETTABUP: {
                    if (jt_upv_is_env(p, a)) {
                        const char *gname = getstr(tsvalue(&p->k[b]));
                        if (fl->reg[c] & JT_JAVA) jt_glob_set(gname, JT_JAVA);
                        if (fl->reg[c] & JT_BINDCLASS) jt_glob_set(gname, JT_BINDCLASS);
                    }
                    break;
                }
                /* 明确非 Java 的寄存器写：覆盖旧类型为 JT_NONE */
                case OP_LOADNIL: {
                    int r;
                    for (r = a; r <= a + b; r++) jt_clr_reg(fl, r);
                    break;
                }
                case OP_VARARG: {
                    int nres = (c >= 2) ? (c - 1) : 1;
                    int r;
                    for (r = a; r <= a + nres - 1; r++) jt_clr_reg(fl, r);
                    break;
                }
                case OP_TFORCALL: {
                    int r;
                    for (r = a + 4; r <= a + 3 + c; r++) jt_clr_reg(fl, r);
                    break;
                }
                case OP_TESTSET: {
                    jt_put_reg(fl, a, fl->reg[b]);
                    break;
                }
                case OP_LOADK: case OP_LOADKX: case OP_LOADI: case OP_LOADF:
                case OP_LOADFALSE: case OP_LFALSESKIP: case OP_LOADTRUE:
                case OP_NEWTABLE:
                case OP_ADDI: case OP_ADDK: case OP_SUBK: case OP_MULK:
                case OP_MODK: case OP_POWK: case OP_DIVK: case OP_IDIVK:
                case OP_BANDK: case OP_BORK: case OP_BXORK:
                case OP_SHLI: case OP_SHRI:
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_MOD:
                case OP_POW: case OP_DIV: case OP_IDIV:
                case OP_BAND: case OP_BOR: case OP_BXOR:
                case OP_SHL: case OP_SHR:
                case OP_MMBIN: case OP_MMBINI: case OP_MMBINK:
                case OP_UNM: case OP_BNOT: case OP_NOT: case OP_LEN:
                case OP_CONCAT:
                    jt_clr_reg(fl, a);
                    break;
                default:
                    break;
            }
        }
    }
    return changed;
}


static void jt_flow_analyze(CodegenCtx *ctx) {
    int i;
    g_flow = (ProtoFlow *)calloc((size_t)ctx->proto_count, sizeof(ProtoFlow));
    g_glob = (GlobalFlow *)calloc((size_t)LUA2C_MAX_PROTOS, sizeof(GlobalFlow));
    g_glob_n = 0;
    /* 框架注入的 Java 对象全局（LuaActivity.initLua / LuaService 等）：activity/this/service/R
       由 Java 侧 setGlobal 注入，数据流无法从 luajava.bindClass 种子推导出，需显式标记 JT_JAVA。
       material/androidx/android 是「装着 Java 类的表」，标记为 JT_JAVA 使 material.R / material.style
       等字段访问被正确识别为 Java（字段自身仍是类对象）。 */
    {
        static const char *framework_java_globals[] = {
            "activity", "this", "service", "R", "material", "androidx", "android",
            "boolean", "byte", "char", "short", "int", "long", "float", "double",
            NULL
        };
        int g;
        for (g = 0; framework_java_globals[g] != NULL; g++) {
            jt_glob_set(framework_java_globals[g], JT_JAVA);
        }
    }
    for (i = 0; i < ctx->proto_count; i++) {
        g_flow[i].nreg = ctx->protos[i]->maxstacksize;
        g_flow[i].reg = (unsigned char *)calloc((size_t)g_flow[i].nreg, 1);
        g_flow[i].nup = ctx->protos[i]->sizeupvalues;
        g_flow[i].up = (unsigned char *)calloc((size_t)g_flow[i].nup, 1);
        g_flow[i].reg_at = (unsigned char *)calloc((size_t)g_flow[i].nreg * (size_t)ctx->protos[i]->sizecode, 1);
    }
    {
        int iter = 0;
        while (jt_flow_pass(ctx) && iter < 64) iter++;
    }
}

void codegen_rename_idents(lua_State *L, CodegenCtx *ctx) {
    int i, pc, j;
    unsigned char **mask;

    if (!ctx->rename_idents || ctx->proto_count == 0) return;

    /* 数据流分析：识别 Java 对象，供重命名跳过框架字段 */
    jt_flow_analyze(ctx);
    collect_aly_strings(ctx);

    /* 每个 Proto 一个 sizek 字节的「标识符常量」位图 */
    mask = (unsigned char **) calloc((size_t) ctx->proto_count, sizeof(unsigned char *));
    if (!mask) { fprintf(stderr, "lua2c: OOM rename mask\n"); exit(1); }
    for (i = 0; i < ctx->proto_count; i++) {
        mask[i] = (unsigned char *) calloc((size_t) ctx->protos[i]->sizek, 1);
        if (!mask[i]) { fprintf(stderr, "lua2c: OOM rename mask[%d]\n", i); exit(1); }
    }

    /* 第一遍：识别标识符常量（表访问指令的 key），登记随机名映射 */
    for (i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        if (is_aly_proto(ctx, i)) continue;
        for (pc = 0; pc < p->sizecode; pc++) {
            Instruction ins = p->code[pc];
            int kidx = -1;
            switch (GET_OPCODE(ins)) {
                case OP_GETTABUP: {
                    /* _ENV 全局变量（视图 ID / 框架全局 / 跨模块全局）由 Java 侧（loadlayout）或
                       require 注入，键名必须与运行时一致，禁止重命名；仅重命名非 _ENV 的
                       upvalue 表字段，且该 upvalue 为 Java 时跳过 */
                    if (jt_upv_is_env(p, GETARG_B(ins))) break;
                    if (g_flow[i].up[GETARG_B(ins)] & JT_JAVA) break;
                    kidx = GETARG_C(ins);
                    break;
                }
                case OP_GETFIELD: {
                    if (g_flow[i].reg_at[pc * g_flow[i].nreg + GETARG_B(ins)] & JT_JAVA) break; /* Java 字段不重命名 */
                    kidx = GETARG_C(ins);
                    break;
                }
                case OP_SETTABUP: {
                    if (jt_upv_is_env(p, GETARG_A(ins))) break;
                    if (g_flow[i].up[GETARG_A(ins)] & JT_JAVA) break;
                    kidx = GETARG_B(ins);
                    break;
                }
                case OP_SETFIELD: {
                    if (g_flow[i].reg_at[pc * g_flow[i].nreg + GETARG_A(ins)] & JT_JAVA) break; /* Java 字段不重命名 */
                    kidx = GETARG_B(ins);
                    break;
                }
                case OP_SELF: {
                    if (g_flow[i].reg_at[pc * g_flow[i].nreg + GETARG_B(ins)] & JT_JAVA) break; /* Java 字段不重命名 */
                    if (TESTARG_k(ins)) kidx = GETARG_C(ins);
                    break;
                }
                default:
                    break;
            }
            if (kidx < 0 || kidx >= p->sizek) continue;
            if (!ttisstring(&p->k[kidx])) continue;
            {
                TString *ts = tsvalue(&p->k[kidx]);
                const char *name = getstr(ts);
                if (tsslen(ts) == 0) continue;
                mask[i][kidx] = 1;
                if (!ident_is_whitelisted(name) && !is_aly_string(name)) {
                    ident_ensure(name);
                }
            }
        }
    }

    /* 第二遍：按位图替换（只有登记过随机名的才改写，白名单/未登记不动） */
    for (i = 0; i < ctx->proto_count; i++) {
        Proto *p = ctx->protos[i];
        for (j = 0; j < p->sizek; j++) {
            if (!mask[i][j]) continue;
            {
                TString *ts = tsvalue(&p->k[j]);
                const char *name = getstr(ts);
                const char *renamed = ident_lookup(name);
                if (renamed) {
                    TString *nts = luaS_newlstr(L, renamed, strlen(renamed));
                    setsvalue(L, &p->k[j], nts);
                }
            }
        }
        if (g_flow[i].reg_at) { free(g_flow[i].reg_at); g_flow[i].reg_at = NULL; }
        free(mask[i]);
    }
    free(mask);
    {
        int ai;
        for (ai = 0; ai < g_aly_str_n; ai++) free(g_aly_str[ai]);
        free(g_aly_str);
        g_aly_str = NULL;
        g_aly_str_n = g_aly_str_cap = 0;
    }
}

void codegen_emit_all(CodegenCtx *ctx) {
    int i;
    FILE *driver;

    if (!ctx->out || ctx->proto_count == 0) {
        return;
    }

    /* 常量 load 预编译会追加 Proto，必须先于 caps 分配与计算 */
    scan_load_const(ctx);

    /* caps 位图按实际 proto 数分配（见 codegen.h 的注释） */
    for (i = 0; i < ctx->proto_count; i++) {
        ctx->caps[i] = (unsigned char *) calloc(LUA2C_MAX_STACK, 1);
        if (!ctx->caps[i]) {
            fprintf(stderr, "lua2c: out of memory (caps[%d])\n", i);
            exit(1);
        }
    }

    compute_caps(ctx);

    /* F1：每个 proto 的寄存器槽位基址随机偏移 K∈[0,8]，由构建种子派生；
       同一 seed 产物可复现，异 seed 指纹不同。K 注入各 proto 的 L2C_BASE。 */
    if (ctx->reg_shuffle) {
        int ri;
        for (ri = 0; ri < ctx->proto_count; ri++) {
            unsigned long long h = obf_mix(l2c_subseed(ctx->obf_seed, "reg.base") ^
                (0x9E3779B97F4A7C15ULL * (unsigned long long)(ri + 1)));
            ctx->reg_k[ri] = (unsigned char)(h % 9u);
        }
    }

    driver = ctx->out;

    /* 驱动器只留前向声明与 extern 常量，函数体逐个落到
       <base>_proto_<id>.c。这样 make -j 才有东西可并行：
       单文件 16 MB 时 clang 前端单线程要 12 分钟，拆成 ~700 行/文件后
       28 核并行约 30 秒。 */
    /* 各 TU 互不可见：protoN 之间会交叉调用（闭包、tail call），
       必须有一份共享声明头，否则 app_proto_0.c 里调 proto1 会编译失败。 */
    {
        char hpath[1400];
        FILE *hf;

        snprintf(hpath, sizeof(hpath), "%s/%s_protos.h",
                 ctx->out_dir, ctx->out_base);
        hf = fopen(hpath, "w");
        if (!hf) {
            fprintf(stderr, "lua2c: 无法创建 %s\n", hpath);
            exit(1);
        }
        fprintf(hf, "/* generated by lua2c poc - do not edit */\n");
        fprintf(hf, "#ifndef LUA2C_PROTOS_H\n");
        fprintf(hf, "#define LUA2C_PROTOS_H\n\n");
        for (i = 0; i < ctx->proto_count; i++) {
            fprintf(hf, "int proto%d(lua_State *L);\n", i);
        }
        fprintf(hf, "\n");
        /* K_<id> 的定义落在各自 TU，这里只声明。 */
        for (i = 0; i < ctx->proto_count; i++) {
            fprintf(hf, "extern TValue K_%d[];\n", i);
        }
        fprintf(hf, "\n#endif\n");
        fclose(hf);
    }
    fprintf(driver, "#include \"%s_protos.h\"\n\n", ctx->out_base);
    if (ctx->tail_tramp) {
        fprintf(driver, "#ifdef L2C_TAIL_TRAMP\n#define l2c_tail_tramp_on 1\n#endif\n\n");
    }

    /* 定长分块：每个 TU 编 32 个 proto。
       一个 proto 一个 TU（936 个）前端最快，但 ld.lld 单次要扫 47 万个小节，
       链接反而要 10+ 分钟 —— 瓶颈就从前端挪到了链接器。
       32 个一组仍能喂满 28 核，同时把对象数压到 ~30，链接回到 ~1 分钟。 */
    {
        const int CHUNK = 32;
        int nchunks = (ctx->proto_count + CHUNK - 1) / CHUNK;
        int c;

        for (c = 0; c < nchunks; c++) {
            char tupath[1400];
            FILE *tu;
            int lo = c * CHUNK;
            int hi = lo + CHUNK;

            if (hi > ctx->proto_count) {
                hi = ctx->proto_count;
            }
            snprintf(tupath, sizeof(tupath), "%s/%s_tu_%d.c",
                     ctx->out_dir, ctx->out_base, c);
            tu = fopen(tupath, "w");
            if (!tu) {
                fprintf(stderr, "lua2c: 无法创建 %s\n", tupath);
                exit(1);
            }
            emit_includes2(tu, ctx->reaction);
            if (ctx->tail_tramp) {
                /* 尾调用 trampoline：TU 侧本产物 CClosure 直调登记（运行端
                   编译旗标 -DL2C_TAIL_TRAMP 亮出引用；关闭态字节零差异）。 */
                fprintf(tu, "#ifdef L2C_TAIL_TRAMP\n#define l2c_tail_tramp_on 1\n#endif\n\n");
            }
            fprintf(tu, "#include \"%s_protos.h\"\n\n", ctx->out_base);
            for (i = lo; i < hi; i++) {
                emit_cap_decl_one(ctx, tu, i);
                /* K_<id> 的定义放本 TU：驱动器只有 extern 声明。 */
                fprintf(tu, "TValue K_%d[%d];\n\n", i,
                        ctx->protos[i]->sizek > 0 ? ctx->protos[i]->sizek : 1);
                ctx->out = tu;
                emit_proto(ctx, ctx->protos[i], i);
                ctx->out = NULL;
            }
            fclose(tu);
        }
    }

    ctx->out = driver;
}

/* guard 字符串池（顺序 = inline_rt.h 的 L2C_GS_LIST，_Static_assert 锁死一致性）：
 * 生成期按构建种子编码 enc[i] = plain[i] ^ key ^ ((i*31)&0xFF)，整池落 .rodata，
 * 首次 l2c_gs() 解码到静态 arena。strings 捞不到任何探测特征。 */
static const char *const l2c_gs_src[] = {
    "/proc/self/status", "TracerPid:", "/proc/self/maps", "frida", "gum-js-loop", "gmain",
    "memfd:", "jit-", "/proc/self/fd", "socket:[", "/proc/net/tcp", "/proc/net/tcp6",
    ":69A2", ":69A3", ":69a2", ":69a3",
    "ro.build.version.sdk", "ro.product.cpu.abilist", "ro.product.cpu.abi", "x86",
    "/mnt/shared/MuMuShared/", "ro.product.board", "windows", "ro.hardware", "ro.kernel.qemu",
    "1", "goldfish", "ranchu", "vbox86", "/dev/socket/qemud",
    "/system/lib/libc_malloc_debug_qemu.so",
    "storage<8GB", "kernel major %d not in [%d,%d] for sdk %d", "x86 abi",
    "MuMu shared dir", "WSA board", "qemu property",
    "_JNIEnv", "_LuaContext", "getContext", "()Landroid/content/Context;",
    "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;",
    "android/content/pm/ApplicationInfo", "flags",
    "android/os/Environment", "getDataDirectory", "()Ljava/io/File;", "getPath",
    "()Ljava/lang/String;", "android/os/StatFs", "<init>", "(Ljava/lang/String;)V",
    "getTotalBytes", "()J",
    "/sys/kernel/tracing/uprobe_events", "/sys/kernel/debug/tracing/uprobe_events",
    "/sys/kernel/tracing/kprobe_events", "/sys/kernel/debug/tracing/kprobe_events",
    "p:", "r:", "/libc.so",
    "tracefs probe", "inline hook", "anon exec map",
    "/proc/self/cmdline", "/dev/__properties__",
};
/* guard_div 扩展段（append-only，与 inline_rt.h 的 L2C_GS_LIST_GD 同序同文）：
 * 仅 --guard-div 开启时并入池；关闭态池大小/内容与历史逐字节一致。 */
static const char *const l2c_gs_src_gd[] = {
    "/proc/self/task/", "%s%d/status", "/proc/%ld/cmdline",
    "/mnt/shared/MuMu/", "gdb", "lldb",
};
/* P0-6 tracefs 扩展段（append-only，排尾；与 inline_rt.h 的 L2C_GS_LIST_EXT
 * 同序同文）：仅 --gs-ext 开启时并入池 —— anti_hook 的 EVBASE 两段 events/
 * 前缀与 "enable" 尾段是 guard 命中路径仅剩的 tracefs 明文常量，strings 一搜
 * 即知在探 tracefs。关闭态不入池，池大小/内容与历史逐字节一致。
 * 已有序号语义不变：段序固定 base → guard_div → ext，开关组合任意。 */
static const char *const l2c_gs_src_ext[] = {
    "/sys/kernel/tracing/events/", "/sys/kernel/debug/tracing/events/",
    "enable",
};
#define L2C_GSSRC(i) ((i) < nbase ? l2c_gs_src[(i)] : \
                      ((i) < nbase + ngd ? l2c_gs_src_gd[(i) - nbase] : \
                       l2c_gs_src_ext[(i) - nbase - ngd]))

static void emit_guard_pool(CodegenCtx *ctx, FILE *out) {
    unsigned char key = (unsigned char)((l2c_subseed(ctx->obf_seed, "guard.key") ^ 0x6A5C93B1ULL) | 1);
    int nbase = (int)(sizeof(l2c_gs_src) / sizeof(l2c_gs_src[0]));
    int ngd = ctx->guard_div ? (int)(sizeof(l2c_gs_src_gd) / sizeof(l2c_gs_src_gd[0])) : 0;
    /* C3 收口（2026-12-08）：shuffle 开启时 EXT 三条（EVBASE×2+enable）无条件
       入池——`ext` 只管「哪些条目进池」（gs-ext 显式指定 或 shuffle 需要
       池化解码），`shuffle` 管「进池的不可折叠」。与 main.c 侧
       codegen_set_gs_ext(gs_ext||gs_shuffle)（L2C_GS_EXT 宏与 inline_rt 枚举）
       成对出现，池条数/枚举/池表三方一致。非 shuffle 配置 next 取值不变。 */
    int next = (ctx->gs_ext || ctx->gs_shuffle)
             ? (int)(sizeof(l2c_gs_src_ext) / sizeof(l2c_gs_src_ext[0])) : 0;
    int n = nbase + ngd + next;
    /* guard_div 串池编码变体（per-build）：0 = 历史公式（XOR + 位序混入），
       1 = 额外 ror8(3) 形态——解码端同源反转，语义零差异，但 pool 字节与
       解码表达式逐构建不同（strings 特征更碎）。关闭态恒 0 → 字节一致。 */
    int encv = ctx->guard_div ? (int)(l2c_subseed(ctx->obf_seed, "guard.gsenc") % 2u) : 0;
    int i, j;
    size_t total = 0;
    int perm[128];        /* T5：槽位→enum id 的洗牌映射（n < 128） */
    int off_of[128];      /* enum id → 池内偏移 */
    if (ctx->gs_shuffle) {
        /* T5：池序 per-build 洗牌（Fisher–Yates，种子驱动）。
           X-macro 的枚举 id 是消费端唯一真源，洗的是物理布局：offset 表
           按 enum id 查槽位，访问器语义不变。 */
        unsigned long long h = obf_mix(l2c_subseed(ctx->obf_seed, "guard.pool") ^ 0x67335348ULL);   /* "g3SH" */
        for (i = 0; i < n; i++) perm[i] = i;
        for (i = n - 1; i > 0; i--) {
            h = obf_mix(h + 0x9E3779B97F4A7C15ULL);
            j = (int)(h % (unsigned long long)(i + 1));
            { int t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
        }
    } else {
        for (i = 0; i < n; i++) perm[i] = i;
    }
    fprintf(out, "\n/* guard 字符串池：%d 条，key=0x%02x，%s */\n", n, key,
            ctx->gs_shuffle ? "按需解码（8 槽轮转缓冲，无明文 arena）" : "首用解码（思想来源：HOST_APP risk 模块）");
    fprintf(out, "_Static_assert(L2C_GS_COUNT == %d, \"guard string pool out of sync\");\n", n);
    /* 拼缝填充修复（2026-12-08）：--gs-shuffle 的「按需解码」里池字节与 key
       全是编译期常量、调用点 id 也是枚举常量 → LLVM 会把 l2c_gs(id) 的解码
       整段常量折叠回明文，以 16B 向量常量落 .rodata.cst16（切片相邻处
       拼出 "tracing/events" 等假阳）。发射侧分隔字节挡不住折叠，故对
       shuffle 池加 volatile：字节只可运行期读，解码不可折叠，池明文
       彻底不进 .rodata。关闭态（非 shuffle）文本零改动 → 字节不变量照旧。 */
    if (ctx->gs_shuffle) {
        fprintf(out, "static const volatile unsigned char l2c_gs_pool[] = {");
    } else {
        fprintf(out, "static const unsigned char l2c_gs_pool[] = {");
    }
    for (i = 0; i < n; i++) {
        int src_id = perm[i];
        const char *s = L2C_GSSRC(src_id);
        off_of[src_id] = (int)total;
        for (j = 0; s[j]; j++) {
            unsigned char enc = (unsigned char)((unsigned char)s[j] ^ key ^ (unsigned char)(j * 31));
            if (encv) enc = (unsigned char)((enc >> 3) | (enc << 5));   /* ror8(3) 变体 */
            fprintf(out, "%s0x%02x,", (total % 8 == 0) ? "\n    " : " ", enc);
            total++;
        }
        fprintf(out, "%s0x00,", (total % 8 == 0) ? "\n    " : " ");   /* NUL 显式落池（后续字节直接接上） */
        total++;
    }
    fprintf(out, "\n};\n");
    if (ctx->gs_shuffle) {
        /* T5：offset/len 表按 enum id 索引（消费端 L2C_GS_* 枚举不变） */
        fprintf(out, "static const unsigned short l2c_gs_off[%d] = {", n);
        for (i = 0; i < n; i++) fprintf(out, "%s%u", i ? ", " : "", (unsigned)off_of[i]);
        fprintf(out, "};\n");
        fprintf(out, "static const unsigned short l2c_gs_len[%d] = {", n);
        /* P0-6：维度随池扩展段走，必须用三段映射取长度（历史写成
           l2c_gs_src[i]，在 --gs-shuffle --guard-div 组合下 i 越出 base 数组
           = 越界读段错误；该组合历史上不可用，无既有产物字节可保）。 */
        for (i = 0; i < n; i++) fprintf(out, "%s%u", i ? ", " : "", (unsigned)strlen(L2C_GSSRC(i)));
        fprintf(out, "};\n");
        /* T5 取舍（档1：全量按需解码）：不保留明文 arena，访问时解码到
           8 槽轮转静态缓冲（最长串 45B，96B 槽足够）。guard 探测串生命周期
           短（open/strncmp/snprintf 当场用完），8 槽覆盖 evs[0..3] 这类
           多指针同时存活的用法；轮转复用时旧槽自然被覆盖，明文残留上限
           = 8 条短串，且池序逐构建不同。全量按需解码成本 = 每次调用一次
           ≤45 字节 XOR，guard 探测低频（init 期 + 命中期），纳秒级，可接受。 */
        fprintf(out, "static const char *l2c_gs(int id) {\n");
        fprintf(out, "    static char l2c_gs_dec[8][96];\n");
        fprintf(out, "    static unsigned char l2c_gs_rot;\n");
        fprintf(out, "    char *dst = l2c_gs_dec[l2c_gs_rot++ & 7];\n");
        /* volatile 读：与池声明的 volatile 配套，堵 LLVM 常量折叠（拼缝修复） */
        fprintf(out, "    const volatile unsigned char *src = l2c_gs_pool + l2c_gs_off[id];\n");
        fprintf(out, "    int j, len = l2c_gs_len[id];\n");
        if (encv) {
            fprintf(out, "    for (j = 0; j < len; j++) dst[j] = (char)((unsigned char)((src[j] << 3) | (src[j] >> 5)) ^ 0x%02x ^ (unsigned char)(j * 31));\n", key);
        } else {
            fprintf(out, "    for (j = 0; j < len; j++) dst[j] = (char)(src[j] ^ 0x%02x ^ (unsigned char)(j * 31));\n", key);
        }
        fprintf(out, "    dst[j] = 0;\n");
        fprintf(out, "    return dst;\n");
        fprintf(out, "}\n");
    } else {
        fprintf(out, "static const unsigned short l2c_gs_off[%d] = {", n);
        {
            size_t off = 0;
            for (i = 0; i < n; i++) {
                fprintf(out, "%s%u", i ? ", " : "", (unsigned)off);
                off += strlen(L2C_GSSRC(i)) + 1;
            }
        }
        fprintf(out, "};\n");
        fprintf(out, "static const unsigned short l2c_gs_len[%d] = {", n);
        for (i = 0; i < n; i++) fprintf(out, "%s%u", i ? ", " : "", (unsigned)strlen(L2C_GSSRC(i)));
        fprintf(out, "};\n");
        fprintf(out, "static char l2c_gs_arena[%u];\n", (unsigned)total);
        fprintf(out, "static const char *l2c_gs(int id) {\n");
        fprintf(out, "    static int inited;\n");
        fprintf(out, "    int i, j;\n");
        fprintf(out, "    if (!inited) {\n");
        fprintf(out, "        for (i = 0; i < %d; i++) {\n", n);
        fprintf(out, "            const unsigned char *src = l2c_gs_pool + l2c_gs_off[i];\n");
        fprintf(out, "            char *dst = l2c_gs_arena + l2c_gs_off[i];\n");
        if (encv) {
            fprintf(out, "            for (j = 0; j < l2c_gs_len[i]; j++) dst[j] = (char)((unsigned char)((src[j] << 3) | (src[j] >> 5)) ^ 0x%02x ^ (unsigned char)(j * 31));\n", key);
        } else {
            fprintf(out, "            for (j = 0; j < l2c_gs_len[i]; j++) dst[j] = (char)(src[j] ^ 0x%02x ^ (unsigned char)(j * 31));\n", key);
        }
        fprintf(out, "            dst[j] = 0;\n");
        fprintf(out, "        }\n");
        fprintf(out, "        inited = 1;\n");
        fprintf(out, "    }\n");
        fprintf(out, "    return l2c_gs_arena + l2c_gs_off[id];\n");
        fprintf(out, "}\n");
    }
}

/* ==================== F2：生成 C 符号名随机化（--sym-shuffle）====================
 * 生成完成后对已落盘的 app.c / <base>_protos.h / <base>_tu_*.c 做标识符改写：
 *   proto<id>            → 随机名（proto<id>_impl/_k/_sc<n> 的后缀自然保留）
 *   K_<id>               → 随机名
 *   P<id>_CAP            → 随机名
 *   P<id>_VMP / _VMP_LEN / _VMP_KEY → 随机名
 * 对外编号（profile.txt 的 "proto<id>"、--vmp-cold 名单）保持不变，解析器零改动。
 * 名字由构建种子确定性派生：同种子可复现，异种子指纹不同。
 * 跳过 "..." / '...' 字面量内部，避免改坏 #line 路径与字符串常量。
 */
static const char l2c_sym_alpha[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

/* kind: 0=proto ff  1=K_  2=P_CAP  3=P_VMP* */
static void l2c_symname(const CodegenCtx *ctx, int kind, int id, char *buf, size_t sz) {
    unsigned long long h = obf_mix(l2c_subseed(ctx->obf_seed, "sym.name") ^
        (0x100000001B3ULL * (unsigned long long)(kind + 1)) ^
        (0x9E3779B97F4A7C15ULL * (unsigned long long)(id + 1)));
    int i;
    if (sz < 14) { buf[0] = '\0'; return; }
    buf[0] = (char)('a' + (int)(h % 26u));
    for (i = 1; i < 12; i++) {
        h = obf_mix(h + 0x9E3779B97F4A7C15ULL);
        buf[i] = l2c_sym_alpha[h % 62u];
    }
    buf[12] = '\0';
}

/* 匹配一个标识符记号；命中则把随机名写入 out 并返回命中的前缀字节数
   （proto<id> 前缀命中时后缀 _impl/_k/_scN 原样保留），未命中返回 0。 */
static int l2c_sym_lookup(const CodegenCtx *ctx, const char *tok, size_t len,
                          char *out, size_t outsz) {
    size_t i;
    int id = 0;
    if (len > 5 && memcmp(tok, "proto", 5) == 0) {
        for (i = 5; i < len; i++) {
            if (tok[i] < '0' || tok[i] > '9') { break; }
            id = id * 10 + (tok[i] - '0');
            if (id > LUA2C_MAX_PROTOS) { return 0; }
        }
        if (i == 5 || (i < len && tok[i] != '_')) { return 0; }
        l2c_symname(ctx, 0, id, out, outsz);
        return (int)i;
    }
    if (len > 2 && tok[0] == 'K' && tok[1] == '_') {
        for (i = 2; i < len; i++) {
            if (tok[i] < '0' || tok[i] > '9') { return 0; }
            id = id * 10 + (tok[i] - '0');
        }
        l2c_symname(ctx, 1, id, out, outsz);
        return (int)len;
    }
    if (len > 3 && tok[0] == 'P') {
        size_t j = 1;
        int suffix = 0; /* 0=_CAP 1=_VMP 2=_VMP_LEN 3=_VMP_KEY */
        while (j < len && tok[j] >= '0' && tok[j] <= '9') {
            id = id * 10 + (tok[j] - '0');
            j++;
        }
        if (j == len) { return 0; }
        if (len - j == 4 && memcmp(tok + j, "_CAP", 4) == 0) { suffix = 0; }
        else if (len - j == 4 && memcmp(tok + j, "_VMP", 4) == 0) { suffix = 1; }
        else if (len - j == 8 && memcmp(tok + j, "_VMP_LEN", 8) == 0) { suffix = 2; }
        else if (len - j == 8 && memcmp(tok + j, "_VMP_KEY", 8) == 0) { suffix = 3; }
        else { return 0; }
        l2c_symname(ctx, 2 + (suffix > 0 ? 1 : 0), id, out, outsz);
        if (suffix > 0) {
            /* 三种 VMP 变体用 kind=3 + 后缀字母保证互相不撞名 */
            size_t n = strlen(out);
            if (n + 2 < outsz) {
                out[n] = (char)('a' + suffix);
                out[n + 1] = '\0';
            }
        }
        return (int)len;
    }
    return 0;
}

static void l2c_rewrite_file(CodegenCtx *ctx, const char *path) {
    FILE *f = fopen(path, "rb");
    FILE *g;
    char *buf;
    long sz, i;
    int in_str = 0, in_chr = 0;

    if (!f) { return; }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return;
    }
    buf = (char *) malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return; }
    buf[sz] = '\0';
    fclose(f);

    g = fopen(path, "wb");
    if (!g) { free(buf); return; }

    i = 0;
    while (i < sz) {
        unsigned char c = (unsigned char) buf[i];
        /* 注释先于字符串判断：注释里的引号不能开启字符串态
           （否则注释文本里的引号会把后续整段标识符吞成字符串态，
           造成漏改写）。 */
        if (c == '/' && i + 1 < sz && buf[i + 1] == '*') {
            fwrite(buf + i, 1, 2, g);
            i += 2;
            while (i < sz) {
                fputc(buf[i], g);
                if (buf[i] == '*' && i + 1 < sz && buf[i + 1] == '/') {
                    fputc('/', g);
                    i += 2;
                    break;
                }
                i++;
            }
            continue;
        }
        if (c == '/' && i + 1 < sz && buf[i + 1] == '/') {
            while (i < sz && buf[i] != '\n') { fputc(buf[i], g); i++; }
            continue;
        }
        if (in_str) {
            fputc(c, g);
            if (c == '\\' && i + 1 < sz) { fputc(buf[i + 1], g); i += 2; continue; }
            if (c == '"') { in_str = 0; }
            i++;
            continue;
        }
        if (in_chr) {
            fputc(c, g);
            if (c == '\\' && i + 1 < sz) { fputc(buf[i + 1], g); i += 2; continue; }
            if (c == '\'') { in_chr = 0; }
            i++;
            continue;
        }
        if (c == '"') { in_str = 1; fputc(c, g); i++; continue; }
        if (c == '\'') { in_chr = 1; fputc(c, g); i++; continue; }
        if (isalpha(c) || c == '_') {
            long s = i;
            char nm[24];
            int plen;
            while (i < sz && (isalnum((unsigned char) buf[i]) || buf[i] == '_')) { i++; }
            plen = l2c_sym_lookup(ctx, buf + s, (size_t)(i - s), nm, sizeof(nm));
            if (plen > 0) {
                fputs(nm, g);
                /* 前缀命中（proto<id>_impl 等）：后缀原样保留 */
                fwrite(buf + s + plen, 1, (size_t)((i - s) - plen), g);
            } else {
                fwrite(buf + s, 1, (size_t)(i - s), g);
            }
            continue;
        }
        fputc(c, g);
        i++;
    }
    fclose(g);
    free(buf);
}

void codegen_apply_sym_shuffle(CodegenCtx *ctx) {
    char p[1400];
    int c, nchunks;
    FILE *sf;

    if (!ctx->sym_shuffle || ctx->out_path[0] == '\0') {
        return;
    }
    l2c_rewrite_file(ctx, ctx->out_path);
    snprintf(p, sizeof(p), "%s/%s_protos.h", ctx->out_dir, ctx->out_base);
    l2c_rewrite_file(ctx, p);
    nchunks = (ctx->proto_count + 31) / 32;
    for (c = 0; c < nchunks; c++) {
        snprintf(p, sizeof(p), "%s/%s_tu_%d.c", ctx->out_dir, ctx->out_base, c);
        l2c_rewrite_file(ctx, p);
    }
    /* 符号映射旁路文件：构建脚本据此把 Hikari policy 的 protoN 换成新名。 */
    snprintf(p, sizeof(p), "%s.syms", ctx->out_path);
    sf = fopen(p, "w");
    if (sf != NULL) {
        int i;
        for (i = 0; i < ctx->proto_count; i++) {
            char a[24], b[24], cc[24], d[24];
            l2c_symname(ctx, 0, i, a, sizeof(a));
            l2c_symname(ctx, 1, i, b, sizeof(b));
            l2c_symname(ctx, 2, i, cc, sizeof(cc));
            l2c_symname(ctx, 3, i, d, sizeof(d));
            fprintf(sf, "%d %s %s %s %s\n", i, a, b, cc, d);
        }
        fclose(sf);
    }
}

/* ===== W2 --scrub-l2c：l2c 运行期字面量随机化（2026-12-05） =====
 * 把 registry 键（l2c_vmp_anchor / l2c_vmp_nc）、logcat tag（l2c_guard）换成
 * 种子派生的随机名，写 <out_dir>/l2c_scrubnames.h（emit_includes2 在
 * inline_rt.h 之前 include，宏覆盖 inline_rt.h 的默认字面量）。
 * 关闭态不写文件不发射 include → 产物逐字节不变。
 * 模块名前缀（l2c_m%016llx）在 main.c 侧换前缀（同种子派生）。
 * 算子名 l2c_lti/lei/gti/gei/eqi/ba/bs/bx/bm 与 l2c_load 经核实为 C 标识符
 * 或构建期 chunkname（不进产物字符串表），不属 strings 泄露面，不改
 * （报告附核实记录）。 */
static void l2c_scrubname(const CodegenCtx *ctx, int kind, char first, char *buf, size_t sz) {
    unsigned long long h = obf_mix(ctx->obf_seed ^
        (0x1B3F2C5DULL * (unsigned long long)(kind + 1)));
    int i;
    if (sz < 14) { buf[0] = '\0'; return; }
    buf[0] = first;
    for (i = 1; i < 12; i++) {
        h = obf_mix(h + 0x9E3779B97F4A7C15ULL);
        buf[i] = l2c_sym_alpha[h % 62u];
    }
    buf[12] = '\0';
}

static void emit_l2c_scrubnames(const CodegenCtx *ctx) {
    char pa[64], pb[64], pt[64];
    char path[1400];
    FILE *f;
    l2c_scrubname(ctx, 0, 'k', pa, sizeof(pa));   /* registry 键：VMP cell 锚表 */
    l2c_scrubname(ctx, 1, 'n', pb, sizeof(pb));   /* registry 键：绑定缓存弱键表 */
    l2c_scrubname(ctx, 2, 't', pt, sizeof(pt));   /* logcat tag */
    snprintf(path, sizeof(path), "%s/l2c_scrubnames.h", ctx->out_dir);
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "lua2c: 无法创建 %s\n", path);
        exit(1);
    }
    fprintf(f, "/* generated by lua2c --scrub-l2c - do not edit\n");
    fprintf(f, " * W2：l2c 运行期字面量 per-build 随机化（种子派生）。\n");
    fprintf(f, " * 覆盖 inline_rt.h 的默认字面量；include 顺序由 emit_includes2 保证。 */\n");
    fprintf(f, "#ifndef L2C_SCRUBNAMES_H\n#define L2C_SCRUBNAMES_H\n\n");
    fprintf(f, "#define L2C_K_VMP_ANCHOR \"%s\"\n", pa);
    fprintf(f, "#define L2C_K_VMP_NC \"%s\"\n", pb);
    fprintf(f, "#define L2C_LOG_TAG \"%s\"\n", pt);
    fprintf(f, "\n#endif\n");
    fclose(f);
}

/* ---------------- P2-B：dispatch 指纹串 per-build 编码池（--scrub-vmp-str）----------------
 *
 * 三条运行期 .rodata 明文串（vmp 缓存键格式 / bvmp 缓存键格式 / upvalue 数
 * 不符消息）在最大硬化产物里也无 pass 覆盖：strings + xref 分钟级即可定位
 * dispatch 入口。本 pass 把它们改成 per-build 编码存放 + 运行期按需解码：
 *
 *   密钥    key = f(l2c_subseed(obf_seed, "lit.vmpstr"))，与既有 lit.* 域同源；
 *   编码    enc[j] = s[j] ^ key ^ (j*31)（guarded by volatile 池，见下）；
 *   池      static const volatile unsigned char l2c_vstr_pool[] —— volatile 是
 *           硬要求：常量池 + 常量 id 会让 LLVM 把解码整段常量折叠回 .rodata.cst16
 *           （P0-6 gs-ext 已踩过，见文档 C3 收口）；
 *   解码    8 槽轮转静态缓冲，volatile 指针读池；只在冷路径发生
 *           （首次建 registry 缓存键 / 载入报错），不进 VM 热循环；
 *   内容    缓存键格式串（原 "l2c_vmp_%p" / "bvm_%016llx"）
 *           的**内容**本就不承载语义，per-build 随机词形即可（生产/消费同构建
 *           自洽；跨构建 registry 键不同 = 允许且预期，dump/load 本就要求同构建）；
 *           upvalue 数不符消息保留稳定前缀 + per-build 后缀，避免用户看不懂。
 *
 * 关闭态（未给 --scrub-vmp-str）不发射本头 → 产物逐字节不变（硬约束）。
 */
/* 基线格式串（真源）：与 inline_rt.h 的 L2C_VSTR_* 默认值同文。
 * 开态只换「键名前缀」，%p / %016llx 转换槽原样保留 —— 缓存键必须仍然是
 * per-proto（指针派生），否则同一构建内所有 vmp/bvmp proto 共用一个 registry
 * 键，缓存会串味（实测症状：rebind 报 upvalue 数不符）。 */
static const char *const l2c_vstr_src[3] = {
    "l2c_vmp_%p",
    "bvm_%016llx",
    "vmp: upvalue count mismatch",
};

static void l2c_vstr_key(const CodegenCtx *ctx, unsigned char *key) {
    unsigned long long h = l2c_subseed(ctx->obf_seed, "lit.vmpstr");
    *key = (unsigned char)((h ^ 0x4C4954564D50ULL) | 1);   /* "LITVMP" 域分隔 */
}

static void l2c_vstr_word(const CodegenCtx *ctx, int kind, char first,
                          unsigned long long salt, char *buf, size_t sz) {
    static const char alpha[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    unsigned long long h = l2c_subseed(ctx->obf_seed, "lit.vmpstr") ^ salt;
    size_t i;
    if (sz < 13) { buf[0] = '\0'; return; }
    buf[0] = first;
    for (i = 1; i < 12; i++) {
        h = obf_mix(h + 0x9E3779B97F4A7C15ULL * (unsigned long long)(kind + 1));
        buf[i] = alpha[h % 62u];
    }
    buf[12] = '\0';
}

static void emit_l2c_vstr(const CodegenCtx *ctx) {
    char strs[3][64];
    unsigned char key;
    int off[3], len[3];
    int i, j, total = 0;
    char path[1400];
    FILE *f;
    l2c_vstr_key(ctx, &key);
    /* 0/1：registry 缓存键格式串 —— per-build 键名前缀 + **原样保留的 printf
       转换槽**（%p / %016llx）：键仍按 proto blob 指针唯一，同构建自洽。 */
    {
        int i;
        for (i = 0; i < 2; i++) {
            char word[16];
            const char *tail = strchr(l2c_vstr_src[i], '%');
            if (tail == NULL) tail = "";
            l2c_vstr_word(ctx, i, i == 0 ? 'k' : 'b', i == 0 ? 0x766D706B65793031ULL
                                                            : 0x62766D706B657930ULL,
                          word, sizeof word);
            snprintf(strs[i], sizeof strs[i], "%s_%s", word, tail);
        }
    }
    /* 2：upvalue 数不符消息 —— 稳定前缀（用户/日志可读）+ per-build 后缀
       （整串字面 grep 死；语义仍能定位「upvalue 数不匹配」）。 */
    {
        unsigned long long t = l2c_subseed(ctx->obf_seed, "lit.vmpstr.tag");
        snprintf(strs[2], sizeof strs[2],
                 "%s [%08x]", l2c_vstr_src[2], (unsigned)(t & 0xffffffffULL));
    }
    snprintf(path, sizeof path, "%s/l2c_vstr.h", ctx->out_dir);
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "lua2c: cannot create %s\n", path);
        exit(1);
    }
    fprintf(f, "/* generated by lua2c --scrub-vmp-str - do not edit\n");
    fprintf(f, " * P2-B：dispatch 指纹串 per-build 编码池 + 运行期按需解码（冷路径）。\n");
    fprintf(f, " * 池 const volatile：解码不可被常量折叠回 .rodata（范式同 P0-6 gs-ext）。 */\n");
    fprintf(f, "#ifndef L2C_VSTR_H\n#define L2C_VSTR_H\n\n");
    fprintf(f, "#if defined(__GNUC__)\n#define L2C_VSTR_UNUSED __attribute__((unused))\n");
    fprintf(f, "#else\n#define L2C_VSTR_UNUSED\n#endif\n\n");
    for (i = 0; i < 3; i++) {
        off[i] = total;
        len[i] = (int)strlen(strs[i]);
        total += len[i] + 1;
    }
    fprintf(f, "static const volatile unsigned char l2c_vstr_pool[] L2C_VSTR_UNUSED = {");
    for (i = 0; i < 3; i++) {
        for (j = 0; j < len[i]; j++) {
            unsigned char enc = (unsigned char)((unsigned char)strs[i][j] ^ key ^
                                                (unsigned char)(j * 31));
            fprintf(f, "%s0x%02x,", ((off[i] + j) % 8 == 0) ? "\n    " : " ", enc);
        }
        fprintf(f, "%s0x00,", ((off[i] + len[i]) % 8 == 0) ? "\n    " : " ");
    }
    fprintf(f, "\n};\n");
    fprintf(f, "static const unsigned short l2c_vstr_off[3] = {%d, %d, %d};\n",
            off[0], off[1], off[2]);
    fprintf(f, "static const unsigned short l2c_vstr_len[3] = {%d, %d, %d};\n",
            len[0], len[1], len[2]);
    /* 8 槽轮转：三个消费点生命周期极短（sprintf 当场用完 / 报错即长跳），
       8 槽足够；不留明文 arena，明文残留上限 = 8 条短串。 */
    fprintf(f, "static const char *l2c_vstr(int id) L2C_VSTR_UNUSED;\n");
    fprintf(f, "static const char *l2c_vstr(int id) {\n");
    fprintf(f, "    static char l2c_vstr_dec[8][80];\n");
    fprintf(f, "    static unsigned char l2c_vstr_rot;\n");
    fprintf(f, "    char *dst = l2c_vstr_dec[l2c_vstr_rot++ & 7];\n");
    fprintf(f, "    const volatile unsigned char *src = l2c_vstr_pool + l2c_vstr_off[id];\n");
    fprintf(f, "    int j, len = l2c_vstr_len[id];\n");
    fprintf(f, "    for (j = 0; j < len; j++) dst[j] = (char)(src[j] ^ 0x%02x ^ (unsigned char)(j * 31));\n", key);
    fprintf(f, "    dst[j] = 0;\n");
    fprintf(f, "    return dst;\n");
    fprintf(f, "}\n\n");
    fprintf(f, "#define L2C_VSTR_KVMP (l2c_vstr(0))\n");
    fprintf(f, "#define L2C_VSTR_KBVMP (l2c_vstr(1))\n");
    fprintf(f, "#define L2C_VSTR_UPMIS (l2c_vstr(2))\n");
    fprintf(f, "#define L2C_VSTR_UPMIS_PUSH(L, s) ((void)(s), (void)lua_pushstring((L), l2c_vstr(2)))\n");
    fprintf(f, "\n#endif\n");
    fclose(f);
}

/* ---------------- debug.getinfo 垫片（--debug-shim）表发射 ----------------
 *
 * 为什么需要：AOT 把每个 Lua 函数编成 C 闭包（lua_pushcclosure(L, protoN, nup)），
 * 原生 lua_getinfo 的 funcinfo 只看 Closure 类别 → 报 what="C"/source="=[C]"/
 * linedefined=-1，与解释器的 what="Lua"/真实 source/行号区间/numparams 全部错位。
 * 垫片要复刻解释器语义，生成期就必须把「只有 Proto 才有」的字段落成只读表。
 *
 * 四张表（全部只在本 pass 开启时发射；关闭态零发射 → 产物逐字节一致）：
 *   L2C_SRC_POOL[]    每 proto 源名。strip_meta 口径（= path_hash pass 同源）：
 *                     "@m%016llx" = obf_mix(FNV-1a(相对路径) ⊕ 子种子 "src.pool")，
 *                     产物内不出现 .lua 明文路径，同一模块的 proto 共享同一个名字
 *                     （与解释器「同文件所有 Proto 共享 p->source」同构）。
 *                     --plain-paths（path_hash=off，调试态）时退回明文相对路径。
 *   L2C_LINE_RANGE[]  每 proto (linedefined, lastlinedefined)。release 二元：
 *                     strip_line（ctx->line_info=0）或 dump_strip 开启时一律 0 ——
 *                     与「产物无行号调试信息」一致，不泄漏行号分布。
 *   L2C_PROTO_META[]  每 proto (nparams, isvararg, nups, is_main)。is_main = 模块
 *                     入口 chunk（release 下 what 仍能区分 main/Lua，不靠行号）。
 *   L2C_LINESET_OFF[]/L2C_LINESET[] 每 proto 有效行集（debug.getinfo(f,"L") 的
 *                     activelines），口径与 ldebug.c 的 collectvalidlines 完全一致：
 *                     逐指令行号，vararg 函数跳过首条 OP_VARARGPREP。release 时空表。
 */
static int l2c_module_of(const CodegenCtx *ctx, int pid) {
    int k;
    for (k = 0; k < ctx->module_count; k++) {
        if (pid >= ctx->modules[k].first && pid < ctx->modules[k].first + ctx->modules[k].count) {
            return k;
        }
    }
    return -1;
}

static int l2c_cmp_u32(const void *a, const void *b) {
    unsigned int x = *(const unsigned int *) a, y = *(const unsigned int *) b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* 去重排序后的有效行集写入 out（容量 >= p->sizecode），返回行数。 */
static int l2c_proto_lineset(Proto *p, unsigned int *out) {
    int i, n = 0, w;
    if (p->lineinfo == NULL) {
        return 0;
    }
    for (i = isvararg(p) ? 1 : 0; i < p->sizecode; i++) {
        int ln = luaG_getfuncline(p, i);
        if (ln > 0) {
            out[n++] = (unsigned int) ln;
        }
    }
    if (n == 0) {
        return 0;
    }
    qsort(out, (size_t) n, sizeof(unsigned int), l2c_cmp_u32);
    w = 1;
    for (i = 1; i < n; i++) {
        if (out[i] != out[w - 1]) {
            out[w++] = out[i];
        }
    }
    return w;
}

static void emit_debug_shim_tables(CodegenCtx *ctx) {
    FILE *out = ctx->out;
    char (*srcname)[LUA2C_MODNAME_MAX + 2] = NULL;
    unsigned int *off = NULL, *flat = NULL;
    unsigned int total = 0, cap = 0;
    int lines_on = (ctx->line_info && !ctx->dump_strip);   /* debug/release 二元 */
    unsigned long long srcseed = l2c_subseed(ctx->obf_seed, "src.pool");
    int k, m, i;

    if (ctx->module_count <= 0 || ctx->proto_count <= 0) {
        return;
    }
    srcname = (char (*)[LUA2C_MODNAME_MAX + 2]) calloc((size_t) ctx->module_count,
                                                       sizeof(*srcname));
    if (srcname == NULL) {
        fprintf(stderr, "lua2c: debug_shim 源池分配失败\n");
        exit(1);
    }
    for (m = 0; m < ctx->module_count; m++) {
        if (ctx->strip_meta && !ctx->plain_paths) {
            unsigned long long h = obf_mix(fnv64(ctx->modules[m].path,
                                                 strlen(ctx->modules[m].path)) ^ srcseed);
            snprintf(srcname[m], sizeof(srcname[m]), "@m%016llx", h);
        } else {
            /* path_hash=off（--plain-paths / 未去元数据）：与既有模块路径同口径，
               保留明文相对路径——这是显式调试态，不是产物默认形态。 */
            snprintf(srcname[m], sizeof(srcname[m]), "@%s", ctx->modules[m].path);
        }
    }

    fprintf(out, "\n/* ===== debug.getinfo 垫片（--debug-shim）：源池 / 行号 / 元数据 ===== */\n");
    fprintf(out, "/* 源池：strip_meta 口径（FNV-1a(path) ⊕ 子种子），无源码文件名明文；\n"
                 "   同一模块的全部 proto 共享同一源名（与解释器 p->source 同构）。 */\n");
    fprintf(out, "static const char *const L2C_SRC_POOL[] = {\n");
    for (k = 0; k < ctx->proto_count; k++) {
        m = l2c_module_of(ctx, k);
        fprintf(out, "    \"%s\",\n", (m >= 0) ? srcname[m] : "@m0000000000000000");
    }
    fprintf(out, "};\n");

    fprintf(out, "/* 行号区间：每 proto (linedefined, lastlinedefined)；release 口径（strip_line\n"
                 "   或 dump_strip）= 全 0，不泄漏行号分布。 */\n");
    fprintf(out, "static const unsigned int L2C_LINE_RANGE[] = {\n");
    for (k = 0; k < ctx->proto_count; k++) {
        Proto *pp = ctx->protos[k];
        unsigned int ld = 0, lld = 0;
        if (lines_on) {
            ld = (unsigned int) pp->linedefined;
            lld = (unsigned int) pp->lastlinedefined;
        }
        fprintf(out, "    %u, %u,\n", ld, lld);
    }
    fprintf(out, "};\n");

    fprintf(out, "/* 元数据：每 proto (nparams, isvararg, nups, is_main)；is_main = 模块入口 chunk */\n");
    fprintf(out, "static const unsigned char L2C_PROTO_META[] = {\n");
    for (k = 0; k < ctx->proto_count; k++) {
        Proto *pp = ctx->protos[k];
        m = l2c_module_of(ctx, k);
        /* isvararg 取 Proto.is_vararg（源码级声明：parlist 遇到 '...' 置 1，主 chunk 恒 1），
           不取 ldebug.c 的 isvararg(p) 宏 —— 那个宏读 Proto.flag，而 luaF_newproto 从未
           初始化 flag（只由 luaK_vapar2local 置 PF_VATAB），所以原生 getinfo 的 isvararg
           读的是未初始化内存位、非确定（开发期实测同一文件两次运行可 true/false 翻转）。
           AOT 侧给确定性语义：函数声明了 '...' ⇔ isvararg=true。 */
        fprintf(out, "    %d, %d, %d, %d,\n", (int) pp->numparams,
                (pp->is_vararg != 0) ? 1 : 0, (int) pp->sizeupvalues,
                (m >= 0 && ctx->modules[m].first == k) ? 1 : 0);
    }
    fprintf(out, "};\n");

    for (k = 0; k < ctx->proto_count; k++) {
        cap += (unsigned int) ctx->protos[k]->sizecode;
    }
    off = (unsigned int *) calloc((size_t) ctx->proto_count + 1, sizeof(unsigned int));
    flat = (unsigned int *) calloc((cap > 0) ? cap : 1, sizeof(unsigned int));
    if (off == NULL || flat == NULL) {
        fprintf(stderr, "lua2c: debug_shim 行集分配失败\n");
        exit(1);
    }
    total = 0;
    for (k = 0; k < ctx->proto_count; k++) {
        off[k] = total;
        if (lines_on) {
            total += (unsigned int) l2c_proto_lineset(ctx->protos[k], flat + total);
        }
    }
    off[ctx->proto_count] = total;

    fprintf(out, "/* 有效行集（debug.getinfo(f,\"L\").activelines）：collectvalidlines 同口径 */\n");
    fprintf(out, "static const unsigned int L2C_LINESET_OFF[] = {");
    for (k = 0; k <= ctx->proto_count; k++) {
        fprintf(out, "%s%u", k ? ", " : "", off[k]);
    }
    fprintf(out, "};\n");
    fprintf(out, "static const unsigned int L2C_LINESET[] = {");
    if (total == 0) {
        fprintf(out, "0");
    } else {
        for (i = 0; i < (int) total; i++) {
            fprintf(out, "%s%u", i ? ", " : "", flat[i]);
        }
    }
    fprintf(out, "};\n");

    free(srcname);
    free(off);
    free(flat);
}

void codegen_finish(CodegenCtx *ctx) {
    FILE *out;
    int k;

    if (!ctx->out) {
        return;
    }
    out = ctx->out;

    /* F1：离开最后一个 proto 的平移宏，驱动器/初始化代码回到原生基址。 */
    if (ctx->reg_shuffle) {
        fprintf(out, "#undef L2C_BASE\n#define L2C_BASE(L) ((L)->ci->func.p + 1)\n");
    }

    /* T2 cipher_pool：运行端解密函数指针表（表序随种子洗牌）与 AID 掩码。
       外部链接定义落在驱动器：inline_rt.h 的 dispatch_cp 以 extern 引用。
       表里看不到算法名——攻击者只能拿到四个匿名函数指针 + 洗牌后的槽位。 */
    if (ctx->cipher_pool) {
        int ti;
        l2c_cp_setup(l2c_subseed(ctx->obf_seed, "vmp.cipher"));
        fprintf(out, "/* T2 算法池：表序种子洗牌（槽位=%d），算法 ID 经 AID^掩码隐藏 */\n",
                l2c_cp_slot);
        fprintf(out, "const l2c_vmp_decfn l2c_vmp_dec_tab[] = {");
        for (ti = 0; ti < L2C_CP_NALG; ti++) {
            fprintf(out, "%s l2c_cp_dec_tab[%d]", ti ? "," : "", l2c_cp_ord[ti]);
        }
        fprintf(out, " };\n");
        fprintf(out, "const unsigned int l2c_cp_aid_mask = 0x%08xu;\n", l2c_cp_mask);
    }

    /* bvmp_isa：逆映射表发射（stored op -> 原 op；未占据槽 = trap）。 */
    if (ctx->bvmp_isa) {
        int ti;
        l2c_bvmp_setup(l2c_subseed(ctx->obf_seed, "vmp.isa"));
        fprintf(out, "/* bvmp_isa 逆映射表（stored -> orig；128 槽池）*/\n");
        fprintf(out, "const unsigned char l2c_bvmp_inv[L2C_BVMP_NSLOT] = {");
        for (ti = 0; ti < L2C_BVMP_NSLOT; ti++) {
            fprintf(out, "%s0x%02x", (ti == 0) ? "" : ", ", l2c_bvmp_s2o[ti]);
        }
        fprintf(out, "\n};\n\n");
    }

    /* 字符串加密：密钥 + 密文数组必须在 lua2c_init_state 之前落盘。
       chacha20.h 放在这里 include 而不是 emit_includes：codegen_init 时
       ctx->encrypt_strings 还没赋值（main 在 codegen_init 之后才设）。 */
    if (ctx->encrypt_strings) {
        fprintf(out, "#include \"chacha20.h\"\n\n");
        emit_enc_key(ctx);
        emit_enc_strings(ctx);
    }

    /* 每个非入口模块一个 opener：只负责造 _ENV cell 并交出 chunk 闭包。
       常量的初始化与锚定统一在 lua2c_init_state 里做（每个 state 只跑一次）。
       下标当后缀保证唯一——模块名里可能带 '.' 或非法标识符字符。 */
    for (k = 0; k < ctx->module_count; k++) {
        l2c_assert_stub_nup(ctx, ctx->modules[k].first, 1);   /* T4：chunk 恒 1 upvalue */
        fprintf(out, "static int lua2c_mod_%d(lua_State *L) {\n", k);
        /* package.preload 的 loader 就是 chunk 本身：require 会直接调用它，
           返回值即模块值。所以这里必须把 chunk 跑起来，不能只交出闭包。 */
        fprintf(out, "    int l2c_base = lua_gettop(L);\n");
        fprintf(out, "    lua_pushglobaltable(L);\n");
        fprintf(out, "    lua_createtable(L, 1, 0);\n");
        /* T1 cell_tag：_ENV cell 置位 */
        if (ctx->cell_tag) {
            fprintf(out, "    l2c_mark_box(hvalue(s2v(L->top.p - 1)));\n");
        }
        fprintf(out, "    lua_insert(L, -2);\n");
        fprintf(out, "    lua_rawseti(L, -2, 1);\n");
        fprintf(out, "    lua_pushcclosure(L, proto%d, 1);\n", ctx->modules[k].first);
        fprintf(out, "    lua_call(L, 0, LUA_MULTRET);\n");
        fprintf(out, "    return lua_gettop(L) - l2c_base;\n");
        fprintf(out, "}\n\n");
    }

    /* ---------------- AOT 兼容垫片：proto 指针表 + upvalue 名表 ---------------- */
    /* AOT 闭包的 upvalue 槽是 cell 表；垫片据此让 debug.* / setfenv/getfenv 语义对齐。 */
    fprintf(out, "static lua_CFunction const L2C_PROTO_LIST[] = {\n");
    for (k = 0; k < ctx->proto_count; k++) {
        fprintf(out, "    proto%d%s\n", k, (k + 1 < ctx->proto_count) ? "," : "");
    }
    fprintf(out, "};\n");
    fprintf(out, "static const unsigned int L2C_PROTO_COUNT = %d;\n", ctx->proto_count);

    /* 尾调用 trampoline：AOT proto 函数指针登记表（--tail-tramp 时发射；
       定义在驱动器、extern 在 inline_rt.h 的 L2C_TAIL_TRAMP 段）。
       VMP proto 的 dispatch 体按 precallC 新帧假设设计，不入表 —— 尾调用
       目标为 VMP proto 时 e_TAILCALL 运行期自动回退嵌套路径。 */
    if (ctx->tail_tramp) {
        int cnt = 0;
        fprintf(out, "\n/* 尾调用 trampoline：AOT proto 直调登记表（VMP proto 不入表）*/\n");
        fprintf(out, "const lua_CFunction l2c_aot_fns[] = {\n    ");
        for (k = 0; k < ctx->proto_count; k++) {
            if ((ctx->vmp || ctx->bvmp_isa) && vmp_selected(ctx, k)) {
                continue;
            }
            fprintf(out, "%sproto%d", cnt ? ", " : "", k);
            cnt++;
        }
        if (cnt == 0) {
            fprintf(out, "NULL");
        }
        fprintf(out, "\n};\n");
        fprintf(out, "const int l2c_aot_fns_n = %d;\n\n", cnt);
    }

    fprintf(out, "static const char *const L2C_UPNAMES[] = {\n");
    for (k = 0; k < ctx->proto_count; k++) {
        Proto *pp = ctx->protos[k];
        int j;
        for (j = 0; j < pp->sizeupvalues; j++) {
            TString *nm = pp->upvalues[j].name;
            const char *ns = (nm != NULL) ? getstr(nm) : "";
            char nb[16];
            /* P0-4：--rand-upnames 时非 _ENV/非空名改为 KDF 派生词形（与 dump
               路径同源派生）；关闭态 ns 原样，产物逐字节不变。 */
            if (ctx->rand_upnames && nm != NULL && !l2c_upname_is_env(nm)) {
                l2c_upname_gen(ctx->obf_seed, k, j, nb, (unsigned)sizeof nb);
                ns = nb;
            }
            fprintf(out, "    ");
            lua2c_emit_cstring(out, ns, strlen(ns));
            fprintf(out, ",\n");
        }
    }
    fprintf(out, "    \"\"\n};\n");
    fprintf(out, "static const unsigned short L2C_UPNAME_OFF[] = {");
    {
        int acc = 0;
        for (k = 0; k < ctx->proto_count; k++) {
            fprintf(out, "%d, ", acc);
            acc += ctx->protos[k]->sizeupvalues;
        }
        fprintf(out, "%d};\n", acc);
    }
    if (ctx->debug_shim) {
        emit_debug_shim_tables(ctx);
    }
    fprintf(out, "#include \"aot_compat.h\"\n\n");

    /* ---------------- 状态级初始化 ---------------- */
    /* 一个项目里每个 .lua 入口（main / main1 / apigl ...）都是独立 LuaState，
       常量锚定与 preload 注册必须在每个 state 上各做一次，且只能做一次。 */
    if (ctx->reaction) {
        /* reaction 跨 TU 共享态的定义（L2C_REACTION_EXTERN 下头文件只有 extern 声明） */
        fprintf(out, "volatile int _l2c_reaction;\n");
        fprintf(out, "volatile int _l2c_poisoned;\n");
        fprintf(out, "volatile int _l2c_pending;\n");
        fprintf(out, "volatile unsigned long long _l2c_deadline_ms;\n");
        fprintf(out, "volatile unsigned long long _l2c_react_junk;\n");
    }
    if (ctx->vault && ctx->reaction == 1 && ctx->keyed_const) {
        /* R1 升级毒化钩子（文件级静态函数；init_state 内只赋 hook 一次）：
           vault 升级发生在运行期——init 期的 l2c_react_degrade_consts 只消费
           init 期 guard 命中（_l2c_poisoned 那时为 0），摸不到 vault 升级。
           这里补 K 表逐项污染：只动数值载荷，不动类型标签（不崩、字符串不动），
           升级后所有 keyed 派生常数输出垃圾（R1 语义可观测）。 */
        int di;
        fprintf(out, "static void l2c_vault_poison_all(void) {\n");
        fprintf(out, "    if (!_l2c_poisoned) { return; }\n");
        for (di = 0; di < ctx->proto_count; di++) {
            if (ctx->protos[di]->sizek > 0) {
                fprintf(out, "    l2c_react_degrade_consts(K_%d, %d);\n", di, ctx->protos[di]->sizek);
            }
        }
        fprintf(out, "}\n\n");
    }
    /* P0-7：state 注册键 —— rand_lit 时按种子派生 16 字母形态，产物内不落
       历史键 lua2c_state_inited（该键本身是 l2c 指纹）；关闭态原样。 */
    {
        static char l2c_state_key[24] = "lua2c_state_inited";
        if (ctx->rand_lit) {
            static const char _al[] = "abcdefghijklmnopqrstuvwxyz";
            unsigned long long h = l2c_subseed(ctx->obf_seed, "state.inited");
            int ki;
            for (ki = 0; ki < 16; ki++) {
                h = obf_mix(h + 0x9E3779B97F4A7C15ULL);
                l2c_state_key[ki] = _al[h % 26u];
            }
            l2c_state_key[16] = '\0';
        }
        ctx->state_key[0] = '\0';
        snprintf(ctx->state_key, sizeof ctx->state_key, "%s", l2c_state_key);
    }
    fprintf(out, "static void lua2c_init_state(lua_State *L) {\n");
    fprintf(out, "    int l2c_top = lua_gettop(L);\n");
    fprintf(out, "    lua_getfield(L, LUA_REGISTRYINDEX, \"%s\");\n", ctx->state_key);
    fprintf(out, "    if (lua_toboolean(L, -1)) { lua_settop(L, l2c_top); return; }\n");
    fprintf(out, "    lua_settop(L, l2c_top);\n\n");
    if (ctx->debug_shim) {
        /* debug.getinfo 垫片：除 proto/upvalue 表外再交出源池/行号/元数据/行集，
           由 l2c_compat_install_ex 安装并保存原生 getinfo 作回退。 */
        fprintf(out, "    l2c_compat_install_ex(L, L2C_PROTO_LIST, L2C_PROTO_COUNT, L2C_UPNAMES, L2C_UPNAME_OFF,\n");
        fprintf(out, "        L2C_SRC_POOL, L2C_LINE_RANGE, L2C_PROTO_META, L2C_LINESET_OFF, L2C_LINESET);\n\n");
    } else {
        fprintf(out, "    l2c_compat_install(L, L2C_PROTO_LIST, L2C_PROTO_COUNT, L2C_UPNAMES, L2C_UPNAME_OFF);\n\n");
    }
    emit_const_inits(ctx);
    if (ctx->reaction && !ctx->guard_mask) {
        /* reaction≠r0 且无 guard pass 时也要设档位（W1 vault 升级阶梯是独立于
           guard 探测的触发源：on_hit 由 vault 失配驱动，_l2c_reaction 必须生效）。
           有 guard_mask 时档位由下方原路径发射（不重复）。 */
        fprintf(out, "    l2c_react_set(%d);\n", ctx->reaction);
    }
    if (ctx->guard_mask) {
        /* sig_verify：先 emit 期望签名与包名常量（keyed 混淆可选——摘要本身
           不含明文敏感信息，但包名会暴露应用身份，用 keyed 同款异或藏起来）。 */
        if (ctx->guard_mask & 4) {
            /* 生成期随机异或密钥：摘要常量以 xored 形式落 .rodata，运行期用
               同一密钥还原。密钥与密文同存意味着这不是加密——目的是让
               strings/反编译无法直接 grep 出 64 位 hex 摘要，抬高门槛即可。 */
            unsigned int seed = (unsigned int)(l2c_subseed(ctx->obf_seed, "sig.mask") ^ 0x51C4LL);
            unsigned char sk = (unsigned char)(seed | 1);
            fprintf(out, "    { static char _sig[65]; int _si;\n");
            fprintf(out, "      static const char _sigh[] = {");
            {
                const char *exp = (ctx->sig_sha256[0] != '\0') ? ctx->sig_sha256 :
                                  "0000000000000000000000000000000000000000000000000000000000000000";
                int ci;
                for (ci = 0; ci < 64; ci++) {
                    fprintf(out, "%s0x%02x", ci ? ", " : "", (unsigned char)(exp[ci] ^ sk));
                }
            }
            fprintf(out, "};\n");
            fprintf(out, "      for (_si = 0; _si < 64; _si++) { _sig[_si] = (char)(_sigh[_si] ^ (unsigned char)0x%02x); }\n", sk);
            fprintf(out, "      _sig[64] = 0;\n");
            fprintf(out, "      l2c_sig_expected = _sig;\n");
            if (ctx->pkg_name[0] != '\0' && !ctx->rand_lit) {
                fprintf(out, "      l2c_pkg_name = ");
                lua2c_emit_cstring(out, ctx->pkg_name, strlen(ctx->pkg_name));
                fprintf(out, ";\n");
            } else if (ctx->pkg_name[0] != '\0') {
                /* P0-3：包名不落明文 —— 种子派生单字节 key，XOR 形态落 .rodata，
                   运行期同一 key 还原到 static 缓冲（与 _sigh 同款手法）。 */
                size_t pl = strlen(ctx->pkg_name), pi;
                unsigned char pkb = (unsigned char)((l2c_subseed(ctx->obf_seed, "pkg.name") ^ 0x2F17ULL) | 1);
                fprintf(out, "      { static char _pk[%u]; static const char _pkh[] = {",
                        (unsigned)(pl + 1));
                for (pi = 0; pi < pl; pi++) {
                    fprintf(out, "%s0x%02x", pi ? ", " : "",
                            (unsigned char)((unsigned char)ctx->pkg_name[pi] ^ pkb));
                }
                fprintf(out, "};\n        for (_si = 0; _si < %u; _si++) { _pk[_si] = (char)(_pkh[_si] ^ (unsigned char)0x%02x); }\n",
                        (unsigned)pl, pkb);
                fprintf(out, "        _pk[%u] = 0; l2c_pkg_name = _pk; }\n", (unsigned)pl);
            }
            fprintf(out, "    }\n");
        }
        if (ctx->guard_mask & 8) {
            /* integrity：期望哈希占位（L2C_TEXT_CHECK_*），两遍编译法回填——
               第一遍编译后从 p1 .so 读金丝雀 l2c_canary 序言真实字节算 fnv1a64，
               第二遍编译以 -DL2C_TEXT_CHECK_HI/LO 注入真实期望值。 */
            fprintf(out, "    l2c_integrity_check();\n");
        }
        if (ctx->reaction) {
            fprintf(out, "    l2c_react_set(%d);\n", ctx->reaction);   /* reaction 档位（r0 不发射 → 产物零变化） */
        }
        fprintf(out, "    l2c_guard_init(%d, L);\n", ctx->guard_mask);
        /* 月壳接收器桥：探测命中时 require 接收器模块并回调对应方法。
           pcall 保护——独立 runner / 未注入接收器的场景静默跳过。 */
        fprintf(out, "    if (_l2c_traced) {\n");
        fprintf(out, "        lua_getglobal(L, \"require\");\n");
        fprintf(out, "        lua_pushstring(L, \"com.lunarcrust.shell.muling.guard\");\n");
        fprintf(out, "        if (lua_pcall(L, 1, 1, 0) == 0 && lua_istable(L, -1)) {\n");
        if (ctx->guard_mask & 1) {
            fprintf(out, "            if (_l2c_traced & 1) { lua_getfield(L, -1, \"onDebuggerAttached\"); if (lua_isfunction(L, -1)) { lua_pushnil(L); if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); } } else { lua_pop(L, 1); } }\n");
        }
        if (ctx->guard_mask & 2) {
            fprintf(out, "            if (_l2c_traced & 2) { lua_getfield(L, -1, \"onFridaArtifacts\"); if (lua_isfunction(L, -1)) { lua_pushnil(L); if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); } } else { lua_pop(L, 1); } }\n");
        }
        if (ctx->guard_mask & 4) {
            fprintf(out, "            if (_l2c_traced & 4) { lua_getfield(L, -1, \"onSignatureMismatch\"); if (lua_isfunction(L, -1)) { lua_pushnil(L); if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); } } else { lua_pop(L, 1); } }\n");
        }
        if (ctx->guard_mask & 8) {
            fprintf(out, "            if (_l2c_traced & 8) { lua_getfield(L, -1, \"onIntegrityViolation\"); if (lua_isfunction(L, -1)) { lua_pushnil(L); if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); } } else { lua_pop(L, 1); } }\n");
        }
        if (ctx->guard_mask & 16) {
            /* anti_emulator：带命中原因串回调（arch / kernel N not in [a,b] / mumu / board / qemu / storage） */
            fprintf(out, "            if (_l2c_traced & 16) { lua_getfield(L, -1, \"onEmulatorDetected\"); if (lua_isfunction(L, -1)) { lua_pushstring(L, l2c_emu_reason); if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); } } else { lua_pop(L, 1); } }\n");
        }
        if (ctx->guard_mask & 32) {
            /* anti_hook：带命中原因串回调（tracefs probe / inline hook / anon exec map） */
            fprintf(out, "            if (_l2c_traced & 32) { lua_getfield(L, -1, \"onHookDetected\"); if (lua_isfunction(L, -1)) { lua_pushstring(L, l2c_emu_reason); if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); } } else { lua_pop(L, 1); } }\n");
        }
        fprintf(out, "            lua_pop(L, 1);\n");
        fprintf(out, "        } else {\n");
        fprintf(out, "            lua_pop(L, 1);\n");
        fprintf(out, "        }\n");
        fprintf(out, "    }\n");
        if (ctx->reaction) {
            /* reaction 处置：r1 污染 keyed 种子 + K 表（不可逆，无 libc 出口）；
               r2 只置隐藏位（终止延后到无栈关联检查点）。 */
            fprintf(out, "    if (_l2c_traced) { l2c_react_on_hit(); }\n");
            if (ctx->reaction == 1 && ctx->keyed_const) {
                int di;
                fprintf(out, "    if (_l2c_poisoned) {\n");
                for (di = 0; di < ctx->proto_count; di++) {
                    if (ctx->protos[di]->sizek > 0) {
                        fprintf(out, "        l2c_react_degrade_consts(K_%d, %d);\n", di, ctx->protos[di]->sizek);
                    }
                }
                fprintf(out, "    }\n");
            }
        }
        if (ctx->guard_mask & 8) {
            /* integrity 扩面：多锚点分段校验（构建脚本 -DL2C_ANCHOR_* 回填）。
               放在 guard_init 之后——guard_init 起始会复位 _l2c_traced。 */
            fprintf(out, "    l2c_integrity_ext_check();\n");
        }
    }
    if (ctx->vault) {
        /* ===== W1 值完整性 v1（受控槽 vault）安装（--vault 时发射）=====
           种子/registry 键/升级阈值由构建种子派生；API 表名 = LC_VAULT_API
           （默认 vault，产物中不出现 l2c.protect 字样；registry 键用 vm_ 前缀，
           与 W2 scrub 独立——vault 开启即无 l2c 字样键）。 */
        unsigned long long vseed = ctx->obf_seed ^ 0x5641554C545631ULL;   /* "VAULTV1" */
        unsigned long long rk = obf_mix(vseed ^ 0x564D4B45ULL);           /* "VMKE" */
        int vt = (int)(obf_mix(vseed ^ 0x54484DULL) % 3u);                /* 升级阈值 3~5 */
        char regkey[24];
        snprintf(regkey, sizeof(regkey), "mk%016llx", rk);
        fprintf(out, "    l2c_vault_seed = 0x%016llxULL;\n", vseed);
        fprintf(out, "    l2c_vault_regkey = ");
        lua2c_emit_cstring(out, regkey, strlen(regkey));
        fprintf(out, ";\n");
        fprintf(out, "    l2c_vault_threshold = %d;\n", 3 + vt);
        if (ctx->reaction == 1 && ctx->keyed_const) {
            fprintf(out, "    l2c_vault_poison_hook = l2c_vault_poison_all;\n");
        }
        fprintf(out, "    l2c_vault_install(L, ");
        lua2c_emit_cstring(out, ctx->vault_api, strlen(ctx->vault_api));
        fprintf(out, ");\n");
    }
    fprintf(out, "\n");

    /* 注册进 package.preload：preload 的 searcher 排在 package.searchers 首位，
       AOT 模块因此优先于磁盘上的同名 .lua，代码里的 require 不需要任何改动。
       package 缺失（裁剪过的运行时）时静默跳过，不影响入口 chunk。 */
    fprintf(out, "    lua_getglobal(L, \"package\");\n");
    fprintf(out, "    if (lua_istable(L, -1)) {\n");
    fprintf(out, "        lua_getfield(L, -1, \"preload\");\n");
    fprintf(out, "        if (lua_istable(L, -1)) {\n");
    for (k = 0; k < ctx->module_count; k++) {
        fprintf(out, "            lua_pushcfunction(L, lua2c_mod_%d);\n", k);
        fprintf(out, "            lua_setfield(L, -2, ");
        lua2c_emit_cstring(out, ctx->modules[k].name, strlen(ctx->modules[k].name));
        fprintf(out, ");\n");
    }
    fprintf(out, "            lua_pushboolean(L, 1);\n");
    fprintf(out, "            lua_setfield(L, LUA_REGISTRYINDEX, \"%s\");\n", ctx->state_key);
    fprintf(out, "        }\n");
    fprintf(out, "        lua_pop(L, 1);\n");
    fprintf(out, "    }\n");
    fprintf(out, "    lua_pop(L, 1);\n\n");

    fprintf(out, "}\n\n");

    /* ---------------- 路径分派 ---------------- */
    /* 后缀匹配：path 以 "<相对路径>" 结尾，且前一个字符是 '/'（或两者等长）。
       多个候选时取最长命中 —— "ui/guide/main.lua" 必须优先于 "main.lua"。
       strip_meta 时不再嵌入路径明文，改为「长度 + FNV-1a 64」匹配：
       运行期对 path 的末 rl 个字节算哈希与常量比较，长度只暴露位数不暴露内容。
       --plain-paths（medium.path_hash=off）时保留明文 strcmp，仅调试用。 */
    if (ctx->strip_meta && !ctx->plain_paths) {
        fprintf(out, "static unsigned long long lua2c_fnv(const char *s, size_t n) {\n");
        fprintf(out, "    unsigned long long h = 1469598103934665603ULL;\n");
        fprintf(out, "    size_t i;\n");
        fprintf(out, "    for (i = 0; i < n; i++) { h ^= (unsigned char) s[i]; h *= 1099511628211ULL; }\n");
        fprintf(out, "    return h;\n");
        fprintf(out, "}\n\n");
    }
    fprintf(out, "int lua2c_has_entry(const char *path) {\n");
    fprintf(out, "    size_t pl, rl;\n");
    fprintf(out, "    if (path == NULL) { return 0; }\n");
    fprintf(out, "    pl = strlen(path);\n");
    for (k = 0; k < ctx->module_count; k++) {
        size_t rl = strlen(ctx->modules[k].path);
        fprintf(out, "    rl = %d;\n", (int) rl);
        if (ctx->strip_meta && !ctx->plain_paths) {
            fprintf(out, "    if (rl <= pl && lua2c_fnv(path + pl - rl, rl) == 0x%016llxULL && (rl == pl || path[pl - rl - 1] == '/')) { return 1; }\n",
                    fnv64(ctx->modules[k].path, rl));
        } else {
            fprintf(out, "    if (rl <= pl && strcmp(path + pl - rl, ");
            lua2c_emit_cstring(out, ctx->modules[k].path, rl);
            fprintf(out, ") == 0 && (rl == pl || path[pl - rl - 1] == '/')) { return 1; }\n");
        }
    }
    fprintf(out, "    return 0;\n");
    fprintf(out, "}\n\n");

    fprintf(out, "int lua2c_open_entry(lua_State *L, const char *path) {\n");
    fprintf(out, "    size_t pl, rl, best_len = 0;\n");
    fprintf(out, "    int best = -1;\n");
    fprintf(out, "    if (path == NULL) { return 0; }\n");
    fprintf(out, "    pl = strlen(path);\n");
    for (k = 0; k < ctx->module_count; k++) {
        size_t rl = strlen(ctx->modules[k].path);
        fprintf(out, "    rl = %d;\n", (int) rl);
        if (ctx->strip_meta && !ctx->plain_paths) {
            fprintf(out, "    if (rl <= pl && lua2c_fnv(path + pl - rl, rl) == 0x%016llxULL && (rl == pl || path[pl - rl - 1] == '/') && rl > best_len)"
                        " { best_len = rl; best = %d; }\n", fnv64(ctx->modules[k].path, rl), k);
        } else {
            fprintf(out, "    if (rl <= pl && strcmp(path + pl - rl, ");
            lua2c_emit_cstring(out, ctx->modules[k].path, rl);
            fprintf(out, ") == 0 && (rl == pl || path[pl - rl - 1] == '/') && rl > best_len)"
                        " { best_len = rl; best = %d; }\n", k);
        }
    }
    fprintf(out, "    if (best < 0) { return 0; }\n\n");
    fprintf(out, "    lua2c_init_state(L);\n");
    fprintf(out, "    switch (best) {\n");
    for (k = 0; k < ctx->module_count; k++) {
        l2c_assert_stub_nup(ctx, ctx->modules[k].first, 1);   /* T4 */
        fprintf(out, "    case %d:\n", k);
        /* 入口 chunk 的 _ENV 也装箱成 cell，保证「所有 upvalue 都是 cell」这一不变量，
           闭包内 GETUPVAL/GETTABUP 才能无分支地解箱 */
        fprintf(out, "        lua_pushglobaltable(L);\n");
        fprintf(out, "        lua_createtable(L, 1, 0);\n");
        /* T1 cell_tag：_ENV cell 置位 */
        if (ctx->cell_tag) {
            fprintf(out, "        l2c_mark_box(hvalue(s2v(L->top.p - 1)));\n");
        }
        fprintf(out, "        lua_insert(L, -2);\n");
        fprintf(out, "        lua_rawseti(L, -2, 1);\n");
        fprintf(out, "        lua_pushcclosure(L, proto%d, 1);\n", ctx->modules[k].first);
        fprintf(out, "        break;\n");
    }
    fprintf(out, "    }\n");
    fprintf(out, "    return 1;\n");
    fprintf(out, "}\n\n");

    /* 向后兼容：等价于打开入口 main.lua */
    fprintf(out, "int luaopen_app(lua_State *L) {\n");
    fprintf(out, "    lua2c_init_state(L);\n");
    l2c_assert_stub_nup(ctx, ctx->modules[0].first, 1);   /* T4 */
    if (ctx->reaction) {
        fprintf(out, "    l2c_react_tick();\n");   /* R2 检查点：luaopen_app 尾（init 后周期路径） */
    }
    if (ctx->guard_mask) {
        /* guard 命中摘要：inline_rt.h 的 l2c_guard_log（stderr + logcat）。 */
        fprintf(out, "    if (_l2c_traced) { l2c_guard_log(_l2c_traced, l2c_emu_reason); }\n");
    }
    fprintf(out, "    lua_pushglobaltable(L);\n");
    fprintf(out, "    lua_createtable(L, 1, 0);\n");
    /* T1 cell_tag：_ENV cell 置位 */
    if (ctx->cell_tag) {
        fprintf(out, "    l2c_mark_box(hvalue(s2v(L->top.p - 1)));\n");
    }
    fprintf(out, "    lua_insert(L, -2);\n");
    fprintf(out, "    lua_rawseti(L, -2, 1);\n");
    fprintf(out, "    lua_pushcclosure(L, proto%d, 1);\n", ctx->modules[0].first);
    fprintf(out, "    return 1;\n");
    fprintf(out, "}\n");
    /* ===== AOT 扩展点 =====
     *
     * HOST_APP本体的 luajava.c 只提供三个函数指针，完全不认识 lua2c。
     * 这里用【静态初始化表达式】把 AOT 实现挂上去 —— 不用
     * __attribute__((constructor))，因为 -flto 会把 constructor 生成的
     * .init_array 条目当作 dead 丢弃，导致指针恒为 NULL。
     * 普通构建里没有这个文件，三个指针保持 NULL，行为与原生完全一致。
     */
    fprintf(out, "static int lua2c_ext_load(lua_State *L, const char *path) {\n");
    fprintf(out, "    if (!lua2c_has_entry(path)) { return 0; }\n");
    fprintf(out, "    lua2c_open_entry(L, path);\n");
    fprintf(out, "    return 1;\n");
    fprintf(out, "}\n\n");

    fprintf(out, "static int lua2c_ext_is_entry(const char *path) {\n");
    fprintf(out, "    return lua2c_has_entry(path) ? 1 : 0;\n");
    fprintf(out, "}\n\n");

    fprintf(out, "static void lua2c_ext_init(lua_State *L) {\n");
    fprintf(out, "    lua2c_init_state(L);\n");
    if (ctx->reaction) {
        fprintf(out, "    l2c_react_tick();\n");   /* R2 检查点：ext_init 尾 */
    }
    if (ctx->guard_mask) {
        /* guard 命中摘要：inline_rt.h 的 l2c_guard_log（stderr + logcat）。 */
        fprintf(out, "    if (_l2c_traced) { l2c_guard_log(_l2c_traced, l2c_emu_reason); }\n");
    }
    fprintf(out, "}\n\n");

    fprintf(out, "int (*lc_host_load_ext)(lua_State *, const char *) = lua2c_ext_load;\n");
    fprintf(out, "int (*lc_host_is_entry_ext)(const char *) = lua2c_ext_is_entry;\n");
    fprintf(out, "void (*lc_host_init_ext)(lua_State *) = lua2c_ext_init;\n");
    /* guard 字符串池 + 访问器（定义放在文件尾：inline_rt.h 里只有前向声明）。
       P0-6：--gs-ext 单独开启（无 guard pass）也必须发池 —— L2C_GS_EXT 下
       anti_hook 的 EVBASE/enable 引用 l2c_gs，没有池定义 = 链接失败。
       C3 收口：--gs-shuffle 开启时无论 ext 是否存在都发池（EXT 三条无条件
       入池，emit_guard_pool 内 next 随 shuffle 放行；ext/shuffle 解耦，
       shuffle 关闭时此门禁与历史逐字一致）。 */
    if (ctx->guard_mask || ctx->gs_ext || ctx->gs_shuffle) {
        emit_guard_pool(ctx, out);
    }

    /* 尾调用 trampoline（--tail-tramp）：guard 探测的 l2c_gs 引用在非
       guard 产物里由 inline_rt.h 的 L2C_TAIL_TRAMP 回退表自持（每 TU
       一份明文表，未引用者被编译器丢弃），驱动器无需额外发射。 */
    (void)out;

    fclose(out);
    ctx->out = NULL;

    /* W2：scrub 开启时写随机名头文件（产物编译时 include） */
    if (ctx->scrub_l2c) {
        emit_l2c_scrubnames(ctx);
    }
    /* P2-B：--scrub-vmp-str 开态写编码池头（emit_includes2 已发射 include） */
    if (l2c_emit_vstr_inc) {
        emit_l2c_vstr(ctx);
    }

    /* --profile-out：per-proto 冷热名单（LunarCrust ir pass 门控输入）。
       hot = 含回边（proto_has_backedge 同一判据），ir selective pass 只上 cold。 */
    if (ctx->profile_out[0] != '\0') {
        FILE *pf = fopen(ctx->profile_out, "w");
        if (pf != NULL) {
            int pi;
            for (pi = 0; pi < ctx->proto_count; pi++) {
                fprintf(pf, "proto%d %s %d\n", pi,
                        proto_has_backedge(ctx->protos[pi]) ? "hot" : "cold",
                        ctx->protos[pi]->sizecode);
            }
            fclose(pf);
        } else {
            fprintf(stderr, "lua2c: cannot write profile: %s\n", ctx->profile_out);
        }
    }

    /* E2 选择性平坦化覆盖日志（stderr，不进产物）：冷热两侧的实际发射形态
       与 proto 总数对得上 = 覆盖可审计；cold == 0 是「无冷 proto 可平坦化」
       的显式信号（构建脚本按它告警，不静默降档）。 */
    if (ctx->flatten == 3) {
        fprintf(stderr,
                "lua2c: flatten-selective: proto=%d cold(flat)=%d hot(shuffled)=%d "
                "hot(as-is)=%d cold_min_codes=%d list=%s\n",
                ctx->proto_count, ctx->flat_cold_n, ctx->flat_shuf_n, ctx->flat_asis_n,
                ctx->cold_min_codes, ctx->flatten_cold[0] ? ctx->flatten_cold : "<derived>");
        if (ctx->flat_cold_n == 0) {
            if (ctx->flatten_cold[0] != '\0') {
                /* 名单非空但一个都没平坦化：典型是 --vmp-cold 与 --flatten-cold
                   同源同名单，冷 proto 已被 VMP 的 dump 委托接管（提前 return），
                   flatten 无 proto 可上。显式说明，别让日志读成「名单为空」。 */
                fprintf(stderr,
                        "lua2c: flatten-selective NOTE: 冷名单 [%s] 的 proto 已被 VMP dump 接管"
                        "（--vmp-cold 优先），本轮无状态机平坦化\n",
                        ctx->flatten_cold);
            } else {
                fprintf(stderr,
                        "lua2c: flatten-selective WARN: 冷名单为空（无 proto 满足 "
                        "cold 且 >= %d 指令）——本轮没有任何状态机平坦化\n",
                        ctx->cold_min_codes);
            }
        }
    } else if (ctx->flatten == 1) {
        fprintf(stderr, "lua2c: flatten-full: proto=%d flat=%d（全量，性能红线自担）\n",
                ctx->proto_count, ctx->flat_cold_n);
    }

    for (k = 0; k < ctx->proto_count; k++) {
        free(ctx->caps[k]);
        ctx->caps[k] = NULL;
    }
    if (ctx->ksupp) {
        for (k = 0; k < ctx->proto_count; k++) {
            free(ctx->ksupp[k]);
        }
        free(ctx->ksupp);
        ctx->ksupp = NULL;
    }
    free(ctx->lc_owner);
    free(ctx->lc_pc);
    free(ctx->lc_a);
    free(ctx->lc_b);
    free(ctx->lc_c);
    free(ctx->lc_chunk);
    ctx->lc_owner = NULL;
    ctx->lc_pc = NULL;
    ctx->lc_a = NULL;
    ctx->lc_b = NULL;
    ctx->lc_c = NULL;
    ctx->lc_chunk = NULL;
    ctx->lc_count = ctx->lc_cap = 0;
}

