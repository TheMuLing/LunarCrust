/*
 * lua2c (PoC) — HOST_APP Lua 5.5 fork 字节码 -> C 源码
 *
 * 用法:
 *   lua2c <entry.lua> [module.lua ...] -o <output.c> [--root <dir>] [--no-line]
 *   lua2c --scan <entry.lua> [module.lua ...] [--root <dir>]
 *
 * 设计约定（见 18 轮决策）:
 *   - 输入源码由HOST_APP fork 的 luac 编译（方言糖 $ / @ / when / case 由 llex.c 消化）
 *   - 本 PoC 阶段只输出 opcode 注释骨架，用于验证 Proto 读取与工具链
 *   - 展开器必须与最终生成器同源，禁止手写简化版
 *
 * 多文件：第一个位置参数是入口 chunk（生成 luaopen_app），其余每个文件
 * 生成一个 package.preload 模块，模块名由 --root 换算（见 module_name）。
 * 这样 require 走 preload 的 searcher，成品源码不需要任何改动。
 */
#include "fork_scrub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lstate.h"
#include "lobject.h"
#include "lundump.h"   /* lua2c_protect_info：--version 输出 PROTECT 参数 */

#include "codegen.h"
#include "scan.h"
#include "seedkdf.h"

#define MAX_INPUTS 256

static void usage(const char *prog) {
    fprintf(stderr,
            "lua2c (PoC) - HOST_APP Lua 5.5 fork -> C source\n"
            "usage: %s <entry.lua> [module.lua ...] -o <output.c> [--root <dir>] [--no-line]\n"
            "       %s --scan <entry.lua> [module.lua ...] [--root <dir>]\n"
            "\n"
            "  第一个位置参数是入口 chunk（生成 luaopen_app），其余生成 package.preload 模块。\n"
            "  --root <dir>  项目根目录，用来把文件路径换算成 require 名（默认取入口所在目录）\n"
            "  --no-line            不生成 #line（默认生成，配合 -g 让崩溃定位到 .lua 行）\n"
            "  --obf-const          medium/high：常量与字符串以随机算术表达式在运行期\n"
            "                       计算（二进制无明文常量），并去除模块路径元数据；\n"
            "                       同时启用常量 load 构建期转译（动态 load/dofile 回退 VM）；\n"
            "                       除非显式 --keep-line，否则一并去掉 #line（见下）\n"
            "  --obf-depth <1-8>    常量混淆表达式树深度（默认 3；越大越难还原、编译越慢）\n"
            "  --plain-paths        模块路径保持明文（关掉 strip_meta 的路径哈希，调试用）\n"
            "  --keep-line          --obf-const 下仍保留 #line/文件名（会泄露 .lua 路径与\n"
            "                       行号，仅调试用；--flatten 时无效——#line 会打乱状态机）\n"
            "  --seed <hex64>       常量混淆的洗牌随机种子（16 位十六进制；记录在构建\n"
            "                       日志保留 7 天，不写进产物；缺省则随机生成并打印）\n"
            "  --flatten            控制流平坦化（全量：每个 proto 都改写成状态机；\n"
            "                       调试/极端场景——全量形态实测 +38%/+5.7% 性能灾难）\n"
            "  --flatten-hybrid     平坦化（hybrid：含回边的 proto 只做基本块洗牌，\n"
            "                       保住循环热点性能；其余仍全量状态机）\n"
            "  --flatten-selective  E2 选择性平坦化（新默认形态）：只对冷 proto\n"
            "                       （无回边且 sizecode >= LC_COLD_MIN_CODES，默认 16）\n"
            "                       做状态机平坦化；热/过小 proto 走 emit_shuffled\n"
            "                       块洗牌（=hybrid 的热侧形态，保护强度 ⊇ hybrid）。\n"
            "                       =asis 变体：热 proto 原样发射（与 base 逐字节一致，\n"
            "                       供覆盖证明），如 --flatten-selective=asis。\n"
            "                       冷名单可显式给 --flatten-cold <ids>（与 --vmp-cold\n"
            "                       同款语法、同一 profile.txt 来源）；未给则按同源判据\n"
            "                       现场判定。与 --flatten / --flatten-hybrid 互斥。\n"
            "  --flatten-cold <ids> selective 模式的显式冷名单（proto id 逗号分隔）\n"
            "  --block-shuffle      仅基本块洗牌（万金油增量：所有 proto 物理块序随机\n"
            "                       打乱 + 显式 fallthrough，无状态机；与 --flatten 互斥）\n"
            "  --guard-integrity    .text 完整性自校验（guard bit3；两遍编译法插桩期望哈希）\n"
            "  --guard-emulator     模拟器检测（guard bit4：arch/kernel/mumu/board/qemu/storage，\n"
            "                       命中回调 onEmulatorDetected(reason)；探测串生成期编码）\n"
            "  --guard-hook         注入/窥视检测（guard bit5：tracefs uprobe/kprobe 探针、\n"
            "                       libc inline hook 内存vs磁盘比对、匿名可执行大映射；\n"
            "                       命中回调 onHookDetected(reason)；svc 直连免疫 libc hook）\n"
            "  --vmp-cold <ids>     VMP-lite：指定 proto 不发原生码，改发 XOR 混淆的\n"
            "                       lua dump + 运行期惰性加载（ids = proto id 逗号分隔）\n"
            "  --reg-shuffle        LunarCrust F1：寄存器槽位映射逐构建随机化\n"
            "                       （每个 proto 帧基址随机平移，产物字节随种子变化）\n"
            "  --sym-shuffle        LunarCrust F2：生成 C 符号名逐构建随机化\n"
            "                       （protoN/K_n/Pn_CAP/Pn_VMP* → 随机标识符；\n"
            "                        对外 protoN 编号不变，profile/脚本解析不受影响）\n"
            "  --cell-tag           LunarCrust T1：fork Table flags bit6 作 cell 标记，\n"
            "                       VMP rebind 判据改读标志位（需运行侧 -DL2C_CELL_TAG）\n"
            "  --cipher-pool        LunarCrust T2：VMP blob 解密算法池 per-build 随机\n"
            "                       {XTEA/Speck/ChaCha20-IETF/XOR}，函数指针表随种子洗牌\n"
            "  --dump-strip         LunarCrust T3：VMP dump release 二元（strip=1），\n"
            "                       行号映射写 <out>.lmap 构建侧文件\n"
            "  --keep-dump-debug    T3 调试侧：保留 dump 行号/变量名（覆盖 --dump-strip）\n"
            "  --gs-shuffle         LunarCrust T5：guard 串池顺序 per-build 洗牌 + 按需解码\n"
            "  --wipe-heap          LunarCrust T6：VMP 解密堆缓冲 free 前 volatile 清零\n"
            "  --priv-dump-head     LunarCrust T7：dump/undump 格式头成对随机化\n"
            "                       （月壳魔数；需两侧同 -DL2C_PRIV_DUMP -DL2C_DUMP_MAGIC）\n"
            "  --vault              LunarCrust W1：值完整性 v1（受控槽 vault）——\n"
            "                       protect/value/trusted/verify_all 四 API 注册为\n"
            "                       全局表，seal 写一次+读时 keyed 校验+升级阶梯\n"
            "  --vault-api <name>   W1 API 全局表名（默认 vault；env LC_VAULT_API 回退）\n"
            "  --scrub-l2c          LunarCrust W2：l2c 运行期字面量 per-build 随机化\n"
            "  --emit-multiform     LunarCrust E3：emit 多形态——高频 opcode 的 C 发射\n"
            "                       语句各备 2~3 种语义等价形态（临时量拆分/do-while\n"
            "                       包裹/keyed 空操作填充），per-build/per-site 由构建\n"
            "                       种子派生选形；破坏「1 opcode == 1 固定 C 形状」的\n"
            "                       工具链指纹（默认关闭；关闭态产物逐字节一致；\n"
            "                       OP_TAILCALL 豁免以保 sibcall 快路径语义）\n"
            "  --scrub-fork-prefix <hex16>\n"
            "                       LunarCrust W2-b：fork 树标识符（libmoonlua\n"
            "                       符号表/.bss 段名）per-build 随机化；需构建期\n"
            "                       同 key 重编 fork（L2C_FORK_SCRUB_INC）\n"
            "                       （registry 键/log tag/模块名前缀 → 种子派生随机名）\n"
            "  --guard-div          LunarCrust F-GD：guard 检测多样化——每个检测子项备\n"
            "                       2~3 套等价实现（anti_debug A/B/C 三种 TracerPid\n"
            "                       读法；anti_frida 三段排列 + 串池编码变体；anti_hook\n"
            "                       两段执行序；anti_emulator 六判据轮转 + micro-variant；\n"
            "                       sig_verify GET_SIGNING_CERTIFICATES 兜底），per-build\n"
            "                       由 l2c_subseed(obf_seed,\"guard.var.*\") 选形，检查\n"
            "                       执行序亦随机化（默认关闭；关闭态产物逐字节一致）\n"
            "  --debug-shim         LunarCrust 反射垫片：debug.getinfo(f)/getinfo(level)\n"
            "                       对 AOT 闭包返回 what=\"Lua\" + 源名/行号区间/nparams/\n"
            "                       isvararg/nups（源名走 path_hash 中性名，无 .lua 明文\n"
            "                       路径；release 口径行号归 0）；非 AOT 目标转交原生\n"
            "                       实现（错误消息一致）。默认关闭；关闭态逐字节一致\n"
            "  --keyed-const        LunarCrust：常量树包运行期派生常数（堵静态求值）\n"
            "  --no-registry        LunarCrust：不建 lua2c_consts 锚表（消除 hook 单点）\n"
            "  --guard-init         LunarCrust：init 期反分析探测（ptrace/frida）\n"
            "  --reaction r0|r1|r2  guard 三档反制（guard 簇参数，非新 pass；env LC_REACTION\n"
            "                       直通，CLI 优先）：r0=现状默认（关闭时产物逐字节不变）；\n"
            "                       r1=软退化（污染 keyed 种子+K 表，存活无日志）；\n"
            "                       r2=硬终止（隐藏位+随机 deadline，无栈关联检查点 svc kill）\n"
            "  --profile-out <file> 输出 per-proto 冷热名单（LunarCrust ir 门控输入）\n"
            "  --rand-upnames       LunarCrust P0-4：upvalue 调试名 AOT 名池/dump 改写为\n"
            "                       种子派生词形（_ENV/空名保留）；与 --debug-shim 互斥\n"
            "                       （同开构建期硬失败 exit 5）。默认关闭；关闭态逐字节一致\n"
            "  --scrub-vmp-str      LunarCrust P2-B：dispatch 指纹串（vmp/bvmp 缓存键\n"
            "                       格式 + upvalue 数不符消息）per-build 编码存放 +\n"
            "                       运行期按需解码（冷路径；默认关，关闭态产物逐字节一致）\n"
            "  --gs-ext             LunarCrust P0-6：guard 串池并入 tracefs 扩展段\n"
            "                       （EVBASE/events 前缀 + enable 尾段，append-only 尾追加；\n"
            "                       strings 不再直出探针路径）。默认关闭；关闭态池逐字节一致\n"
            "  （--encrypt-strings / --rename-idents 已移除：AOT 不再提供源码保护，\n"
            "    保护性判定由服务端授权接口承担）\n",
            prog, prog);
}

