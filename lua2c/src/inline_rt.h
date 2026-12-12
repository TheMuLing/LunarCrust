#ifndef LUA2C_INLINE_RT_H
#define LUA2C_INLINE_RT_H
/* ---------------------------------------------------------------
 * P0-5 / P0-8 字面量残渣（运行期消息 / chunk 名 / 金丝雀特征值）
 * 关闭态（未定义 L2C_LIT_SEED）：宏 = 历史原文，预处理 token 流不变，
 * 产物逐字节一致（硬约束）。
 * 开启态（-DL2C_LIT_SEED -I<seedemit 产物目录>）：由 l2c_seed_gen.h 覆盖成
 * 种子派生词形；格式槽（%d/%x/%s）保留，参数约定不变。
 * --------------------------------------------------------------- */
#ifdef L2C_LIT_SEED
#include "l2c_seed_gen.h"
#endif
#ifndef L2C_LIT_GUARD_HIT
#define L2C_LIT_GUARD_HIT "L2C_GUARD_HIT bits=0x%x emu=%s"
#endif
#ifndef L2C_LIT_OOM
#define L2C_LIT_OOM "vmp: oom"
#endif
#ifndef L2C_LIT_CHUNK
#define L2C_LIT_CHUNK "=vmp"
#endif
#ifndef L2C_LIT_BADSTK
#define L2C_LIT_BADSTK "[BADSTK] slot=%d tt=%d"
#endif
#ifndef L2C_LIT_CANARY
#define L2C_LIT_CANARY 0x4C43555AU
#endif

/* ---------------------------------------------------------------
 * P2-B（2026-12-08）：dispatch 指纹串槽位（--scrub-vmp-str）
 * 三条运行期 .rodata 明文串（vmp / bvmp 缓存键格式 + upvalue 数不符消息）
 * 历史上无任何 pass 覆盖，IDA strings→xref 即可分钟级定位 dispatch。
 * 关闭态（未定义 L2C_VSTR_*）：宏 = 历史原文，预处理 token 流不变 →
 *   产物逐字节一致（硬约束）。
 * 开启态：生成端写 <out_dir>/l2c_vstr.h（emit_includes2 在 inline_rt.h 之前
 *   include），池为 `static const volatile unsigned char l2c_vstr_pool[]`，
 *   解码走 volatile 指针 + 8 槽轮转缓冲（范式同 P0-6 gs-ext：直接常量会被
 *   LLVM 常量折叠回 .rodata.cst16，等于没做）。
 * 解码点全部在冷路径：首次建 registry 缓存键（sprintf）/ 载入期 upvalue
 *   数不符报错，不进 VM 热循环。
 * --------------------------------------------------------------- */
#ifndef L2C_VSTR_KVMP
#define L2C_VSTR_KVMP "l2c_vmp_%p"
#endif
#ifndef L2C_VSTR_KBVMP
#define L2C_VSTR_KBVMP "bvm_%016llx"
#endif
#ifndef L2C_VSTR_UPMIS_PUSH
#define L2C_VSTR_UPMIS "vmp: upvalue count mismatch"
#define L2C_VSTR_UPMIS_PUSH(L, s) lua_pushliteral(L, s)
#endif

/*
 * inline_rt.h — 内联 C 运行时（#5 方案的核心）
 *
 * 类型约定（Lua 5.5）:
 *   - base 是 StkId（StackValue*），ci->func 指向 C 函数自身，+1 为第一个参数
 *   - R(i)   返回 TValue*，用于 setivalue/ttisinteger 等值操作
 *   - RES(i) 返回 StkId，用于 luaT_trybinTM 等要求结果槽位的内部 API
 *
 * 注意：本 PoC 版本未处理整数溢出与除零（正式阶段需按 lvm.c 的
 *       luaV_idiv / luaV_mod 规则补）。
 */
#include "fork_scrub.h"
#include "lua.h"
#include "lobject.h"
#include "ldo.h"
#include "lgc.h"
#include "lstate.h"
#include "ltable.h"
#include "lvm.h"
#include "ldebug.h"
#include "lfunc.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <dlfcn.h>   /* anti_hook：dlsym 定位 libc 符号真身（RTLD_DEFAULT 查 symtab，不受 GOT hook 影响） */
#ifdef L2C_CIPHER_POOL
#include "vmpcipher.h"   /* T2 算法池：enc/dec 对偶实现（构建端与运行端共用） */
#endif

/* sig_verify 的 JNI 直调需要 jni.h。宿主构建（无 Android sysroot）时退化为
 * 最小类型声明，保证 lua2c 工具链本身仍可在任意 Linux 上编译。 */
#if defined(__ANDROID__) || defined(L2C_HAVE_JNI)
#include <jni.h>
#else
typedef struct _jobject *jobject;
typedef struct _jclass *jclass;
typedef struct _jstring *jstring;
typedef struct _jarray *jarray;
typedef jarray jbyteArray;
typedef jarray jobjectArray;
typedef struct _jmethodID *jmethodID;
typedef struct _jfieldID *jfieldID;
typedef struct JNIEnv_ JNIEnv;
struct JNIEnv_;
#endif

/* integrity 扩面（多锚点分段哈希，T5 差距闭合）：仅 integrity 两遍编译时由
 * 构建脚本注入 L2C_INTEGRITY_EXT_PASS1 / L2C_INTEGRITY_EXT 与每锚点
 * -DL2C_ANCHOR_<fn>_HI/LO/LEN。无这些 define 时宏为空，锚点函数保持原
 * 内联决策——产物行为与字节均与旧路径一致（旧单 canary 路径保留）。 */
#if defined(L2C_INTEGRITY_EXT_PASS1) || defined(L2C_INTEGRITY_EXT)
#define L2C_ANCHORFN __attribute__((noinline))
#else
#define L2C_ANCHORFN
#endif

#define L2C_BASE(L)     ((L)->ci->func.p + 1)

/* ===== MVP 运行期派生常数（LunarCrust P1：堵静态求值器） =====
 * 值从栈地址 + CLOCK_MONOTONIC 派生，只在进程内存在，绝不进 .rodata。
 * 生成的常量表达式包成 l2c_bs(l2c_ba(T, l2c_rk()), l2c_rk())：
 * 第二次读取同一个 volatile 全局，值相等 → 结果精确等于 T；
 * 但任何静态求值器无法在编译产物里找到这个运行期值，无法离线还原。 */
static volatile unsigned long long _l2c_rkv;
static inline unsigned long long l2c_inv_odd(unsigned long long a) {
    /* 奇数模 2^64 乘法逆元（Newton 6 轮收敛） */
    unsigned long long x = 1;
    int i;
    for (i = 0; i < 6; i++) { x *= (2ULL - a * x); }
    return x;
}
static inline unsigned long long l2c_rk(void) {
    if (_l2c_rkv == 0) {
        struct timespec ts;
        unsigned long long x = (unsigned long long)(size_t)&_l2c_rkv;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        x ^= (unsigned long long)ts.tv_nsec * 0x9E3779B97F4A7C15ULL;
        x ^= ((unsigned long long)ts.tv_sec << 21) | 1ULL;
        _l2c_rkv = x | 1ULL;
    }
    return _l2c_rkv;
}

/* ===== 反分析 guard 系（LunarCrust）：init 期一次性探测，只记录不阻断 =====
 * 掩码位：bit0=anti_debug bit1=anti_frida bit2=sig_verify bit3=integrity
 *         bit4=anti_emulator（模拟器检测，命中带原因回调 onEmulatorDetected）
 *
 * 思想移植（来源：HOST_APP native risk 模块 jni/risk/risk_check.c）：
 *  ① svc 直连内核读 /proc —— 不经 libc，hook fopen/read/strstr 拦不住探测
 *  ② 探测特征字符串池 —— 生成期按构建种子 XOR 编码、首用解码，strings 捞不到
 *  ③ frida 默认端口 27042/27043 只认「本进程持有的 socket」（/proc/self/fd 核对 inode）
 *  ④ maps 的 memfd 可执行段报警（排除 ART JIT 缓存）
 *  ⑤ debug 包白名单：FLAG_DEBUGGABLE 时不以 TracerPid 判调试（release 行为不变）
 *  ⑥ 无状态不缓存：每次 init 重算，缓存值会被注入框架改写 */
static volatile int _l2c_traced;   /* bit0=被调试 bit1=frida bit2=签名异常 bit3=代码被改 bit4=模拟器 */
static char l2c_emu_reason[96];     /* anti_emulator 命中原因（回调参数；空 = 未命中/未知） */

#if defined(__linux__) || defined(__ANDROID__)
#define L2C_HAVE_SVC 1
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <dirent.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#endif

/* ① svc 直连内核（arm64/arm 内联汇编；其它架构退回 libc syscall） */
#if defined(L2C_HAVE_SVC)
#if defined(__aarch64__)
static __attribute__((noinline)) long l2c_sys6(long n, long a1, long a2, long a3,
                                              long a4, long a5, long a6) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    register long x5 __asm__("x5") = a6;
    __asm__ __volatile__("svc #0"
                         : "+r"(x0)
                         : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                         : "memory");
    return x0;
}
#elif defined(__arm__)
static __attribute__((noinline)) long l2c_sys6(long n, long a1, long a2, long a3,
                                              long a4, long a5, long a6) {
    register long r7 __asm__("r7") = n;
    register long r0 __asm__("r0") = a1;
    register long r1 __asm__("r1") = a2;
    register long r2 __asm__("r2") = a3;
    register long r3 __asm__("r3") = a4;
    register long r4 __asm__("r4") = a5;
    register long r5 __asm__("r5") = a6;
    __asm__ __volatile__("swi 0"
                         : "+r"(r0)
                         : "r"(r7), "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5)
                         : "memory");
    return r0;
}
#else
static L2C_ANCHORFN long l2c_sys6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    return syscall(n, a1, a2, a3, a4, a5, a6);
}
#endif
#define L2C_AT_FDCWD (-100)

/* 整文件读进 buf（NUL 结尾），返回字节数，失败 -1 */
static L2C_ANCHORFN int l2c_slurp(const char *path, char *buf, size_t cap) {
    long fd = l2c_sys6(__NR_openat, L2C_AT_FDCWD, (long)path, 0, 0, 0, 0);
    size_t used = 0;
    if (fd < 0) return -1;
    while (used + 1 < cap) {
        long n = l2c_sys6(__NR_read, fd, (long)(buf + used), (long)(cap - 1 - used), 0, 0, 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    l2c_sys6(__NR_close, fd, 0, 0, 0, 0, 0);
    buf[used] = '\0';
    return (int)used;
}

/* 路径存在（文件或目录） */
static int l2c_path_exists(const char *path) {
    long fd = l2c_sys6(__NR_openat, L2C_AT_FDCWD, (long)path, 0 /* O_RDONLY */, 0, 0, 0);
    if (fd < 0) return 0;
    l2c_sys6(__NR_close, fd, 0, 0, 0, 0, 0);
    return 1;
}

/* 内核主版本号：uname 走 svc；release 形如 "5.15.94-android13-8-00001-..." */
static int l2c_kernel_major(void) {
    struct utsname u;
    int i;
    if (l2c_sys6(__NR_uname, (long)&u, 0, 0, 0, 0, 0) != 0) {
        if (uname(&u) != 0) return -1;
    }
    for (i = 0; u.release[i]; i++) {
        if (u.release[i] >= '0' && u.release[i] <= '9') {
            int v = 0;
            while (u.release[i] >= '0' && u.release[i] <= '9') { v = v * 10 + (u.release[i] - '0'); i++; }
            return v;
        }
    }
    return -1;
}

/* ===== P1-16 guard/integrity 阈值随机化（2026-12-08） =====
 * 由 inline_rt_thresholds.h（构建脚本 seedemit 风格生成，factor=guard.thresh）
 * 覆盖默认值；未 include（关闭态/独立 runner）时每个宏 = 历史字面量，
 * 预处理 token 流与历史逐字节一致（关闭态硬基线）。区间依据见各宏注。
 * 使用者：l2c_scan_debug（B 变体 chunk）、l2c_scan_frida、l2c_scan_hook（libc
 * 头读取）、l2c_react_on_hit（r2 deadline）。语义常量（frida 端口、maps 特征串、
 * storage 8GB、kernel 区间表、匿名 rx 256KB 下界）不在随机化范围（改了会误杀或
 * 让探针夹具自身逃逸）。 */
#ifdef L2C_THRESH_INC
/* 构建脚本 LC_GUARD_THRESH=1 时 -DL2C_THRESH_INC -I<thresh 目录>：
 * 每阈值载荷来自 guard.thresh 子种子派生头。未定义 = 关闭态，历史字面量。 */
#include "inline_rt_thresholds.h"
#endif
#ifndef L2C_TH_DBG_CHUNK
#define L2C_TH_DBG_CHUNK 512   /* B 变体 pread64 分块：状态 chunk[512]+carry[24]；[400,768] ⊆ 布局 */
#endif
#ifndef L2C_TH_FRIDA_CAP_KB
#define L2C_TH_FRIDA_CAP_KB 1024  /* maps 全量读上限 KiB：动态 buf 1024KB；[640,1280] ⊆ 布局 */
#endif
#ifndef L2C_TH_HOOK_EVBUF
#define L2C_TH_HOOK_EVBUF 8192    /* 事件文件读上限：栈帧 eb[8192]；[6144,10240] ⊆ 布局 */
#endif
#ifndef L2C_TH_HOOK_ELFHDR_KB
#define L2C_TH_HOOK_ELFHDR_KB 16  /* libc ELF 头读取：elfh[16KB]，min≥4KB；[12,24] ⊆ 布局 */
#endif
#ifndef L2C_TH_HOOK_ELFMIN
#define L2C_TH_HOOK_ELFMIN 4096   /* ELF 头有效性下限（≥此值才解析 phdr）；[3072,6144]（< elfh 分配） */
#endif
#ifndef L2C_TH_REACT_BASE_MS
#define L2C_TH_REACT_BASE_MS 100ULL   /* r2 deadline 基值 ms；[60,150]（非负，与 span 域不重叠） */
#endif
#ifndef L2C_TH_REACT_SPAN_MS
#define L2C_TH_REACT_SPAN_MS 1200ULL  /* r2 deadline 抖动域 ms；[900,1500]（非负） */
#endif

#else
static L2C_ANCHORFN int l2c_slurp(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "r");
    size_t used = 0;
    size_t n;
    if (!f) return -1;
    while (used + 1 < cap && (n = fread(buf + used, 1, cap - 1 - used, f)) > 0) used += n;
    fclose(f);
    buf[used] = '\0';
    return (int)used;
}
static int l2c_path_exists(const char *path) { FILE *f = fopen(path, "r"); if (f) { fclose(f); return 1; } return 0; }
static int l2c_kernel_major(void) { struct utsname u; if (uname(&u) != 0) return -1; return atoi(u.release); }
#endif

/* ===== reaction 三档反制（guard 簇参数：--reaction=r0|r1|r2，env LC_REACTION 直通） =====
 * r0 = 现状：置 bit + Lua 回调（默认；本节全部为未引用静态函数 → 编译器丢弃，
 *      产物与未开 reaction 版本逐字节一致）。
 * r1 = 软退化：命中后污染 _l2c_rkv（纯内联算术 + svc 时钟，无 libc 可 hook 出口）
 *      → keyed_const 后续派生全错 → 业务输出垃圾但不崩、无新增可见日志；
 *      已初始化的 K 表常量由 l2c_react_degrade_consts 逐项污染（只动值载荷，
 *      不动类型标签与字符串 → 不崩）。无 keyed_const 构建降级为 _l2c_poisoned
 *      标志位供后续检查点消费（生成代码默认不消费——已知局限，见报告）。
 * r2 = 硬终止：命中不立即终止——置 volatile 隐藏位 + 种子派生随机 deadline
 *      （100~1300ms）；终止消费点 = 与检测点无调用栈关联的检查点（proto 入口 /
 *      VMP dispatch 入口 / init 尾，由 codegen 在 reaction≠r0 时发射），
 *      deadline 过后 l2c_sys6 svc 直连 tgkill(pid,tid,SIGKILL) → kill(pid,
 *      SIGKILL)（全线程）→ exit_group(94)；全程禁用 libc exit/_exit/abort。 */
#ifdef L2C_REACTION_EXTERN
/* 拆 TU 产物（app_tu_*.c）：proto 内的 tick 必须读到 driver 设置的 pending/reaction
 * —— 全局态必须 extern 跨 TU 共享；定义由 codegen 在 driver 里发射（仅 reaction≠r0）。 */
extern volatile int _l2c_reaction;
extern volatile int _l2c_poisoned;
extern volatile int _l2c_pending;
extern volatile unsigned long long _l2c_deadline_ms;
extern volatile unsigned long long _l2c_react_junk;
#else
static volatile int _l2c_reaction;                   /* 0=r0 1=r1 2=r2 */
static volatile int _l2c_poisoned;                   /* r1 退化标志位 */
static volatile int _l2c_pending;                    /* r2 待终止隐藏位 */
static volatile unsigned long long _l2c_deadline_ms; /* r2 终止 deadline（CLOCK_MONOTONIC ms） */
static volatile unsigned long long _l2c_react_junk;  /* 运行期垃圾种子（退化/延迟共用） */
#endif

static __attribute__((noinline)) void l2c_react_set(int lvl) { _l2c_reaction = lvl; }

/* svc 直连单调毫秒时钟（不经 libc clock_gettime 可 hook 封装；失败退 libc） */
static unsigned long long l2c_react_now_ms(void) {
    struct timespec ts;
    int ok = 0;
#if defined(L2C_HAVE_SVC)
    ok = (l2c_sys6(__NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts, 0, 0, 0, 0) == 0);
#endif
    if (!ok) { clock_gettime(CLOCK_MONOTONIC, &ts); }
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
}

/* 命中处置入口：codegen 在 reaction≠r0 时于 guard 回调发射后调用。
 * 动作本身 = volatile 算术 + svc 时钟，无任何 libc 出口。 */
static __attribute__((noinline)) void l2c_react_on_hit(void) {
    unsigned long long junk;
    if (_l2c_reaction == 0) return;
    junk = (unsigned long long)(size_t)&_l2c_rkv ^ l2c_react_now_ms();
    junk ^= junk << 13; junk ^= junk >> 7; junk ^= junk << 17;
    _l2c_react_junk = junk | 1ULL;
    if (_l2c_reaction == 1) {
        /* 软退化：污染 keyed 种子。bit0 恒保持 1 → _l2c_rkv 永非零，
         * l2c_rk() 的惰性初始化永不重触发 → 退化不可逆。 */
        _l2c_rkv = _l2c_rkv ^ (_l2c_react_junk & ~1ULL);
        _l2c_poisoned = 1;
    } else if (_l2c_reaction == 2) {
        /* 硬终止预备：只置隐藏位，不终止；终止时刻 = 检查点消费时
         * + 种子派生随机延迟（deadline 已含 100~1300ms 抖动）。 */
        _l2c_pending = 1;
        _l2c_deadline_ms = l2c_react_now_ms() + L2C_TH_REACT_BASE_MS + (_l2c_react_junk % L2C_TH_REACT_SPAN_MS);
    }
}

/* R2 进程组终止：svc 直连（exit_group=94 / SIGKILL=9），不用 libc exit/_exit/abort */
static __attribute__((noinline)) void l2c_react_kill(void) {
#if defined(L2C_HAVE_SVC)
    long pid = l2c_sys6(__NR_getpid, 0, 0, 0, 0, 0, 0);
    long tid = l2c_sys6(__NR_gettid, 0, 0, 0, 0, 0, 0);
    l2c_sys6(__NR_tgkill, pid, tid, 9 /* SIGKILL */, 0, 0, 0);
    l2c_sys6(__NR_kill, pid, 9, 0, 0, 0, 0);   /* 组内其余线程兜底 */
    for (;;) { l2c_sys6(__NR_exit_group, 94, 0, 0, 0, 0, 0); }
#else
    for (;;) { }   /* 非 svc 构建平台：不终止（实验档不覆盖） */
#endif
}

/* R2 检查点：codegen 发射在 proto 入口 / VMP dispatch 入口 / init 尾 /
 * luaopen_app 尾——调用栈与 l2c_guard_init/l2c_scan_* 无关联（抗二分②） */
static __attribute__((noinline)) void l2c_react_tick(void) {
    if (_l2c_pending && _l2c_reaction == 2) {
        if ((long long)(l2c_react_now_ms() - _l2c_deadline_ms) >= 0) {
            l2c_react_kill();
        }
    }
}

/* R1 常量表退化（codegen 在 reaction=r1 且 keyed_const 构建的 guard 命中后逐表调用）：
 * 只污染整型/浮点值载荷；类型标签不动 → 不会崩；字符串不动 → 不会引发
 * require/查表类可见异常（R1 约束①）。对 vault 强制增加 observable 侧效应：
 * vault 溢出升级时可把已有浮点/整数槽的值载荷作一次额外受控退化，但不改类型标签。
 * 该动作只走已有 l2c_react_degrade_consts 宏，避免新增反制出口。 */
static __attribute__((noinline)) void l2c_react_degrade_consts(TValue *k, int n) {
    int i;
    if (!_l2c_poisoned) return;
    for (i = 0; i < n; i++) {
        if (ttisinteger(&k[i])) {
            setivalue(&k[i], (lua_Integer)((lua_Unsigned)ivalue(&k[i]) ^ _l2c_react_junk));
        } else if (ttisfloat(&k[i])) {
            unsigned long long b; double d = (double)fltvalue(&k[i]);
            memcpy(&b, &d, sizeof(b));
            b ^= _l2c_react_junk;
            memcpy(&d, &b, sizeof(d));
            setfltvalue(&k[i], d);
        }
    }
}

/* 系统属性（Android 专有；其它平台恒失败） */
static int l2c_prop(const char *name, char *out, size_t outLen) {
#ifdef __ANDROID__
    char buf[PROP_VALUE_MAX];
    int n = __system_property_get(name, buf);
    if (n <= 0 || (size_t)n >= outLen) return 0;
    memcpy(out, buf, (size_t)n + 1);
    return 1;
#else
    (void)name; (void)out; (void)outLen;
    return 0;
#endif
}

/* 子串查找 / 定界子串查找 / 取第 idx 个空白分隔字段（0 起） */
static int l2c_has(const char *hay, const char *needle) {
    for (; *hay; ++hay) {
        const char *h = hay; const char *n = needle;
        while (*h && *n && *h == *n) { ++h; ++n; }
        if (!*n) return 1;
    }
    return 0;
}
static int l2c_has_n(const char *hay, const char *end, const char *needle) {
    for (const char *p = hay; p < end; ++p) {
        const char *h = p; const char *n = needle;
        while (h < end && *h && *n && *h == *n) { ++h; ++n; }
        if (!*n) return 1;
    }
    return 0;
}
static int l2c_token(const char *line, const char *end, int idx, const char **out, size_t *out_len) {
    const char *p = line;
    int cur = -1;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
        if (p >= end) break;
        const char *q = p;
        while (q < end && *q != ' ' && *q != '\t' && *q != '\r') ++q;
        if (++cur == idx) { *out = p; *out_len = (size_t)(q - p); return 1; }
        p = q;
    }
    return 0;
}

