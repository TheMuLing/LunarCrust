/*
** seedemit.c — P0-2 / P1-11 / P1-12 构建种子常量生成器
**
** 用法（构建期，与 forkscrub_emit 同模式）：
**   seedemit <16-hex-seed>            输出完整生成头到 stdout
**   seedemit <16-hex-seed> <out.h>    写文件
**
** 派生真源（唯一）：
**   l2c_subseed(master, factor) = SHA-256(master_le64 || factor)[0..8] 小端
** 每类常量独立 factor，单因素泄漏不能反推 master（与 seedkdf.h 设计一致）：
**   fork.protect → LUA_PROTECT_KEY   32 位（dump 端 ldump.c / load 端 lundump.c 同值）
**   fork.int     → LUAC_INT          头校验整型（避开 0）
**   fork.num     → LUAC_NUM          尾数 / 8192.0（除 2 的幂 → IEEE 精确，两端相等）
**   fork.calls   → LUAI_MAXCCALLS     6000..8000 （真机实测：arm64 8MB 栈的 C 栈干净边界≈8888 层；**取实测 0.67~0.9 倍**使派生值成为**绑定约束**——若取 [40000,60000]，所有 arm64 产物实际都饱和在同一物理边界 ~8.9k，种子随机化在主目标平台上可观察为 0。详见 docs §真机验证 V2-4 决议）
**   fork.tag     → L2C_SEED_TAG      8 位短指纹（两端一致性断言，不参与语义）
**   lit.*        → P0-5/P0-8 运行期字面量词形（消息 / chunk 名 / 金丝雀）
**
** 关闭态：构建不注入 -DL2C_SEED_HDR（fork 侧）与 -DL2C_LIT_SEED（inline_rt 侧）
** → 本头不参与任何 TU，产物与基线逐字节一致。
**
** 纪律：两端（lua2c 内嵌 fork + libmoonlua）必须吃同一个生成头；构建脚本
** 用 `lua2c --version` 的 seed 字段与头内值比对，不一致 exit 3。
*/
#include <stdio.h>
#include <stdint.h>
#include <string.h>

unsigned long long l2c_subseed(unsigned long long master, const char *factor);