/* 把绝对路径换算成相对项目根的路径。
   sep 指定分隔符（'.' 用于 require 名，'/' 用于 _LloadFile 后缀匹配）；
   strip_lua 为真时去掉结尾的 ".lua"。 */
static void rel_path(const char *file, const char *root, char sep,
                     int strip_lua, char *out, size_t outsz) {
    const char *rel = file;
    size_t n = 0;

    if (root != NULL && *root != '\0') {
        size_t rl = strlen(root);
        while (rl > 0 && (root[rl - 1] == '/' || root[rl - 1] == '\\')) {
            rl--;
        }
        if (strncmp(file, root, rl) == 0 && (file[rl] == '/' || file[rl] == '\\')) {
            rel = file + rl + 1;
        }
    }

    for (; *rel != '\0' && n + 1 < outsz; rel++) {
        out[n++] = (*rel == '/' || *rel == '\\') ? sep : *rel;
    }
    out[n] = '\0';

    /* 剥离扩展名：.lua 和 .aly 都要剥。
       .aly 漏剥会让 package.preload 的 key 变成 "ui.guide.lyt.aly"，
       而 require("ui.guide.lyt") 查的是 "ui.guide.lyt" —— 永远匹配不上。
       历史实现只处理 .lua，于是有人往 loadlayout.c 里塞了一段 searcher 打补丁，
       把 AOT 逻辑带进了HOST_APP本体。根因在这里，不在 searcher。 */
    if (strip_lua && n > 4 &&
        (strcmp(out + n - 4, ".lua") == 0 || strcmp(out + n - 4, ".aly") == 0)) {
        out[n - 4] = '\0';
    }
}

/* 把模块相对路径（斜杠分隔、保留后缀）滚成 FNV-1a 64，生成确定性 preload 名。
   preload key 混淆：so 注册 key 与占位文件 `return require"<名>"` 必须用同一名字，
   因此这里不能引入随机性——同 relpath 必须产出同名，AotPackager 侧用同一算法。
   入口（name="main"）不经过这里，保持明文（运行时 require("main") 硬编码）。
   前缀 g_mod_prefix：默认 "l2c_m"（历史指纹）；--scrub-l2c 时换成种子派生
   8 字符 alnum（per-build 不同，同 seed 可复现）。 */
static char g_mod_prefix[16] = "l2c_m";
static void obfuscate_module_name(const char *relpath, char *out, size_t outsz) {
    uint64_t h = 1469598103934665603ULL;   /* FNV-1a offset basis */
    for (const char *p = relpath; *p; p++) {
        h = (h ^ (unsigned char) *p) * 1099511628211ULL;   /* FNV-1a prime */
    }
    snprintf(out, outsz, "%s%016llx", g_mod_prefix, (unsigned long long) h);
}

/* 把输入文件内容滚成 32 字节 ChaCha20 密钥。
   确定性：同内容 -> 同密钥（build_aot_apk.py 的内容哈希守卫生效，缓存命中）；
   不同项目 -> 不同密钥（否则拿一个项目的密钥就能交叉验证另一个）。
   --key-seed 传 64 位十六进制时直接用它，跳过文件哈希。 */