/* ---- ② 探测特征字符串池 ----
 * 顺序是真源（X 列表）；lua2c 生成端在 codegen.c 持有同一顺序的字面量数组，
 * 生成 app.c 时按构建种子 XOR 编码整池，并以 _Static_assert(L2C_GS_COUNT == N)
 * 锁死两端一致。无外部池（L2C_GS_EXTERNAL 未定义）时退回明文，供 TU 文件与
 * 宿主编译通过（这些场景不调用 guard，表被编译器丢弃）。 */
#define L2C_GS_LIST(X) \
    X(L2C_GS_PROC_STATUS,  "/proc/self/status") \
    X(L2C_GS_TRACERPID,    "TracerPid:") \
    X(L2C_GS_PROC_MAPS,    "/proc/self/maps") \
    X(L2C_GS_FRIDA,        "frida") \
    X(L2C_GS_GUMLOOP,      "gum-js-loop") \
    X(L2C_GS_GMAIN,        "gmain") \
    X(L2C_GS_MEMFD,        "memfd:") \
    X(L2C_GS_JIT,          "jit-") \
    X(L2C_GS_PROC_FD,      "/proc/self/fd") \
    X(L2C_GS_SOCKET,       "socket:[") \
    X(L2C_GS_NET_TCP,      "/proc/net/tcp") \
    X(L2C_GS_NET_TCP6,     "/proc/net/tcp6") \
    X(L2C_GS_PORT_A,       ":69A2") \
    X(L2C_GS_PORT_B,       ":69A3") \
    X(L2C_GS_PORT_A2,      ":69a2") \
    X(L2C_GS_PORT_B2,      ":69a3") \
    X(L2C_GS_PROP_SDK,     "ro.build.version.sdk") \
    X(L2C_GS_PROP_ABILIST, "ro.product.cpu.abilist") \
    X(L2C_GS_PROP_ABI,     "ro.product.cpu.abi") \
    X(L2C_GS_X86,          "x86") \
    X(L2C_GS_MUMU,         "/mnt/shared/MuMuShared/") \
    X(L2C_GS_PROP_BOARD,   "ro.product.board") \
    X(L2C_GS_WINDOWS,      "windows") \
    X(L2C_GS_PROP_HW,      "ro.hardware") \
    X(L2C_GS_PROP_QEMU,    "ro.kernel.qemu") \
    X(L2C_GS_ONE,          "1") \
    X(L2C_GS_GOLDFISH,     "goldfish") \
    X(L2C_GS_RANCHU,       "ranchu") \
    X(L2C_GS_VBOX86,       "vbox86") \
    X(L2C_GS_QEMUD_DEV,    "/dev/socket/qemud") \
    X(L2C_GS_QEMU_MALLOC,  "/system/lib/libc_malloc_debug_qemu.so") \
    X(L2C_GS_R_STORAGE,    "storage<8GB") \
    X(L2C_GS_R_KERNEL,     "kernel major %d not in [%d,%d] for sdk %d") \
    X(L2C_GS_R_ARCH,       "x86 abi") \
    X(L2C_GS_R_MUMU,       "MuMu shared dir") \
    X(L2C_GS_R_BOARD,      "WSA board") \
    X(L2C_GS_R_QEMU,       "qemu property") \
    X(L2C_GS_JNI_ENV,      "_JNIEnv") \
    X(L2C_GS_JNI_LCTX,     "_LuaContext") \
    X(L2C_GS_GETCTX,       "getContext") \
    X(L2C_GS_SIG_CTX,      "()Landroid/content/Context;") \
    X(L2C_GS_GETAPPINFO,   "getApplicationInfo") \
    X(L2C_GS_SIG_APPINFO,  "()Landroid/content/pm/ApplicationInfo;") \
    X(L2C_GS_CLS_APPINFO,  "android/content/pm/ApplicationInfo") \
    X(L2C_GS_FLAGS,        "flags") \
    X(L2C_GS_CLS_ENV,      "android/os/Environment") \
    X(L2C_GS_GETDATADIR,    "getDataDirectory") \
    X(L2C_GS_SIG_FILE,     "()Ljava/io/File;") \
    X(L2C_GS_GETPATH,      "getPath") \
    X(L2C_GS_SIG_STR,      "()Ljava/lang/String;") \
    X(L2C_GS_CLS_STATFS,   "android/os/StatFs") \
    X(L2C_GS_INIT,         "<init>") \
    X(L2C_GS_SIG_INIT_STR, "(Ljava/lang/String;)V") \
    X(L2C_GS_GETTOTAL,     "getTotalBytes") \
    X(L2C_GS_SIG_LONG,     "()J") \
    X(L2C_GS_UPROBE_EV,    "/sys/kernel/tracing/uprobe_events") \
    X(L2C_GS_UPROBE_EV2,   "/sys/kernel/debug/tracing/uprobe_events") \
    X(L2C_GS_KPROBE_EV,    "/sys/kernel/tracing/kprobe_events") \
    X(L2C_GS_KPROBE_EV2,   "/sys/kernel/debug/tracing/kprobe_events") \
    X(L2C_GS_EV_P,         "p:") \
    X(L2C_GS_EV_R,         "r:") \
    X(L2C_GS_LIBC,         "/libc.so") \
    X(L2C_GS_R_TRACE,      "tracefs probe") \
    X(L2C_GS_R_HOOK,       "inline hook") \
    X(L2C_GS_R_ANON,       "anon exec map") \
    X(L2C_GS_PROC_CMDLINE, "/proc/self/cmdline") \
    X(L2C_GS_DEVPROP,      "/dev/__properties__")
/* guard_div（2026-12-06）变体实现新增串：append-only，与生成端 codegen.c 的
 * l2c_gs_src 扩展段同序同文。仅在 L2C_GUARD_DIV 构建态展开——关闭态的枚举
 * 计数/回退池与历史逐字节一致（关闭态回归硬约束）。 */
#ifdef L2C_GUARD_DIV
#define L2C_GS_LIST_GD(X) \
    X(L2C_GS_TASK_PRE,     "/proc/self/task/") \
    X(L2C_GS_TSTAT_FMT,    "%s%d/status") \
    X(L2C_GS_CMD_FMT,      "/proc/%ld/cmdline") \
    X(L2C_GS_MUMU2,        "/mnt/shared/MuMu/") \
    X(L2C_GS_DBG_GDB,      "gdb") \
    X(L2C_GS_DBG_LLDB,     "lldb")
#else
#define L2C_GS_LIST_GD(X)
#endif
/* P0-6（2026-12-08）tracefs 事件目录/使能文件名并入池：guard 命中路径里仅剩的
 * tracefs 明文常量（EVBASE 两段 events/ 前缀 + "enable" 尾段，anti_hook 的
 * 探针使能检查用）。append-only：排在 L2C_GS_LIST_GD 之后，既有 enum 序号在
 * 任何开关组合下都不变；仅 --gs-ext（L2C_GS_EXT 构建态）展开——关闭态宏未定义，
 * 池内容/回退表与历史逐字节一致（关闭态回归硬约束）。生成端 codegen.c 的
 * l2c_gs_src_ext 扩展段同序同文，_Static_assert 计数由生成端按 n 追平。 */
#ifdef L2C_GS_EXT
#define L2C_GS_LIST_EXT(X) \
    X(L2C_GS_EVBASE_A,     "/sys/kernel/tracing/events/") \
    X(L2C_GS_EVBASE_B,     "/sys/kernel/debug/tracing/events/") \
    X(L2C_GS_ENABLE,       "enable")
#else
#define L2C_GS_LIST_EXT(X)
#endif
#define L2C_GS_ALL(X) L2C_GS_LIST(X) L2C_GS_LIST_GD(X) L2C_GS_LIST_EXT(X)
#define L2C_GS_ENUM(id, s) id,
enum { L2C_GS_ALL(L2C_GS_ENUM) L2C_GS_COUNT };
#undef L2C_GS_ENUM

#ifdef L2C_GS_EXTERNAL
static const char *l2c_gs(int id);   /* app.c 尾部：生成期编码池 + 解码访问器 */
#else
#define L2C_GS_STR(id, s) s,
static const char *const l2c_gs_default[] = { L2C_GS_ALL(L2C_GS_STR) };
#undef L2C_GS_STR
static L2C_ANCHORFN const char *l2c_gs(int id) { return l2c_gs_default[id]; }
#endif

/* tail-tramp（非 guard 产物，运行端 -DL2C_TAIL_TRAMP 编译）：驱动器不发射
 * guard 池，TU 的 extern 声明没有定义可指。回退明文表（本 TU 自持定义，
 * 与上方 #else 分支同构；多 TU 各带一份，编译器丢弃未引用者）。 */
#if defined(L2C_GS_EXTERNAL) && defined(L2C_TAIL_TRAMP) && !defined(L2C_GS_POOL_HERE)
static const char *l2c_gs_fallback(int id);
#define L2C_GS_STR(id, s) s,
static const char *const l2c_gs_ttpool[] = { L2C_GS_ALL(L2C_GS_STR) };
#undef L2C_GS_STR
static const char *l2c_gs(int id) { return l2c_gs_ttpool[id]; }
#endif

/* ---- JNI 上下文：与 sig_verify 同源（registry "_JNIEnv" / "_LuaContext"） ---- */
#if defined(__ANDROID__) || defined(L2C_HAVE_JNI)
static JNIEnv *l2c_env_from_state(lua_State *L) {
    JNIEnv *env = NULL;
    lua_pushstring(L, l2c_gs(L2C_GS_JNI_ENV));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isuserdata(L, -1)) env = *(JNIEnv **) lua_touserdata(L, -1);
    lua_pop(L, 1);
    return env;
}
/* LuaContext.getContext()；取不到返回 NULL（独立 runner / 未注入），不兜底 */
static jobject l2c_app_context(lua_State *L, JNIEnv *env) {
    jobject ctx = NULL;
    lua_pushstring(L, l2c_gs(L2C_GS_JNI_LCTX));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isuserdata(L, -1)) {
        jobject lctx = *(jobject *) lua_touserdata(L, -1);
        if (lctx != NULL) {
            jclass cls = (*env)->GetObjectClass(env, lctx);
            if (cls) {
                jmethodID m = (*env)->GetMethodID(env, cls, l2c_gs(L2C_GS_GETCTX), l2c_gs(L2C_GS_SIG_CTX));
                if (m) ctx = (*env)->CallObjectMethod(env, lctx, m);
                (*env)->DeleteLocalRef(env, cls);
            }
        }
    }
    lua_pop(L, 1);
    if (ctx == NULL) (*env)->ExceptionClear(env);
    return ctx;
}
/* ⑤ debug 包白名单：ApplicationInfo.FLAG_DEBUGGABLE（bit 1）。-1=未知 0=release 1=debug */
static int l2c_app_debuggable(lua_State *L, JNIEnv *env) {
    int r = -1;
    jobject ctx = l2c_app_context(L, env);
    jobject ai = NULL;
    if (ctx == NULL) return -1;
    {
        jclass ctxCls = (*env)->GetObjectClass(env, ctx);
        jmethodID m = (*env)->GetMethodID(env, ctxCls, l2c_gs(L2C_GS_GETAPPINFO), l2c_gs(L2C_GS_SIG_APPINFO));
        if (ctxCls) (*env)->DeleteLocalRef(env, ctxCls);
        if (m == NULL) { (*env)->ExceptionClear(env); (*env)->DeleteLocalRef(env, ctx); return -1; }
        ai = (*env)->CallObjectMethod(env, ctx, m);
        (*env)->DeleteLocalRef(env, ctx);
        if (ai == NULL) { (*env)->ExceptionClear(env); return -1; }
    }
    {
        jclass aiCls = (*env)->FindClass(env, l2c_gs(L2C_GS_CLS_APPINFO));
        jfieldID ff = aiCls ? (*env)->GetFieldID(env, aiCls, l2c_gs(L2C_GS_FLAGS), "I") : NULL;
        r = 0;
        if (ff) r = ((*env)->GetIntField(env, ai, ff) & 0x2) ? 1 : 0;
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (aiCls) (*env)->DeleteLocalRef(env, aiCls);
    }
    (*env)->DeleteLocalRef(env, ai);
    return r;
}
/* 模拟器特征：数据分区 < 8GB（Environment.getDataDirectory → StatFs.getTotalBytes，无需 Context） */
static int l2c_storage_small(lua_State *L, JNIEnv *env) {
    int small = 0;
    jclass envCls = (*env)->FindClass(env, l2c_gs(L2C_GS_CLS_ENV));
    if (!envCls) { (*env)->ExceptionClear(env); return 0; }
    jmethodID mDD = (*env)->GetStaticMethodID(env, envCls, l2c_gs(L2C_GS_GETDATADIR), l2c_gs(L2C_GS_SIG_FILE));
    jobject dir = mDD ? (*env)->CallStaticObjectMethod(env, envCls, mDD) : NULL;
    (*env)->DeleteLocalRef(env, envCls);
    if (!dir) { (*env)->ExceptionClear(env); return 0; }
    jclass fileCls = (*env)->GetObjectClass(env, dir);
    jmethodID mPath = (*env)->GetMethodID(env, fileCls, l2c_gs(L2C_GS_GETPATH), l2c_gs(L2C_GS_SIG_STR));
    jstring jpath = mPath ? (jstring)(*env)->CallObjectMethod(env, dir, mPath) : NULL;
    if (fileCls) (*env)->DeleteLocalRef(env, fileCls);
    (*env)->DeleteLocalRef(env, dir);
    if (!jpath) { (*env)->ExceptionClear(env); return 0; }
    const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
    if (path) {
        jclass sfCls = (*env)->FindClass(env, l2c_gs(L2C_GS_CLS_STATFS));
        jmethodID ctor = sfCls ? (*env)->GetMethodID(env, sfCls, l2c_gs(L2C_GS_INIT), l2c_gs(L2C_GS_SIG_INIT_STR)) : NULL;
        jobject sf = ctor ? (*env)->NewObject(env, sfCls, ctor, jpath) : NULL;
        jmethodID mTotal = sf ? (*env)->GetMethodID(env, sfCls, l2c_gs(L2C_GS_GETTOTAL), l2c_gs(L2C_GS_SIG_LONG)) : NULL;
        if (mTotal) {
            jlong bytes = (*env)->CallLongMethod(env, sf, mTotal);
            small = ((double)bytes / (1024.0 * 1024.0 * 1024.0)) < 8.0;
        }
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (sf) (*env)->DeleteLocalRef(env, sf);
        if (sfCls) (*env)->DeleteLocalRef(env, sfCls);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
    }
    (*env)->DeleteLocalRef(env, jpath);
    (void)L;
    return small;
}
#else
static JNIEnv *l2c_env_from_state(lua_State *L) { (void)L; return NULL; }
static jobject l2c_app_context(lua_State *L, JNIEnv *env) { (void)L; (void)env; return NULL; }
static int l2c_app_debuggable(lua_State *L, JNIEnv *env) { (void)L; (void)env; return -1; }
static int l2c_storage_small(lua_State *L, JNIEnv *env) { (void)L; (void)env; return 0; }
#endif
/* ===== W2 --scrub-l2c：l2c 运行期字面量 per-build 随机化（2026-12-05） =====
 * 生成端（--scrub-l2c 开启时）把种子派生的随机名写进 l2c_scrubnames.h，
 * 该头文件在 inline_rt.h 之前 include（emit_includes2 控制），宏覆盖下面的
 * 默认值。默认值 = 原字面量：scrub 关闭时产物逐字节不变。
 * 命名指纹审计基线：产物 strings | grep l2c 实测 16 处（模块名 l2c_m%016llx
 * 派生），源码 23 处（registry 键 / 日志 tag / 算子名 / load 预编译 chunkname）。 */
#ifndef L2C_K_VMP_ANCHOR
#define L2C_K_VMP_ANCHOR "l2c_vmp_anchor"   /* registry 键：VMP cell 锚表 */
#endif
#ifndef L2C_K_VMP_NC
#define L2C_K_VMP_NC "l2c_vmp_nc"           /* registry 键：VMP 绑定缓存（弱键表） */
#endif
#ifndef L2C_LOG_TAG
#define L2C_LOG_TAG "l2c_guard"             /* logcat tag：guard 命中摘要 */
#endif

/* guard 命中摘要（测试期可见：stderr + logcat tag l2c_guard）。独立 runner
 * 与测试宿主都没有接收器模块，靠这条输出确认探测真的跑了、命中什么。 */
#ifdef __ANDROID__
#include <android/log.h>
static void l2c_guard_log(int bits, const char *emu) {
    fprintf(stderr, L2C_LIT_GUARD_HIT "\n", bits, emu ? emu : "");
    __android_log_print(ANDROID_LOG_INFO, L2C_LOG_TAG, "bits=0x%x emu=%s", bits, emu ? emu : "");
}
#else
static void l2c_guard_log(int bits, const char *emu) {
    fprintf(stderr, L2C_LIT_GUARD_HIT "\n", bits, emu ? emu : "");
}
#endif

