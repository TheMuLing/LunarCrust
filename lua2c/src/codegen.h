#ifndef LUA2C_CODEGEN_H
#define LUA2C_CODEGEN_H

#include "fork_scrub.h"
#include <stdio.h>

#include "lobject.h"

#define LUA2C_MAX_PROTOS  8192
#define LUA2C_MAX_MODULES  64
#define LUA2C_MAX_STACK   256   /* LUAI_MAXSTACK 下界；Lua 编译器不会捕获超过 maxstacksize 的槽位 */
#define LUA2C_MODNAME_MAX 192

/*
 * 一个模块 = 一个 .lua 文件（含它的整棵 Proto 子树）。
 * 模块 0 是入口（项目根的 main.lua），生成 luaopen_app；
 * 其余模块生成 lua2c_mod_<n>，注册进 package.preload 供 require 命中。
 */
typedef struct {
    char name[LUA2C_MODNAME_MAX]; /* require 名：相对项目根的路径，'/' -> '.'，去掉 .lua */
    char path[LUA2C_MODNAME_MAX]; /* 相对路径原样（'/' 保留、带 .lua），供 _LloadFile 按后缀分派 */
    int first;                    /* 在 protos[] 中的起始下标 */
    int count;                    /* 本模块的 Proto 个数 */
} L2CModule;