static void derive_key(unsigned char key[32], const char *seed_hex,
                       const char **inputs, int ninputs) {
    uint64_t h = 1469598103934665603ULL;
    int i, k;

    if (seed_hex != NULL) {
        for (i = 0; i < 32; i++) {
            unsigned int b = 0;
            if (sscanf(seed_hex + i * 2, "%2x", &b) != 1) {
                b = 0;
            }
            key[i] = (unsigned char) b;
        }
        return;
    }

    /* FNV-1a 64：路径 + 内容一起滚 */
    for (k = 0; k < ninputs; k++) {
        FILE *f = fopen(inputs[k], "rb");
        unsigned char buf[8192];
        size_t n;
        const char *pf = inputs[k];

        while (*pf != '\0') {
            h = (h ^ (unsigned char) *pf++) * 1099511628211ULL;
        }
        if (f == NULL) {
            continue;
        }
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            size_t b;
            for (b = 0; b < n; b++) {
                h = (h ^ buf[b]) * 1099511628211ULL;
            }
        }
        fclose(f);
    }

    /* 展开成 32 字节：h 依次派生 4 个 64 位字 */
    for (i = 0; i < 4; i++) {
        uint64_t x = h + (uint64_t) (i + 1) * 0x9E3779B97F4A7C15ULL;
        for (k = 0; k < 8; k++) {
            key[i * 8 + k] = (unsigned char) (x >> (k * 8));
        }
    }
}

/* 入口所在目录，作为 --root 的默认值。返回 malloc 的串。 */
static char *default_root(const char *entry) {
    const char *slash = strrchr(entry, '/');
    const char *bslash = strrchr(entry, '\\');
    const char *p = (slash > bslash) ? slash : bslash;
    size_t n;
    char *r;

    if (p == NULL) {
        r = (char *) malloc(2);
        if (r != NULL) {
            strcpy(r, ".");
        }
        return r;
    }
    n = (size_t) (p - entry);
    r = (char *) malloc(n + 1);
    if (r == NULL) {
        return NULL;
    }
    memcpy(r, entry, n);
    r[n] = '\0';
    return r;
}

/*
 * .aly 是「裸 table 表达式」（`{ ... }`），不是合法 chunk —— 语句不能以 '{' 开头。
 * 运行时侧 loadlayout.lua 的 alyloader 等价于 load("return " .. s)，这里补同一层包装，
 * 保证「同一份 .aly 源码」在解释器与 AOT 下解析结果完全一致。
 *
 * 已经是字节码（\27Lua 开头）的 .aly 直接走 luaL_loadfile —— 那条路径本来就合法。
 */
static int is_aly(const char *path) {
    size_t n = strlen(path);

    return n >= 4 && strcmp(path + n - 4, ".aly") == 0;
}

static int load_aly(lua_State *L, const char *path) {
#define L2C_ALY_PREFIX "return "
    const size_t pfx = sizeof(L2C_ALY_PREFIX) - 1;
    FILE *f;
    long sz;
    char *buf;
    int rc;

    f = fopen(path, "rb");
    if (f == NULL) {
        return luaL_loadfile(L, path);   /* 交给 luaL 报标准错误 */
    }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return luaL_loadfile(L, path);
    }
    if (sz >= 4) {
        char magic[4];

        if (fread(magic, 1, 4, f) != 4) {
            fclose(f);
            return luaL_loadfile(L, path);
        }
        if (memcmp(magic, "\27Lua", 4) == 0) {
            fclose(f);
            return luaL_loadfile(L, path);
        }
        fseek(f, 0, SEEK_SET);
    }
    buf = (char *) malloc(pfx + (size_t) sz);
    if (buf == NULL) {
        fclose(f);
        return LUA_ERRMEM;
    }
    memcpy(buf, L2C_ALY_PREFIX, pfx);
    if (sz > 0 && fread(buf + pfx, 1, (size_t) sz, f) != (size_t) sz) {
        free(buf);
        fclose(f);
        return luaL_loadfile(L, path);
    }
    fclose(f);
    /* loadbuffer 会复制源码，返回后即可释放 */
    rc = luaL_loadbuffer(L, buf, pfx + (size_t) sz, path);
    free(buf);
    return rc;
#undef L2C_ALY_PREFIX
}

/* P2-B：池发射开关在 codegen.c 内以文件级静态态保存（codegen_init 会 memset
   ctx，与 codegen_set_gs_ext 同款时序），实现在 codegen.c。 */
extern void codegen_set_scrub_vmp_str(int on);