/* ---- bit0 anti_debug：TracerPid（debug 包放行，见 ⑤） ----
 * guard_div（--guard-div）变体化（2026-12-06）：L2C_GD_DBG_SEL 由生成端
 * l2c_subseed(obf_seed,"guard.var.debug")%3 per-build 选一：
 *   0 = A：/proc/self/status 全量读入 + 正向扫描 TracerPid（历史实现同型）
 *   1 = B：gettid → /proc/self/task/<tid>/status 通道 + svc pread64 分块读 +
 *          逐块 needle 扫描（不同 I/O 通道/路径形态，同命中语义）
 *   2 = C：status 反向行扫描（由尾部收行）+ getppid 关系校验
 *          （父进程 cmdline 首段含 gdb/lldb 关键词 → 附加命中）
 * 命中语义一致（TracerPid>0 或调试器父链）→ bit0。宏由生成端从
 *  --guard-div 派生（L2C_GD_DBG_SEL 未定义 = 关闭态，走变体 A 历史实现；
 *  关闭态预处理结果与历史逐字节一致）。 */

/* 变体公共（仅 L2C_GD_DBG_SEL 变体分支编译）：debug 包放行门 + needle 后数值解析 */
#ifndef L2C_GD_DBG_SEL
/* 变体 A（等价默认实现）：关闭态 / 开启态选 0 时使用，与历史实现同型 */
static L2C_ANCHORFN void l2c_scan_debug(lua_State *L) {
    JNIEnv *env = l2c_env_from_state(L);
    if (env && l2c_app_debuggable(L, env) == 1) return;   /* debug 包：TracerPid 恒 > 0 */
    {
        char *buf = (char *) malloc(8192);
        int n;
        if (!buf) return;
        n = l2c_slurp(l2c_gs(L2C_GS_PROC_STATUS), buf, 8192);
        if (n > 0) {
            const char *key = l2c_gs(L2C_GS_TRACERPID);
            const char *p = buf;
            while (*p) {
                const char *h = p; const char *k = key;
                while (*h && *k && *h == *k) { ++h; ++k; }
                if (!*k) {
                    long pid = 0;
                    while (*h == ':' || *h == ' ') ++h;
                    while (*h >= '0' && *h <= '9') { pid = pid * 10 + (*h - '0'); ++h; }
                    if (pid > 0) _l2c_traced |= 1;
                    break;
                }
                ++p;
            }
        }
        free(buf);
    }
}
#else
static int l2c_dbg_gate(lua_State *L) {
    JNIEnv *env = l2c_env_from_state(L);
    return !(env && l2c_app_debuggable(L, env) == 1);   /* debug 包：TracerPid 恒 > 0 → 跳过 */
}
static long l2c_dbg_parse_tp(const char *h) {
    long pid = 0;
    while (*h == ':' || *h == ' ' || *h == '\t') ++h;
    while (*h >= '0' && *h <= '9') { pid = pid * 10 + (*h - '0'); ++h; }
    return pid;
}
#if (L2C_GD_DBG_SEL == 1)
#ifndef L2C_NR_PREAD64_GEN
#define L2C_NR_PREAD64_GEN __NR_pread64
#endif
/* 变体 B：task/<tid>/status 通道 + svc pread64 分块读 + carry 跨块 needle 扫描 */
static L2C_ANCHORFN void l2c_scan_debug(lua_State *L) {
    char path[64];
    char chunk[L2C_TH_DBG_CHUNK];
    char carry[24];
    const char *key = l2c_gs(L2C_GS_TRACERPID);
    long tid, fd, off = 0;
    int klen = 0, cn = 0, hit = 0;
    if (!l2c_dbg_gate(L)) return;
    while (key[klen]) ++klen;
#if defined(L2C_HAVE_SVC) && defined(__NR_gettid) && defined(__NR_pread64)
    tid = l2c_sys6(__NR_gettid, 0, 0, 0, 0, 0, 0);
    snprintf(path, sizeof path, l2c_gs(L2C_GS_TSTAT_FMT), l2c_gs(L2C_GS_TASK_PRE), (int)tid);
    fd = l2c_sys6(__NR_openat, L2C_AT_FDCWD, (long)path, 0, 0, 0, 0);
    if (fd < 0) return;
    for (;;) {
        long n = l2c_sys6(L2C_NR_PREAD64_GEN, fd, (long)(chunk + cn), (long)(sizeof chunk - cn), off, 0, 0);
        int total, i, q, found = 0;
        if (n <= 0) break;
        total = cn + (int)n;
        for (i = 0; i + klen <= total && !found; i++) {
            int eq = 1;
            for (q = 0; q < klen; q++) if (chunk[i + q] != key[q]) { eq = 0; break; }
            if (eq) {   /* TracerPid 行找到：数值 >0 才置位（被调试），否则继续扫 */
                found = 1;
                if (l2c_dbg_parse_tp(chunk + i + klen) > 0) { _l2c_traced |= 1; hit = 1; }
            }
        }
        if (hit) break;
        cn = (klen > 1 && (size_t)(klen - 1) <= sizeof carry) ? (klen - 1) : 0;
        if (cn > total) cn = total;
        __builtin_memmove(chunk, chunk + total - cn, (size_t)cn);   /* 尾部 carry 进下一块前缀 */
        off += n;
    }
    l2c_sys6(__NR_close, fd, 0, 0, 0, 0, 0);
#else
    /* 非 svc 平台（宿主构建）：退 A 通道（l2c_slurp），语义一致 */
    {
        char *buf = (char *) malloc(8192);
        int n;
        if (buf) {
            n = l2c_slurp(l2c_gs(L2C_GS_PROC_STATUS), buf, 8192);
            if (n > 0 && l2c_has(buf, key)) {
                const char *h = strstr(buf, key);
                if (h && l2c_dbg_parse_tp(h + klen) > 0) _l2c_traced |= 1;
            }
            free(buf);
        }
    }
#endif
    (void)tid; (void)path;
}
#else
/* 变体 C：status 反向行扫描 + getppid 关系校验（父进程 cmdline 首段含 gdb/lldb） */
static L2C_ANCHORFN void l2c_scan_debug(lua_State *L) {
    char *buf;
    int n;
    if (!l2c_dbg_gate(L)) return;
    buf = (char *) malloc(4096);
    if (!buf) return;
    n = l2c_slurp(l2c_gs(L2C_GS_PROC_STATUS), buf, 4096);
    if (n > 0) {
        const char *key = l2c_gs(L2C_GS_TRACERPID);
        const char *p = buf + n;
        for (;;) {
            const char *ls = p;   /* 行首 */
            while (ls > buf && ls[-1] != '\n') --ls;
            if (l2c_has_n(ls, p, key)) {
                const char *q = ls;
                while (q < p) {
                    const char *h = q, *k = key;
                    while (h < p && *k && *h == *k) { ++h; ++k; }
                    if (!*k) {
                        /* h 可能越过本行行尾：buf 已 NUL 终止，逐字符数字解析在 NUL 处停止 */
                        if (l2c_dbg_parse_tp(h) > 0) _l2c_traced |= 1;
                        break;
                    }
                    ++q;
                }
            }
            if (ls == buf) break;
            p = ls - 1;
        }
    }
#if defined(L2C_HAVE_SVC) && defined(__NR_getppid)
    if (!(_l2c_traced & 1)) {
        /* getppid 附加通道：tracer 是父进程的典型调试形态（gdbserver/gdb 直启） */
        long pp = l2c_sys6(__NR_getppid, 0, 0, 0, 0, 0, 0);
        char pb[64];
        snprintf(pb, sizeof pb, l2c_gs(L2C_GS_CMD_FMT), pp);
        n = l2c_slurp(pb, buf, 4096);
        if (n > 0) {
            const char *z = (const char *) memchr(buf, '\0', (size_t)n);
            if (!z) z = buf + n;
            if (l2c_has_n(buf, z, l2c_gs(L2C_GS_DBG_GDB)) ||
                l2c_has_n(buf, z, l2c_gs(L2C_GS_DBG_LLDB))) _l2c_traced |= 1;
        }
    }
#endif
    free(buf);
}
#endif /* L2C_GD_DBG_SEL == 1 ? B : C */
#endif /* L2C_GD_DBG_SEL 收口（变体 B/C；关闭态走变体 A） */

/* 本进程是否持有该 socket inode：/proc/self/fd/* readlink == "socket:[inode]" */

static int l2c_fd_owns_socket(const char *inode, size_t inode_len) {
    char want[48];
    size_t w = 0;
    const char *pre = l2c_gs(L2C_GS_SOCKET);
    size_t i;
    long dfd;
    for (i = 0; pre[i] && w + 1 < sizeof(want); ++i) want[w++] = pre[i];
    for (i = 0; i < inode_len && w + 1 < sizeof(want); ++i) want[w++] = inode[i];
    if (w + 2 >= sizeof(want)) return 0;
    want[w++] = ']';
    want[w] = '\0';
#if defined(L2C_HAVE_SVC)
    dfd = l2c_sys6(__NR_openat, L2C_AT_FDCWD, (long)l2c_gs(L2C_GS_PROC_FD), 0, 0, 0, 0);
    if (dfd < 0) return 0;
    {
        char dbuf[2048];
        int found = 0;
        for (;;) {
            long n = l2c_sys6(__NR_getdents64, dfd, (long)dbuf, (long)sizeof(dbuf), 0, 0, 0);
            long off = 0;
            if (n <= 0) break;
            while (off < n) {
                struct dirent64 *d = (struct dirent64 *)(dbuf + off);
                const char *nm;
                int dot;
                if (d->d_reclen == 0) break;
                nm = d->d_name;
                dot = (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')));
                if (!dot) {
                    char lbuf[64];
                    long ln = l2c_sys6(__NR_readlinkat, dfd, (long)nm, (long)lbuf, (long)(sizeof(lbuf) - 1), 0, 0);
                    if (ln > 0) {
                        size_t k = 0;
                        lbuf[ln] = '\0';
                        while (k < w && lbuf[k] == want[k]) ++k;
                        if (k == w && lbuf[k] == '\0') { found = 1; break; }
                    }
                }
                off += d->d_reclen;
            }
            if (found) break;
        }
        l2c_sys6(__NR_close, dfd, 0, 0, 0, 0, 0);
        return found;
    }
#else
    (void)want; (void)dfd;
    return 0;
#endif
}

/* /proc/net/tcp{,6} 里命中 frida 端口且 inode 属于本进程 */
static int l2c_net_hit(const char *buf, int len) {
    const char *p = buf, *end = buf + len;
    while (p < end) {
        const char *nl = p;
        while (nl < end && *nl != '\n') ++nl;
        if (l2c_has_n(p, nl, l2c_gs(L2C_GS_PORT_A)) || l2c_has_n(p, nl, l2c_gs(L2C_GS_PORT_B)) ||
            l2c_has_n(p, nl, l2c_gs(L2C_GS_PORT_A2)) || l2c_has_n(p, nl, l2c_gs(L2C_GS_PORT_B2))) {
            const char *tok = 0;
            size_t L = 0;
            if (l2c_token(p, nl, 9, &tok, &L) && L > 0 && L < 24 &&
                l2c_fd_owns_socket(tok, L)) return 1;
        }
        p = (nl < end) ? nl + 1 : end;
    }
    return 0;
}

/* ---- bit1 anti_frida：maps 注入痕迹 + memfd 可执行段 + 本进程持有的 frida 端口 ----
 * guard_div 变体化（2026-12-06）：三探测（maps 关键字 / maps memfd-exec 段 /
 * 端口+fd 归属）执行序 per-build 随机化（L2C_GD_FRIDA_ORD 0..5 = 6 种排列）。
 * 开态三段**全部执行**、命中 OR 汇总——能力 ⊆ ⊇ 历史（历史有短路，开态没有）；
 * 另外 guard_div 开启时 guard 串池编码公式 per-build 变体（guard.gsenc，见
 * 生成端 emit_guard_pool）。关闭（宏未定义）= 历史实现逐字节一致。 */
#ifndef L2C_GD_FRIDA_ORD
static L2C_ANCHORFN void l2c_scan_frida(void) {
    const size_t CAP = (size_t)L2C_TH_FRIDA_CAP_KB * 1024u;
    char *buf = (char *) malloc(CAP);
    if (!buf) return;
    /* maps：frida / gum 线程名 */
    {
        int n = l2c_slurp(l2c_gs(L2C_GS_PROC_MAPS), buf, CAP);
        if (n > 0) {
            char *end = buf + n;
            if (l2c_has(buf, l2c_gs(L2C_GS_FRIDA)) ||
                l2c_has(buf, l2c_gs(L2C_GS_GUMLOOP)) ||
                l2c_has(buf, l2c_gs(L2C_GS_GMAIN))) {
                _l2c_traced |= 2;
            } else {
                /* ④ memfd 可执行段：ART JIT 缓存本身就是 memfd，排除 jit- */
                char *line = buf;
                while (line && line < end) {
                    char *nl = line;
                    while (nl < end && *nl != '\n') ++nl;
                    if (l2c_has_n(line, nl, l2c_gs(L2C_GS_MEMFD))) {
                        const char *sp = line;
                        int exec = 0;
                        while (sp < nl && *sp != ' ') ++sp;
                        if (sp + 3 < nl && sp[3] == 'x') exec = 1;
                        if (exec && !l2c_has_n(line, nl, l2c_gs(L2C_GS_JIT))) { _l2c_traced |= 2; break; }
                    }
                    line = (nl < end) ? nl + 1 : end;
                }
            }
        }
    }
    /* ③ 端口 27042/27043：只认本进程持有的 socket（别人跑 frida-server 不算） */
    if (!(_l2c_traced & 2)) {
        int n = l2c_slurp(l2c_gs(L2C_GS_NET_TCP), buf, CAP);
        int hit = (n > 0) && l2c_net_hit(buf, n);
        if (!hit) {
            n = l2c_slurp(l2c_gs(L2C_GS_NET_TCP6), buf, CAP);
            hit = (n > 0) && l2c_net_hit(buf, n);
        }
        if (hit) _l2c_traced |= 2;
    }
    free(buf);
}
#else
/* 变体：三探测阶段函数（与历史实现同判据，仅拆段+全量执行） */
static L2C_ANCHORFN int l2c_frida_chk_keys(const char *buf, int n) {
    return n > 0 && (l2c_has(buf, l2c_gs(L2C_GS_FRIDA)) ||
                     l2c_has(buf, l2c_gs(L2C_GS_GUMLOOP)) ||
                     l2c_has(buf, l2c_gs(L2C_GS_GMAIN)));
}
static L2C_ANCHORFN int l2c_frida_chk_memfd(const char *buf, int n) {
    const char *p = buf, *end = buf + n;
    while (p < end) {
        const char *nl = (const char *) memchr(p, '\n', (size_t)(end - p));
        if (!nl) nl = end;
        if (l2c_has_n(p, nl, l2c_gs(L2C_GS_MEMFD))) {
            const char *sp = p;
            while (sp < nl && *sp != ' ') ++sp;
            /* ART JIT 缓存本身就是 memfd，排除 jit-（判据不变） */
            if (sp + 3 < nl && sp[3] == 'x' && !l2c_has_n(p, nl, l2c_gs(L2C_GS_JIT))) return 1;
        }
        p = (nl < end) ? nl + 1 : end;
    }
    return 0;
}
/* 端口段：**独立缓冲**（maps 缓冲跨段共享，若复用会把 maps 内容覆盖掉，
 * 使「端口先跑」的排列下 memfd/keys 段失明 —— 变体顺序必须零语义差异） */
static L2C_ANCHORFN int l2c_frida_chk_ports(void) {
    const size_t CAP = (size_t)L2C_TH_FRIDA_CAP_KB * 1024u;
    char *pbuf = (char *) malloc(CAP);
    int n, hit;
    if (!pbuf) return 0;
    n = l2c_slurp(l2c_gs(L2C_GS_NET_TCP), pbuf, CAP);
    hit = (n > 0) && l2c_net_hit(pbuf, n);
    if (!hit) {
        n = l2c_slurp(l2c_gs(L2C_GS_NET_TCP6), pbuf, CAP);
        hit = (n > 0) && l2c_net_hit(pbuf, n);
    }
    free(pbuf);
    return hit;
}
static L2C_ANCHORFN void l2c_scan_frida(void) {
    const size_t CAP = (size_t)L2C_TH_FRIDA_CAP_KB * 1024u;
    char *buf = (char *) malloc(CAP);
    int n;
    if (!buf) return;
    n = l2c_slurp(l2c_gs(L2C_GS_PROC_MAPS), buf, CAP);
    /* 执行序 per-build 轮转：三段全部执行，命中 OR 汇总（无短路） */
    switch (L2C_GD_FRIDA_ORD) {
        case 0:   /* keys → memfd → ports（历史序） */
            if (l2c_frida_chk_keys(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_memfd(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_ports()) _l2c_traced |= 2;
            break;
        case 1:   /* keys → ports → memfd */
            if (l2c_frida_chk_keys(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_ports()) _l2c_traced |= 2;
            if (l2c_frida_chk_memfd(buf, n)) _l2c_traced |= 2;
            break;
        case 2:   /* memfd → keys → ports */
            if (l2c_frida_chk_memfd(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_keys(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_ports()) _l2c_traced |= 2;
            break;
        case 3:   /* memfd → ports → keys */
            if (l2c_frida_chk_memfd(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_ports()) _l2c_traced |= 2;
            if (l2c_frida_chk_keys(buf, n)) _l2c_traced |= 2;
            break;
        case 4:   /* ports → keys → memfd */
            if (l2c_frida_chk_ports()) _l2c_traced |= 2;
            if (l2c_frida_chk_keys(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_memfd(buf, n)) _l2c_traced |= 2;
            break;
        default:  /* ports → memfd → keys */
            if (l2c_frida_chk_ports()) _l2c_traced |= 2;
            if (l2c_frida_chk_memfd(buf, n)) _l2c_traced |= 2;
            if (l2c_frida_chk_keys(buf, n)) _l2c_traced |= 2;
            break;
    }
    free(buf);
}
#endif /* L2C_GD_FRIDA_ORD 收口 */

/* ---- bit4 anti_emulator：模拟器检测（命中 → _l2c_traced |= 16 + 原因） ----
 * 判据（移植 risk_isEmulator + 同类廉价属性特征）：
 *   arch    ro.product.cpu.abilist / abi 含 x86
 *   kernel  内核主版本与 SDK 不符（KERNEL_RANGES，Google/AOSP GKI 口径）
 *   mumu    /mnt/shared/MuMuShared/ 存在
 *   board   ro.product.board == windows（WSA）
 *   qemu    ro.kernel.qemu==1 / ro.hardware ∈ {goldfish,ranchu,vbox86} / qemud 设备节点
 *   storage 数据分区 < 8GB（需 JNI 宿主；Environment.getDataDirectory，无需 Context）
 * 未移植（需 Context + CameraManager，带副作用）：后置闪光灯缺失。 */
static const int L2C_KERNEL_RANGES[][3] = {
    {28, 3, 5}, {29, 4, 5}, {30, 4, 5}, {31, 4, 6}, {32, 4, 6}, {33, 4, 6},
    {34, 4, 6}, {35, 5, 6}, {36, 5, 6}, {37, 5, 6},
};
/* guard_div 变体化（2026-12-06）：六判据执行序 per-build 轮转
 * （L2C_GD_EMU_ORD 0..5 = 循环起点旋转，六判据全跑、命中即止）；
 * micro-variant（L2C_GD_EMU_VAR 0/1）：v1 在 arch 判据补 ABI 属性独立复核、
 * 在 mumu 判据补 /mnt/shared/MuMu/ 备用路径——判据集 ⊇ 历史，不降能力。
 * 关闭（宏未定义）= 历史实现逐字节一致。 */
#ifndef L2C_GD_EMU_ORD
static L2C_ANCHORFN void l2c_scan_emulator(lua_State *L) {
    char v[256];
    JNIEnv *env;
    /* arch：abilist / abi 含 x86 */
    if (l2c_prop(l2c_gs(L2C_GS_PROP_ABILIST), v, sizeof v) ||
        l2c_prop(l2c_gs(L2C_GS_PROP_ABI), v, sizeof v)) {
        if (l2c_has(v, l2c_gs(L2C_GS_X86))) {
            strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_ARCH)); goto emu_hit;
        }
    }
    /* kernel：内核主版本与 SDK 区间不符 */
    if (l2c_prop(l2c_gs(L2C_GS_PROP_SDK), v, sizeof v)) {
        int sdk = atoi(v), major = l2c_kernel_major();
        int i, n = (int)(sizeof(L2C_KERNEL_RANGES) / sizeof(L2C_KERNEL_RANGES[0]));
        for (i = 0; i < n; i++) {
            if (L2C_KERNEL_RANGES[i][0] == sdk) {
                int kmin = L2C_KERNEL_RANGES[i][1], kmax = L2C_KERNEL_RANGES[i][2];
                if (major > 0 && (major < kmin || major > kmax)) {
                    snprintf(l2c_emu_reason, sizeof l2c_emu_reason, l2c_gs(L2C_GS_R_KERNEL),
                             major, kmin, kmax, sdk);
                    goto emu_hit;
                }
                break;
            }
        }
    }
    /* mumu */
    if (l2c_path_exists(l2c_gs(L2C_GS_MUMU))) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_MUMU)); goto emu_hit;
    }
    /* board：WSA */
    if (l2c_prop(l2c_gs(L2C_GS_PROP_BOARD), v, sizeof v) &&
        strcmp(v, l2c_gs(L2C_GS_WINDOWS)) == 0) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_BOARD)); goto emu_hit;
    }
    /* qemu：属性 / 设备节点 */
    if ((l2c_prop(l2c_gs(L2C_GS_PROP_QEMU), v, sizeof v) &&
         strcmp(v, l2c_gs(L2C_GS_ONE)) == 0) ||
        (l2c_prop(l2c_gs(L2C_GS_PROP_HW), v, sizeof v) &&
         (strcmp(v, l2c_gs(L2C_GS_GOLDFISH)) == 0 || strcmp(v, l2c_gs(L2C_GS_RANCHU)) == 0 ||
          strcmp(v, l2c_gs(L2C_GS_VBOX86)) == 0)) ||
        l2c_path_exists(l2c_gs(L2C_GS_QEMUD_DEV)) ||
        l2c_path_exists(l2c_gs(L2C_GS_QEMU_MALLOC))) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_QEMU)); goto emu_hit;
    }
    /* storage：数据分区 < 8GB（仅 JNI 宿主可测；独立 runner 跳过） */
    env = l2c_env_from_state(L);
    if (env != NULL && l2c_storage_small(L, env)) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_STORAGE)); goto emu_hit;
    }
    return;