typedef struct {
    FILE *out;
    Proto *protos[LUA2C_MAX_PROTOS];
    int proto_count;
    int current_id;   /* 正在展开的 Proto id，供 emit.c 生成 K_<id> 引用 */
    int line_info;    /* 1 = 生成 #line，把原生崩溃映射回 .lua 行 */
    /* 1 = 字符串常量以 ChaCha20 密文落盘（--encrypt-strings）。
       只防静态分析（strings / objdump 的 adrp+add 直接读 .rodata）；
       挡不住 frida hook luaS_newlstr —— 密钥必须在二进制里。 */
    int encrypt_strings;
    /* 1 = 标识符重命名（--rename-idents，仅 high 档）：把全局变量名/table 键名
       替换成无意义短名，防运行时 dump（frida 在 luaS_newlstr 拿到的仍是语义名）。
       字符串字面量（LOADK 数据）不重命名，框架约定的标识符走白名单。 */
    int rename_idents;
    unsigned char key[32]; /* ChaCha20 密钥（encrypt_strings 时有效） */
    /* 常量混淆（medium/high）：1 = 每个常量在运行期由一棵随机算术/位运算
       表达式树算出（volatile 屏障阻止编译期折叠），二进制里不出现明文常量
       和明文字符串；0 = 直接落字面量（low 档，便于调试）。 */
    int obf_const;
    /* 常量混淆表达式树深度（--obf-depth，1~8）：每层随机选算子并递归求解，
       越大越难静态还原、编译越慢。0 = 取默认 3。 */
    int obf_depth;
    unsigned long long obf_seed; /* 洗牌随机源种子：记录在构建日志，不进产物 */
    /* 1 = 去元数据：模块路径字符串改为 FNV-1a 哈希匹配（不再嵌入路径明文）。
       通常与 --no-line（去 #line / 文件名）一起用。 */
    int strip_meta;
    /* 1 = 模块路径保持明文（--plain-paths）：strip_meta 开启时关掉路径哈希，
       调试用——崩溃日志和 _LloadFile 行为与未混淆时一致。 */
    int plain_paths;
    /* 控制流平坦化（high 档）：把 proto 的「标签 + goto」展开体改写成
       「基本块洗牌 + for(;;) switch 状态机」，块间转移改为状态赋值。
       取值：0 = 关；1 = --flatten（全量，每个 proto 都平坦化）；
             2 = --flatten-hybrid（含回边 proto 只洗牌，其余平坦化）；
             3 = --flatten-selective（E2：只平坦化冷 proto，热/过小 proto 洗牌）。 */
    int flatten;
    /* E2 选择性平坦化（flatten == 3）的冷名单门控。
       冷 = 「无回边」且「sizecode >= cold_min_codes」——与 profile.txt 的
       cold 判定、ir/vms selective pass 的冷名单完全同源（同一函数
       proto_has_backedge + 同一阈值 LC_COLD_MIN_CODES），不引入第三套门控。
       冷名单来源二选一（后者优先）：
         1) 现场判定（默认）：无名单时按上述判据逐个 proto 判；
         2) 显式名单（--flatten-cold <ids>）：构建脚本从首遍 profile.txt
            转译出的 proto id 逗号名单（与 --vmp-cold 同款语法/同一来源）。
       cold → emit_flat（状态机）；hot/tiny → emit_shuffled（块洗牌，
       保留循环热点性能；与 --flatten-hybrid 的降级形态一致）。 */
    char flatten_cold[512];
    int cold_min_codes;   /* LC_COLD_MIN_CODES（默认 16）：冷 proto 最小指令数 */
    /* 热/过小 proto 的发射策略（E2，--flatten-selective[=asis|shuffle]）：
       0 = shuffle（默认）：热 proto 走 emit_shuffled，与 --flatten-hybrid 同强度，
           保证 full_cff 的保护强度 ⊇ hybrid_cff（冷多一层状态机，热不降档）；
       1 = asis：热 proto 原样发射（与 base 逐字节一致），用于覆盖证明——
           「热 proto 未被平坦化」可拿产物逐字节 diff 直接背书。 */
    int flatten_hot_asis;
    int flat_cold_n;      /* 统计：走 emit_flat 的 proto 数（日志/覆盖证据） */
    int flat_shuf_n;      /* 统计：走 emit_shuffled 的 proto 数（日志/覆盖证据） */
    int flat_asis_n;      /* 统计：原样发射的 proto 数（日志/覆盖证据） */
    /* 1 = 仅基本块洗牌（--block-shuffle，L1 万金油增量）：所有 proto 走
       emit_shuffled（保留标签与 goto，只打乱物理顺序并补显式 fallthrough），
       不引入状态机。与 flatten 互斥；两者都给时 flatten 优先。 */
    int block_shuffle;
    /* MVP 因素（LunarCrust）：keyed=常量树包运行期派生常数；noreg=不建 registry
       锚表（测量锚定开销/单点收敛代价）；guard=init 期反分析探测。 */
    int keyed_const;
    int no_registry;
    int guard_init;
    /* guard 拆分（LunarCrust）：bit0=anti_debug(ptrace/TracerPid)
       bit1=anti_frida(maps 扫 frida/gum) bit2=sig_verify(签名校验，云端插桩) */
    int guard_mask;
    /* reaction 三档反制（guard 簇参数，非新 pass；--reaction=r0|r1|r2，
       env LC_REACTION 直通，CLI 优先）：r0=现状（默认，开关关闭产物逐字节
       不变）；r1=软退化（污染 _l2c_rkv + K 表整型/浮点逐项污染，进程存活）；
       r2=硬终止（隐藏位 + 随机 deadline，无栈关联检查点 svc 终止）。
       codegen 仅在 reaction≠r0 时发射 l2c_react_set/on_hit/tick 调用。 */
    int reaction;
    /* VMP-lite（LunarCrust）：1 = 选定 proto 不发原生码，改发 XOR 混淆的
       lua dump + 运行期惰性 lua_load 委托（解释执行，无原生指令可逆向）。
       选择性名单用 --vmp-list "0,3,7"（proto id 逗号分隔；空 = 不启用）。 */
    int vmp;
    char vmp_list[512];
    /* --profile-out <file>：每行 "proto<N> hot|cold <sizecode>"（LunarCrust
       per-proto 门控输入；hot=含回边，ir pass 只上 cold）。空=不输出。 */
    char profile_out[512];
    /* sig_verify：--sig-sha256 <64hex>（期望 APK 签名摘要）；空 = 占位全 0。 */
    char sig_sha256[65];
    /* --pkg-name <包名>：getPackageInfo 参数；缺省 android（月壳构建时替换）。 */
    char pkg_name[128];
    /* LunarCrust 第二轮 F1：寄存器槽位映射随机化（--reg-shuffle）。
       每个 proto 的整帧基址相对 func+1 的随机偏移 K（0..8，由 obf_seed 派生，
       逐构建、逐 proto 不同）。实现方式：在每个 proto 函数族前重定义
       L2C_BASE(L) = func+1+K，整帧槽位统一平移，多槽位区间（FORLOOP/TFORCALL/
       CALL 参数搬运）的邻接关系天然保持，无需改写任何索引。K=0 时与原产物
       逐字节一致（默认关闭）。 */
    int reg_shuffle;
    unsigned char reg_k[LUA2C_MAX_PROTOS];
    /* LunarCrust 第二轮 F2：生成 C 符号名随机化（--sym-shuffle）。
       生成完成后对 app.c / *_protos.h / *_tu_*.c 做标识符改写：
       protoN → 每构建随机名，K_<id>/P%d_CAP/P%d_VMP* 同理；对外编号
       （profile.txt 的 protoN、--vmp-cold 名单）保持不变。 */
    int sym_shuffle;
    /* ===== 近程批（2026-12-05）七项加固 =====
       均为独立开关，关闭时产物与旧版逐字节一致（回归零影响）。 */
    /* T1 cell_tag（--cell-tag）：fork Table flags bit6 做 1-bit cell 标记。
       emit_cell_box 与所有 _ENV cell 创建点置位；inline_rt.h 的
       l2c_vmp_rebind 判据改读标志位，真表 upvalue 走值拷贝降级。 */
    int cell_tag;
    /* T2 cipher_pool（--cipher-pool）：VMP blob 解密算法 per-build 随机
       {XTEA, Speck64/128, ChaCha20-IETF, XOR}；函数指针表按种子洗牌，
       算法 ID 以双分量 XOR 藏进产物（.rodata 无明文算法标识）。 */
    int cipher_pool;
    /* T3 dump_strip（--dump-strip）：VMP dump strip=1（release 二元），
       行号映射写 <out>.lmap 构建侧文件；--keep-dump-debug 覆盖回 strip=0。 */
    int dump_strip;
    int keep_dump_debug;
    /* T5 gs_shuffle（--gs-shuffle）：guard 串池 per-build 顺序洗牌，
       访问器改按需解码（8 槽轮转缓冲），不再保留明文 arena。 */
    int gs_shuffle;
    /* T6 heap_wipe（--wipe-heap）：VMP 解密堆缓冲 free 前 volatile 清零。 */
    int wipe_heap;
    /* T7 dump_priv（--priv-dump-head）：dump/undump 格式头成对 per-build
       随机化（月壳魔数，种子驱动；经 -DL2C_DUMP_MAGIC 同时给构建/运行两侧）。 */
    int dump_priv;
    /* bvmp_isa（真 VMP Phase 0，--bvmp=isa）：冷 proto dump 前 per-build
       opcode 置换（构建种子派生 128 槽池，未用槽填 trap）；运行期由
       lundump.c 的 L2C_FS_MAP + Proto.custom_flag bit0 还原。
       复用 --vmp-cold 名单做冷选择。默认关，关闭态与 vmp 产物逐字节一致。 */
    int bvmp_isa;
    unsigned bvmp_feat;   /* bvmp 特性位图（写 custom_version，见 lobject.h L2C_BVMP_V_*） */
    /* 尾调用 trampoline（--tail-tramp）：修复 AOT 路径 2000 层尾调用
       C 栈溢出。开启后 OP_TAILCALL 的非 cap 快路径发射「帧复用直调」：
       ci->func.p 移到被调 func 槽，直接调被调 proto 的 C 函数，返回后恢复
       func.p 并上报结果个数 —— C 栈深与尾调用层数解耦（等价解释器
       luaD_pretailcall 的帧复用语义）。Yield 安全：直调前按 lua_callk
       同款机制注册 protoN_tk{pc} 续体；非 AOT proto 目标
       （LUA_VLCF / 外部 CClosure / VMP proto / __call）回退原嵌套路径。
       默认 0：关闭时产物逐字节不变。VMP proto 不入 l2c_aot_fns 登记
       表，运行期自动回退。 */
    int tail_tramp;
    /* LunarCrust E3·emit 多形态（--emit-multiform，2026-12-06）：
       高频 opcode（LOADK/GETTABUP/SETTABUP/GETTABLE/SETTABLE/CALL/RETURN/
       ADD/SUB/MUL/EQ/LT/JMP）的 C 发射语句各备 2~3 种语义等价形态，
       per-build/per-site 由 l2c_subseed(obf_seed, "emit.form.<OP>") ⊕ proto id
       ⊕ pc 派生选形，破坏「1 opcode == 1 固定 C 形状」的工具链指纹
       （消除 lua2c 专用反编译器的 1:1 指令形状对应 / 跨构建 L_0..L_n 对齐）。
       形态差异 = 临时变量拆分/宏内联/do-while 包裹/keyed 空操作填充，语义零差异。
       默认 0：关闭态产物逐字节一致；OP_TAILCALL 豁免（sibcall tramp 快路径
       对发射文本敏感，多形态一律走原发射，见 docs §13.20）。
       与 flatten/block_shuffle/bvmp invmap/reg_shuffle/sym_shuffle 正交：
       本 pass 作用于语句层文本形状，不改块序/块选择/寄存器布局/ISA。 */
    int emit_multiform;
    /* debug.getinfo 垫片（--debug-shim，pass id debug_shim；默认关）。
       AOT 把每个 Lua 函数编成 C 闭包，原生 debug.getinfo(f) 只能报 what="C" /
       source="=[C]" / linedefined=-1 —— 与解释器（what="Lua"、真实 source、
       行号区间、nparams/isvararg）不一致，属反射兼容缺口（base AOT 与 VMP 同病）。
       开启时发射四张只读表：
         L2C_SRC_POOL[]    每 proto 源名（strip_meta 口径：FNV-1a(path) ⊕ 子种子
                           派生 "@m%016llx" 品牌中性名；--plain-paths 时保留相对路径）
         L2C_LINE_RANGE[]  每 proto linedefined/lastlinedefined（release 二元：全 0）
         L2C_PROTO_META[]  每 proto nparams/isvararg/nups/is_main（isvararg 取
                           Proto.is_vararg 源码级声明——原生 isvararg(p) 宏读未初始化的
                           Proto.flag，值不确定，垫片不复刻该 UB）
         L2C_LINESET_OFF[]/L2C_LINESET[]  每 proto 有效行集（collectvalidlines 同口径）
       垫片（aot_compat.h 的 l2c_dbg_getinfo）只接管「AOT 闭包 / AOT 栈帧」目标，
       其余一律转交安装前保存的原生 debug.getinfo（错误消息天然一致）。
       关闭态零发射：产物与旧版逐字节一致。不进任何档位 preset。 */
    int debug_shim;
    /* ===== W1 值完整性 v1（受控槽 vault，--vault；2026-12-05）=====
       用户侧 API 全局表名（--vault-api <name> / env LC_VAULT_API，默认 vault）。
       运行期实现见 vault.h（全 static，vault 关闭时产物逐字节不变）。
       pass id = value_vault（Scope runtime，Perf Cheap，Selective，不进 preset）。 */
    int vault;
    char vault_api[64];
    /* ===== W2 l2c 字面量随机化（--scrub-l2c；2026-12-05）=====
       registry 键 l2c_vmp_anchor/l2c_vmp_nc、logcat tag l2c_guard、模块名前缀
       l2c_m%016llx → 种子派生随机名（l2c_scrubnames.h + main.c 前缀）。
       关闭态逐字节不变；并入 --sym-shuffle/--gs-shuffle 无需新 pass（独立开关，
       报告说明：scrub 是字面量层、sym_shuffle 是符号层，二者正交，故独立
       --scrub-l2c 而不挂进既有 pass，避免「开 sym-shuffle 必 scrub」的组合污染）。 */
    int scrub_l2c;
    /* F-GD guard 检测多样化（--guard-div，2026-12-06）：每个检测子项备
       2~3 套等价实现（anti_debug A/B/C、anti_frida 6 种段排列 + 串池编码
       变体、anti_hook 2 种执行序、anti_emulator 6 种轮转序 + micro-variant、
       sig_verify GET_SIGNING_CERTIFICATES 兜底），per-build 由
       l2c_subseed(obf_seed,"guard.var.*") 选形 + 检查执行序随机化——打破
       「逆一次 guard 通吃所有构建」。默认 0：关闭态产物逐字节一致；
       不进任何档位 preset（pass id = guard_div）。 */
    int guard_div;
    /* P0-3/P0-7：字面量残渣随机化（--rand-lit）。1 = state 注册键与包名
       按 l2c_subseed("state.inited"/"pkg.name") 派生，产物不落明文；
       0 = 历史明文（关闭态逐字节一致）。 */
    int rand_lit;
    /* P0-4（--rand-upnames）：upvalue 调试名残渣随机化。1 = AOT 的
       L2C_UPNAMES 名池与 dump（strip=0）路径的 upvalue 名改写为
       l2c_subseed("lit.upname") 派生词形（每 proto×槽独立）；"_ENV" 与空名
       恒保留（setfenv/getfenv 与 l2c_find_env 语义锚，且为通用无信息名）；
       与 --debug-shim 互斥（main 里构建期硬失败 exit 5）。默认 0：关闭态
       逐字节一致。 */
    int rand_upnames;
    /* P0-6（--gs-ext）：guard 串池 tracefs 扩展段并入（append-only 尾追加 3 条：
       EVBASE×2 + "enable"）。生成端发 #define L2C_GS_EXT 1 + 池尾追加 + 计数
       assert 同步；关闭态池内容逐字节一致。无 guard pass 时池照发（否则
       L2C_GS_EXT 引用 L2C_GS_* 有声明无定义 → 链接失败）。 */
    int gs_ext;
    /* P0-7 派生结果：lua2c_init_state 的 registry 键（rand_lit 时随机，
       否则历史键）。codegen_finish 两处发射点共用，避免漂移。 */
    char state_key[24];
    /* codegen_init 收到的产物路径（F2 后处理定位文件用）。 */
    char out_path[1400];
    /* 构建期 Lua 状态：常量 load 的预编译用（main 在 codegen_init 后设置）。 */
    lua_State *L;
    /* 常量 load 构建期转译（medium/high）：
       load("字面量串") 的串构建期已知 → 直接转译成 AOT proto；
       静态无法预知的 load/dofile/动态 require 自动回退产物内 VM 解释。
       站点列表 + 每个 proto 的「源串常量抑制」位图（抑制后产物不再含源串）。 */
    int lc_count;
    int lc_cap;
    int *lc_owner;   /* 站点所在 proto id */
    int *lc_pc;      /* CALL 的 pc */
    int *lc_a;       /* CALL 的 A */
    int *lc_b;       /* CALL 的 B */
    int *lc_c;       /* CALL 的 C */
    int *lc_chunk;   /* 预编译 chunk 的 proto id */
    unsigned char **ksupp; /* 每 proto 的 sizek 抑制位图（NULL 段 = 未扫描） */
    int cur_line;     /* 当前指令对应的 .lua 行号（0 = 未知） */
    char cur_file[512]; /* 当前 chunk 名，已转义为 C 字面量内容 */
    char out_dir[512];  /* 输出目录（app.c 的父目录），拆 TU 用 */
    char out_base[128]; /* 输出基名（"app"），拼 app_proto_<id>.c */
    /* 每个 Proto 的「被闭包捕获的寄存器槽位」位图，下标与 protos 对齐。
       按需分配（每个 LUA2C_MAX_STACK 字节）：固定 [8192][256] 会占 2 MB，
       而 CodegenCtx 在 main 的栈上，Windows 默认 1 MB 栈直接爆。 */
    unsigned char *caps[LUA2C_MAX_PROTOS];
    L2CModule modules[LUA2C_MAX_MODULES];
    int module_count;
} CodegenCtx;

