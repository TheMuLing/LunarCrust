/*
** $Id: lundump.h $
** load precompiled Lua chunks
** See Copyright Notice in lua.h
*/

#ifndef lundump_h
#define lundump_h

#include "llimits.h"
#include "lobject.h"
#include "lzio.h"


/* data to catch conversion errors */
#define LUAC_DATA    "\x19\x93\r\n\x1a\n"

#define LUAC_INT    0x5678
#define LUAC_NUM    cast_num(370.5)

/* P0-2 / P1-11：构建种子常量（-DL2C_SEED_HDR + -I<seedemit 生成头>）。
 * 关闭态不包含生成头：宏与历史值（0x5678 / 370.5）逐字节一致。
 * 开启态：dump 端（ldump.c）与 load 端（lundump.c）吃同一头，异头即
 * 头校验失败（显式拒绝，不静默降级）。 */
#if defined(L2C_SEED_HDR)
#include "l2c_seed_gen.h"
#undef LUAC_INT
#undef LUAC_NUM
#define LUAC_INT  L2C_SEED_LUAC_INT
#define LUAC_NUM  cast_num(L2C_SEED_LUAC_NUM)
#endif

/*
** Encode major-minor version in one byte, one nibble for each
*/
#define LUAC_VERSION  (((LUA_VERSION_NUM / 100) * 16) + LUA_VERSION_NUM % 100)

#define LUAC_FORMAT    0    /* this is the official format */


/* LunarCrust T7：私有 dump 头（月壳魔数，种子驱动）。
 * 构建侧注入 -DL2C_DUMP_MAGIC_HEX=0x..,0x..（12 字节，等长替换
 * signature+version+format+LUAC_DATA）；首字节不得为 0x1b/0x00。
 * 标准头兼容由 checkHeader 双头识别保留。
 * 工具（lua2c）以 -DL2C_DUMP_RUNTIME_MAGIC 编译：魔数数组可写 +
 * L2C_FS_SWMM 运行期开关（--priv-dump-head / --dump-magic-hex），
 * 使 per-build 魔数不用重编工具；产物运行侧用烘焙常量（static const）。 */
#ifdef L2C_PRIV_DUMP
#ifdef L2C_DUMP_RUNTIME_MAGIC
extern char L2C_FS_PMAG[12];
extern int L2C_FS_SWMM;
#else
static const char L2C_FS_PMAG[12] = { L2C_DUMP_MAGIC_HEX };
/* 产物形态（烘焙常量）：私有头恒开，ldo.c 的判向式与 ldump.c 的分支共用
 * 同一个「开关」名字 —— 这里用常量宏替代运行期变量，保证两处引用都能编译
 * 且语义等价（-DL2C_PRIV_DUMP 注入即代表本产物一律发/收私有头）。 */
#define L2C_FS_SWMM 1
#endif
#define L2C_PMAG L2C_FS_PMAG
/* f_parser 首字节（ldo.c 写、lundump.c 读）：两种形态都需要的双头判向输入 */
extern int L2C_FS_FPARS;
#endif

/* load one chunk; from lundump.c */
LUAI_FUNC LClosure *luaU_undump(lua_State *L, ZIO *Z, Table *anchor,
                               const char *name, int fixed);

/* dump one chunk; from ldump.c */
LUAI_FUNC int luaU_dump(lua_State *L, const Proto *f, lua_Writer w,
                        void *data, int strip);

#endif

/* 构建期自检：本 TU 生效的 PROTECT 参数（见 lundump.c） */
LUAI_FUNC void lua2c_protect_info(unsigned *flags, unsigned *key);

/* P0-2/P1-11/P1-12 构建期自检入口：把本 TU 实际生效的种子常量暴露给
 * `lua2c --version`，供构建脚本断言两端同头（异头 exit 3）。
 * 关闭态返回历史常量与 tag=0。 */
LUAI_FUNC void lua2c_seed_info(unsigned *key, unsigned *li, double *ln,
                                unsigned *mcc, unsigned *tag);