emu_hit:
    _l2c_traced |= 16;
}
#else
/* 变体：判据拆段（返回 1=命中，原因已写），执行序由 L2C_GD_EMU_ORD 轮转 */
static L2C_ANCHORFN int l2c_emu_ck_arch(char *v, size_t vsz) {
    /* micro-variant 1：ABI 属性独立复核（abilist 读不到时历史实现也能命中 ABI） */
    if (L2C_GD_EMU_VAR == 1) {
        if (l2c_prop(l2c_gs(L2C_GS_PROP_ABI), v, vsz) && l2c_has(v, l2c_gs(L2C_GS_X86))) {
            strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_ARCH));
            return 1;
        }
    }
    if (l2c_prop(l2c_gs(L2C_GS_PROP_ABILIST), v, vsz) ||
        l2c_prop(l2c_gs(L2C_GS_PROP_ABI), v, vsz)) {
        if (l2c_has(v, l2c_gs(L2C_GS_X86))) {
            strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_ARCH));
            return 1;
        }
    }
    return 0;
}
static L2C_ANCHORFN int l2c_emu_ck_kernel(char *v, size_t vsz) {
    if (l2c_prop(l2c_gs(L2C_GS_PROP_SDK), v, vsz)) {
        int sdk = atoi(v), major = l2c_kernel_major();
        int i, n = (int)(sizeof(L2C_KERNEL_RANGES) / sizeof(L2C_KERNEL_RANGES[0]));
        for (i = 0; i < n; i++) {
            if (L2C_KERNEL_RANGES[i][0] == sdk) {
                int kmin = L2C_KERNEL_RANGES[i][1], kmax = L2C_KERNEL_RANGES[i][2];
                if (major > 0 && (major < kmin || major > kmax)) {
                    snprintf(l2c_emu_reason, sizeof l2c_emu_reason, l2c_gs(L2C_GS_R_KERNEL),
                             major, kmin, kmax, sdk);
                    return 1;
                }
                break;
            }
        }
    }
    return 0;
}
static L2C_ANCHORFN int l2c_emu_ck_mumu(void) {
    /* micro-variant 1：补 /mnt/shared/MuMu/ 备用路径（历史只认 MuMuShared 全名） */
    if (L2C_GD_EMU_VAR == 1 && l2c_path_exists(l2c_gs(L2C_GS_MUMU2))) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_MUMU));
        return 1;
    }
    if (l2c_path_exists(l2c_gs(L2C_GS_MUMU))) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_MUMU));
        return 1;
    }
    return 0;
}
static L2C_ANCHORFN int l2c_emu_ck_board(char *v, size_t vsz) {
    if (l2c_prop(l2c_gs(L2C_GS_PROP_BOARD), v, vsz) &&
        strcmp(v, l2c_gs(L2C_GS_WINDOWS)) == 0) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_BOARD));
        return 1;
    }
    return 0;
}
static L2C_ANCHORFN int l2c_emu_ck_qemu(char *v, size_t vsz) {
    if ((l2c_prop(l2c_gs(L2C_GS_PROP_QEMU), v, vsz) &&
         strcmp(v, l2c_gs(L2C_GS_ONE)) == 0) ||
        (l2c_prop(l2c_gs(L2C_GS_PROP_HW), v, vsz) &&
         (strcmp(v, l2c_gs(L2C_GS_GOLDFISH)) == 0 || strcmp(v, l2c_gs(L2C_GS_RANCHU)) == 0 ||
          strcmp(v, l2c_gs(L2C_GS_VBOX86)) == 0)) ||
        l2c_path_exists(l2c_gs(L2C_GS_QEMUD_DEV)) ||
        l2c_path_exists(l2c_gs(L2C_GS_QEMU_MALLOC))) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_QEMU));
        return 1;
    }
    return 0;
}
static L2C_ANCHORFN int l2c_emu_ck_storage(lua_State *L) {
    JNIEnv *env = l2c_env_from_state(L);
    if (env != NULL && l2c_storage_small(L, env)) {
        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_STORAGE));
        return 1;
    }
    return 0;
}
static L2C_ANCHORFN void l2c_scan_emulator(lua_State *L) {
    char v[256];
    int k, s = L2C_GD_EMU_ORD % 6, hit = 0;
    for (k = 0; k < 6 && !hit; k++) {
        switch ((s + k) % 6) {
            case 0: hit = l2c_emu_ck_arch(v, sizeof v); break;
            case 1: hit = l2c_emu_ck_kernel(v, sizeof v); break;
            case 2: hit = l2c_emu_ck_mumu(); break;
            case 3: hit = l2c_emu_ck_board(v, sizeof v); break;
            case 4: hit = l2c_emu_ck_qemu(v, sizeof v); break;
            default: hit = l2c_emu_ck_storage(L); break;
        }
    }
    if (hit) _l2c_traced |= 16;
}
#endif /* L2C_GD_EMU_ORD 收口 */

/* ---- bit5 anti_hook：三类注入/窥视检测（guard 0x20） ----
 * 攻击面参考（52pojie thread-2140233 实战复盘）：四层用户态装甲
 * （加固/反调试/完整性/私网络栈）防的是「进门的人」，防不了内核态
 * tracefs uprobe——零安装、不改目标进程字节、无 root 的 App 读不了
 * /sys/kernel/tracing。anti_hook 对着三层攻击面检测：
 *
 * ① tracefs 探针（uprobe/kprobe）：挂探针必须 root + 事件文件可读。
 *    检测「事件文件可读 且 定义了指向自身映射路径的探针」——非 root
 *    设备 open 即被 SELinux 拒 → slurp 失败 → 零误报；有探针且打我们
 *    → 命中。攻防不对称在这里收敛：能挂探针的环境恰好是能读到的环境。
 * ② libc inline hook（Frida Interceptor/Substrate 改函数序言）：
 *    dlsym 取符号真身（查 symtab，GOT hook 不影响）→ 读自身内存 32 字节
 *    vs 磁盘 libc.so 同 vaddr 字节（ELF64 phdr vaddr→file offset）。
 *    磁盘读取走 openat/pread64 直连 syscall——libc 被改也拦不住 svc。
 *    仅 aarch64（ELF64 解析）；其它 ABI 此层跳过。
 * ③ 匿名可执行大映射：无路径 rx 段 ≥256KB = 注入裸代码嫌疑
 *    （有名字的注入由 anti_frida 的关键字层兜底）。
 *
 * 直连 syscall 读取（l2c_slurp/pread_file）本身免疫 libc hook——这是
 * risk 模块 svc 思想的延续：检测逻辑不能依赖可能被改的 libc 封装。 */
#ifdef __aarch64__
#include <sys/syscall.h>
#ifndef L2C_NR_PREAD64
#define L2C_NR_PREAD64 __NR_pread64   /* arm64 = 67 */
#endif
/* 按文件偏移读段（svc 直连，不经 libc open/read） */
static L2C_ANCHORFN int l2c_pread_file(const char *path, long off, unsigned char *buf, int n) {
    long fd = l2c_sys6(__NR_openat, L2C_AT_FDCWD, (long)path, 0, 0, 0, 0);
    if (fd < 0) return -1;
    long r = l2c_sys6(L2C_NR_PREAD64, fd, (long)buf, n, off, 0, 0);
    l2c_sys6(__NR_close, fd, 0, 0, 0, 0, 0);
    return (int)r;
}
/* ELF64 phdr：模块内 vaddr → 磁盘 file offset；找不到返回 -1 */
static long l2c_elf_v2o(const unsigned char *elf, int len, long vaddr) {
    long e_phoff; unsigned short e_phentsize, e_phnum; int i;
    __builtin_memcpy(&e_phoff, elf + 0x20, 8);
    __builtin_memcpy(&e_phentsize, elf + 0x36, 2);
    __builtin_memcpy(&e_phnum, elf + 0x38, 2);
    if (e_phoff <= 0 || e_phoff + (long)e_phnum * e_phentsize > len) return -1;
    for (i = 0; i < e_phnum; i++) {
        const unsigned char *p = elf + e_phoff + (long)i * e_phentsize;
        unsigned int p_type; long p_offset, p_vaddr, p_filesz;
        __builtin_memcpy(&p_type, p + 0, 4);
        __builtin_memcpy(&p_offset, p + 8, 8);
        __builtin_memcpy(&p_vaddr, p + 16, 8);
        __builtin_memcpy(&p_filesz, p + 32, 8);
        if (p_type == 1 && vaddr >= p_vaddr && vaddr < p_vaddr + p_filesz)
            return p_offset + (vaddr - p_vaddr);
    }
    return -1;
}
#endif

/* guard_div 变体化（2026-12-06）：①tracefs 探针 与 ②libc 序言比对 的执行序
 * per-build 随机（L2C_GD_HOOK_ORD 0=历史序 ①→②→③，1=②→①→③）；③匿名
 * 可执行映射恒在最后（前两层短路时不会再做全 maps 线性扫，成本纪律）。
 * 判据与命中语义（bit5 + 原因串）逐条不变，仅执行序/函数拆分不同。
 * 关闭（宏未定义）= 历史实现逐字节一致。 */
#ifndef L2C_GD_HOOK_ORD
static void l2c_scan_hook(void) {
    static char buf[49152];   /* 48KB：大进程 maps 可达数百 KB，静态区防栈溢出；
                                 仍可能截断 → 路径收集从尾部反向扫（自身映射在尾部） */
    int n, hit = 0;
    /* ① tracefs 探针：先收集自身映射路径（≤8），再扫事件文件 */
    n = l2c_slurp(l2c_gs(L2C_GS_PROC_MAPS), buf, (int)sizeof buf);
    if (n > 0) {
        static char selfbuf[12][192];   /* NUL 结尾：l2c_has_n 的 needle 依赖 '\0' 终止，
                                           存行内指针会越过行尾继续匹配 → 永不命中 */
        const char *self[12]; int nself = 0, slen[12];
        /* 候选一：/proc/self/cmdline 第一段（argv0，对独立 binary 最准） */
        {
            char cb[192]; int cn = l2c_slurp(l2c_gs(L2C_GS_PROC_CMDLINE), cb, (int)sizeof cb - 1);
            if (cn > 1) {
                cb[cn] = '\0';   /* slurp 已补 NUL；防御性再补 */
                if (cb[0] == '/') { __builtin_memcpy(selfbuf[0], cb, (size_t)cn + 1); self[0] = selfbuf[0]; slen[0] = cn; nself = 1; }
            }
        }
        /* 候选二：maps 反扫 .so 路径（宿主场景：libluajava.so 等；过滤 /dev/__properties__） */
        {
            const char *p, *nl;
            p = buf + n - 1;
            while (p > buf && nself < 12) {
                const char *e = p;
                while (e > buf && *(e - 1) != '\n') --e;
                nl = e;
                {
                    const char *t; size_t tl;
                    if (l2c_token(nl, p, 5, &t, &tl) && tl > 6 && t[0] == '/' &&
                        l2c_has_n(t, t + tl, l2c_gs(L2C_GS_LIBC)) == 0 &&
                        l2c_has(t, l2c_gs(L2C_GS_DEVPROP)) == 0) {
                        int dup = 0, i;
                        for (i = 0; i < nself; i++)
                            if (slen[i] == (int)tl && __builtin_memcmp(selfbuf[i], t, tl) == 0) { dup = 1; break; }
                        if (!dup) {
                            int cp = (int)tl; if (cp > 190) cp = 190;
                            __builtin_memcpy(selfbuf[nself], t, (size_t)cp);
                            selfbuf[nself][cp] = '\0';
                            self[nself] = selfbuf[nself]; slen[nself] = cp; nself++;
                        }
                    }
                }
                p = (nl > buf) ? nl - 1 : buf;
            }
        }
        {
            const char *evs[4]; int i, e;
            evs[0] = l2c_gs(L2C_GS_UPROBE_EV);  evs[1] = l2c_gs(L2C_GS_UPROBE_EV2);
            evs[2] = l2c_gs(L2C_GS_KPROBE_EV);  evs[3] = l2c_gs(L2C_GS_KPROBE_EV2);
            for (e = 0; e < 4 && !hit; e++) {
                char eb[L2C_TH_HOOK_EVBUF];
                int en = l2c_slurp(evs[e], eb, (int)sizeof eb);
#ifdef L2C_HOOK_DEBUG
                fprintf(stderr, "hookdbg: ev=%s en=%d nself=%d\n", evs[e], en, nself);
                if (en > 0) fprintf(stderr, "hookdbg: ev_head=%.60s\n", eb);
                { int i; for (i = 0; i < nself; i++) fprintf(stderr, "hookdbg: self[%d]=%.50s\n", i, self[i]); }
#endif
                if (en <= 0) continue;   /* 读不到 = 无 root/SELinux 拒 = 零误报 */
                const char *lp = eb;
                while (lp < eb + en && !hit) {
                    const char *lnl = (const char *)memchr(lp, '\n', (size_t)(eb + en - lp));
                    if (!lnl) break;
                    /* 探针定义行以 p: 开头；须指向自身映射路径 **且当前 enabled**
                       （disabled 的定义无实际监控，报命中属误报）。
                       enable 路径 = events/<p: 后面的 system/name>/enable */
                    if (lnl - lp > 2 && lp[0] == 'p' && lp[1] == ':') {
                        const char *t; size_t tl;
                        if (l2c_token(lp, lnl, 0, &t, &tl) && tl > 2) {
                            /* enable 文件：EVBASE 已含 events/ 段，直接拼 tail。
                               P0-6：--gs-ext 时 EVBASE/enable 从 guard 串池解码
                               （strings 不再直出 tracefs 路径）；关闭态宏未定义，
                               预处理结果与历史 token 流逐字节一致。 */
#ifdef L2C_GS_EXT
                            /* 局部指针（非 static）：gs-shuffle 的 l2c_gs 用 8 槽
                               轮转缓冲，static 初始化只跑一次会把轮转槽指针钉死，
                               后续解码会覆盖掉池名——这里本块内 3 个指针即用即弃 */
                            const char *const EVBASE[2] = {
                                l2c_gs(L2C_GS_EVBASE_A),
                                l2c_gs(L2C_GS_EVBASE_B)
                            };
                            const char *tail = l2c_gs(L2C_GS_ENABLE);
#else
                            static const char *EVBASE[2] = {
                                "/sys/kernel/tracing/events/",
                                "/sys/kernel/debug/tracing/events/"
                            };
                            const char *tail = "enable";
#endif
                            char enp[256];
                            int k = 0, vi = 0, e2;
                            const char *seg = t + 2; size_t segn = tl - 2;
                            /* EVBASE[e]: e=0,1 → uprobes；e=2,3 → kprobes */
                            for (e2 = 0; e2 < 1; e2++) {
                                const char *base = EVBASE[e2];
                                int bl = 0;
                                while (base[bl]) { enp[k++] = base[bl++]; if (k >= 200) break; }
                                { size_t q; for (q = 0; q < segn && k < 200; q++) enp[k++] = seg[q]; }
                                if (k < 200) enp[k++] = '/';
                                { const char *x = tail; while (*x && k < 200) enp[k++] = *x++; }
                                enp[k] = '\0';
                                {
                                    char enb[8];
                                    int vn = l2c_slurp(enp, enb, (int)sizeof enb);
#ifdef L2C_HOOK_DEBUG
                                    fprintf(stderr, "hookdbg: enp=%s vn=%d enb0=%c\n", enp, vn, vn > 0 ? enb[0] : '?');
#endif
                                    if (vn >= 1 && enb[0] == '1') {
                                        /* 仅启用的探针参与匹配 */
                                        for (i = 0; i < nself && !hit; i++)
                                            if (l2c_has_n(lp, lnl, self[i]))
                                                hit = 1;
                                    }
                                }
                                if (hit) break;
                            }
                        }
                    }
                    lp = lnl + 1;
                }
            }
        }
        if (hit) { strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_TRACE)); _l2c_traced |= 32; return; }

        /* ② libc inline hook：内存序言 vs 磁盘字节（仅 aarch64） */
#ifdef __aarch64__
        {
            /* 找 /libc.so 结尾的映射行：最小 start / 最大 end / path */
            long base = -1, end = -1;
            char libc_path[192]; libc_path[0] = '\0';
            const char *p = buf, *nl;
            while (p < buf + n) {
                nl = (const char *)memchr(p, '\n', (size_t)(buf + n - p));
                if (!nl) break;
                {
                    const char *t0, *t5; size_t l0, l5;
                    if (l2c_token(p, nl, 0, &t0, &l0) && l2c_token(p, nl, 5, &t5, &l5) &&
                        l5 > 8 && __builtin_memcmp(t5 + l5 - 8, l2c_gs(L2C_GS_LIBC), 8) == 0) {
                        /* token0 = "start-end"（hex） */
                        char ab[40]; int k;
                        long va = -1, ve = -1;
                        if (l0 < (long)sizeof ab) {
                            __builtin_memcpy(ab, t0, (size_t)l0); ab[l0] = '\0';
                            for (k = 0; k < l0; k++) if (ab[k] == '-') { ab[k] = '\0'; break; }
                            va = strtoul(ab, NULL, 16);
                            ve = strtoul(ab + k + 1, NULL, 16);
                        }
                        if (va > 0) {
                            if (base < 0 || va < base) base = va;
                            if (ve > end) end = ve;
                            if (libc_path[0] == '\0') {
                                int cp = (int)l5; if (cp > (int)sizeof libc_path - 1) cp = (int)sizeof libc_path - 1;
                                __builtin_memcpy(libc_path, t5, (size_t)cp); libc_path[cp] = '\0';
                            }
                        }
                    }
                }
                p = nl + 1;
            }
            if (base > 0 && libc_path[0]) {
                static const char *fns[] = { "open", "read", "write", "mmap", "pthread_create", "ptrace" };
                unsigned char elfh[L2C_TH_HOOK_ELFHDR_KB * 1024];
                int hn = l2c_pread_file(libc_path, 0, elfh, (int)sizeof elfh);
                if (hn >= L2C_TH_HOOK_ELFMIN) {
                    unsigned i;
                    for (i = 0; i < sizeof fns / sizeof fns[0]; i++) {
                        void *a = dlsym(RTLD_DEFAULT, fns[i]);
                        if (!a) continue;
                        long va = (long)a;
                        if (va < base || va >= end) continue;
                        long inso = va - base;
                        long fo = l2c_elf_v2o(elfh, hn, inso);
                        if (fo < 0) continue;
                        unsigned char disk[32];
                        if (l2c_pread_file(libc_path, fo, disk, 32) < 32) continue;
                        if (__builtin_memcmp((const void *)va, disk, 32) != 0) {
                            strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_HOOK));
                            _l2c_traced |= 32;
                            return;
                        }
                    }
                }
            }
        }
