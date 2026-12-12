/*
** forkscrub_emit.c — LunarCrust W2-b：fork 树标识符 per-build 随机名生成器
**
** 用法（构建期）：
**   forkscrub_emit <16-hex-key>            输出完整 fork_scrub.h 到 stdout
**   forkscrub_emit <16-hex-key> <out.h>    写文件
**
** 派生（唯一真源）：
**   h0 = mix(key ^ (0x7C4F52B1 * (kind + 1)))
**   name[0] = (char)('a' + kind % 10)      10 个符号槽 → a..j，天然不撞
**   name[i] = alpha[mix(h + 0x9E3779B97F4A7C15) % 52]   i=1..12
**   mix = splitmix64 终混（与 fork bvmp 同款常数）
**   字母表纯 [A-Za-z]：数字指纹（l2c/v2v/s3y/q7i/k5q）结构上被排除；
**   派生后仍过黑名单（含大小写交叉形态），命中则确定重试。
**
** 错误消息槽位（kind 10..12）：保留 %d 格式槽的随机文本。
**
** 关闭态：不生成、不注入 → 源码头 fork_scrub.h 的历史名生效，产物
** 逐字节不变。
*/
#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef struct { const char *macro; const char *legacy; } Slot;

/* 顺序 = 槽位 kind；追加只能尾部（改序 = 全部名字变，构建不可复现） */
static const Slot l2c_slots[] = {
    { "L2C_FS_FPARS",  "l2c_fparser_c"    },  /* f_parser 首字节（双头判向） */
    { "L2C_FS_PMAG",   "l2c_pmag_data"    },  /* T7 月壳魔数 12B */
    { "L2C_FS_SWMM",   "l2c_priv_dump_on" },  /* T7 运行期开关 */
    { "L2C_FS_MAP",    "l2c_bvmp_map"     },  /* bvmp base 逆表指针 */
    { "L2C_FS_DECODE", "l2c_decode_instr" },  /* 存储态指令还原 */
    { "L2C_FS_MIX",    "l2c_bvmp_mix"     },  /* splitmix64 终混 */
    { "L2C_FS_AXA",    "l2c_bvmp_ksw"     },  /* 代码字密钥流 */
    { "L2C_FS_OMASK",  "l2c_bvmp_omask"   },  /* 操作数掩码 */
    { "L2C_FS_JKEY",   "l2c_bvmp_jkey"    },  /* 跳转目标键 */
    { "L2C_FS_PERM",   "l2c_bvmp_perm"    },  /* pi 置换 */
    { "L2C_FS_KCST",   "l2c_bvmp_kcst"    },  /* 常量密钥流（kconst） */
    { "L2C_FS_JSK",    "l2c_bvmp_jsk"     },  /* OP_JMP 目标键（sJ 域） */
    { "L2C_FS_KFLIPB", "l2c_bvmp_kflipb"  },  /* 数值位型翻转 */
};

typedef struct { const char *macro; const char *legacy; } MsgSlot;
static const MsgSlot l2c_msgs[] = {
    { "L2C_FS_MSG_VER",   "unsupported bvmp version (%d)" },
    { "L2C_FS_MSG_NOTAB", "private ISA chunk without bvmp base table" },
    { "L2C_FS_MSG_TRAP",  "bvmp dtab trap" },
    { "L2C_FS_MSG_DTBAD", "bvmp dtab inconsistent (%d)" },
    { "L2C_FS_MSG_KIDX", "bvmp kidx ent self-check failed (%d)" },
};