int main(int argc, char **argv) {
    /* --version：输出版本与 PROTECT 保护参数。构建脚本用它核验
       「lua2c（dump 端）与 libmoonlua.a（load 端）必须用同一套
       LUA_PROTECT_FLAGS/LUA_PROTECT_KEY」——历史上两者不一致会让运行端
       多解一次 code，字节码静默烂掉（症状：stored 序列与 blob 不符、
       `global '?' already defined`、vmp_lite 段错误）。
       纪律：lua2c 必须由 tools/lua2c/poc/CMakeLists.txt 同一工程构建，
       禁止手工 gcc 拼（会退回默认 0x01/0x5a5a5a5a）。 */
    if (argc == 2 && (strcmp(argv[1], "--version") == 0 ||
                      strcmp(argv[1], "-V") == 0)) {
        unsigned pf = 0, pk = 0;
        unsigned s_key = 0, s_int = 0, s_mcc = 0, s_tag = 0;
        double s_num = 0.0;
        lua2c_protect_info(&pf, &pk);   /* 定义在 lundump.c：只有它能看见 PROTECT 宏 */
        /* P0-2/P1-11/P1-12：种子常量自述。构建脚本把头内派生值与这四个字段
           比对，任一不等 exit 3（两端异头 = dump/load 头校验必失败）。 */
        lua2c_seed_info(&s_key, &s_int, &s_num, &s_mcc, &s_tag);
        /* LunarCrust T8：dump 头形态自述（lua2c 侧约束位）。
           构建脚本据此断言「dump_priv 选中时 dump 端必须已进私有头模式」——
           报告 std 却勾了 dump_priv = 静默降级（blob 仍发标准头，私有价值为零）。
           priv-runtime：工具形态（lua2c 自身以 -DL2C_PRIV_DUMP
           -DL2C_DUMP_RUNTIME_MAGIC 构建），魔数运行期由 --dump-magic-hex /
           种子派生写入，--version 只报能力与当前内建值（未设 = 全零）；
           priv-baked：产物形态（烘焙常量）。 */
        printf("lua2c (LunarCrust) protect_flags=0x%02x protect_key=0x%08x", pf, pk);
#if defined(L2C_PRIV_DUMP) && defined(L2C_DUMP_RUNTIME_MAGIC)
        printf(" dump_head=priv-runtime");
#elif defined(L2C_PRIV_DUMP)
        {
            int mi;
            printf(" dump_head=priv-baked(");
            for (mi = 0; mi < 12; mi++) printf("%02x", (unsigned char) L2C_FS_PMAG[mi]);
            printf(")");
        }
#else
        printf(" dump_head=std");
#endif
        printf(" seed_tag=0x%08x seed_key=0x%08x seed_int=0x%08x seed_num=%.6f maxccalls=%u",
               s_tag, s_key, s_int, s_num, s_mcc);
        /* P2-B：dispatch 指纹串编码池 pass 可用性标记（行为开关，能力自述） */
        printf(" vmp_str=scrub-capable");
        printf("\n");
        return 0;
    }
    const char *inputs[MAX_INPUTS];
    int ninputs = 0;
    const char *output = NULL;
    const char *root = NULL;
    char *owned_root = NULL;
    int scan_only = 0;
    int line_info = 1;   /* 默认生成 #line：崩溃可定位到 .lua 行 */
    int encrypt_strings = 0;
    int rename_idents = 0;
    int obf_const = 0;
    int obf_depth = 0;    /* 0 = 取 codegen 默认 3 */
    int plain_paths = 0;
    int keep_line = 0;    /* 1 = --obf-const 下仍保留 #line（仅调试） */
    int flatten = 0;             /* 0=关 1=全量 2=hybrid 3=selective */
    unsigned flatten_given = 0;  /* E2：bit0=--flatten bit1=--flatten-hybrid bit2=--flatten-selective */
    int flatten_hot_asis = 0;   /* E2：=asis 时热 proto 原样发射（默认 shuffle） */
    char flatten_cold[512] = "";   /* E2：显式冷名单（--flatten-cold，可空=现场判定） */
    int block_shuffle = 0;
    int keyed_const = 0;
    int no_registry = 0;
    int guard_init = 0;
    int guard_mask = 0;
    int reaction = -1;   /* 未指定：env LC_REACTION 直通；最终默认 r0 */
    int vmp = 0;
    char vmp_list[512] = "";
    int bvmp_isa = 0;
    unsigned bvmp_feat = 0;   /* bvmp 特性位图（--bvmp=isa,kstream,...） */
    int reg_shuffle = 0;
    int sym_shuffle = 0;
    int cell_tag = 0;
    int cipher_pool = 0;
    int dump_strip = 0;
    int keep_dump_debug = 0;
    int gs_shuffle = 0;
    int wipe_heap = 0;
    int dump_priv = 0;    int have_dump_magic = 0;
    char dump_magic[12];
    int tail_tramp = 0;
    int emit_multiform = 0;         /* E3 emit 多形态（--emit-multiform） */
    int debug_shim = 0;             /* debug.getinfo 垫片（--debug-shim） */
    int vault = 0;                  /* W1 值完整性 v1（--vault） */
    const char *vault_api = NULL;   /* W1 API 表名（--vault-api / env LC_VAULT_API） */
    const char *fork_pfx = NULL;   /* W2-b：fork 标识符 scrub key（十六进制） */
    int scrub_l2c = 0;              /* W2 l2c 字面量随机化（--scrub-l2c） */
    int scrub_vmp_str = 0;          /* P2-B dispatch 指纹串编码池（--scrub-vmp-str） */
    int guard_div = 0;              /* F-GD guard 检测多样化（--guard-div） */
    /* P0 字面量残渣：state 键 / 包名按种子派生（--rand-lit，关闭态零发射） */
    int rand_lit = 0;
    /* P0-4：upvalue 调试名残渣（--rand-upnames，关闭态零发射）；与 debug 垫片
       --debug-shim 互斥（解析后立即硬失败 exit 5）。 */
    int rand_upnames = 0;
    /* P0-6：guard 串池 tracefs 扩展段（--gs-ext，append-only 尾追加） */
    int gs_ext = 0;
    const char *profile_out = NULL;
    const char *sig_sha256 = NULL;
    const char *pkg_name = NULL;
    int have_seed = 0;
    unsigned long long obf_seed = 0;
    const char *key_seed = NULL;
    int refs[MAX_INPUTS];
    int i, k;
    lua_State *L;
    CodegenCtx ctx;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output = argv[++i];
        }
        else if (strcmp(argv[i], "--no-line") == 0) {
            line_info = 0;
        }
        else if (strcmp(argv[i], "--obf-const") == 0) {
            obf_const = 1;
        }
        else if (strcmp(argv[i], "--obf-depth") == 0 && i + 1 < argc) {
            obf_depth = atoi(argv[++i]);
            if (obf_depth < 0) { obf_depth = 0; }          /* 0 = 默认 3 */
            if (obf_depth > 8) { obf_depth = 8; }
        }
        else if (strcmp(argv[i], "--plain-paths") == 0) {
            plain_paths = 1;
        }
        else if (strcmp(argv[i], "--keep-line") == 0) {
            keep_line = 1;
        }
        else if (strcmp(argv[i], "--flatten") == 0) {
            flatten = 1;
            flatten_given |= 1;
        }
        else if (strcmp(argv[i], "--flatten-hybrid") == 0) {
            flatten = 2;
            flatten_given |= 2;
        }
        /* ===== E2 选择性平坦化（新默认形态）===== */
        else if (strcmp(argv[i], "--flatten-selective") == 0) {
            flatten = 3;
            flatten_given |= 4;
        }
        else if (strncmp(argv[i], "--flatten-selective=", 20) == 0) {
            const char *m = argv[i] + 20;
            if (strcmp(m, "shuffle") == 0) { flatten = 3; flatten_hot_asis = 0; }
            else if (strcmp(m, "asis") == 0) { flatten = 3; flatten_hot_asis = 1; }
            else {
                fprintf(stderr, "lua2c: --flatten-selective 仅支持 shuffle|asis（得到 %s）\n", m);
                return 1;
            }
            flatten_given |= 4;
        }
        else if (strcmp(argv[i], "--flatten-cold") == 0 && i + 1 < argc) {
            snprintf(flatten_cold, sizeof(flatten_cold), "%s", argv[++i]);
        }
        else if (strcmp(argv[i], "--block-shuffle") == 0) {
            block_shuffle = 1;
        }
        else if (strcmp(argv[i], "--keyed-const") == 0) {
            keyed_const = 1;
        }
        else if (strcmp(argv[i], "--no-registry") == 0) {
            no_registry = 1;
        }
        else if (strcmp(argv[i], "--guard-init") == 0) {
            guard_init = 1;
        }
        else if (strcmp(argv[i], "--guard-debug") == 0) {
            guard_mask |= 1;
        }
        else if (strcmp(argv[i], "--guard-frida") == 0) {
            guard_mask |= 2;
        }
        else if (strcmp(argv[i], "--guard-sig") == 0) {
            guard_mask |= 4;
        }
        else if (strcmp(argv[i], "--guard-integrity") == 0) {
            guard_mask |= 8;
        }
        else if (strcmp(argv[i], "--guard-emulator") == 0) {
            guard_mask |= 16;
        }
        else if (strcmp(argv[i], "--guard-hook") == 0) {
            guard_mask |= 32;
        }
        else if (strcmp(argv[i], "--reaction") == 0 && i + 1 < argc) {
            const char *r = argv[++i];
            if (strcmp(r, "r0") == 0) reaction = 0;
            else if (strcmp(r, "r1") == 0) reaction = 1;
            else if (strcmp(r, "r2") == 0) reaction = 2;
            else { fprintf(stderr, "lua2c: --reaction 仅支持 r0|r1|r2（得到 %s）\n", r); return 1; }
        }
        else if (strncmp(argv[i], "--reaction=", 11) == 0) {
            const char *r = argv[i] + 11;
            if (strcmp(r, "r0") == 0) reaction = 0;
            else if (strcmp(r, "r1") == 0) reaction = 1;
            else if (strcmp(r, "r2") == 0) reaction = 2;
            else { fprintf(stderr, "lua2c: --reaction 仅支持 r0|r1|r2（得到 %s）\n", r); return 1; }
        }
        else if (strcmp(argv[i], "--vmp-cold") == 0 && i + 1 < argc) {
            vmp = 1;
            snprintf(vmp_list, sizeof(vmp_list), "%s", argv[++i]);
        }
        else if (strncmp(argv[i], "--bvmp=", 7) == 0) {
            /* bvmp 组开关：--bvmp=isa[,kstream,omask,dtab,state,regmap,kconst,kidx]
               Phase 0 仅实现 isa；其余特性显式报错（宁可失败不静默降档） */
            char tmp[128];
            char *tok, *save = NULL;
            snprintf(tmp, sizeof(tmp), "%s", argv[i] + 7);
            for (tok = tmp; ; tok = NULL) {
                tok = strtok_r(tok, ",", &save);
                if (tok == NULL) break;
                if (strcmp(tok, "isa") == 0) bvmp_isa = 1;
                else if (strcmp(tok, "kstream") == 0) bvmp_feat |= L2C_BVMP_V_KSTREAM;
                else if (strcmp(tok, "omask") == 0) bvmp_feat |= L2C_BVMP_V_OMASK;
                else if (strcmp(tok, "dtab") == 0) bvmp_feat |= L2C_BVMP_V_DTAB;
                else if (strcmp(tok, "state") == 0) bvmp_feat |= L2C_BVMP_V_STATE;
                else if (strcmp(tok, "regmap") == 0) bvmp_feat |= L2C_BVMP_V_REGMAP;
                else if (strcmp(tok, "kconst") == 0) bvmp_feat |= L2C_BVMP_V_KCONST;
                else if (strcmp(tok, "kidx") == 0) bvmp_feat |= L2C_BVMP_V_KIDX;   /* P1-9 */
                else {
                    fprintf(stderr, "lua2c: --bvmp: 未知特性 \"%s\"\n", tok);
                    return 1;
                }
            }
            /* P1-9：kidx 作用于 kstream 表索引——缺 kstream 时构建期硬失败，
               不静默产生「有置换位但无表」的坏组合。 */
            if ((bvmp_feat & L2C_BVMP_V_KIDX) && !(bvmp_feat & L2C_BVMP_V_KSTREAM)) {
                fprintf(stderr, "lua2c: --bvmp=kidx 需与 kstream 同开（kidx 作用于 kstream 表索引）\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--reg-shuffle") == 0) {
            reg_shuffle = 1;
        }
        else if (strcmp(argv[i], "--sym-shuffle") == 0) {
            sym_shuffle = 1;
        }
        /* ===== 近程批七项加固开关（默认全关，产物与旧版逐字节一致）===== */
        else if (strcmp(argv[i], "--cell-tag") == 0) {           /* T1 */
            cell_tag = 1;
        }
        else if (strcmp(argv[i], "--cipher-pool") == 0) {        /* T2 */
            cipher_pool = 1;
        }
        else if (strcmp(argv[i], "--dump-strip") == 0) {         /* T3 */
            dump_strip = 1;
        }
        else if (strcmp(argv[i], "--keep-dump-debug") == 0) {    /* T3 调试侧 */
            keep_dump_debug = 1;
        }
        else if (strcmp(argv[i], "--gs-shuffle") == 0) {         /* T5 */
            gs_shuffle = 1;
        }
        else if (strcmp(argv[i], "--wipe-heap") == 0) {          /* T6 */
            wipe_heap = 1;
        }
        else if (strcmp(argv[i], "--priv-dump-head") == 0) {     /* T7 */
            dump_priv = 1;
        }
        else if (strcmp(argv[i], "--tail-tramp") == 0) {         /* 尾调用 trampoline */
            tail_tramp = 1;
        }
        else if (strcmp(argv[i], "--emit-multiform") == 0) {     /* E3 emit 多形态 */
            emit_multiform = 1;
        }
        else if (strcmp(argv[i], "--debug-shim") == 0) {         /* debug.getinfo 垫片 */
            debug_shim = 1;
        }
        /* ===== W1 值完整性 v1（受控槽 vault）===== */
        else if (strcmp(argv[i], "--vault") == 0) {
            vault = 1;
        }
        else if (strcmp(argv[i], "--vault-api") == 0 && i + 1 < argc) {
            vault_api = argv[++i];
        }
        /* ===== W2 l2c 字面量随机化 ===== */
        else if (strcmp(argv[i], "--scrub-l2c") == 0) {
            scrub_l2c = 1;
        }
        /* ===== P2-B dispatch 指纹串随机化（默认关，关闭态逐字节一致）===== */
        else if (strcmp(argv[i], "--scrub-vmp-str") == 0) {
            scrub_vmp_str = 1;
        }
        /* ===== F-GD guard 检测多样化（默认关，关闭态逐字节一致）===== */
        else if (strcmp(argv[i], "--guard-div") == 0) {
            guard_div = 1;
        }
        /* ===== P0-3/P0-7 字面量残渣随机化（默认关，关闭态逐字节一致）===== */
        else if (strcmp(argv[i], "--rand-lit") == 0) {
            rand_lit = 1;
        }
        /* ===== P0-4 upvalue 调试名残渣（默认关，关闭态逐字节一致）===== */
        else if (strcmp(argv[i], "--rand-upnames") == 0) {
            rand_upnames = 1;
        }
        /* ===== P0-6 guard 串池 tracefs 扩展段（默认关，关闭态池逐字节一致）===== */
        else if (strcmp(argv[i], "--gs-ext") == 0) {
            gs_ext = 1;
        }
        /* ===== W2-b fork 标识符 scrub（16 位十六进制构建种子）===== */
        else if (strcmp(argv[i], "--scrub-fork-prefix") == 0 && i + 1 < argc) {
            fork_pfx = argv[++i];
        }
        else if (strcmp(argv[i], "--dump-magic-hex") == 0 && i + 1 < argc) {  /* T7 魔数 */
            const char *hx = argv[++i];
            size_t hl = strlen(hx);
            if (hl == 24 || hl == 26) {   /* 24 hex 或 0x 前缀 26 */
                int mi, ok = 1;
                const char *q = (hx[0] == '0' && (hx[1] == 'x' || hx[1] == 'X')) ? hx + 2 : hx;
                unsigned int bytes[12];
                for (mi = 0; mi < 12; mi++) {
                    unsigned int b;
                    if (sscanf(q + mi * 2, "%2x", &b) != 1) { ok = 0; break; }
                    bytes[mi] = b;
                }
                if (ok && bytes[0] != 0x1b && bytes[0] != 0x00) {   /* 首字节避开标准 ESC/NUL */
                    dump_priv = 1;
                    for (mi = 0; mi < 12; mi++) {
                        dump_magic[mi] = (char) bytes[mi];
                    }
                    have_dump_magic = 1;
                } else {
                    fprintf(stderr, "lua2c: --dump-magic-hex 首字节必须非 0x1b/0x00\n");
                    return 1;
                }
            } else {
                fprintf(stderr, "lua2c: --dump-magic-hex 需要 24 位十六进制（12 字节）\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--sig-sha256") == 0 && i + 1 < argc) {
            sig_sha256 = argv[++i];
        }
        else if (strcmp(argv[i], "--pkg-name") == 0 && i + 1 < argc) {
            pkg_name = argv[++i];
        }
        else if (strcmp(argv[i], "--profile-out") == 0 && i + 1 < argc) {
            profile_out = argv[++i];
        }
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            obf_seed = strtoull(argv[++i], NULL, 16);
            have_seed = 1;
        }
        else if (strcmp(argv[i], "--encrypt-strings") == 0 ||
                 strcmp(argv[i], "--rename-idents") == 0) {
            /* 已移除：rename 破坏 luajava 反射契约（EdgeToEdge.enable→l2c_0），
               encrypt 的密钥随产物分发（提取即解密）。AOT 不做保护层。 */
            fprintf(stderr,
                    "lua2c: %s 已移除。AOT 只做转译，不提供源码保护（见《PLATFORM插件对接文档》§9）。\n",
                    argv[i]);
            return 1;
        }
        else if (strcmp(argv[i], "--key-seed") == 0 && i + 1 < argc) {
            i++; /* 兼容旧调用方：接受但忽略（字符串已不加密） */
        }
        else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        }
        else if (strcmp(argv[i], "--scan") == 0) {
            scan_only = 1;
        }
        else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
        else {
            if (ninputs >= MAX_INPUTS) {
                fprintf(stderr, "too many inputs (max %d)\n", MAX_INPUTS);
                return 1;
            }
            inputs[ninputs++] = argv[i];
        }
    }

    if (ninputs == 0 || (!scan_only && output == NULL)) {
        usage(argv[0]);
        return 1;
    }

    /* E2：三种平坦化形态互斥——同时给 = 调用方意图矛盾，明确报错而非静默取后值。
       （--block-shuffle 与 flatten 保持既有「flatten 优先」关系：
         flatten 自带块洗牌，selective/hybrid 下 block-shuffle 语义被吸收。） */
    {
        const char *names[3] = { "--flatten", "--flatten-hybrid", "--flatten-selective" };
        int n = (flatten_given & 1 ? 1 : 0) + (flatten_given & 2 ? 1 : 0) + (flatten_given & 4 ? 1 : 0);
        if (n > 1) {
            int first = 1;
            fprintf(stderr, "lua2c: 平坦化模式互斥，同时给");
            for (k = 0; k < 3; k++) {
                if (flatten_given & (1u << k)) {
                    fprintf(stderr, "%s%s", first ? " " : " + ", names[k]);
                    first = 0;
                }
            }
            fprintf(stderr, "。全量(--flatten)仅调试/极端场景；生产用 --flatten-selective。\n");
            return 1;
        }
    }
    if (flatten_cold[0] != '\0' && flatten != 3) {
        fprintf(stderr,
                "lua2c: --flatten-cold 仅在 --flatten-selective 下有效（当前 flatten=%d）\n",
                flatten);
        return 1;
    }

    /* P0-4 门控（构建期硬失败，exit 5）：upvalue 改名后 debug 反射面必须关闭。
       --debug-shim 打开时 debug.getinfo/getupvalue 对外提供的是 AOT 名池
       （L2C_UPNAMES）里的名字——upnames 一开，业务侧拿到的全是派生假名；
       凡有真实按名依赖（setupvalue 定位、按名诊断、脚本绑定）都会静默出错。
       与其给「名字换了但接口还在」的产物，构建期直接拒绝。 */
    if (rand_upnames && debug_shim) {
        fprintf(stderr,
                "lua2c: --rand-upnames 与 --debug-shim 互斥：upvalue 改名会让 "
                "debug.getinfo/getupvalue 返回派生假名（业务按名依赖会静默出错）。\n"
                "lua2c: 若确无按名依赖，去掉 --debug-shim 后再开 --rand-upnames；"
                "两者同时需要 implies 设计冲突，拒绝生成。\n");
        return 5;
    }

    /* 构建种子 master（LunarCrust 2026-12-06）：
       - --seed/LC_SEED 显式给定 → pinned：全部子种子 = SHA256(master||factor)，
         同 pinned master 跨构建逐字节可复现；
       - 缺省 → getrandom(2) / /dev/urandom 取 64 位真随机。
       旧实现 = time(NULL)*黄金比 ^ &ctx（秒级时间+栈地址，熵约 45~55 位，可离线爆破），
       已废弃。master 在参数解析后立即定值：dump_magic 等下游在 codegen 前就要用它，
       旧代码把生成放到 dump_priv 之后，未 pinned 时 dump_magic 会退化成固定值。 */
    if (!have_seed) {
        obf_seed = l2c_random_u64();
    }

    /* W2-b：fork 侧符号 scrub 协议。fork 是预编译库（libmoonlua.a），
       名字由构建种子派生 —— 构建脚本必须把同一个 16 位十六进制 key 传给
       cmake 的 -DL2C_FORK_SCRUB_KEY 重编 fork，否则链接期符号缺失
       （显式失败，不静默降级）。 */
    if (fork_pfx == NULL) {
        const char *ev = getenv("L2C_FORK_KEY");
        if (ev && ev[0] != '\0') fork_pfx = ev;
    }
    if (fork_pfx != NULL) {
        fprintf(stderr, "lua2c: scrub-fork-prefix=%s（fork 需同 key 重编 libmoonlua）\n",
                fork_pfx);
    }

    if (root == NULL) {
        owned_root = default_root(inputs[0]);
        if (owned_root == NULL) {
            fprintf(stderr, "out of memory\n");
            return 1;
        }
        root = owned_root;
    }

    L = luaL_newstate();
    if (L == NULL) {
        fprintf(stderr, "luaL_newstate failed\n");
        free(owned_root);
        return 1;
    }
    luaL_openlibs(L);

    /* 停止 GC：Proto->upvalues[i].name 只是调试信息，不被任何 root 引用，
     * 编译期的分配会触发回收，导致名字读成垃圾。
     * 多文件时每个 chunk 的闭包都用 luaL_ref 钉住，同样依赖 GC 停机。 */
    lua_gc(L, LUA_GCSTOP, 0);

    for (k = 0; k < ninputs; k++) {
        int lrc = is_aly(inputs[k]) ? load_aly(L, inputs[k]) : luaL_loadfile(L, inputs[k]);

        if (lrc != LUA_OK) {
            fprintf(stderr, "compile error (%s): %s\n", inputs[k], lua_tostring(L, -1));
            lua_close(L);
            free(owned_root);
            return 2;
        }
        if (!ttisLclosure(s2v(L->top.p - 1))) {
            fprintf(stderr, "internal: %s is not a Lua chunk\n", inputs[k]);
            lua_close(L);
            free(owned_root);
            return 3;
        }
        refs[k] = luaL_ref(L, LUA_REGISTRYINDEX);
    }

    if (scan_only) {
        codegen_scan_reset();
        for (k = 0; k < ninputs; k++) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, refs[k]);
            codegen_scan_add(clLvalue(s2v(L->top.p - 1))->p);
            lua_pop(L, 1);
        }
        i = codegen_scan_report();
        lua_close(L);
        free(owned_root);
        return i;
    }

    /* reaction 三档（guard 簇参数）：CLI --reaction > env LC_REACTION > r0 默认。
       extern 化（-DL2C_REACTION_EXTERN）由构建脚本按 LC_REACTION 注入编译旗标，
       定义由 codegen 在 driver 里按 ctx.reaction 发射（codegen_init 之后生效）。 */
    if (reaction < 0) {
        const char *er = getenv("LC_REACTION");
        if (er && strcmp(er, "r1") == 0) reaction = 1;
        else if (er && strcmp(er, "r2") == 0) reaction = 2;
        else reaction = 0;
    }
    /* W1：API 表名。CLI --vault-api > env LC_VAULT_API > 默认 vault。
       产物中不出现 l2c.protect 字样（契约项 6）。 */
    if (vault_api == NULL) {
        const char *ev = getenv("LC_VAULT_API");
        vault_api = (ev && ev[0] != '\0') ? ev : "vault";
    }
    /* W1/W2：include 发射开关必须在 codegen_init 之前设好（include 在
       codegen_init 里发射，而 ctx 此时还未填充）。 */
    codegen_set_emit_flags(vault, scrub_l2c);
    /* F-GD：guard 变体选形宏同理（include 前发射；掩码按 --guard-init 等价
       展开 —— 与下方 ctx.guard_mask 同式，避免两处漂移）。 */
    codegen_set_guard_div(guard_div, obf_seed, guard_mask | (guard_init ? 3 : 0));
    /* P0-6：gs-ext 开态声明在 include 发射前定死（与 guard_div 同款时序）。
       C3 收口（2026-12-08）：--gs-shuffle 开启时无论 --gs-ext 是否存在，
       EVBASE×2+enable 三条都必须入池走解码——ext 只管「哪些条目进池」，
       shuffle 管「进池的不可折叠/不留明文」；#else 明文分支只在 shuffle
       关闭时保留。非 shuffle 配置此处取值不变 → 字节不动。 */
    codegen_set_gs_ext(gs_ext || gs_shuffle);
    /* P2-B：--scrub-vmp-str 的池头 include 同样在 codegen_init 里发射，
       必须在此之前定死开关。 */
    codegen_set_scrub_vmp_str(scrub_vmp_str);
    if (codegen_init(&ctx, output) != 0) {
        fprintf(stderr, "cannot open output: %s\n", output);
        lua_close(L);
        free(owned_root);
        return 4;
    }
    ctx.line_info = line_info;
    ctx.encrypt_strings = encrypt_strings;
    ctx.rename_idents = rename_idents;
    ctx.obf_const = obf_const;
    ctx.strip_meta = obf_const;
    ctx.obf_depth = obf_depth;
    ctx.plain_paths = plain_paths;
    ctx.flatten = flatten;
    ctx.flatten_hot_asis = flatten_hot_asis;
    snprintf(ctx.flatten_cold, sizeof(ctx.flatten_cold), "%s", flatten_cold);
    /* E2 冷阈值：LC_COLD_MIN_CODES（构建脚本导出，ir/vms selective pass 同款），
       缺省 16——与 profile.txt 转译端（awk $3>=min）完全同源。 */
    {
        const char *cm = getenv("LC_COLD_MIN_CODES");
        int v = 16;
        if (cm && *cm) {
            char *end = NULL;
            long n = strtol(cm, &end, 10);
            if (end && *end == '\0' && n >= 0 && n <= 1000000) v = (int) n;
        }
        ctx.cold_min_codes = v;
    }
    ctx.keyed_const = keyed_const;
    ctx.no_registry = no_registry;
    ctx.guard_init = guard_init;
    /* --guard-init（旧总开关）等价 debug+frida 两项；sig 只随 --guard-sig 开 */
    ctx.guard_mask = guard_mask | (guard_init ? 3 : 0);
    /* reaction 三档（guard 簇参数）：CLI --reaction > env LC_REACTION > r0 默认。
       codegen_init 会 memset ctx → 必须在其后赋值；driver/TU 的 extern 化由
       构建脚本按 LC_REACTION 注入 -DL2C_REACTION_EXTERN 编译旗标。 */
    if (reaction < 0) {
        const char *er = getenv("LC_REACTION");
        if (er && strcmp(er, "r1") == 0) reaction = 1;
        else if (er && strcmp(er, "r2") == 0) reaction = 2;
        else reaction = 0;
    }
    ctx.reaction = reaction;
    ctx.vmp = vmp;
    ctx.bvmp_isa = bvmp_isa;
    ctx.bvmp_feat = bvmp_feat;
    snprintf(ctx.vmp_list, sizeof(ctx.vmp_list), "%s", vmp_list);
    ctx.reg_shuffle = reg_shuffle;
    ctx.sym_shuffle = sym_shuffle;
    ctx.cell_tag = cell_tag;
    ctx.cipher_pool = cipher_pool;
    ctx.dump_strip = dump_strip && !keep_dump_debug;   /* --keep-dump-debug 覆盖（debug 二元） */
    ctx.keep_dump_debug = keep_dump_debug;
    ctx.gs_shuffle = gs_shuffle;
    ctx.wipe_heap = wipe_heap;
    ctx.dump_priv = dump_priv;
    ctx.tail_tramp = tail_tramp;
    /* E3 emit 多形态：高频 opcode C 语句 per-build/per-site 等价形态随机
       （--emit-multiform）；关闭态产物逐字节一致。 */
    ctx.emit_multiform = emit_multiform;
    /* debug.getinfo 垫片：源池名派生要用到 obf_seed（与 path_hash 同口径），
       故 --debug-shim 也纳入下方「需要种子」的判定。关闭态零发射。 */
    ctx.debug_shim = debug_shim;
    /* W1/W2：ctx 赋值（codegen_init memset 之后） */
    ctx.vault = vault;
    snprintf(ctx.vault_api, sizeof ctx.vault_api, "%s", vault_api);
    ctx.scrub_l2c = scrub_l2c;
    /* F-GD guard 检测多样化：emit_guard_pool 的池扩展/编码变体按此开关选择
       （关闭态池大小/公式与历史一致 → 产物逐字节不变）。 */
    ctx.guard_div = guard_div;
    /* P0-3/P0-7：state 键与包名按种子派生（关闭态不发射 → 字节一致） */
    ctx.rand_lit = rand_lit;
    /* P0-4：upvalue 调试名派生（--rand-upnames；与 --debug-shim 互斥已在解析后硬失败） */
    ctx.rand_upnames = rand_upnames;
    /* P0-6：guard 串池 tracefs 扩展段（--gs-ext；emit_guard_pool 调用点随此开关放行） */
    ctx.gs_ext = gs_ext;
    if (dump_priv) {
        /* T7/T8：per-build 魔数注入运行期开关与数组（fork 以
           -DL2C_DUMP_RUNTIME_MAGIC 编译暴露这两个符号，见 lundump.h）。
           T8 门控：工具若以 std / priv-baked 形态构建（无 RUNTIME_MAGIC），
           那两个符号不存在——此时 --priv-dump-head/--dump-magic-hex 是空旗标，
           必须显式拒绝（exit 4）而不是产出「标准头却被当成私有」的产物。
           这是构建脚本 assert_dump_priv_flags 之外的第二道静默降级防线。 */
#if defined(L2C_PRIV_DUMP) && defined(L2C_DUMP_RUNTIME_MAGIC)
        if (!have_dump_magic) {
            /* 未显式给 --dump-magic-hex 时按种子派生（首字节避开 0x1b/0x00） */
            unsigned long long h = 0xD0B57EEDULL ^ l2c_subseed(obf_seed, "dump.magic");
            int mi;
            h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
            h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
            h = (h ^ (h >> 31));
            for (mi = 0; mi < 12; mi++) {
                dump_magic[mi] = (char)((h >> ((mi % 8) * 8)) & 0xFF);
                h = (h * 0x9E3779B97F4A7C15ULL) + 0x2545F4914F6CDD1DULL;
            }
            /* 首字节 = 0x7C..0x7F 月壳壳标（非 0x1b/0x00，可打印域外） */
            dump_magic[0] = (char)(0x7C | ((unsigned char) dump_magic[0] & 0x03));
        }
        {
            extern char L2C_FS_PMAG[12];
            extern int L2C_FS_SWMM;
            int mi;
            for (mi = 0; mi < 12; mi++) L2C_FS_PMAG[mi] = dump_magic[mi];
            L2C_FS_SWMM = 1;
        }
        {
            int mi;
            fprintf(stderr, "lua2c: dump-magic=");
            for (mi = 0; mi < 12; mi++) fprintf(stderr, "%02x", (unsigned char) dump_magic[mi]);
            fprintf(stderr, "\n");
        }
#else
        fprintf(stderr,
                "lua2c: FATAL: 本二进制不带运行期魔数能力（无 -DL2C_PRIV_DUMP "
                "-DL2C_DUMP_RUNTIME_MAGIC），--priv-dump-head/--dump-magic-hex 无法生效。\n");
        fprintf(stderr,
                "lua2c: FATAL: 用 tools/lua2c/poc/CMakeLists.txt（LUA2C_DUMP_PRIV=ON，默认）重建。\n");
        return 4;
#endif
    }
    if (profile_out != NULL) {
        snprintf(ctx.profile_out, sizeof ctx.profile_out, "%s", profile_out);
    }
    if (sig_sha256 != NULL && strlen(sig_sha256) == 64) {
        int si, hexok = 1;
        for (si = 0; si < 64; si++) {
            char c = sig_sha256[si];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) { hexok = 0; break; }
        }
        if (hexok) {
            snprintf(ctx.sig_sha256, sizeof ctx.sig_sha256, "%s", sig_sha256);
        } else {
            fprintf(stderr, "lua2c: --sig-sha256 必须是 64 位十六进制\n");
            return 2;
        }
    }
    if (pkg_name != NULL) {
        snprintf(ctx.pkg_name, sizeof ctx.pkg_name, "%s", pkg_name);
    } else if (ctx.sig_sha256[0] != '\0') {
        snprintf(ctx.pkg_name, sizeof ctx.pkg_name, "android");
    }
    ctx.L = L;   /* 常量 load 预编译用（codegen_emit_all → scan_load_const） */
    if (flatten) {
        /* 平坦化把 #line 包进 switch 的 case 体里会让后续行号错位，必须关掉 */
        ctx.line_info = 0;
        /* flatten 自带洗牌（emit_flat 的 case 编号 / emit_shuffled），互斥优先 */
        ctx.block_shuffle = 0;
    } else if (block_shuffle) {
        ctx.block_shuffle = 1;
        /* 洗牌把 #line 打进重排的块里，行号映射随发射顺序漂移 → 关掉 */
        ctx.line_info = 0;
    }
    if (obf_const && !keep_line) {
        /* 常量混淆档默认同时去元数据：#line 会泄露 .lua 文件路径与行号，
           与「产物内无关键还原线索」的目标冲突。--keep-line 显式保留（调试用，
           由服务端 strip_line_info=false 映射而来）。 */
        ctx.line_info = 0;
    }
    /* 洗牌类变换（obf_const 表达式树 / flatten 状态机 / block_shuffle）共用
       master 种子；每个因素用 l2c_subseed(master, "<factor>") 派生独立子种子
       （见 seedkdf.h）。master 未显式 --seed 时即真随机，构建日志保留，
       不进产物。 */
    if (obf_const || flatten || block_shuffle || guard_mask || reg_shuffle || sym_shuffle ||
        cell_tag || cipher_pool || ctx.dump_strip || gs_shuffle || wipe_heap || dump_priv ||
        bvmp_isa || vmp || vault || scrub_l2c || emit_multiform || guard_div || debug_shim ||
        rand_lit || rand_upnames || gs_ext || scrub_vmp_str) {
        ctx.obf_seed = obf_seed;
        /* 只打印 master。子种子/派生值一律不打：打了就等于把某个因素的
           派生结果写进构建日志，恢复该因素不再需要破 KDF。 */
        fprintf(stderr, "lua2c: obf-seed=%016llx%s\n", obf_seed, have_seed ? " (pinned)" : "");
        if (scrub_l2c) {
            /* W2：模块名前缀 per-build 随机化（种子派生 8 字符 alnum，首字符字母）。
               .aly 的 preload key/占位文件用同一前缀（AotPackager 同款算法需按
               LC_SEED 复算——集成注记见 W2 报告）。 */
            unsigned long long h = obf_seed ^ 0x4D4F4450524546ULL;
            int pi;
            static const char l2c_mod_alpha[] =
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
            g_mod_prefix[0] = (char)('a' + (int)(h % 26u));
            for (pi = 1; pi < 8; pi++) {
                h = h * 0x9E3779B97F4A7C15ULL + 0x2545F4914F6CDD1DULL;
                g_mod_prefix[pi] = l2c_mod_alpha[h % 62u];
            }
            g_mod_prefix[8] = '\0';
            fprintf(stderr, "lua2c: scrub mod-prefix=%s\n", g_mod_prefix);
        }
    }
    if (encrypt_strings) {
        derive_key(ctx.key, key_seed, inputs, ninputs);
    }

    for (k = 0; k < ninputs; k++) {
        char name[LUA2C_MODNAME_MAX];
        char relpath[LUA2C_MODNAME_MAX];
        Proto *p;

        lua_rawgeti(L, LUA_REGISTRYINDEX, refs[k]);
        p = clLvalue(s2v(L->top.p - 1))->p;
        lua_pop(L, 1);

        /* 入口（模块 0）硬编码 name=main / relpath=main.lua：
           运行时按 main.lua 分派，_LloadFile 后缀匹配 main.lua、
           require("main") 命中 package.preload['main']，两条路径都必须命中。
           入口在子目录（如 ui/splash/main.lua）时 rel_path 会把 name 退化成
           ui.splash.main、relpath 退化成 ui/splash/main.lua，导致运行时
           require("main") 与 _LloadFile 都找不到入口。 */
        if (k == 0) {
            strcpy(name, "main");
            strcpy(relpath, "main.lua");
        } else {
            rel_path(inputs[k], root, '/', 0, relpath, sizeof(relpath));
            if (is_aly(inputs[k])) {
                /* .aly 布局：preload key 混淆（占位文件 require 同步混淆）。
                   布局是裸 table 表达式，用户代码里没有 require 引用它，可安全改名。 */
                obfuscate_module_name(relpath, name, sizeof(name));
            } else {
                /* 普通 .lua：preload key 保持明文，与代码里的 require("xx.yy") 匹配。 */
                rel_path(inputs[k], root, '.', 1, name, sizeof(name));
            }
        }
        codegen_add_module(&ctx, name, relpath, p);
    }

    if (rename_idents) {
        codegen_rename_idents(L, &ctx);
    }

    codegen_emit_all(&ctx);
    codegen_finish(&ctx);
    if (sym_shuffle) {
        /* F2：生成的 C 已全部落盘（driver / protos.h / tu）。此处做符号改写，
           并写 <app.c>.syms 供构建脚本把 Hikari policy 的 protoN 映射到新名。 */
        codegen_apply_sym_shuffle(&ctx);
    }

    lua_close(L);
    free(owned_root);
    return 0;
}