#endif

        /* ③ 匿名可执行大映射（无路径 rx ≥256KB） */
        {
            const char *p = buf, *nl;
            while (p < buf + n) {
                nl = (const char *)memchr(p, '\n', (size_t)(buf + n - p));
                if (!nl) break;
                {
                    const char *t0, *t1, *t5; size_t l0, l1, l5;
                    if (l2c_token(p, nl, 1, &t1, &l1) && l1 >= 4 &&
                        t1[2] == 'x' &&
                        !l2c_token(p, nl, 5, &t5, &l5)) {
                        /* 无 path：查段大小 */
                        char ab[40]; int k; long va, ve;
                        if (l2c_token(p, nl, 0, &t0, &l0) && l0 < (long)sizeof ab) {
                            __builtin_memcpy(ab, t0, (size_t)l0); ab[l0] = '\0';
                            for (k = 0; k < l0; k++) if (ab[k] == '-') { ab[k] = '\0'; break; }
                            va = strtoul(ab, NULL, 16); ve = strtoul(ab + k + 1, NULL, 16);
                            if (ve - va >= 256 * 1024) {
                                strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_ANON));
                                _l2c_traced |= 32;
                                return;
                            }
                        }
                    }
                }
                p = nl + 1;
            }
        }
    }
}
#else
/* 变体：① 段（tracefs 探针 + 自身映射路径收集）——命中返回 1（原因已写） */
static L2C_ANCHORFN int l2c_hook_stage_tracefs(const char *maps, int n) {
    static char selfbuf[12][192];   /* NUL 结尾：l2c_has_n 的 needle 依赖 '\0' 终止 */
    const char *self[12]; int nself = 0, slen[12];
    /* 候选一：/proc/self/cmdline 第一段（argv0，对独立 binary 最准） */
    {
        char cb[192]; int cn = l2c_slurp(l2c_gs(L2C_GS_PROC_CMDLINE), cb, (int)sizeof cb - 1);
        if (cn > 1) {
            cb[cn] = '\0';
            if (cb[0] == '/') { __builtin_memcpy(selfbuf[0], cb, (size_t)cn + 1); self[0] = selfbuf[0]; slen[0] = cn; nself = 1; }
        }
    }
    /* 候选二：maps 反扫 .so 路径（宿主场景；过滤 /dev/__properties__） */
    {
        const char *p, *nl;
        p = maps + n - 1;
        while (p > maps && nself < 12) {
            const char *e = p;
            while (e > maps && *(e - 1) != '\n') --e;
            nl = e;
            {
                const char *t; size_t tl;
                if (l2c_token(nl, p, 5, &t, &tl) && tl > 6 && t[0] == '/' &&
                    l2c_has_n(t, t + tl, l2c_gs(L2C_GS_LIBC)) == 0 &&
                    l2c_has(t, l2c_gs(L2C_GS_DEVPROP)) == 0) {
                    int dup = 0, i;
                    for (i = 0; i < nself; i++)
                        if (slen[i] == (int)tl && __builtin_memcmp(selfbuf[i], t, tl) == 0) { dup = 1; break; }
                    if (!dup) {
                        int cp = (int)tl; if (cp > 190) cp = 190;
                        __builtin_memcpy(selfbuf[nself], t, (size_t)cp);
                        selfbuf[nself][cp] = '\0';
                        self[nself] = selfbuf[nself]; slen[nself] = cp; nself++;
                    }
                }
            }
            p = (nl > maps) ? nl - 1 : maps;
        }
    }
    {
        const char *evs[4]; int i, e, hit = 0;
        evs[0] = l2c_gs(L2C_GS_UPROBE_EV);  evs[1] = l2c_gs(L2C_GS_UPROBE_EV2);
        evs[2] = l2c_gs(L2C_GS_KPROBE_EV);  evs[3] = l2c_gs(L2C_GS_KPROBE_EV2);
        for (e = 0; e < 4 && !hit; e++) {
            char eb[L2C_TH_HOOK_EVBUF];
            int en = l2c_slurp(evs[e], eb, (int)sizeof eb);
#ifdef L2C_HOOK_DEBUG
            fprintf(stderr, "hookdbg: ev=%s en=%d nself=%d\n", evs[e], en, nself);
#endif
            if (en <= 0) continue;   /* 读不到 = 无 root/SELinux 拒 = 零误报 */
            {
                const char *lp = eb;
                while (lp < eb + en && !hit) {
                    const char *lnl = (const char *)memchr(lp, '\n', (size_t)(eb + en - lp));
                    if (!lnl) break;
                    if (lnl - lp > 2 && lp[0] == 'p' && lp[1] == ':') {
                        const char *t; size_t tl;
                        if (l2c_token(lp, lnl, 0, &t, &tl) && tl > 2) {
                            /* P0-6：同上方历史实现——--gs-ext 时 EVBASE/enable
                               从 guard 串池解码，关闭态 token 流逐字节一致。 */
#ifdef L2C_GS_EXT
                            const char *const EVBASE[2] = {
                                l2c_gs(L2C_GS_EVBASE_A),
                                l2c_gs(L2C_GS_EVBASE_B)
                            };
                            const char *tail = l2c_gs(L2C_GS_ENABLE);
#else
                            static const char *EVBASE[2] = {
                                "/sys/kernel/tracing/events/",
                                "/sys/kernel/debug/tracing/events/"
                            };
                            const char *tail = "enable";
#endif
                            char enp[256];
                            int k = 0, e2;
                            const char *seg = t + 2; size_t segn = tl - 2;
                            for (e2 = 0; e2 < 1; e2++) {
                                const char *base = EVBASE[e2];
                                int bl = 0;
                                while (base[bl]) { enp[k++] = base[bl++]; if (k >= 200) break; }
                                { size_t q; for (q = 0; q < segn && k < 200; q++) enp[k++] = seg[q]; }
                                if (k < 200) enp[k++] = '/';
                                { const char *x = tail; while (*x && k < 200) enp[k++] = *x++; }
                                enp[k] = '\0';
                                {
                                    char enb[8];
                                    int vn = l2c_slurp(enp, enb, (int)sizeof enb);
                                    if (vn >= 1 && enb[0] == '1') {
                                        /* 仅启用的探针参与匹配 */
                                        for (i = 0; i < nself && !hit; i++)
                                            if (l2c_has_n(lp, lnl, self[i])) hit = 1;
                                    }
                                }
                                if (hit) break;
                            }
                        }
                    }
                    lp = lnl + 1;
                }
            }
        }
        if (hit) { strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_TRACE)); return 1; }
    }
    return 0;
}
/* 变体：② 段（libc 序言 vs 磁盘字节，仅 aarch64） */
static L2C_ANCHORFN int l2c_hook_stage_libc(const char *maps, int n) {
#ifdef __aarch64__
    long base = -1, end = -1;
    char libc_path[192]; libc_path[0] = '\0';
    const char *p = maps, *nl;
    while (p < maps + n) {
        nl = (const char *)memchr(p, '\n', (size_t)(maps + n - p));
        if (!nl) break;
        {
            const char *t0, *t5; size_t l0, l5;
            if (l2c_token(p, nl, 0, &t0, &l0) && l2c_token(p, nl, 5, &t5, &l5) &&
                l5 > 8 && __builtin_memcmp(t5 + l5 - 8, l2c_gs(L2C_GS_LIBC), 8) == 0) {
                char ab[40]; int k;
                long va = -1, ve = -1;
                if (l0 < (long)sizeof ab) {
                    __builtin_memcpy(ab, t0, (size_t)l0); ab[l0] = '\0';
                    for (k = 0; k < l0; k++) if (ab[k] == '-') { ab[k] = '\0'; break; }
                    va = strtoul(ab, NULL, 16);
                    ve = strtoul(ab + k + 1, NULL, 16);
                }
                if (va > 0) {
                    if (base < 0 || va < base) base = va;
                    if (ve > end) end = ve;
                    if (libc_path[0] == '\0') {
                        int cp = (int)l5; if (cp > (int)sizeof libc_path - 1) cp = (int)sizeof libc_path - 1;
                        __builtin_memcpy(libc_path, t5, (size_t)cp); libc_path[cp] = '\0';
                    }
                }
            }
        }
        p = nl + 1;
    }
    if (base > 0 && libc_path[0]) {
        static const char *fns[] = { "open", "read", "write", "mmap", "pthread_create", "ptrace" };
        unsigned char elfh[L2C_TH_HOOK_ELFHDR_KB * 1024];
        int hn = l2c_pread_file(libc_path, 0, elfh, (int)sizeof elfh);
        if (hn >= L2C_TH_HOOK_ELFMIN) {
            unsigned i;
            for (i = 0; i < sizeof fns / sizeof fns[0]; i++) {
                void *a = dlsym(RTLD_DEFAULT, fns[i]);
                long va, fo, inso;
                unsigned char disk[32];
                if (!a) continue;
                va = (long)a;
                if (va < base || va >= end) continue;
                inso = va - base;
                fo = l2c_elf_v2o(elfh, hn, inso);
                if (fo < 0) continue;
                if (l2c_pread_file(libc_path, fo, disk, 32) < 32) continue;
                if (__builtin_memcmp((const void *)va, disk, 32) != 0) {
                    strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_HOOK));
                    return 1;
                }
            }
        }
    }
#else
    (void)maps; (void)n;
#endif
    return 0;
}
/* 变体：③ 段（匿名可执行大映射 ≥256KB） */
static L2C_ANCHORFN int l2c_hook_stage_anon(const char *maps, int n) {
    const char *p = maps, *nl;
    while (p < maps + n) {
        nl = (const char *)memchr(p, '\n', (size_t)(maps + n - p));
        if (!nl) break;
        {
            const char *t0, *t1, *t5; size_t l0, l1, l5;
            if (l2c_token(p, nl, 1, &t1, &l1) && l1 >= 4 &&
                t1[2] == 'x' &&
                !l2c_token(p, nl, 5, &t5, &l5)) {
                char ab[40]; int k; long va, ve;
                if (l2c_token(p, nl, 0, &t0, &l0) && l0 < (long)sizeof ab) {
                    __builtin_memcpy(ab, t0, (size_t)l0); ab[l0] = '\0';
                    for (k = 0; k < l0; k++) if (ab[k] == '-') { ab[k] = '\0'; break; }
                    va = strtoul(ab, NULL, 16); ve = strtoul(ab + k + 1, NULL, 16);
                    if (ve - va >= 256 * 1024) {
                        strcpy(l2c_emu_reason, l2c_gs(L2C_GS_R_ANON));
                        return 1;
                    }
                }
            }
        }
        p = nl + 1;
    }
    return 0;
}
static void l2c_scan_hook(void) {
    static char buf[49152];
    int n = l2c_slurp(l2c_gs(L2C_GS_PROC_MAPS), buf, (int)sizeof buf);
    if (n <= 0) return;
#if L2C_GD_HOOK_ORD == 0
    /* 历史序：tracefs → libc → anon */
    if (l2c_hook_stage_tracefs(buf, n)) { _l2c_traced |= 32; return; }
    if (l2c_hook_stage_libc(buf, n)) { _l2c_traced |= 32; return; }
    if (l2c_hook_stage_anon(buf, n)) { _l2c_traced |= 32; return; }
#else
    /* 变体序：libc 序言 → tracefs → anon */
    if (l2c_hook_stage_libc(buf, n)) { _l2c_traced |= 32; return; }
    if (l2c_hook_stage_tracefs(buf, n)) { _l2c_traced |= 32; return; }
    if (l2c_hook_stage_anon(buf, n)) { _l2c_traced |= 32; return; }
#endif
}
#endif /* L2C_GD_HOOK_ORD 收口 */

/* integrity：构建期插桩的期望校验和（fnv1a64 的 8 字节，构建脚本回填）。
 * 哈希对象是**金丝雀函数** l2c_canary 的序言 64 字节：金丝雀内容固定、
 * 不含期望常量，两遍编译（-D 只改 integrity_check 的常量）下字节稳定。
 * inline hook / 代码篡改改写 .text 时金丝雀字节变化 → 失配。
 * 占位 0 = 跳过（独立 runner / 未插桩）。 */
#ifndef L2C_TEXT_CHECK_HI
#define L2C_TEXT_CHECK_HI 0x00000000ULL
#endif
#ifndef L2C_TEXT_CHECK_LO
#define L2C_TEXT_CHECK_LO 0x00000000ULL
#endif
static inline unsigned long long l2c_fnv1a64(const unsigned char *p, int n) {
    unsigned long long h = 0xCBF29CE484222325ULL;
    int i;
    for (i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ULL; }
    return h;
}
/* 金丝雀：noinline 保证有独立符号与固定序言；内容不含任何插桩常量 */
__attribute__((noinline)) static void l2c_canary(void) {
    volatile unsigned x = L2C_LIT_CANARY;   /* "LCUZ" 特征值 */
    volatile unsigned y = x ^ 0xA5A5A5A5U;
    (void)y;
}
/* 供构建期工具对同一函数重新计算（同一编译单元同一优化级别下序言稳定）。
 * expect 经 volatile 读取：占位 0 时编译器若能常量折叠 expect==0，
 * 会把校验体坍缩成空函数并 DCE 掉金丝雀（符号消失，两遍编译法失效）——
 * volatile 加载保证占位阶段也保留完整调用结构。 */
static const unsigned long long l2c_expect_orig =
    (L2C_TEXT_CHECK_HI << 32) | L2C_TEXT_CHECK_LO;
__attribute__((noinline)) static void l2c_integrity_check(void) {
    volatile const unsigned long long *ep = &l2c_expect_orig;
    unsigned long long expect = *ep;
    unsigned long long actual;
    if (expect == 0) return;   /* 未插桩：跳过 */
    actual = l2c_fnv1a64((const unsigned char *)(const void *)&l2c_canary, 64);
#ifdef L2C_HOOK_DEBUG
    fprintf(stderr, "integdbg: expect=%llx actual=%llx canary=%p match=%d\n",
            (unsigned long long)expect, (unsigned long long)actual,
            (const void *)&l2c_canary, actual == expect);
#endif
    if (actual != expect) { _l2c_traced |= 8; }
}

/* sig_verify 期望签名（SHA-256 hex，小写）。默认全 0 = 占位；月壳构建时按
 * 宿主 APK 实际签名插桩替换（--sig-sha256 <hex>，64 hex 字符）。 */
#ifndef L2C_SIG_EXPECTED
#define L2C_SIG_EXPECTED "0000000000000000000000000000000000000000000000000000000000000000"
#endif
/* 运行期由 init_state 的 keyed 解包代码填充（sig_verify 时） */
static const char *l2c_sig_expected = NULL;
static const char *l2c_pkg_name = NULL;
static const char SIG_EXPECTED_PLACEHOLDER[] = L2C_SIG_EXPECTED;
/* P1-15 v2：清零动作外联（noinline）——guard_init 内联写 _l2c_traced /
 * l2c_emu_reason 会产生 adrp+add 对静态全局的直接引用，.bss 槽位随两遍
 * 全局合并布局漂移，使 anchor 窗口字节跨遍不稳（实测 LEN 稳定但内容差
 * ±0x40）。外联后跨遍只差 R_AARCH64_CALL26 偏移（重定位类，链接期决定），
 * 窗口内仍是稳定调用序。 */
static __attribute__((noinline)) void l2c_guard_clear(void) {
    _l2c_traced = 0;
    l2c_emu_reason[0] = '\0';
}
static L2C_ANCHORFN void l2c_guard_init(int mask, lua_State *L) {
    (void)L;
    l2c_guard_clear();
    /* integrity 校验（bit3）：无条件执行，不再由 mask bit3 门控。
     * P0/P1-B 两遍编译法前提：guard_init 的 .text 必须对"掩码+锚点 define"
     * 的两遍差异逐字节稳定（bit3 门控的字节在掩码变化时会触发编译器
     * 重排同址指令，实测使 anchor_hash 的窗口跨遍变动）。driver 的
     * init_state 承担无条件自查；此处不回退条件位语义。 */
    l2c_integrity_check();
#ifndef L2C_GD_INIT_ORD
    if (mask & 1) { l2c_scan_debug(L); }     /* bit0 anti_debug */
    if (mask & 2) { l2c_scan_frida(); }      /* bit1 anti_frida */
    if (mask & 16) { l2c_scan_emulator(L); } /* bit4 anti_emulator */
    if (mask & 32) { l2c_scan_hook(); }      /* bit5 anti_hook（tracefs/inline hook/anon exec） */
#else
    /* guard_div 执行序随机化（2026-12-06）：四探测 per-build 全排列
       （L2C_GD_INIT_ORD 0..23，由生成端 l2c_subseed(obf_seed,"guard.var.init")
       派生）。integrity 恒先（被改代码的探测逻辑本身不可信）、sig_verify 恒后
       ——随机化只作用于四探测之间，检测能力与命中位完全不变。 */
#if L2C_GD_INIT_ORD == 0
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 32) { l2c_scan_hook(); }
#elif L2C_GD_INIT_ORD == 1
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 16) { l2c_scan_emulator(L); }
#elif L2C_GD_INIT_ORD == 2
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 32) { l2c_scan_hook(); }
#elif L2C_GD_INIT_ORD == 3
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 2) { l2c_scan_frida(); }
#elif L2C_GD_INIT_ORD == 4
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 16) { l2c_scan_emulator(L); }
#elif L2C_GD_INIT_ORD == 5
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 2) { l2c_scan_frida(); }
#elif L2C_GD_INIT_ORD == 6
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 32) { l2c_scan_hook(); }
#elif L2C_GD_INIT_ORD == 7
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 16) { l2c_scan_emulator(L); }
#elif L2C_GD_INIT_ORD == 8
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 32) { l2c_scan_hook(); }
#elif L2C_GD_INIT_ORD == 9
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 1) { l2c_scan_debug(L); }
#elif L2C_GD_INIT_ORD == 10
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 16) { l2c_scan_emulator(L); }
#elif L2C_GD_INIT_ORD == 11
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 1) { l2c_scan_debug(L); }
#elif L2C_GD_INIT_ORD == 12
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 32) { l2c_scan_hook(); }
#elif L2C_GD_INIT_ORD == 13
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 2) { l2c_scan_frida(); }
#elif L2C_GD_INIT_ORD == 14
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 32) { l2c_scan_hook(); }
#elif L2C_GD_INIT_ORD == 15
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 1) { l2c_scan_debug(L); }
#elif L2C_GD_INIT_ORD == 16
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 2) { l2c_scan_frida(); }
#elif L2C_GD_INIT_ORD == 17
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 1) { l2c_scan_debug(L); }
#elif L2C_GD_INIT_ORD == 18
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 16) { l2c_scan_emulator(L); }
#elif L2C_GD_INIT_ORD == 19
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 2) { l2c_scan_frida(); }
#elif L2C_GD_INIT_ORD == 20
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 16) { l2c_scan_emulator(L); }
#elif L2C_GD_INIT_ORD == 21
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 1) { l2c_scan_debug(L); }
#elif L2C_GD_INIT_ORD == 22
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 1) { l2c_scan_debug(L); }
    if (mask & 2) { l2c_scan_frida(); }
#else
    if (mask & 32) { l2c_scan_hook(); }
    if (mask & 16) { l2c_scan_emulator(L); }
    if (mask & 2) { l2c_scan_frida(); }
    if (mask & 1) { l2c_scan_debug(L); }