/* 在每条生成的 C 语句前补 #line。
   为什么必须逐语句而不是逐指令：一条 Lua 指令会展开成十几行 C，
   而 #line 只对「下一条 C 语句」生效，之后的 C 行会依次 +1。
   只逐指令发的话，崩溃落在展开体中间就会报出 lua 行 +k 的假行号。 */
void lua2c_line_hint(CodegenCtx *ctx);

/* 打开输出文件，成功返回 0 */
int codegen_init(CodegenCtx *ctx, const char *path);

/* 登记一个模块并递归收集它的所有子 Proto。
   必须在 codegen_emit_all 之前把所有模块登记完。 */
void codegen_add_module(CodegenCtx *ctx, const char *name, const char *path, Proto *p);

/* 生成全部 Proto 的函数体、常量表与 Cell 位图 */
void codegen_emit_all(CodegenCtx *ctx);

/* 标识符重命名：预扫描全部 Proto 识别标识符（字段/全局名），
   对非白名单标识符按「原始串→短名」全局映射改写 p->k 里的字符串。
   必须在所有 codegen_add_module 之后、codegen_emit_all 之前调用。 */
void codegen_rename_idents(lua_State *L, CodegenCtx *ctx);

/* 收尾：生成各模块 opener、luaopen_app 并关闭文件 */
void codegen_finish(CodegenCtx *ctx);