static const char l2c_alpha[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
#define L2C_ALPHA_N 52u
#define L2C_MSG_ALPHA_N 36u

/* 指纹子串黑名单：任何派生名/消息不得包含（大小写都查） */
static const char *const l2c_banned[] = {
    "l2c", "L2C", "v2v", "V2V", "s3y", "S3Y",
    "q7i", "Q7I", "k5q", "K5Q", "m0d", "M0D", "s2y", "S2Y",
    "bvmp", "BVMP", "Bvmp", "bVmp",
};

static uint64_t l2c_mix(uint64_t x) {
    x ^= x >> 30; x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27; x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

static int l2c_banned_hit(const char *s) {
    unsigned i;
    for (i = 0; i < sizeof(l2c_banned) / sizeof(l2c_banned[0]); i++) {
        if (strstr(s, l2c_banned[i]) != NULL) return 1;
    }
    return 0;
}

static void l2c_name(uint64_t key, unsigned kind, char *buf, size_t sz) {
    uint64_t h = l2c_mix(key ^ (UINT64_C(0x7C4F52B1) * (uint64_t)(kind + 1)));
    unsigned attempt;
    size_t i;

    if (sz < 14) { buf[0] = '\0'; return; }
    for (attempt = 0; attempt < 64; attempt++) {
        buf[0] = (char)('a' + (int)(kind % 10u));
        for (i = 1; i < 13; i++) {
            h = l2c_mix(h + UINT64_C(0x9E3779B97F4A7C15));
            buf[i] = l2c_alpha[h % L2C_ALPHA_N];
        }
        buf[13] = '\0';
        if (!l2c_banned_hit(buf)) return;   /* 确定重试：同 key 必同结果 */
    }
    fprintf(stderr, "forkscrub_emit: kind %u 派生失败（指纹子串未避开）\n", kind);
    buf[0] = '\0';
}

/* 错误消息随机化：句式 [a-z]{6} ' ' [A-Za-z]{8}，保留 %d 槽 */
static void l2c_msg(uint64_t key, unsigned kind, char *buf, size_t sz) {
    uint64_t h = l2c_mix(key ^ (UINT64_C(0x51DE51AB) * (uint64_t)(kind + 1)));
    unsigned attempt;
    size_t i, n;

    if (sz < 32) { buf[0] = '\0'; return; }
    for (attempt = 0; attempt < 64; attempt++) {
        n = 0;
        for (i = 0; i < 6; i++) {
            h = l2c_mix(h + UINT64_C(0x9E3779B97F4A7C15));
            buf[n++] = l2c_alpha[h % L2C_ALPHA_N];
        }
        buf[n++] = ' ';
        for (i = 0; i < 10; i++) {
            h = l2c_mix(h + UINT64_C(0x9E3779B97F4A7C15));
            buf[n++] = l2c_alpha[h % L2C_ALPHA_N];
        }
        buf[n] = '\0';
        if (!l2c_banned_hit(buf)) {
            strcat(buf, " (%d)");       /* 语义槽：kind=VER 需要；其余无害 */
            return;
        }
    }
    fprintf(stderr, "forkscrub_emit: msg kind %u 派生失败\n", kind);
    buf[0] = '\0';
}

int main(int argc, char **argv) {
    uint64_t key = 0;
    unsigned i;
    const char *hx;
    char khex[32];
    FILE *out = stdout;
    unsigned long long parsed = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <16-hex-key> [out.h]\n", argv[0]);
        return 1;
    }
    hx = argv[1];
    if (hx[0] == '0' && (hx[1] == 'x' || hx[1] == 'X')) hx += 2;
    if (strlen(hx) != 16 || sscanf(hx, "%16llx", &parsed) != 1) {
        fprintf(stderr, "forkscrub_emit: key 必须是 16 位十六进制（得到 %s）\n", argv[1]);
        return 2;
    }
    key = (uint64_t)parsed;
    snprintf(khex, sizeof(khex), "%016llx", parsed);
    /* 评论里不落 key 原文：key 本身就是构建指纹（换成「已派生」说明）。 */
    if (argc >= 3) {
        out = fopen(argv[2], "w");
        if (!out) { perror(argv[2]); return 3; }
    }

    fprintf(out, "/* generated by forkscrub_emit — do not edit\n");
    fprintf(out, " * W2-b fork 标识符 per-build 随机化（key 已派生，不入注释）\n");
    fprintf(out, " * 槽位顺序与源码头 fork_scrub.h 一一对应（不可变）。 */\n");
    fprintf(out, "#ifndef L2C_FORK_SCRUB_H\n#define L2C_FORK_SCRUB_H\n\n");
    fprintf(out, "#define L2C_FORK_SCRUB 1\n");
    fprintf(out, "#define L2C_FORK_SCRUB_GEN 1\n");
    for (i = 0; i < sizeof(l2c_slots) / sizeof(l2c_slots[0]); i++) {
        char nm[16];
        l2c_name(key, i, nm, sizeof(nm));
        if (nm[0] == '\0') return 4;
        fprintf(out, "#define %-15s %s\n", l2c_slots[i].macro, nm);
    }
    for (i = 0; i < sizeof(l2c_msgs) / sizeof(l2c_msgs[0]); i++) {
        char nm[48];
        l2c_msg(key, (unsigned)(sizeof(l2c_slots) / sizeof(l2c_slots[0])) + i,
                nm, sizeof(nm));
        if (nm[0] == '\0') return 4;
        fprintf(out, "#define %-16s \"%s\"\n", l2c_msgs[i].macro, nm);
    }
    fprintf(out, "\n#endif /* L2C_FORK_SCRUB_H */\n");
    if (out != stdout) fclose(out);
    return 0;
}