#endif
#endif /* L2C_GD_INIT_ORD 收口 */
    /* mask & 4：sig_verify —— JNI 直调 PackageManager 验签名（LunarCrust P5）。
     * JNIEnv* 从 luajava 存在 registry 的 "_JNIEnv" 键取（getEnvFromState 同源）；
     * 独立 runner 无该键 → env=NULL → 跳过（不误报）。签名摘要由月壳在构建期
     * 按 APK 实际签名计算后以 SHA-256 十六进制常量插桩。 */
#if (defined(__ANDROID__) || defined(L2C_HAVE_JNI)) && !defined(L2C_HOST_NO_JNI)
    /* 宿主构建（-DL2C_HOST_NO_JNI）无 JNI 上下文：整段跳过。
       默认（未定义该宏）预处理结果与历史完全一致 → 产物逐字节不变。 */
    if (mask & 4) {
        JNIEnv *env = NULL;
        jclass pmCls, pkgCls, sigCls, shaCls, fibCls;
        jobject ctx = NULL, pm = NULL, pkg = NULL, sigs = NULL, sig0 = NULL, fib = NULL, dig = NULL;
        jmethodID mPkgMgr, mPkgInfo, mSigs, mToByteArray, mGetInstance, mDigest, mUpdate, mDigest2, mFormat;
        jstring pname = NULL;
        jbyteArray bytes = NULL;
        jobjectArray sarr = NULL;
        int i, ok = 0;
        unsigned char sha[32];
        char hex[65];

        lua_pushstring(L, "_JNIEnv");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (lua_isuserdata(L, -1)) {
            env = *(JNIEnv **) lua_touserdata(L, -1);
        }
        lua_pop(L, 1);
        if (env == NULL) {
            /* fails-closed（T5 差距①闭合；仅 reaction≠r0 生效——r0 保持旧语义
               兼容独立 runner/测试管线）：无法验证 ≠ 放行。置 bit2|0x100
               （0x100 = "无法验证"子状态），R1/R2 同策略处置。 */
            if (_l2c_reaction) { _l2c_traced |= 4 | 0x100; }
            goto sig_done;
        }

        /* 唯一路径（公开 API）：luajava LuaState.pushContext 在启动时把
           com.androlua.LuaContext 的全局 jobject 存进 registry "_LuaContext"；
           取 LuaContext.getContext() → Context → getPackageManager()。
           取不到 Context 就跳过（不误报）——不做 ActivityThread 兜底
           （隐藏 API 不靠谱，兜底比主路径更脆）。 */
        lua_pushstring(L, "_LuaContext");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (lua_isuserdata(L, -1)) {
            jobject lctx = *(jobject *) lua_touserdata(L, -1);
            if (lctx != NULL) {
                jclass lctxCls = (*env)->GetObjectClass(env, lctx);
                jmethodID mCtx = (*env)->GetMethodID(env, lctxCls, "getContext",
                                                     "()Landroid/content/Context;");
                if (mCtx != NULL) {
                    ctx = (*env)->CallObjectMethod(env, lctx, mCtx);
                }
                (*env)->DeleteLocalRef(env, lctxCls);
            }
        }
        lua_pop(L, 1);
        if (ctx == NULL) {
            (*env)->ExceptionClear(env);
            /* fails-closed：_LuaContext 通道被破坏（如 hook getContext）时，
               reaction≠r0 下视为无法验证而非放行（bit2|0x100）。 */
            if (_l2c_reaction) { _l2c_traced |= 4 | 0x100; }
            goto sig_done;   /* 主路径失败：r0 跳过校验（旧语义），非 r0 已置位 */
        }

        mPkgMgr = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, ctx),
                                      "getPackageManager", "()Landroid/content/pm/PackageManager;");
        if (mPkgMgr == NULL) { goto sig_done_clear; }
        pm = (*env)->CallObjectMethod(env, ctx, mPkgMgr);
        if (pm == NULL) { goto sig_done_clear; }
        pmCls = (*env)->GetObjectClass(env, pm);

        mPkgInfo = (*env)->GetMethodID(env, pmCls, "getPackageInfo",
                                       "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;");
        if (mPkgInfo == NULL || l2c_pkg_name == NULL) {
            /* fails-closed：包名缺失 = 无法定位 APK = 无法验证（reaction≠r0 置位） */
            if (_l2c_reaction) { _l2c_traced |= 4 | 0x100; }
            goto sig_done_clear;
        }
        pname = (*env)->NewStringUTF(env, l2c_pkg_name);
        if (mPkgInfo == NULL || pname == NULL) { goto sig_done_clear; }
        pkg = (*env)->CallObjectMethod(env, pm, mPkgInfo, pname, /* GET_SIGNATURES */ 64);
        if (pkg == NULL) { goto sig_done_clear; }
        pkgCls = (*env)->GetObjectClass(env, pkg);
        mSigs = (*env)->GetFieldID(env, pkgCls, "signatures", "[Landroid/content/pm/Signature;");
        if (mSigs == NULL) { goto sig_done_clear; }
        sarr = (jobjectArray) (*env)->GetObjectField(env, pkg, mSigs);
#if defined(L2C_GD_SIG_SEL) && (L2C_GD_SIG_SEL == 1)
        /* guard_div sig 变体（2026-12-06）：legacy 签名数组为空时走
           GET_SIGNING_CERTIFICATES（P28+）→ PackageInfo.signingInfo.
           getSigningCertificateHistory()[0] 兜底；两条通道都取 Signature
           原始字节再算 SHA-256（比较语义不变）。低版本字段/方法 lookup
           失败 → 维持 sig_done_clear（旧语义），不新增误报面。 */
        if (sarr == NULL || (*env)->GetArrayLength(env, sarr) < 1) {
            jobject pkg2, si2;
            jclass siCls2;
            jfieldID fSi2;
            jmethodID mHist2;
            jobjectArray shist;
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            pkg2 = (*env)->CallObjectMethod(env, pm, mPkgInfo, pname,
                                            0x08000000 /* GET_SIGNING_CERTIFICATES */);
            if (pkg2 != NULL) {
                fSi2 = (*env)->GetFieldID(env, pkgCls, "signingInfo",
                                          "Landroid/content/pm/SigningInfo;");
                si2 = fSi2 ? (*env)->GetObjectField(env, pkg2, fSi2) : NULL;
                if (si2 != NULL) {
                    siCls2 = (*env)->FindClass(env, "android/content/pm/SigningInfo");
                    mHist2 = siCls2 ? (*env)->GetMethodID(
                                          env, siCls2, "getSigningCertificateHistory",
                                          "()[Landroid/content/pm/Signature;") : NULL;
                    shist = mHist2 ? (jobjectArray) (*env)->CallObjectMethod(env, si2, mHist2) : NULL;
                    if (shist != NULL && (*env)->GetArrayLength(env, shist) >= 1) {
                        sarr = shist;   /* 后续流程共用（sig0/toByteArray/digest 不变） */
                        (*env)->DeleteLocalRef(env, si2);
                        (*env)->DeleteLocalRef(env, siCls2);
                    } else if (siCls2) {
                        (*env)->DeleteLocalRef(env, siCls2);
                    }
                }
                (*env)->DeleteLocalRef(env, pkg2);
            }
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        }
#endif /* L2C_GD_SIG_SEL == 1 */
        if (sarr == NULL || (*env)->GetArrayLength(env, sarr) < 1) { goto sig_done_clear; }
        sig0 = (*env)->GetObjectArrayElement(env, sarr, 0);
        if (sig0 == NULL) { goto sig_done_clear; }
        sigCls = (*env)->GetObjectClass(env, sig0);
        mToByteArray = (*env)->GetMethodID(env, sigCls, "toByteArray", "()[B");
        if (mToByteArray == NULL) { goto sig_done_clear; }
        bytes = (jbyteArray) (*env)->CallObjectMethod(env, sig0, mToByteArray);
        if (bytes == NULL) { goto sig_done_clear; }

        /* SHA-256 */
        shaCls = (*env)->FindClass(env, "java/security/MessageDigest");
        if (shaCls == NULL) { goto sig_done_clear; }
        mGetInstance = (*env)->GetStaticMethodID(env, shaCls, "getInstance",
                                                 "(Ljava/lang/String;)Ljava/security/MessageDigest;");
        mDigest = NULL; mUpdate = NULL; mDigest2 = NULL;
        if (mGetInstance != NULL) {
            jstring alg = (*env)->NewStringUTF(env, "SHA-256");
            fib = (*env)->CallStaticObjectMethod(env, shaCls, mGetInstance, alg);
            (*env)->DeleteLocalRef(env, alg);
            if (fib != NULL) {
                fibCls = (*env)->GetObjectClass(env, fib);
                mUpdate = (*env)->GetMethodID(env, fibCls, "update", "([B)V");
                mDigest2 = (*env)->GetMethodID(env, fibCls, "digest", "()[B");
            }
        }
        if (mUpdate == NULL || mDigest2 == NULL) { goto sig_done_clear; }
        (*env)->CallVoidMethod(env, fib, mUpdate, bytes);
        dig = (jbyteArray) (*env)->CallObjectMethod(env, fib, mDigest2);
        if (dig == NULL) { goto sig_done_clear; }
        memset(sha, 0, sizeof sha);
        (*env)->GetByteArrayRegion(env, dig, 0,
                                   (*env)->GetArrayLength(env, dig) < 32 ?
                                       (*env)->GetArrayLength(env, dig) : 32,
                                   (jbyte *) sha);
        for (i = 0; i < 32; i++) { sprintf(hex + i * 2, "%02x", sha[i]); }
        hex[64] = 0;
        /* 包名回填：jstring 常量 "___PKG_NAME___" 是构建期占位——若生成时已确定
           包名（--pkg-name），则直接用 l2c_pkg_name；否则跳过（无法定位 APK）。 */
        if (l2c_sig_expected != NULL) {
            ok = (strcmp(hex, l2c_sig_expected) == 0);
        } else {
            ok = (strcmp(hex, L2C_SIG_EXPECTED) == 0) &&
                 (strcmp(L2C_SIG_EXPECTED,
                         "0000000000000000000000000000000000000000000000000000000000000000") != 0);
        }
        if (!ok) { _l2c_traced |= 4; }

sig_done_clear:
        (*env)->ExceptionClear(env);
sig_done:
        /* 局部引用集中释放（JNI 局部引用表在 Attach 的线程上限有限） */
        if (pname) (*env)->DeleteLocalRef(env, pname);
        if (bytes) (*env)->DeleteLocalRef(env, bytes);
        if (dig)   (*env)->DeleteLocalRef(env, dig);
        if (fib)   (*env)->DeleteLocalRef(env, fib);
        if (sig0)  (*env)->DeleteLocalRef(env, sig0);
        if (sarr)  (*env)->DeleteLocalRef(env, sarr);
        if (pkg)   (*env)->DeleteLocalRef(env, pkg);
        if (pm)    (*env)->DeleteLocalRef(env, pm);
        if (ctx)   (*env)->DeleteLocalRef(env, ctx);
        (void) ok; (void) mFormat; (void) hex; (void) sha;
    }
#else
    if (mask & 4) { /* 宿主构建：无 JNI 上下文，跳过签名校验（不误报） */ }
#endif
}

/* ===== integrity 扩面：guard 代码多锚点分段 fnv1a64（T5 差距②闭合） =====
 * 期望值由构建脚本两遍编译法回填：p1（L2C_INTEGRITY_EXT_PASS1，本函数空体）→
 * 读 p1 .so 符号表按锚点符号全函数字节算 fnv1a64 → p2 注入
 * -DL2C_ANCHOR_<fn>_HI/LO/LEN（LEN = 符号表相邻符号间距 = 全函数长度）。
 * 运行期逐段比对，任一段失配 → bit3。覆盖 l2c_sys6/slurp/pread_file/gs 解码/
 * scan 系/integrity_check/guard_init（sig 比对分支在 guard_init 段内）。
 * 两遍 app.c 逐字节相同（只有 -D 不同）→ 锚点函数字节稳定，两遍前提成立。
 * 兼容：L2C_INTEGRITY_EXT 未定义时空体零行为变化，旧单 canary 路径保留。 */
/* noinline + volatile 表：挡住编译器对占位/真实期望值的常量传播——两遍编译
 * （p1 占位值 vs p2 真实值）必须产出逐字节相同的 .text，否则锚点自检失配。 */
/* P1-15 v2（2026-12-08 reviewer 裁决）：运行期校验子集由 L2C_ANCHOR_SEL_MASK
 * （64 位位图，bit i = 校验下方第 i 行）选择——两遍编译只差 .rodata 常量
 * （掩码 + HI/LO/LEN），.text 逐字节相同，LEN（相邻符号间距）稳定。
 * 关闭态未定义掩码 → 全行校验（历史行为）。 */
#ifndef L2C_ANCHOR_SEL_MASK
#define L2C_ANCHOR_SEL_MASK 0xFFFFFFFFFFFFFFFFULL
#endif
/* V5：构建侧需同时注入 -DL2C_ANCHOR_ROWCOUNT=<|P|>；本头用它生成"有效位掩码"，
 * 越界位置 0 —— 运行期越界即位8（配置错 = 篡改样处置）。行数 ≤64 恒成立。 */
#ifndef L2C_ANCHOR_ROWCOUNT
#define L2C_ANCHOR_ROWCOUNT 10
#endif
/* V5：有效位掩码 = 低 ROWCOUNT 位（ROWCOUNT = 运行期表行数 = 构建侧 |P|）。
 * 掩码若含 ≥ROWCOUNT 的位 = 配置错（空转）→ 运行期置位8。 */
#define L2C_ANCHOR_BITS_VALID_MASK \
    ((L2C_ANCHOR_ROWCOUNT >= 64) ? ~0ULL : ((1ULL << (L2C_ANCHOR_ROWCOUNT)) - 1ULL))
/* 运行期行数可见性：X 宏展开前计数现存行。
 * L2C_ANCHORTableRowCount = 候选池按序 #ifdef 展开后的行数（≡ 构建侧 |P|）。
 * 宏计数法：每个 X 是索引项；X 行展开的同时把 idx 乘 2 加 1 的 0/1 二进制
 * 计数器（每行使 (count<<1)+1，缺行使 (count<<1)+0）—— evolve 与构建侧
 * P 的保序位串完全同构，直接 compile-time 得到行位图 L2C_ANCHOR_ROW_BITS；
 * 构建侧断言 mask ⊆ ROW_BITS（越界位必为 0）。 */