/* F2：符号名随机化后处理（--sym-shuffle）。必须在 codegen_finish 之后调用，
   对已落盘的 app.c / *_protos.h / *_tu_*.c 做标识符改写并写 <app.c>.syms 映射。 */
void codegen_apply_sym_shuffle(CodegenCtx *ctx);

/* W1/W2 include 发射开关（vault.h / l2c_scrubnames.h）：CLI 解析在 codegen_init
   之前完成，但 include 发射也在 codegen_init 里 → 用本函数在两者之间传递
   （codegen_init 会 memset ctx，不能走 ctx）。 */
void codegen_set_emit_flags(int vault, int scrub);
/* F-GD guard 检测多样化（--guard-div）：变体选形宏必须在 codegen_init 发射
   include 之前落定（同 codegen_set_emit_flags 的理由）。mask = guard 掩码，
   只有选中位对应的检测才发射变体宏；on=0 时零发射（关闭态逐字节一致）。 */
void codegen_set_guard_div(int on, unsigned long long seed, int mask);
/* P0-6（--gs-ext）：tracefs 扩展段开态声明必须在 codegen_init 发射 include
   之前落定（同上理由）；on=0 时零发射（关闭态产物逐字节一致）。 */
void codegen_set_gs_ext(int on);

/* T4 发射端断言：stub 实际接收的 upvalue 个数必须等于 proto 声明数。
   所有 pushcclosure 发射点（e_CLOSURE / loadconst / 模块 opener / 入口）逐点核；
   失配 = 异常产物，构建期 exit(1) 优于运行期 lua_error。恒开（不影响产物字节）。 */
void l2c_assert_stub_nup(CodegenCtx *ctx, int pid, int stub_nup);

/* 区间 [a, a+n) 是否含被闭包捕获的槽位；含则必须解箱到栈顶临时区。
   codegen.c 与 emit.c 共用一份，避免两处判据漂移。 */
static inline int l2c_any_cap(CodegenCtx *ctx, int a, int n) {
    const unsigned char *cap = ctx->caps[ctx->current_id];
    int k;
    for (k = 0; k < n; k++) {
        if (cap[a + k]) {
            return 1;
        }
    }
    return 0;
}

#endif /* LUA2C_CODEGEN_H */