static const char l2c_alpha[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
#define L2C_ALPHA_N 52u

static uint64_t l2c_mix(uint64_t x) {
    x ^= x >> 30; x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27; x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

/* 词形黑名单：派生词不得含这些指纹子串（大小写都查） */
static const char *const l2c_banned[] = {
    "lua", "Lua", "LUA", "l2c", "L2C", "vmp", "VMP", "Vmp",
    "bad", "BAD", "lcu", "LCU", "moon", "MOON", "oom",
};

static int l2c_banned_hit(const char *s) {
    unsigned i;
    for (i = 0; i < sizeof(l2c_banned) / sizeof(l2c_banned[0]); i++) {
        if (strstr(s, l2c_banned[i]) != NULL) return 1;
    }
    return 0;
}

/* 纯字母词形，确定重试（同 seed 必同结果） */
static void l2c_word(uint64_t h, char *buf, size_t sz, unsigned len) {
    unsigned attempt;
    size_t i;
    if (sz < len + 1) { buf[0] = '\0'; return; }
    for (attempt = 0; attempt < 64; attempt++) {
        for (i = 0; i < len; i++) {
            h = l2c_mix(h + UINT64_C(0x9E3779B97F4A7C15));
            buf[i] = l2c_alpha[h % L2C_ALPHA_N];
        }
        buf[len] = '\0';
        if (!l2c_banned_hit(buf)) return;
    }
    buf[0] = '\0';
}

/* P1-13：错误消息派生模板。'@' = 派生词（6~9 字母），其余原样；
   %s/%d 等格式槽原样保留（printf 契约：个数/类型/顺序不变）。
   条数与 l2c_emsg.h 的槽位一一对应：改这里须同改 fork 头。 */
typedef struct { const char *macro; const char *tpl; } EMsg;
static const EMsg l2c_emsgs[] = {
    { "L2C_EMSG_TYPERR",     "@ @ %s @ %s @%s" },
    { "L2C_EMSG_TOINT",      "@%s @ @ @ @ @@" },
    { "L2C_EMSG_CMP2",       "@ @ @ @ %s @@" },
    { "L2C_EMSG_CMPW",       "@ @ @ %s @ %s" },
    { "L2C_EMSG_DIV0",       "@ @ @ @" },
    { "L2C_EMSG_MOD0",       "@ @ @ @@" },
    { "L2C_EMSG_YIELDC",     "@ @ @ @ @ @ @ @" },
    { "L2C_EMSG_YIELDO",     "@ @ @ @ @ @ @" },
    { "L2C_EMSG_LOADC",      "@ @ @ @ %s @ (@ @ '%s')" },
    { "L2C_EMSG_BADARG",     "@ @ #%d (%s)" },
    { "L2C_EMSG_ARG2",       "@ %s #%d @ '%s' (%s)" },
    { "L2C_EMSG_OPARITH",    "@ @ @" },
    { "L2C_EMSG_OPBITW",     "@ @ @ @" },
    { "L2C_EMSG_OPIDX",      "@" },
    { "L2C_EMSG_OPCALL",     "@" },
    { "L2C_EMSG_OPCAT",      "@" },
    { "L2C_EMSG_OPLEN",      "@ @ @" },
};

/* 逐 token 展开消息模板：'@'→派生词，'%…'→原样格式槽，余者原样。 */
static void l2c_msg_emit(FILE *out, uint64_t msgseed,
                         const char *macro, const char *tpl) {
    char buf[256];
    size_t o = 0;
    const char *q = tpl;
    unsigned wseed = 0;
    while (*q != '\0' && o + 16 < sizeof(buf)) {
        if (*q == '@') {
            char w[16];
            uint64_t h = l2c_mix(msgseed ^
                                 (UINT64_C(0x9E3779B97F4A7C15) * (uint64_t)(++wseed)));
            unsigned len = 6u + (unsigned)(h % 4u);   /* 6..9 字母 */
            l2c_word(h, w, sizeof w, len);
            o += (size_t) snprintf(buf + o, sizeof(buf) - o, "%s", w);
            q++;
        } else if (*q == '%') {
            const char *s = q;
            while (*q != '\0' && *q != ' ') q++;
            o += (size_t) snprintf(buf + o, sizeof(buf) - o, "%.*s",
                                   (int)(q - s), s);
        } else {
            buf[o++] = *q++;
        }
    }
    buf[o] = '\0';
    fprintf(out, "#define %s \"%s\"\n", macro, buf);
}

int main(int argc, char **argv) {
    uint64_t master = 0, tag;
    unsigned long long parsed = 0;
    const char *hx;
    FILE *out = stdout;
    unsigned key, li, maxc, canary, num_mant;
    unsigned mi;
    char w_gh[16], w_oom[16], w_chunk[16], w_stk[16];

    if (argc < 2) {
        fprintf(stderr, "usage: %s <16-hex-seed> [out.h]\n"
                        "       %s <16-hex-seed> <out.h> <subseed-hex> <factor>   /* P1-B 单因素宏头 */\n",
                argv[0], argv[0]);
        return 1;
    }
    /* P1-B（P1-14/P1-16）：subemit 模式 —— 给定派生好的子种子与 factor 名，
     * 发射 <L2C_ upper(factor)> 宏 = 64 位子种子 ULL。生成端 build script 持有
     * factor→子种子的唯一真源，这里只做十六进制→宏的落盘（不再二次派生）。 */
    if (argc >= 5) {
        unsigned long long sub;
        char up[64];
        unsigned ci;
        const char *factor = argv[4];
        if (strlen(argv[3]) != 16 || sscanf(argv[3], "%16llx", &sub) != 1) {
            fprintf(stderr, "seedemit: subseed 必须是 16 位十六进制（得到 %s）\n", argv[3]);
            return 2;
        }
        if (strlen(factor) == 0 || strlen(factor) > 32) {
            fprintf(stderr, "seedemit: factor 名长度非法\n");
            return 2;
        }
        for (ci = 0; factor[ci]; ci++) {
            char c = factor[ci];
            up[ci] = (char) ((c >= 'a' && c <= 'z') ? c - 'a' + 'A'
                             : (c == '.') ? '_' : c);
        }
        up[ci] = '\0';
        out = fopen(argv[2], "w");
        if (!out) { perror(argv[2]); return 3; }
        fprintf(out, "/* generated by seedemit — P1-B per-factor header (do not edit)\n"
                     " * factor=%s subseed=%s（构建侧 KDF 派生，本头只落值）\n */\n",
                factor, argv[3]);
        fprintf(out, "#ifndef L2C_B_%s_H\n#define L2C_B_%s_H\n", up, up);
        fprintf(out, "#define L2C_B_%s 0x%016llxULL\n", up, sub);
        fprintf(out, "#endif\n");
        fclose(out);
        return 0;
    }
    hx = argv[1];
    if (hx[0] == '0' && (hx[1] == 'x' || hx[1] == 'X')) hx += 2;
    if (strlen(hx) != 16 || sscanf(hx, "%16llx", &parsed) != 1) {
        fprintf(stderr, "seedemit: seed 必须是 16 位十六进制（得到 %s）\n", argv[1]);
        return 2;
    }
    master = (uint64_t) parsed;

    key = (unsigned) (l2c_subseed(master, "fork.protect") & 0xFFFFFFFFULL);
    if (key == 0x5A5A5A5AULL || key == 0) key ^= 0x3B7F11C3U;   /* 避开历史默认/零键 */
    li = (unsigned) (0x10000000ULL | (l2c_subseed(master, "fork.int") & 0x0FFFFFFFULL));
    num_mant = (unsigned) (0x00100000ULL + (l2c_subseed(master, "fork.num") % 0x00F00000ULL));
    maxc = (unsigned) (6000ULL + (l2c_subseed(master, "fork.calls") % 2001ULL));   /* [6000,8000]，低于 arm64/host 实测 C 栈边界(8888/11000)，派生值可观察 */
    tag = (unsigned) (l2c_subseed(master, "fork.tag") & 0xFFFFFFFFULL);

    canary = (unsigned) (l2c_subseed(master, "lit.canary") & 0xFFFFFFFFULL);
    if (canary == 0 || canary == 0x4C43555AU) canary ^= 0x91E3B70DU;   /* 避开 0/历史特征值 */

    l2c_word(l2c_subseed(master, "lit.guardhit"), w_gh, sizeof w_gh, 12);
    l2c_word(l2c_subseed(master, "lit.oom"), w_oom, sizeof w_oom, 10);
    l2c_word(l2c_subseed(master, "lit.chunk"), w_chunk, sizeof w_chunk, 8);
    l2c_word(l2c_subseed(master, "lit.badstk"), w_stk, sizeof w_stk, 9);
    if (!w_gh[0] || !w_oom[0] || !w_chunk[0] || !w_stk[0]) {
        fprintf(stderr, "seedemit: 词形派生失败（黑名单未避开）\n");
        return 4;
    }

    if (argc >= 3) {
        out = fopen(argv[2], "w");
        if (!out) { perror(argv[2]); return 3; }
    }

    fprintf(out, "/* generated by seedemit — do not edit\n");
    fprintf(out, " * P0-2/P1-11/P1-12 种子常量（master 与 factor 均不落头，只落派生值）\n");
    fprintf(out, " * fork 侧：-DL2C_SEED_HDR + -I<本头目录>；inline_rt 侧：-DL2C_LIT_SEED\n */\n");
    fprintf(out, "#ifndef L2C_SEED_GEN_H\n#define L2C_SEED_GEN_H\n\n");
    fprintf(out, "/* ---- dump/load 成对常量（两端必须同头，异头 = 头校验失败） ---- */\n");
    fprintf(out, "#define L2C_SEED_PROTECT_KEY  0x%08xu\n", key);
    fprintf(out, "#define L2C_SEED_LUAC_INT     0x%08xu\n", li);
    fprintf(out, "#define L2C_SEED_LUAC_NUM_MANT %uu\n", num_mant);
    fprintf(out, "#define L2C_SEED_LUAC_NUM     ((double)L2C_SEED_LUAC_NUM_MANT / 8192.0)\n");
    fprintf(out, "#define L2C_SEED_MAXCCALLS    %uu\n", maxc);
    fprintf(out, "#define L2C_SEED_TAG          0x%08xu\n", tag);
    fprintf(out, "\n/* ---- P0-5/P0-8 运行期字面量词形（格式槽保留，只换词） ---- */\n");
    fprintf(out, "#define L2C_LIT_GUARD_HIT \"%s bits=0x%%x emu=%%s\"\n", w_gh);
    fprintf(out, "#define L2C_LIT_OOM       \"%s\"\n", w_oom);
    fprintf(out, "#define L2C_LIT_CHUNK     \"=%s\"\n", w_chunk);
    fprintf(out, "#define L2C_LIT_BADSTK    \"[%s] slot=%%d tt=%%d\"\n", w_stk);
    fprintf(out, "#define L2C_LIT_CANARY    0x%08xU\n", canary);
    fprintf(out, "\n/* ---- P1-13 fork 错误消息白名单（种子态覆盖，格式槽保留） ---- */\n");
    {
        uint64_t es = l2c_subseed(master, "err.msg");
        for (mi = 0; mi < sizeof l2c_emsgs / sizeof l2c_emsgs[0]; mi++)
            l2c_msg_emit(out, es ^ (UINT64_C(0xC2B2AE3D27D4EB4F) * (uint64_t)(mi + 1)),
                         l2c_emsgs[mi].macro, l2c_emsgs[mi].tpl);
    }
    fprintf(out, "\n#endif /* L2C_SEED_GEN_H */\n");
    if (out != stdout) fclose(out);
    return 0;
}