__attribute__((noinline)) static void l2c_integrity_ext_check(void) {
#if defined(L2C_INTEGRITY_EXT)
    typedef struct { const void *fn; unsigned len; unsigned long long expect; } l2c_anchor_ent;
    static const volatile l2c_anchor_ent l2c_anchors[] = {
#define L2C_ANCHOR_ROW(fn) \
        { (const void *)&fn, (unsigned)L2C_ANCHOR_##fn##_LEN, \
          (((unsigned long long)L2C_ANCHOR_##fn##_HI) << 32) | (unsigned long long)L2C_ANCHOR_##fn##_LO },
/* 行计数宏：每展开一行（无论掩码位是否被选），位序计数+1（bit i ↔ 第 i 行） */
#define L2C_ANCHOR_X(fn) L2C_ANCHOR_ROW(fn)
        /* P1-15 v2 修（2026-12-08 V5）：表行由宏按**候选池固定序**逐候选展开，
         * 每行 #ifdef L2C_ANCHOR_<fn>_HI 门控 ⇒ 展开结果恒等于构建侧
         * P = 候选 ∩ 符号表 的保序集合（两遍注入全候选真值 ⇒ 全部 20 行都进表；
         * 其它构建只有历史 10 define ⇒ 只 10 行），掩码 bit i ↔ 第 i 行
         * 一一对应，无空转。行⇒池序固定：任何候选消失只"截短"，不变位序。 */
#ifdef L2C_ANCHOR_l2c_sys6_HI
        L2C_ANCHOR_X(l2c_sys6)
#endif
#ifdef L2C_ANCHOR_l2c_slurp_HI
        L2C_ANCHOR_X(l2c_slurp)
#endif
#ifdef L2C_ANCHOR_l2c_pread_file_HI
        L2C_ANCHOR_X(l2c_pread_file)
#endif
#ifdef L2C_ANCHOR_l2c_scan_debug_HI
        L2C_ANCHOR_X(l2c_scan_debug)
#endif
#ifdef L2C_ANCHOR_l2c_scan_frida_HI
        L2C_ANCHOR_X(l2c_scan_frida)
#endif
#ifdef L2C_ANCHOR_l2c_scan_emulator_HI
        L2C_ANCHOR_X(l2c_scan_emulator)
#endif
#ifdef L2C_ANCHOR_l2c_scan_hook_HI
        L2C_ANCHOR_X(l2c_scan_hook)
#endif
#ifdef L2C_ANCHOR_l2c_gs_HI
        L2C_ANCHOR_X(l2c_gs)
#endif
#ifdef L2C_ANCHOR_l2c_integrity_check_HI
        L2C_ANCHOR_X(l2c_integrity_check)
#endif
#ifdef L2C_ANCHOR_l2c_guard_init_HI
        L2C_ANCHOR_X(l2c_guard_init)
#endif
#ifdef L2C_ANCHOR_l2c_react_on_hit_HI
        L2C_ANCHOR_X(l2c_react_on_hit)
#endif
#ifdef L2C_ANCHOR_l2c_react_tick_HI
        L2C_ANCHOR_X(l2c_react_tick)
#endif
#ifdef L2C_ANCHOR_l2c_react_kill_HI
        L2C_ANCHOR_X(l2c_react_kill)
#endif
#ifdef L2C_ANCHOR_l2c_react_degrade_consts_HI
        L2C_ANCHOR_X(l2c_react_degrade_consts)
#endif
#if defined(L2C_ANCHOR_l2c_hook_stage_tracefs_HI) && defined(L2C_GD_HOOK_ORD)
        L2C_ANCHOR_X(l2c_hook_stage_tracefs)
#endif
#if defined(L2C_ANCHOR_l2c_hook_stage_libc_HI) && defined(L2C_GD_HOOK_ORD)
        L2C_ANCHOR_X(l2c_hook_stage_libc)
#endif
#if defined(L2C_ANCHOR_l2c_hook_stage_anon_HI) && defined(L2C_GD_HOOK_ORD)
        L2C_ANCHOR_X(l2c_hook_stage_anon)
#endif
#if defined(L2C_ANCHOR_l2c_emu_ck_arch_HI) && defined(L2C_GD_EMU_ORD)
        L2C_ANCHOR_X(l2c_emu_ck_arch)
#endif
#if defined(L2C_ANCHOR_l2c_emu_ck_kernel_HI) && defined(L2C_GD_EMU_ORD)
        L2C_ANCHOR_X(l2c_emu_ck_kernel)
#endif
#if defined(L2C_ANCHOR_l2c_emu_ck_qemu_HI) && defined(L2C_GD_EMU_ORD)
        L2C_ANCHOR_X(l2c_emu_ck_qemu)
#endif
#undef L2C_ANCHOR_X
    };
    unsigned _ai;
    unsigned _rows = (unsigned)(sizeof(l2c_anchors) / sizeof(l2c_anchors[0]));
    static const volatile unsigned long long _l2c_selmask_c = L2C_ANCHOR_SEL_MASK;
    unsigned long long _selmask;
    const volatile unsigned long long *_smp = &_l2c_selmask_c;
    _selmask = *_smp;   /* volatile 读出：挡常量折叠，两遍代码形状一致 */
    /* V5：越界位自检（构建期断言的运行期兜底）：选中位 ≥ 行数 = 配置错，立即位8 */
    if (_selmask & ~L2C_ANCHOR_BITS_VALID_MASK) {
        _l2c_traced |= 8;
        return;
    }
    for (_ai = 0; _ai < _rows; _ai++) {
        if ((_selmask >> _ai) & 1ULL) {
            if (l2c_fnv1a64((const unsigned char *)l2c_anchors[_ai].fn,
                            (int)l2c_anchors[_ai].len) != l2c_anchors[_ai].expect) {
                _l2c_traced |= 8;
                return;
            }
        }
    }
#endif
}

/*
 * 常量混淆辅助（medium/high 档）：每个运算都经 volatile 屏障，
 * 编译器无法把「随机字面量组合」折叠回原始常量，二进制里因此不出现
 * 明文常量；真实值只在运行期由这些算术指令算出。仅在 lua2c_init_state
 * 里对每个常量各调一次（一次性的），不进入任何热路径。
 */
static inline unsigned long long l2c_ba(unsigned long long a, unsigned long long b) {
    volatile unsigned long long t = a; t += b; return t;
}
static inline unsigned long long l2c_bs(unsigned long long a, unsigned long long b) {
    volatile unsigned long long t = a; t -= b; return t;
}
static inline unsigned long long l2c_bx(unsigned long long a, unsigned long long b) {
    volatile unsigned long long t = a; t ^= b; return t;
}
static inline unsigned long long l2c_bm(unsigned long long a, unsigned long long b) {
    volatile unsigned long long t = a; t *= b; return t;
}
/* 把 64 位比特模式按位重解释为 double（用于浮点常量的混淆重建）。 */
static inline double l2c_u2d(unsigned long long u) {
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

/*
 * 与 luaT_getvarargs 同语义，但变参个数不读 ci->u.l.nextraargs：
 * 该字段与 C 函数的 ci->u.c.ctx 在 32 位 ABI 下是同一块内存，
 * OP_CALL 改用 lua_callk 后会被恢复入口码覆盖。
 * 变参个数改由 l2c_adjustvarargs 存的位移量反推：
 *     nextra = (actual + 1) - (nfixparams + 1)
 * where_off 是临时区基址相对 L->stack.p 的字节偏移（luaD_checkstack 会搬栈）。
 */
static inline void l2c_getvarargs(lua_State *L, int nfixparams, ptrdiff_t where_off,
                                  int wanted) {
    CallInfo *ci = L->ci;
    int nextra = cast_int(ci->u.c.old_errfunc) - (nfixparams + 1);
    int all = (wanted < 0);
    StkId where;
    int i;
    if (all) {
        wanted = nextra;
    }
    luaD_checkstack(L, wanted);
    where = restorestack(L, where_off);
    for (i = 0; i < wanted && i < nextra; i++) {
        setobjs2s(L, where + i, ci->func.p - nextra + i);
    }
    for (; i < wanted; i++) {  /* 不足的补 nil */
        setnilvalue(s2v(where + i));
    }
    if (all) {
        L->top.p = where + nextra;  /* 下一条指令需要 top */
    }
}

/*
 * OP_GETVARG —— R[A] := R[B][R[C]]，R[B] 在 fork 的 luaT_getvararg 里
 * 未被使用（取值直接走 ci->func.p）。变参个数与 l2c_getvarargs 同源，
 * 由 l2c_adjustvarargs 存的位移量反推。
 *
 * 结果先写进调用方提供的 TValue：R[A] 可能被装箱，落槽要经 L2C_WR 的
 * 写屏障，而 rc 可能是 cell 内部地址，不能直接当目标。
 * 索引越界时 luaG_runerror 长跳转，不会返回到本函数。
 */
static inline void l2c_getvararg(lua_State *L, int nfixparams, TValue *out,
                                 const TValue *rc) {
    CallInfo *ci = L->ci;
    int nextra = cast_int(ci->u.c.old_errfunc) - (nfixparams + 1);
    lua_Integer n;
    if (tointegerns(rc, &n)) {  /* integral value? */
        if (l_castS2U(n) - 1 < cast_uint(nextra)) {
            StkId slot = ci->func.p - nextra + cast_int(n) - 1;
            *out = *s2v(slot);
            return;
        }
    } else if (ttisstring(rc)) {  /* string value? */
        size_t len;
        const char *s = getlstr(tsvalue(rc), len);
        if (len == 1 && s[0] == 'n') {  /* key is "n"? */
            setivalue(out, nextra);
            return;
        }
    }
    luaG_runerror(L, "invalid vararg index");
}

/*
 * OP_ERRNNIL —— R[A] 非 nil 即报「global 'X' already defined」。
 * 全局名由转换期从 K[Bx-1] 取出编成字面量传进来：AOT 函数是 C 闭包，
 * 运行期没有 Proto 可供 luaG_errnnil 回查。
 */
static inline void l2c_errnnil(lua_State *L, const char *name) {
    luaG_runerror(L, "global '%s' already defined", name);
}

/* 与 luaT_adjustvarargs 同语义，改为接收 maxstacksize 常量（生成的 C 无 Proto*）。
   rb = F1 寄存器槽位随机平移量：帧按 rb 整体上移，params 逐槽搬移、空隙补 nil
   （否则 GC 会把 top 之下的残留槽当有效 TValue 扫描）。rb=0 时与旧行为逐字节一致。 */
static inline void l2c_adjustvarargs_b(lua_State *L, int nfixparams, int maxstacksize, int rb) {
    CallInfo *ci = L->ci;
    int actual = cast_int(L->top.p - ci->func.p) - 1;
    int nextra = actual - nfixparams;
    int i;
    /*
     * 位移量（actual + 1）不能存 u.l.nextraargs：C 函数的 CallInfo 里
     * u.c.ctx 与 u.l.nextraargs 在 32 位 ABI 下是同一块内存（64 位下
     * u.c.old_errfunc 也与 nextraargs 重叠），而 OP_CALL 一旦改用
     * lua_callk 就会写 u.c.ctx，位移量会被踩成 pc 编码，返回时 func.p
     * 还原错误的量 → 结果落错位置。
     * u.c.old_errfunc 只被 lua_pcallk / finishpcallk 使用，生成的代码
     * 从不调用 lua_pcallk，因此可以安全借用。
     */
    ci->u.c.old_errfunc = (ptrdiff_t)(actual + 1);
    luaD_checkstack(L, maxstacksize + rb + 1);
    setobjs2s(L, L->top.p++, ci->func.p);
    for (i = 1; i <= nfixparams; i++) {
        setobjs2s(L, L->top.p++, ci->func.p + i);
        setnilvalue(s2v(ci->func.p + i));
    }
    ci->func.p += actual + 1;
    ci->top.p += actual + 1;
    if (rb > 0) {
        StkId nb = ci->func.p;   /* 新 func 槽（poscall 依赖它，不能动） */
        int j;
        luaD_checkstack(L, rb);
        /* 降序拷贝：目的区间严格在源区间之上，不会自覆 */
        for (j = nfixparams; j >= 1; j--) {
            setobj2s(L, nb + rb + j, s2v(nb + j));
        }
        for (j = 1; j <= rb; j++) {   /* 平移空隙补 nil（GC 安全） */
            setnilvalue(s2v(nb + j));
        }
        L->top.p += rb;
        ci->top.p += rb;
    }
}
#define L2C_CLOSURE(L)  (clLvalue(s2v((L)->ci->func.p)))
/* 表访问：先 luaH_get 快路径，未命中才走 luaV_finishget（__index 链） */
static inline TValue *l2c_rd(StkId base, int i, const unsigned char *cap) {
    if (cap && cap[i]) {
        return &hvalue(s2v(base + i))->array[0];
    }
    return s2v(base + i);
}

/*
 * 写 cell 内部值。不能用 setobj/setobj2s：它们的写屏障会对 o1 做
 * isblack(obj2gco(o1))，而 &h->array[0] 不是 GC 对象头，会越界读
 * 并可能把错误指针传进 luaC_barrier_ 破坏内存。
 * 正确做法是无屏障赋值 + 对 cell 表本身做 barrierback。
 */
static inline void l2c_cell_set(lua_State *L, Table *h, const TValue *v) {
    TValue *dst = &h->array[0];
    checkliveness(L, v);
    *dst = *v;
    luaC_barrierback(L, obj2gco(h), v);
}

/* 写寄存器槽位：captured 走 cell，否则直接写栈 */
/*
 * OP_EQI / LTI / LEI / GTI / GEI —— 「寄存器与立即数比较」。
 *
 * 解释器（lvm.c）的语义是三分支：整数快路径、浮点快路径、其余类型
 * 走元方法（== 例外，非数字直接判假）。早期实现只判 ttisinteger，
 * 于是 6.0 == 6 这类浮点比较全部返回假（实测 __div / __pow 失败）。
 *
 * v 可能是 Cell 里的堆地址，而下面的元方法调用会让 GC 移动栈，
 * 因此先值拷贝到局部 TValue 再比较。
 */
static inline int l2c_eqi(lua_State *L, const TValue *v, lua_Integer im) {
    TValue a = *v;
    (void)L;
    if (ttisinteger(&a)) return (ivalue(&a) == im);
    if (ttisfloat(&a)) return (fltvalue(&a) == (lua_Number)im);
    return 0;  /* 其它类型不可能等于数字，也不触发元方法 */
}

static inline int l2c_lti(lua_State *L, const TValue *v, lua_Integer im) {
    TValue a = *v, b;
    setivalue(&b, im);
    if (ttisinteger(&a)) return (ivalue(&a) < im);
    if (ttisfloat(&a)) return (fltvalue(&a) < (lua_Number)im);
    L->top.p = L->ci->top.p;
    return luaV_lessthan(L, &a, &b);
}

static inline int l2c_lei(lua_State *L, const TValue *v, lua_Integer im) {
    TValue a = *v, b;
    setivalue(&b, im);
    if (ttisinteger(&a)) return (ivalue(&a) <= im);
    if (ttisfloat(&a)) return (fltvalue(&a) <= (lua_Number)im);
    L->top.p = L->ci->top.p;
    return luaV_lessequal(L, &a, &b);
}

static inline int l2c_gti(lua_State *L, const TValue *v, lua_Integer im) {
    TValue a = *v, b;
    setivalue(&b, im);
    if (ttisinteger(&a)) return (im < ivalue(&a));
    if (ttisfloat(&a)) return ((lua_Number)im < fltvalue(&a));
    L->top.p = L->ci->top.p;
    return luaV_lessthan(L, &b, &a);
}

static inline int l2c_gei(lua_State *L, const TValue *v, lua_Integer im) {
    TValue a = *v, b;
    setivalue(&b, im);
    if (ttisinteger(&a)) return (im <= ivalue(&a));
    if (ttisfloat(&a)) return ((lua_Number)im <= fltvalue(&a));
    L->top.p = L->ci->top.p;
    return luaV_lessequal(L, &b, &a);
}

static inline void l2c_store(lua_State *L, StkId base, int i, const TValue *v,
                             const unsigned char *cap) {
    if (cap && cap[i]) {
        l2c_cell_set(L, hvalue(s2v(base + i)), v);
    } else {
        setobj2s(L, base + i, v);
    }
}

static inline void l2c_gettable_b(lua_State *L, StkId base, const TValue *t, TValue *key,
                                  int a, const unsigned char *cap) {
    const TValue *slot = NULL;
    /* F1：base 可能带每 proto 随机平移（reg-shuffle）。GC/元方法调用会重分配
       栈，缓存的 base 失效 → 用相对 ci->func 的偏移重算。 */
    ptrdiff_t l2c_rb = base - (L->ci->func.p + 1);
    L->top.p = L->ci->top.p;  /* 等价于 savestate：栈顶必须先归位 */
    if (ttistable(t)) {
        slot = luaH_get(hvalue(t), key);
        if (!isempty(slot)) {
            l2c_store(L, L->ci->func.p + 1 + l2c_rb, a, slot, cap);
            return;
        }
    }
    /* luaT_callTMres 用 savestack/restorestack 做栈内重定位，而目标可能
       是 cell.array[0]（堆）；且 luaD_call 可能重分配栈使 base 失效。
       因此先写栈上临时槽，返回后再用新的 base 重算目标。 */
    {
        ptrdiff_t tmp_off;
        /* luaT_callTMres 要推 func + p1 + p2 共 3 槽 */
        luaD_checkstack(L, 4);
        tmp_off = savestack(L, L->top.p);
        L->top.p = restorestack(L, tmp_off) + 1;
        luaV_finishget(L, t, key, restorestack(L, tmp_off), slot);
        l2c_store(L, L->ci->func.p + 1 + l2c_rb, a, s2v(restorestack(L, tmp_off)), cap);
        L->top.p = L->ci->top.p;
    }
}

static inline void l2c_settable(lua_State *L, const TValue *t, TValue *key, TValue *val) {    const TValue *slot = NULL;
    L->top.p = L->ci->top.p;  /* 等价于 savestate：栈顶必须先归位 */
    if (ttistable(t)) {
        Table *h = hvalue(t);
        slot = luaH_get(h, key);
        if (!isempty(slot)) {
            setobj2t(L, cast(TValue *, slot), val);
            luaC_barrierback(L, obj2gco(h), val);
            return;
        }
    }
    luaV_finishset(L, t, key, val, slot);
}

#define L2C_INTADD(a, b)  ((lua_Integer)((lua_Unsigned)(a) + (lua_Unsigned)(b)))
#define L2C_INTSUB(a, b)  ((lua_Integer)((lua_Unsigned)(a) - (lua_Unsigned)(b)))
#define L2C_INTMUL(a, b)  ((lua_Integer)((lua_Unsigned)(a) * (lua_Unsigned)(b)))
#define L2C_INTAND(a, b)  ((lua_Integer)((lua_Unsigned)(a) & (lua_Unsigned)(b)))
#define L2C_INTOR(a, b)   ((lua_Integer)((lua_Unsigned)(a) | (lua_Unsigned)(b)))
#define L2C_INTXOR(a, b)  ((lua_Integer)((lua_Unsigned)(a) ^ (lua_Unsigned)(b)))

/*
 * 被闭包捕获的槽位（captured）在栈上存的是 1 元素 table（cell），
 * 真实值在 cell[1]。这样 CClosure 才能持有「共享引用」而非值拷贝。
 *
 * 未捕获的槽位保持原样（栈上直接存值），所以绝大多数指令零开销。
 * L2C_CAP 由每个 proto 函数体开头的 #define 提供。
 */
#ifndef L2C_CAP
#define L2C_CAP NULL
#endif

/* 写回 cell 内部值后，把栈槽位里的 cell 表同步给 GC（值已在里面，只需 barrier） */
static inline void l2c_touch(lua_State *L, StkId base, int i, const unsigned char *cap) {
    if (cap && cap[i]) {
        luaC_barrierback(L, obj2gco(hvalue(s2v(base + i))), &hvalue(s2v(base + i))->array[0]);
    }
}

/*
 * 把 [a, a+n) 解箱到栈顶临时区（未捕获的也一并拷贝，保持连续）。
 * 返回临时区起点；调用方负责 L->top 复位。
 * 只在「区间内含 captured 槽位」时由生成代码调用，热路径不受影响。
 */
static inline StkId l2c_unbox(lua_State *L, StkId base, int a, int n, const unsigned char *cap) {
    StkId dst;
    int k;
    /* F1：base 可能带每 proto 随机平移；checkstack 可能 realloc 整个栈，
       缓存 StkId 全部失效 → 先记下相对 ci->func 的偏移，之后重算。 */
    ptrdiff_t l2c_rb = base - (L->ci->func.p + 1);
    /* 临时区固定在 ci->top 之上。上一条指令可能把 top 留在寄存器区内
       （CALL 的 nresults 写回、FORLOOP 的 ra+n 等），若不归位，
       这里的拷贝就会覆盖 R(A) 之后仍存活（且已装箱）的槽位。 */
    L->top.p = L->ci->top.p;
    luaD_checkstack(L, n);
    /* checkstack 可能 realloc 整个栈，缓存的 StkId 全部失效，必须重算 */
    base = L->ci->func.p + 1 + l2c_rb;
    dst = L->top.p;
    for (k = 0; k < n; k++) {
        const TValue *v = (cap && cap[a + k]) ? &hvalue(s2v(base + a + k))->array[0]
                                              : s2v(base + a + k);
        setobj2s(L, dst + k, v);
    }
    L->top.p = dst + n;
    return dst;
}

/*
 * 关闭槽位 j 上的 upvalue（OP_CLOSE 的 AOT 等价物）。
 *
 * Lua 语义：OP_CLOSE 把 >= R(A) 的 upvalue 从栈上摘下，此后的写入不再
 * 影响已创建的闭包；同时该槽位可以安全复用为临时量。
 *
 * AOT 里「upvalue」就是栈槽位里的 1 元素 cell 表，因此等价操作是：
 *   - 为槽位换一个**全新的 cell**，内容拷贝当前值
 *   - 旧闭包持有旧 cell（值就此冻结），新闭包捕获新 cell
 * 若只把槽位改回普通值（不装箱），后续 L2C_WR 会把 cell 当表解引用而崩溃。
 */
static inline void l2c_close_slot_b(lua_State *L, StkId base, int j) {
    StkId slot;
    TValue old;
    /* F1：base 带每 proto 随机平移；lua_createtable 可能换栈，用偏移重算。 */
    ptrdiff_t l2c_rb = base - (L->ci->func.p + 1);
    /* 先取值：lua_createtable 可能触发 GC 换栈，旧地址会失效 */
    slot = L->ci->func.p + 1 + l2c_rb + j;
    old = hvalue(s2v(slot))->array[0];
    L->top.p = L->ci->top.p;
    luaD_checkstack(L, 2);
    lua_createtable(L, 1, 0);
    setobj2s(L, L->top.p, &old);
    L->top.p++;
    lua_rawseti(L, -2, 1);
    setobj2s(L, L->ci->func.p + 1 + l2c_rb + j, s2v(L->top.p - 1));
    L->top.p--;
}

/* F1 兼容垫片：保持生成的调用文本不变（关闭 reg-shuffle 时产物逐字节可比），
   真实实现接收显式 base —— 该 base 在调用点展开，自动带上每 proto 的平移量。 */
#define l2c_gettable(L, t, key, a, cap) \
    l2c_gettable_b((L), L2C_BASE(L), (t), (key), (a), (cap))
#define l2c_close_slot(L, j) l2c_close_slot_b((L), L2C_BASE(L), (j))
#define l2c_adjustvarargs(L, n, m) \
    l2c_adjustvarargs_b((L), (n), (m), (int)(L2C_BASE(L) - ((L)->ci->func.p + 1)))

/*
 * 每次从 ci->func 重算：CONCAT/CALL/GC 都可能移动栈，缓存 base 会失效。
 *
 * R(i)   —— 取「值」，被捕获槽位自动解箱（cell.array[0]，可能在堆上）。
 * RES(i) —— 取「栈槽」，永远是 func + 1 + i，**不解箱**。
 *
 * 二者不能混用：luaD_call / luaV_concat / luaT_callTMres 都要把结果或参数
 * 直接写进栈槽，且内部用 savestack/restorestack 按「栈内偏移」重定位。
 * 早期把 RES 写成 ((StkId)R(i))，槽位被捕获时得到的是堆地址，
 * savestack 出来是垃圾偏移，restorestack 后写野指针 → 段错误
 * （实测 MyApplication1 / forum_audit 的 coroutine.resume 触发）。
 */
#define R(i)            l2c_rd(L2C_BASE(L), (i), L2C_CAP)
#define RES(i)          (L2C_BASE(L) + (i))
#define L2C_WR(i, v)    l2c_store(L, L2C_BASE(L), (i), (v), L2C_CAP)
#define L2C_TOUCH(i)    l2c_touch(L, L2C_BASE(L), (i), L2C_CAP)
static inline int l2c_hascap(const unsigned char *cap, int a, int n) {
    int k;
    if (!cap) return 0;
    for (k = 0; k < n; k++) {
        if (cap[a + k]) return 1;
    }
    return 0;
}
#define L2C_HASCAP(a, n) (l2c_hascap(L2C_CAP, (a), (n)))

#ifdef LUA2C_TRACE
/* 调试断言：被捕获的槽位必须是 Cell 表。任何 emitter 漏解箱都会在这里暴露。 */
static inline void l2c_check_stack_(lua_State *L, StkId base, int n,
                                   const unsigned char *cap) {
    static int reported = 0;
    int j;
    if (reported) return;
    for (j = 0; j < n; j++) {
        if (cap && cap[j] && !ttistable(s2v(base + j))) {
            reported = 1;
            fprintf(stderr, L2C_LIT_BADSTK "\n", j,
                    (int)s2v(base + j)->tt_);
            return;
        }
    }
}
#define l2c_check_stack(L, base, n, cap) l2c_check_stack_((L), (base), (n), (cap))
#endif /* LUA2C_TRACE */

/* ===== VMP-lite（LunarCrust）：XOR 混淆 dump 的惰性加载与委托 =====
 * proto 原生码不在产物里，只有混淆后的 lua dump。首次调用时解混淆、
 * lua_load 成闭包并缓存（registry 钉住防 GC），后续调用直接委托。
 * 参数/返回值透传，语义与原生路径一致（由同一份 Lua VM 解释）。
 *
 * T1 cell_tag：cell 表以 fork Table.flags bit6 标记（l2c_tbox_set，见
 * lobject.h；bit0-5 是 TM 快缓存，bit7 是 BITRAS，bit6 空闲）。rebind
 * 判据从「结构猜测」改为读标志位，真表 upvalue 走值拷贝降级。 */
static inline void l2c_mark_box(Table *h) { h->flags |= (unsigned char) 0x40; }

#ifdef L2C_CIPHER_POOL
/* T2 cipher_pool：解密函数指针表（定义由 lua2c 落进 app.c 驱动器，表序
 * 随种子洗牌）与算法槽位掩码。AID 以双分量 XOR 藏进产物，.rodata 无明文
 * 算法标识。 */
typedef void (*l2c_vmp_decfn)(unsigned char *buf, int len, const unsigned char *key);
extern const l2c_vmp_decfn l2c_vmp_dec_tab[];
extern const unsigned int l2c_cp_aid_mask;
#endif

#ifdef L2C_TAIL_TRAMP
/* 尾调用 trampoline：AOT proto 函数指针登记表（定义由 lua2c 落进
 * app.c 驱动器；--sym-shuffle 的标识符改写同样覆盖表中 protoN 引用）。
 * VMP proto 不入表 —— 它的 dispatch 体按「precallC 新帧」假设设计，
 * 尾调用目标为 VMP proto 时 e_TAILCALL 自动走嵌套回退路径。 */
extern const lua_CFunction l2c_aot_fns[];
extern const int l2c_aot_fns_n;
/* 线性扫描足够：proto 数典型 10..700，尾调用路径 2000 次循环 × 首条目
 * 命中（自递归链），开销远小于被替换掉的 luaD_call 嵌套。 */
#ifdef _MSC_VER
static int l2c_is_aot_fn(lua_CFunction f);
#pragma warning(disable: 4505)
static int l2c_is_aot_fn(lua_CFunction f)
#else
static __attribute__((unused)) int l2c_is_aot_fn(lua_CFunction f)
#endif
{
    int i;
    for (i = 0; i < l2c_aot_fns_n; i++) {
        if (l2c_aot_fns[i] == f) {
            return 1;
        }
    }
    return 0;
}
#endif

#ifdef L2C_WIPE_HEAP
/* T6 heap_wipe：free 前 volatile 清零——volatile 逐字节写阻止编译器把
 * 「死存储」优化掉（SecureZeroMemory 同型实现）。 */
static inline void l2c_memset_wipe(void *p, size_t n) {
    volatile unsigned char *wp = (volatile unsigned char *) p;
    size_t i;
    for (i = 0; i < n; i++) {
        wp[i] = 0;
    }
}
#endif

/* Plan D（upvalue 绑定修复）：loadbuffer 得到的闭包 upvalue 全是
 * luaF_initupvals 新建的 nil 闭式 UpVal，与父 AOT 闭包的存储无关。
 * 而 AOT 侧给本 dispatch C 闭包的 upvalue 一律是共享 cell 表（值在
 * cell->array[0]，含 _ENV：入口/lua2c_mod/loadconst/e_CLOSURE 同约定）。
 * 绑定办法：新建 LClosure，逐槽把 UpVal 的 v.p 别名到对应 cell 的
 * array[0] —— 此后 VMP 内 GETUPVAL/SETUPVAL 与原生侧 L2C_WR/R()
 * 读写同一 TValue，双向共享，与解释器/纯 AOT 基线语义一致。
 * registry 只缓存未绑定模板闭包（当 proto 持有者）；每次调用按当前
 * dispatch 闭包重建绑定 —— 不同父闭包实例捕获的值不同，不能复用。
 * cell 生命周期由持有它的 dispatch C 闭包（即 VMP 闭包本体）锚定，
 * GC 经 UpVal->v.p 标记内容，无悬挂风险。 */
/* 别名 upvalue 的安全链表尾：v.p 指向外部时 upisopen 为真，lua_close
 * 的 freeupval 会调 luaF_unlinkupval 做 *u.open.previous = u.open.next。
 * 这些 UpVal 从未链入 thread->openupval（其 level 不在栈上，也没有
 * 可挂的 level），previous 若留 NULL 就是空指针写 → 实测 SIGSEGV
 * fault addr 0x0（真机 tombstone：POC 输出完整后退出期崩）。
 * 把 previous 指向本文件内的静态槽、next 置 NULL：unlink 变成对该
 * 静态槽写 NULL，无副作用，且不干扰任何真实链表的遍历。 */
static UpVal *l2c_vmp_upnull;

/* 锚表：registry["l2c_vmp_anchor"]，键 = cell 的 Table*（lightuserdata），
 * 值 = cell 表本体。别名的 UpVal 只经 v.p 裸指针指进 cell，GC 看不见这条
 * 边；若 VMP 帧里创建的闭包逃逸出去（返回/存进表/挂到协程）而父 AOT 闭包
 * 先死，cell 就会被回收 → 悬空写。锚表把被别名过的 cell 钉在 registry 上，
 * 使 UpVal->v.p 在整个进程生命周期内有效。
 * 规模上界 = 「带 upvalue 的 VMP proto × 其父闭包实例数」；VMP 只选冷 proto，
 * 同一 proto 的实例数通常为 1-N，且键按指针去重，不会随调用次数增长。 */
static inline void l2c_vmp_anchor(lua_State *L, const TValue *cellv) {
    Table *h = hvalue(cellv);
    luaD_checkstack(L, 4);
    if (lua_getfield(L, LUA_REGISTRYINDEX, L2C_K_VMP_ANCHOR) != LUA_TTABLE) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, L2C_K_VMP_ANCHOR);
    }
    lua_pushlightuserdata(L, (void *) h);
    lua_rawget(L, -2);
    if (!ttisnil(s2v(L->top.p - 1))) {
        lua_pop(L, 2);           /* 命中：已锚过 */
        return;
    }
    lua_pop(L, 1);
    lua_pushlightuserdata(L, (void *) h);
    setobj2s(L, L->top.p, cellv);   /* 值 = cell 表（强引用） */
    L->top.p++;
    lua_rawset(L, -3);
    lua_pop(L, 1);
}

/* 绑定缓存：registry["l2c_vmp_nc"]，弱键表（__mode="k"）。
 * 键 = 发起调用的 dispatch C 闭包（dc），值 = 已绑好的 LClosure。
 * 同一 dc 实例的 cell 是同一批，绑一次即可复用；dc 死亡后条目自动清理，
 * 不会随调用次数膨胀。 */
static inline int l2c_vmp_ncache_hit(lua_State *L) {
    luaD_checkstack(L, 5);
    if (lua_getfield(L, LUA_REGISTRYINDEX, L2C_K_VMP_NC) != LUA_TTABLE) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_newtable(L);
        lua_pushliteral(L, "k");
        lua_setfield(L, -2, "__mode");
        lua_setmetatable(L, -2);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, L2C_K_VMP_NC);
    }
    setobj2s(L, L->top.p, s2v(L->ci->func.p));  /* 键：闭包自身 */
    L->top.p++;
    lua_rawget(L, -2);
    if (lua_isfunction(L, -1)) {
        lua_remove(L, -2);      /* 只留 nc */
        return 1;
    }
    lua_pop(L, 2);
    return 0;
}

static inline void l2c_vmp_ncache_put(lua_State *L, const LClosure *nc) {
    luaD_checkstack(L, 4);
    lua_getfield(L, LUA_REGISTRYINDEX, L2C_K_VMP_NC);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    setobj2s(L, L->top.p, s2v(L->ci->func.p));  /* 键 */
    L->top.p++;
    setclLvalue2s(L, L->top.p, (LClosure *) nc);  /* 值（弱键表存普通引用） */
    L->top.p++;
    lua_rawset(L, -3);
    lua_pop(L, 1);
}

/* 绑定一个 LClosure，把结果压栈（返回新闭包）。 */
static inline LClosure *l2c_vmp_rebind(lua_State *L, Proto *p) {
    CClosure *dc = clCvalue(s2v(L->ci->func.p));
    int nup = p->sizeupvalues;
    int i;
    LClosure *nc;
    if (cast_uint(nup) > cast_uint(dc->nupvalues)) {
        /* 双保险：构建期守卫已移除，数量不符只可能来自异常产物。
           运行期没有原生码可回退，报错优于错绑崩溃。 */
        L2C_VSTR_UPMIS_PUSH(L, L2C_VSTR_UPMIS);
        lua_error(L);  /* noreturn */
    }
    luaD_checkstack(L, 1);
    nc = luaF_newLclosure(L, nup);
    nc->p = p;
    setclLvalue2s(L, L->top.p, nc);  /* 先锚定再填 upvalue */
    L->top.p++;
    luaF_initupvals(L, nc);  /* 全部槽位：nil 闭式 UpVal（自带 objbarrier） */
    for (i = 0; i < nup; i++) {
        TValue *src = &dc->upvalue[i];
        UpVal *uv = nc->upvals[i];
#ifdef L2C_CELL_TAG
        /* T1：判据改读 fork Table.flags bit6 标志位（emit_cell_box 与全部
           _ENV cell 创建点置位）。真表 upvalue 不再被结构猜测误别名，
           落入下方值拷贝降级（D1 语义）。 */
        if (ttistable(src) && l2c_tbox_is(hvalue(src)) && hvalue(src)->array != NULL) {
#else
        if (ttistable(src) && hvalue(src)->alimit >= 1 && hvalue(src)->array != NULL) {
#endif
            /* 共享 cell：UpVal 直接别名 cell 的存储单元（当前值已在
               array[0]，无需拷贝）。v.p != &u.value 呈「open」形态：
               luaF_close/栈重排只遍历 thread->openupval，碰不到它；
               GC 只按 upisopen 保持灰色（不回收、值经 v.p 标记）。 */
            uv->v.p = &hvalue(src)->array[0];
            uv->u.open.next = NULL;
            uv->u.open.previous = &l2c_vmp_upnull;
            l2c_vmp_anchor(L, src);  /* cell 钉住，防逃逸闭包悬空 */
        } else if (!ttisnil(src)) {
            /* 防御性降级：非 cell 约定（异常产物）退化为值拷贝（D1 语义） */
            setobj(L, uv->v.p, src);
            luaC_barrier(L, uv, uv->v.p);
        }
    }
    return nc;
}

/* dispatch 的续体：yield 恢复后照原样返回被调函数的全部结果。
 * lua_call 会把 C 栈帧标成不可跨越（attempt to yield across a C-call
 * boundary），而 VMP 内是真正被解释执行的 Lua 代码，协程 yield 必须能穿
 * 过去。改用 lua_callk + 本续体：非 yield 路径零成本，yield 路径由 VM
 * 重入到这里接着返回（实测边界 POC 的 CORO100 / 逃逸 POC 的 ESC3）。 */
static int l2c_vmp_k(lua_State *L, int status, lua_KContext ctx) {
    (void) status; (void) ctx;
    return lua_gettop(L);
}

static inline int l2c_vmp_dispatch(lua_State *L, const unsigned char *xorbuf,
                                   int len, unsigned char key) {
    char kbuf[64];
    unsigned char *plain;
    int i, rc, nargs;
    Proto *tp;
    sprintf(kbuf, L2C_VSTR_KVMP, (const void *)xorbuf);
    lua_getfield(L, LUA_REGISTRYINDEX, kbuf);
    if (lua_isfunction(L, -1)) {
        /* 缓存命中：未绑定模板。带 upvalue 的 proto 每次调用按当前
           dispatch 闭包重建绑定；无 upvalue 直接复用缓存闭包。 */
        tp = clLvalue(s2v(L->top.p - 1))->p;
        if (tp->sizeupvalues > 0) {
            if (!l2c_vmp_ncache_hit(L)) {
                l2c_vmp_rebind(L, tp);
                l2c_vmp_ncache_put(L, clLvalue(s2v(L->top.p - 1)));
            }
            lua_remove(L, -2);          /* 丢掉未绑定模板，只留 nc */
        }
        lua_insert(L, 1);
        nargs = lua_gettop(L) - 1;
        lua_callk(L, nargs, LUA_MULTRET, 0, l2c_vmp_k);
        return lua_gettop(L);
    }
    lua_pop(L, 1);
    plain = (unsigned char *) malloc((size_t) len);
    if (!plain) { lua_pushliteral(L, L2C_LIT_OOM); return lua_error(L); }
    for (i = 0; i < len; i++) { plain[i] = (unsigned char)(xorbuf[i] ^ key); }
    rc = luaL_loadbuffer(L, (const char *)plain, (size_t)len, L2C_LIT_CHUNK);
#ifdef L2C_WIPE_HEAP
    /* T6：解密明文堆缓冲用后即清，free 前 volatile 清零防编译器优化掉 */
    l2c_memset_wipe(plain, (size_t) len);
#endif
    free(plain);
    if (rc != LUA_OK) {
        return lua_error(L);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, kbuf);  /* 缓存未绑定模板 */
    tp = clLvalue(s2v(L->top.p - 1))->p;
    if (tp->sizeupvalues > 0) {
        if (l2c_vmp_ncache_hit(L)) {
            ;
        } else {
            l2c_vmp_rebind(L, tp);
            l2c_vmp_ncache_put(L, clLvalue(s2v(L->top.p - 1)));
        }
    }
    lua_insert(L, 1);
    nargs = lua_gettop(L) - 1;
    lua_callk(L, nargs, LUA_MULTRET, 0, l2c_vmp_k);
    return lua_gettop(L);
}

/* ===== bvmp_isa（真 VMP Phase 0）：私有 ISA 解码 dispatch =====
 * 机制：构建期 dump 前对选定 proto 子树做 per-build opcode 置换
 * （构建种子 → 128 槽池；未占据槽 = trap；Proto.custom_flag bit0 标
 * 私有 ISA，随 dump 序列化）。本 TU 驱动器发射逆映射表
 * l2c_bvmp_inv[128]（存储态 op -> 原 op）；本函数在 luaL_loadbuffer
 * 前把 fork 的全局指针 L2C_FS_MAP（lundump.c 定义）指向逆表——
 * 解释器（lvm.c 主 fetch + luaV_finishOp）查表还原原 opcode 后走
 * 完全标准语义。per-build 单表：全产物所有 bvmp proto 共用，
 * 嵌套 dispatch 幂等。攻击者逆不动存储态字节码（map 不在其侧），
 * 需先解外层存储 + 逆 128 槽置换 + 区分 43 个 trap 槽。 */
#define L2C_BVMP_NSLOT 128
extern const unsigned char *L2C_FS_MAP;          /* lundump.c 定义 */
extern const unsigned char l2c_bvmp_inv[L2C_BVMP_NSLOT];  /* 驱动器发射 */

#ifdef L2C_BVMP
static inline int l2c_bvmp_dispatch(lua_State *L, const unsigned char *xorbuf,
                                    int len, unsigned char key) {
    char kbuf[64];
    unsigned char *plain;
    int i, rc, nargs;
    Proto *tp;
    L2C_FS_MAP = l2c_bvmp_inv;   /* wiring 逆表（幂等，先于一切 loadbuffer） */
    /* 独立 registry 键命名空间（bvm 前缀；proto blob 指针派生，与 vmp 互不碰撞） */
    sprintf(kbuf, L2C_VSTR_KBVMP, (unsigned long long)(uintptr_t)xorbuf);
    lua_getfield(L, LUA_REGISTRYINDEX, kbuf);
    if (lua_isfunction(L, -1)) {
        tp = clLvalue(s2v(L->top.p - 1))->p;
        if (tp->sizeupvalues > 0) {
            if (!l2c_vmp_ncache_hit(L)) {
                l2c_vmp_rebind(L, tp);
                l2c_vmp_ncache_put(L, clLvalue(s2v(L->top.p - 1)));
            }
            lua_remove(L, -2);
        }
        lua_insert(L, 1);
        nargs = lua_gettop(L) - 1;
        lua_callk(L, nargs, LUA_MULTRET, 0, l2c_vmp_k);
        return lua_gettop(L);
    }
    lua_pop(L, 1);
    plain = (unsigned char *) malloc((size_t) len);
    if (!plain) { lua_pushliteral(L, L2C_LIT_OOM); return lua_error(L); }
    for (i = 0; i < len; i++) { plain[i] = (unsigned char)(xorbuf[i] ^ key); }
    rc = luaL_loadbuffer(L, (const char *)plain, (size_t)len, L2C_LIT_CHUNK);
#ifdef L2C_WIPE_HEAP
    l2c_memset_wipe(plain, (size_t) len);
#endif
    free(plain);
    if (rc != LUA_OK) {
        return lua_error(L);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, kbuf);
    tp = clLvalue(s2v(L->top.p - 1))->p;
    if (tp->sizeupvalues > 0) {
        if (l2c_vmp_ncache_hit(L)) {
            ;
        } else {
            l2c_vmp_rebind(L, tp);
            l2c_vmp_ncache_put(L, clLvalue(s2v(L->top.p - 1)));
        }
    }
    lua_insert(L, 1);
    nargs = lua_gettop(L) - 1;
    lua_callk(L, nargs, LUA_MULTRET, 0, l2c_vmp_k);
    return lua_gettop(L);
}
#endif /* L2C_BVMP */

#ifdef L2C_CIPHER_POOL
/* T2 cipher_pool：统一解密入口。算法槽位 = AID ^ 掩码（构建期按种子
 * 洗牌后的表序）；解密函数指针表落在 app.c 驱动器。缓冲整体对齐填充，
 * 解密后按原始 dump 长度 loadbuffer。 */
static inline int l2c_vmp_dispatch_cp(lua_State *L, const unsigned char *enc,
                                      int clen, int olen, const unsigned char *km,
                                      unsigned int aid) {
    char kbuf[64];
    unsigned char *buf;
    l2c_vmp_decfn dec;
    int rc, nargs;
    Proto *tp;
    sprintf(kbuf, L2C_VSTR_KVMP, (const void *)enc);
    lua_getfield(L, LUA_REGISTRYINDEX, kbuf);
    if (lua_isfunction(L, -1)) {
        tp = clLvalue(s2v(L->top.p - 1))->p;
        if (tp->sizeupvalues > 0) {
            if (!l2c_vmp_ncache_hit(L)) {
                l2c_vmp_rebind(L, tp);
                l2c_vmp_ncache_put(L, clLvalue(s2v(L->top.p - 1)));
            }
            lua_remove(L, -2);          /* 丢掉未绑定模板，只留 nc */
        }
        lua_insert(L, 1);
        nargs = lua_gettop(L) - 1;
        lua_callk(L, nargs, LUA_MULTRET, 0, l2c_vmp_k);
        return lua_gettop(L);
    }
    lua_pop(L, 1);
    buf = (unsigned char *) malloc((size_t) clen);
    if (!buf) { lua_pushliteral(L, L2C_LIT_OOM); return lua_error(L); }
    memcpy(buf, enc, (size_t) clen);
    dec = l2c_vmp_dec_tab[(int)(aid ^ l2c_cp_aid_mask)];
    dec(buf, clen, km);
    rc = luaL_loadbuffer(L, (const char *)buf, (size_t) olen, L2C_LIT_CHUNK);
#ifdef L2C_WIPE_HEAP
    l2c_memset_wipe(buf, (size_t) clen);
#endif
    free(buf);
    if (rc != LUA_OK) {
        return lua_error(L);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, kbuf);  /* 缓存未绑定模板 */
    tp = clLvalue(s2v(L->top.p - 1))->p;
    if (tp->sizeupvalues > 0) {
        if (l2c_vmp_ncache_hit(L)) {
            ;
        } else {
            l2c_vmp_rebind(L, tp);
            l2c_vmp_ncache_put(L, clLvalue(s2v(L->top.p - 1)));
        }
    }
    lua_insert(L, 1);
    nargs = lua_gettop(L) - 1;
    lua_callk(L, nargs, LUA_MULTRET, 0, l2c_vmp_k);
    return lua_gettop(L);
}
#endif




#endif /* LUA2C_INLINE_RT_H */
