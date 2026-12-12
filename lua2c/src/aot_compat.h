#include "fork_scrub.h"
#ifndef L2C_AOT_COMPAT_H
#define L2C_AOT_COMPAT_H

/*
 * aot_compat.h —— AOT 产物内的 Lua 兼容垫片
 *
 * 背景：AOT 把 Lua 函数编译成 C 闭包，每个 upvalue 槽里存的是「1 元素 cell 表」
 * （值在 cell[1]，见 emit.c 的 GETUPVAL/GETTABUP 约定）。这让：
 *   - debug.getupvalue 直接读到 cell 表而不是真实值；
 *   - debug.setupvalue 把槽位换成裸值后，函数按 cell 解引用会越界；
 *   - debug.upvalueid 的身份语义与解释器不同；
 *   - setfenv/getfenv 对 C 闭包无正确路径。
 *
 * 本垫片在 init 时替换 debug.getupvalue/setupvalue/upvalueid/upvaluejoin 与
 * 全局 setfenv/getfenv，让 AOT 闭包上的行为与解释器一致（写 cell[1] 而非替换槽位）。
 *
 * 依赖（包含本文件前必须已引入）：lua.h lauxlib.h lobject.h lstate.h ltable.h lgc.h string.h
 * 生成侧需提供：
 *   static lua_CFunction const L2C_PROTO_LIST[];   // proto 指针表
 *   static const char *const  L2C_UPNAMES[];        // upvalue 名池
 *   static const unsigned short L2C_UPNAME_OFF[];   // 每个 proto 在名池中的起点（长度 nprotos+1）
 */

typedef struct {
    lua_CFunction const *protos;
    unsigned int nprotos;
    const char *const *names;
    const unsigned short *off;
} L2CProtoTable;

static L2CProtoTable l2c_ptab;

/* debug 库可能未开（裁剪运行时/宿主未 openLibs）：垫片自己补开，
   否则 setfenv 依赖的 debug 语义与上层错误处理器都会因 debug==nil 而失败。 */
LUAMOD_API int luaopen_debug(lua_State *L);

static int l2c_proto_id(lua_CFunction f) {
    unsigned int i;
    if (l2c_ptab.protos == NULL || f == NULL) {
        return -1;
    }
    for (i = 0; i < l2c_ptab.nprotos; i++) {
        if (l2c_ptab.protos[i] == f) {
            return (int) i;
        }
    }
    return -1;
}

static const char *l2c_upname(int pid, int k) {
    if (pid < 0 || l2c_ptab.off == NULL || l2c_ptab.names == NULL) {
        return "";
    }
    return l2c_ptab.names[l2c_ptab.off[pid] + k];
}

static int l2c_find_env(int pid, int nup) {
    int k;
    for (k = 0; k < nup; k++) {
        const char *n = l2c_upname(pid, k);
        if (n != NULL && strcmp(n, "_ENV") == 0) {
            return k;
        }
    }
    return -1;
}

/* 取 AOT 闭包第 k 个 upvalue 的真实值（cell[1] 的引用） */
static TValue *l2c_cell_value(CClosure *cl, int k) {
    return &hvalue(&cl->upvalue[k])->array[0];
}

/* rc=139 根因护栏：该 AOT 函数是 LIGHT C function 吗？
 * lua_pushcclosure(L, fn, 0) 在 Lua 5.4+ 走 setfvalue 快路径 → 生成侧所有
 * 0-upvalue 的 AOT proto（以及垫片函数自身）在 Lua 栈上是 LUA_VLCF，函数
 * 指针就是 proto 代码地址，根本不是 GC 对象。把它的 lua_topointer 结果当
 * CClosure* 解引用 = 读 .text 机器码字节：nupvalues/upvalue 全是垃圾，
 * find_env 撞上 Garbage 名就会向只读代码段 setobj 写入 → SIGSEGV（rc=139）。
 * 是否为 light 用公开 API 判定：light 时 lua_topointer 与 lua_tocfunction
 * 返回同一个函数指针；真 CClosure 时 topointer 是堆地址、tocfunction 是
 * cl->f（.text），两者必不等。light AOT proto 一律走原生回退路径（原生对
 * light C 函数有自己的确定语义：getupvalue/setupvalue 返回 nil、upvalueid
 * 报 invalid upvalue index、upvaluejoin 报 Lua function expected），不写任何内存。 */
static int l2c_is_lightcf(lua_State *L, int idx) {
    if (!lua_iscfunction(L, idx)) {
        return 0;
    }
    return lua_topointer(L, idx) == (const void *) lua_tocfunction(L, idx);
}

/* debug.getupvalue(f, n) -> name, value */
static int l2c_dbg_getupvalue(lua_State *L) {
    int n = (int) luaL_checkinteger(L, 2);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (lua_iscfunction(L, 1)) {
        int pid = l2c_proto_id(lua_tocfunction(L, 1));
        /* light AOT proto（0-upvalue）不进 cell 路径：原生回退有确定语义 */
        if (pid >= 0 && !l2c_is_lightcf(L, 1)) {
            CClosure *cl = (CClosure *) lua_topointer(L, 1);
            if (n < 1 || n > (int) cl->nupvalues) {
                return 0;
            }
            lua_pushstring(L, l2c_upname(pid, n - 1));
            setobj2s(L, L->top.p, l2c_cell_value(cl, n - 1));
            L->top.p++;
            return 2;
        }
    }
    {
        const char *name = lua_getupvalue(L, 1, n);
        if (name == NULL) {
            return 0;
        }
        lua_pushstring(L, name);
        lua_insert(L, -2);
        return 2;
    }
}

/* debug.setupvalue(f, n, v) -> name（AOT 写 cell[1]，不替换槽位） */
static int l2c_dbg_setupvalue(lua_State *L) {
    int n = (int) luaL_checkinteger(L, 2);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    luaL_checkany(L, 3);
    if (lua_iscfunction(L, 1)) {
        int pid = l2c_proto_id(lua_tocfunction(L, 1));
        /* light AOT proto：原生回退（lua_setupvalue 对 light 不写内存） */
        if (pid >= 0 && !l2c_is_lightcf(L, 1)) {
            CClosure *cl = (CClosure *) lua_topointer(L, 1);
            if (n < 1 || n > (int) cl->nupvalues) {
                return 0;
            }
            /* 写 cell[1] = 参数3（带写屏障） */
            luaH_setint(L, hvalue(&cl->upvalue[n - 1]), 1, s2v(L->ci->func.p + 3));
            lua_pushstring(L, l2c_upname(pid, n - 1));
            return 1;
        }
    }
    {
        const char *name = lua_setupvalue(L, 1, n);
        if (name == NULL) {
            return 0;
        }
        lua_pushstring(L, name);
        return 1;
    }
}

/* debug.upvalueid(f, n) -> 身份（AOT 返回共享 cell 表地址） */
static int l2c_dbg_upvalueid(lua_State *L) {
    int n = (int) luaL_checkinteger(L, 2);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (lua_iscfunction(L, 1)) {
        int pid = l2c_proto_id(lua_tocfunction(L, 1));
        /* light AOT proto：绕开 cell 解引用，恒 nil */
        if (pid >= 0 && l2c_is_lightcf(L, 1)) {
            lua_pushnil(L);
            return 1;
        }
        if (pid >= 0) {
            CClosure *cl = (CClosure *) lua_topointer(L, 1);
            if (n < 1 || n > (int) cl->nupvalues) {
                lua_pushnil(L);
                return 1;
            }
            lua_pushlightuserdata(L, hvalue(&cl->upvalue[n - 1]));
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }
    {
        LClosure *lc = (LClosure *) lua_topointer(L, 1);
        if (n < 1 || n > (int) lc->nupvalues) {
            lua_pushnil(L);
            return 1;
        }
        lua_pushlightuserdata(L, lc->upvals[n - 1]);
        return 1;
    }
}

/* debug.upvaluejoin(f1, n1, f2, n2)：AOT 闭包共享同一 cell */
static int l2c_dbg_upvaluejoin(lua_State *L) {
    int n1 = (int) luaL_checkinteger(L, 2);
    int n2 = (int) luaL_checkinteger(L, 4);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    luaL_checktype(L, 3, LUA_TFUNCTION);
    if (lua_iscfunction(L, 1) && lua_iscfunction(L, 3) &&
        !l2c_is_lightcf(L, 1) && !l2c_is_lightcf(L, 3) &&
        l2c_proto_id(lua_tocfunction(L, 1)) >= 0 && l2c_proto_id(lua_tocfunction(L, 3)) >= 0) {
        CClosure *a = (CClosure *) lua_topointer(L, 1);
        CClosure *b = (CClosure *) lua_topointer(L, 3);
        if (n1 < 1 || n1 > (int) a->nupvalues || n2 < 1 || n2 > (int) b->nupvalues) {
            return luaL_error(L, "invalid upvalue index");
        }
        setobj(L, &a->upvalue[n1 - 1], &b->upvalue[n2 - 1]);
        luaC_barrier(L, a, &a->upvalue[n1 - 1]);
        return 0;
    }
    return luaL_error(L, "upvaluejoin requires AOT functions");
}

/* ================= debug.getinfo 垫片（--debug-shim） =================
 *
 * 缺口：AOT 把每个 Lua 函数编成 C 闭包（lua_pushcclosure(L, protoN, nup)），
 * 原生 lua_getinfo 的 funcinfo() 只看 Closure 类别 → what="C"、source="=[C]"、
 * linedefined=lastlinedefined=-1，而解释器给 what="Lua"、真实 source、行号区间、
 * nparams/isvararg。这是 base AOT 与 VMP 共有的反射兼容缺口（非 VMP 特有）。
 *
 * 契约：目标为 AOT 闭包 / AOT 栈帧时，按解释器语义（ldebug.c 的 funcinfo +
 * auxgetinfo）逐字段填充；其余目标（解释器闭包、普通 C 函数、越界 level、非法
 * 参数、非法 option）一律转交安装前保存的原生 debug.getinfo —— 错误消息与边界
 * 行为因此与原生完全一致，垫片里不重写任何 luaL_* 参数检查。
 *
 * 字段映射：
 *   source          L2C_SRC_POOL[pid]        （"@m%016llx" 中性名；--plain-paths 明文）
 *   short_src       '=' / '@' 前缀去掉（池名恒短于 LUA_IDSIZE，无需截断）
 *   linedefined     L2C_LINE_RANGE[2*pid]    （release 口径 0）
 *   lastlinedefined L2C_LINE_RANGE[2*pid+1]  （release 口径 0）
 *   what            is_main ? "main" : "Lua" （原生 linedefined==0 判据在 release 下
 *                   不可用，改用 L2C_PROTO_META 的 is_main 位，语义等价）
 *   currentline     -1（AOT 帧无 pc→line 映射；原生对 C 帧同样给 -1）
 *   nups            L2C_PROTO_META[4*pid+2]  （= sizeupvalues，与闭包 nupvalues 一致）
 *   nparams         L2C_PROTO_META[4*pid+0]
 *   isvararg        L2C_PROTO_META[4*pid+1]  （源码级：声明了 '...' ⇔ true。注意本
 *                   fork 原生的 isvararg(p) 宏读未初始化的 Proto.flag，值不确定，
 *                   垫片不复制该 UB，见 docs 审计表）
 *   activelines     L2C_LINESET[OFF[pid] .. OFF[pid+1])（release 空表）
 *   name/namewhat   namewhat=""、name 缺失：AOT 帧的 CALL 站点已不存在，
 *                   与原生「找不到名字」同形
 *   istailcall=false、ftransfer=ntransfer=0、func=该函数对象
 *
 * 生成侧提供（仅 --debug-shim 时发射）：
 *   static const char *const  L2C_SRC_POOL[];
 *   static const unsigned int L2C_LINE_RANGE[];    // 2*nprotos
 *   static const unsigned char L2C_PROTO_META[];   // 4*nprotos
 *   static const unsigned int L2C_LINESET_OFF[];   // nprotos+1
 *   static const unsigned int L2C_LINESET[];
 */

typedef struct {
    const char *const *src;
    const unsigned int *line;
    const unsigned char *meta;
    const unsigned int *lsoff;
    const unsigned int *lset;
} L2CInfoTable;

static L2CInfoTable l2c_itab;
static lua_CFunction l2c_orig_getinfo;   /* 安装前保存的原生 debug.getinfo */
static lua_CFunction l2c_orig_getlocal;  /* 安装前保存的原生 debug.getlocal */
static lua_CFunction l2c_orig_setlocal;  /* 安装前保存的原生 debug.setlocal */

/* ================= debug.getlocal / setlocal 垫片（--debug-shim v2） =================
 *
 * 缺口：AOT 帧是 C 帧（CClosure + luaD_precallC），没有 Proto 局部变量表。
 * 原生 lua_getlocal 对它走 luaG_findlocal 的兜底分支：返回 "(C temporary)"
 * 并把 base+n-1（AOT 寄存器槽）当"局部变量"；lua_setlocal 则直接写该槽。
 * 实测 debug.setlocal(1, 1, 9) 把 AOT 寄存器 7 改成 9，越界索引会覆盖 GC
 * 引用槽 → 崩溃风险。
 *
 * 契约（与原生「无效索引返回 nil」同形，不写任何内存）：
 *   - AOT 栈帧 / AOT 闭包：getlocal 返回 nil（或仅名字 nil），setlocal 返回 nil；
 *   - 其余目标（解释器 Lua 帧、普通 C 函数帧、越界 level、非法参数）原样转交
 *     安装前保存的原生实现，错误消息与边界行为与原生完全一致。
 */

/* 该栈帧（L1 上 level 层）是否为 AOT 帧：取其函数对象，命中 proto 表即 AOT。 */
static int l2c_frame_is_aot(lua_State *L1, int level) {
    lua_Debug ar;
    if (!lua_getstack(L1, level, &ar)) {
        return 0;   /* 越界：交原生去报 "level out of range" */
    }
    lua_getinfo(L1, "f", &ar);
    if (lua_iscfunction(L1, -1) && l2c_proto_id(lua_tocfunction(L1, -1)) >= 0) {
        lua_pop(L1, 1);
        return 1;
    }
    lua_pop(L1, 1);
    return 0;
}

/* 原样转交原生。bump=1 时把 level 参数 +1：垫片自身占了调用栈一层，只有
   同线程的 level 形式需要补偿（跨线程 co 的栈里没有本垫片帧）。 */
static lua_CFunction l2c_local_running;   /* 本次 delegate 的原生目标 */
static int l2c_local_trampoline(lua_State *L) {
    return l2c_local_running(L);
}
static int l2c_local_delegate(lua_State *L, lua_CFunction native_fn, int bump) {
    int nargs = lua_gettop(L);
    l2c_local_running = native_fn;
    lua_pushcfunction(L, l2c_local_trampoline);
    lua_insert(L, 1);
    if (bump && lua_isnumber(L, 2)) {   /* level 原位置 arg+1（arg=0），插队后 +1 */
        lua_pushinteger(L, lua_tointeger(L, 2) + 1);
        lua_replace(L, 2);
    }
    lua_call(L, nargs, LUA_MULTRET);
    return lua_gettop(L);
}

/* debug.getlocal([thread,] f | level, n) */
static int l2c_dbg_getlocal(lua_State *L) {
    lua_State *L1 = L;
    int arg = 0;
    int nvar;
    if (lua_isthread(L, 1)) {
        L1 = lua_tothread(L, 1);
        arg = 1;
    }
    nvar = (int) luaL_checkinteger(L, arg + 2);
    if (lua_isfunction(L, arg + 1)) {
        /* 函数形式：原生只返回名字。AOT 闭包无局部变量表 → nil。 */
        if (lua_iscfunction(L, arg + 1) &&
            l2c_proto_id(lua_tocfunction(L, arg + 1)) >= 0) {
            luaL_pushfail(L);
            return 1;
        }
        return l2c_local_delegate(L, l2c_orig_getlocal, 0);
    }
    {
        int level = (int) luaL_checkinteger(L, arg + 1);
        if (l2c_frame_is_aot(L1, level) && nvar >= 0) {
            luaL_pushfail(L);
            return 1;
        }
    }
    /* 原样转交原生（同线程 level 形式补 +1） */
    return l2c_local_delegate(L, l2c_orig_getlocal, (L1 == L) ? 1 : 0);
}

/* debug.setlocal([thread,] level, n, value) */
static int l2c_dbg_setlocal(lua_State *L) {
    lua_State *L1 = L;
    int arg = 0;
    int level;
    if (lua_isthread(L, 1)) {
        L1 = lua_tothread(L, 1);
        arg = 1;
    }
    level = (int) luaL_checkinteger(L, arg + 1);
    if (l2c_frame_is_aot(L1, level)) {
        /* 拒绝写：不触碰 AOT 寄存器槽。与原生「无效索引」同形返回 nil。 */
        luaL_checkany(L, arg + 3);
        lua_pushnil(L);
        return 1;
    }
    /* 原样转交原生（同线程 level 形式补 +1） */
    return l2c_local_delegate(L, l2c_orig_setlocal, (L1 == L) ? 1 : 0);
}

/* 该 proto 的源名（池缺失时退回与解释器同形的占位） */
static const char *l2c_srcname(int pid) {
    if (l2c_itab.src == NULL || pid < 0) {
        return "=?";
    }
    return l2c_itab.src[pid];
}

/* option 字集合校验：与 ldblib.c 一致（'>' 首字符非法，未知字符非法）。
   返回 1 = 合法。 */
static int l2c_getinfo_opts_ok(const char *options) {
    const char *o;
    for (o = options; *o; o++) {
        if (strchr("flnSrtuL", *o) == NULL) {
            return 0;
        }
    }
    return 1;
}

/* 错误消息一律由原生 luaL_* 成形（名字解析 / 'file:line:' 前缀 / 参数序号 /
   extraargs 全走 lauxlib 同一套逻辑），垫片不手写任何消息文本。
   与解释器的已知差异只有两处，都源于「AOT 帧没有可解调的 CALL 站点」：
     1) 位置前缀 "file:line: " 缺失（AOT 帧 currentline 不可得）；
     2) 函数名落到 package.loaded 兜底名 'debug.getinfo'（解释器直调时是 'getinfo'）。 */

/* 用池数据填结果表。调用约定：函数对象已在栈顶；成功时表在栈顶（函数对象在其
   下方，由调用方弹出），返回 1。 */
static int l2c_getinfo_aot(lua_State *L, int pid, int arg, const char *options) {
    const char *o;
    const char *src = l2c_srcname(pid);
    unsigned int nparams = 0, isvararg = 0, nups = 0, ismain = 0;
    if (l2c_itab.meta != NULL) {
        nparams = l2c_itab.meta[pid * 4 + 0];
        isvararg = l2c_itab.meta[pid * 4 + 1];
        nups = l2c_itab.meta[pid * 4 + 2];
        ismain = l2c_itab.meta[pid * 4 + 3];
    }
    /* option 校验：与 db_getinfo/lua_getinfo 同序同型（先 '>'，再逐字符） */
    luaL_argcheck(L, options[0] != '>', arg + 2, "invalid option '>'");
    if (!l2c_getinfo_opts_ok(options)) {
        return luaL_argerror(L, arg + 2, "invalid option");
    }
    lua_createtable(L, 0, 8);
    for (o = options; *o; o++) {
        switch (*o) {
            case 'S': {
                lua_pushstring(L, src);
                lua_setfield(L, -2, "source");
                lua_pushstring(L, (src[0] == '@' || src[0] == '=') ? src + 1 : src);
                lua_setfield(L, -2, "short_src");
                lua_pushinteger(L, (lua_Integer) ((l2c_itab.line != NULL) ? l2c_itab.line[pid * 2 + 0] : 0));
                lua_setfield(L, -2, "linedefined");
                lua_pushinteger(L, (lua_Integer) ((l2c_itab.line != NULL) ? l2c_itab.line[pid * 2 + 1] : 0));
                lua_setfield(L, -2, "lastlinedefined");
                lua_pushstring(L, ismain ? "main" : "Lua");
                lua_setfield(L, -2, "what");
                break;
            }
            case 'l':
                lua_pushinteger(L, -1);
                lua_setfield(L, -2, "currentline");
                break;
            case 'u':
                lua_pushinteger(L, (lua_Integer) nups);
                lua_setfield(L, -2, "nups");
                lua_pushinteger(L, (lua_Integer) nparams);
                lua_setfield(L, -2, "nparams");
                lua_pushboolean(L, (int) isvararg);
                lua_setfield(L, -2, "isvararg");
                break;
            case 'n':
                lua_pushstring(L, "");
                lua_setfield(L, -2, "namewhat");
                break;
            case 'r':
                lua_pushinteger(L, 0);
                lua_setfield(L, -2, "ftransfer");
                lua_pushinteger(L, 0);
                lua_setfield(L, -2, "ntransfer");
                break;
            case 't':
                lua_pushboolean(L, 0);
                lua_setfield(L, -2, "istailcall");
                break;
            case 'L': {
                unsigned int b = 0, e = 0, i;
                if (l2c_itab.lsoff != NULL) {
                    b = l2c_itab.lsoff[pid];
                    e = l2c_itab.lsoff[pid + 1];
                }
                lua_createtable(L, (int) (e - b), 0);
                for (i = b; i < e; i++) {
                    lua_pushinteger(L, (lua_Integer) l2c_itab.lset[i]);
                    lua_pushboolean(L, 1);
                    lua_rawset(L, -3);
                }
                lua_setfield(L, -2, "activelines");
                break;
            }
            case 'f':
                break;   /* 统一在循环后处理 */
            default:
                break;   /* 已在上方校验，不可达 */
        }
    }
    if (strchr(options, 'f') != NULL) {
        lua_pushvalue(L, -2);          /* 函数对象（表下方） */
        lua_setfield(L, -2, "func");
    }
    return 1;
}

/* 原样转交原生 debug.getinfo。bump=1 时把 level 参数 +1（垫片自身占了调用栈
   一层，只有同线程的 level 形式需要补偿；跨线程 co 的栈里没有本垫片帧）。 */
static int l2c_getinfo_delegate(lua_State *L, int arg, int bump) {
    int nargs = lua_gettop(L);
    lua_pushcfunction(L, l2c_orig_getinfo);
    lua_insert(L, 1);
    if (bump && lua_isnumber(L, arg + 2)) {   /* 原位置 arg+1，插队后 +1 */
        lua_pushinteger(L, lua_tointeger(L, arg + 2) + 1);
        lua_replace(L, arg + 2);
    }
    lua_call(L, nargs, LUA_MULTRET);
    return lua_gettop(L);
}

/* debug.getinfo([thread,] f|level [, what])
 *
 * 契约（与 ldblib.c 的 db_getinfo 同序同型）：
 *   - 参数校验 / 错误消息全部走原生 luaL_*（名字解析、位置前缀、参数序号、
 *     extraargs 与解释器同一套 lauxlib 逻辑），垫片不手写任何消息文本；
 *   - 目标为 AOT 闭包 / AOT 栈帧 → 用池数据填表；
 *   - 其余目标 → 原样转交安装前保存的原生实现（level 形式补偿垫片自身那一帧）。
 * 已知缺口（都是「AOT 帧没有可解调的 CALL 站点」的直接后果）：
 *   错误消息缺 "file:line: " 前缀；函数名落到 package.loaded 兜底名
 *   'debug.getinfo'（解释器直调时是调用点名 'getinfo'）。
 */
static int l2c_dbg_getinfo(lua_State *L) {
    lua_State *L1 = L;
    int arg = 0;
    const char *options;
    lua_Debug ar;

    if (lua_isthread(L, 1)) {
        L1 = lua_tothread(L, 1);
        arg = 1;
    }
    options = luaL_optstring(L, arg + 2, "flnSrtu");
    luaL_argcheck(L, options[0] != '>', arg + 2, "invalid option '>'");
    if (lua_isfunction(L, arg + 1)) {          /* 函数形式 */
        int pid = lua_iscfunction(L, arg + 1)
                ? l2c_proto_id(lua_tocfunction(L, arg + 1)) : -1;
        /* option 字符校验放在「是否 AOT」判定之前：原生 lua_getinfo 也是先校验
           option 再看函数，校验先做才能保证错误消息由本垫片成形（名字可解析成
           'debug.getinfo'）；否则转交给原生时它会以未注册的自身为 frame 0，
           名字退化成 '?'（实测 bvmp 把 proto 降级成 Lua 帧后就会走到这条路）。 */
        if (!l2c_getinfo_opts_ok(options)) {
            return luaL_argerror(L, arg + 2, "invalid option");
        }
        if (pid < 0) {
            return l2c_getinfo_delegate(L, arg, 0);   /* 原生全权（此处已无错误路径） */
        }
        lua_pushvalue(L, arg + 1);
        l2c_getinfo_aot(L, pid, arg, options);
        lua_remove(L, -2);                     /* 去掉函数对象，表留在栈顶 */
        return 1;
    }
    {   /* level 形式：luaL_checkinteger 与原生同判据（含 "no integer
           representation"）；越界时原生 luaL_pushfail → nil，且不校验 option 字符 */
        int level = (int) luaL_checkinteger(L, arg + 1);
        if (!lua_getstack(L1, level, &ar)) {
            luaL_pushfail(L);
            return 1;
        }
        if (!l2c_getinfo_opts_ok(options)) {
            return luaL_argerror(L, arg + 2, "invalid option");
        }
        lua_getinfo(L1, "f", &ar);             /* 压入该层函数 */
        if (lua_iscfunction(L1, -1)) {
            int pid = l2c_proto_id(lua_tocfunction(L1, -1));
            if (pid >= 0) {
                if (L1 != L) {
                    lua_xmove(L1, L, 1);       /* 函数对象搬到主栈 */
                }
                l2c_getinfo_aot(L, pid, arg, options);
                lua_remove(L, -2);
                return 1;
            }
        }
        lua_pop(L1, 1);
        return l2c_getinfo_delegate(L, arg, (L1 == L) ? 1 : 0);
    }
}

/* 安装垫片：先保存原生 debug.getinfo 作回退，再替换。debug 表不存在时跳过
   （l2c_compat_install 已确保 debug 被 open）。 */
static void l2c_getinfo_install(lua_State *L) {
    lua_getglobal(L, "debug");
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "getinfo");
        if (lua_iscfunction(L, -1)) {
            l2c_orig_getinfo = lua_tocfunction(L, -1);
        }
        lua_pop(L, 1);
        if (l2c_orig_getinfo != NULL) {
            lua_pushcfunction(L, l2c_dbg_getinfo);
            lua_setfield(L, -2, "getinfo");
        }
        /* v2：getlocal/setlocal 对 AOT 帧拒绝（见上方契约）。只在原生实现
           可保存时替换，保证总能回退。 */
        lua_getfield(L, -1, "getlocal");
        if (lua_iscfunction(L, -1)) {
            l2c_orig_getlocal = lua_tocfunction(L, -1);
        }
        lua_pop(L, 1);
        if (l2c_orig_getlocal != NULL) {
            lua_pushcfunction(L, l2c_dbg_getlocal);
            lua_setfield(L, -2, "getlocal");
        }
        lua_getfield(L, -1, "setlocal");
        if (lua_iscfunction(L, -1)) {
            l2c_orig_setlocal = lua_tocfunction(L, -1);
        }
        lua_pop(L, 1);
        if (l2c_orig_setlocal != NULL) {
            lua_pushcfunction(L, l2c_dbg_setlocal);
            lua_setfield(L, -2, "setlocal");
        }
    }
    lua_pop(L, 1);
}

/* getfenv(f)：AOT 取 _ENV cell[1]；无 _ENV 或无参返回全局表 */
static int l2c_getfenv(lua_State *L) {
    if (lua_isnoneornil(L, 1) || lua_isnumber(L, 1)) {
        lua_pushglobaltable(L);
        return 1;
    }
    if (lua_isfunction(L, 1)) {
        if (lua_iscfunction(L, 1)) {
            int pid = l2c_proto_id(lua_tocfunction(L, 1));
            /* light AOT proto：绕开 cell 解引用 → 落到下方全局表返回 */
            if (pid >= 0 && !l2c_is_lightcf(L, 1)) {
                CClosure *cl = (CClosure *) lua_topointer(L, 1);
                int k = l2c_find_env(pid, (int) cl->nupvalues);
                if (k >= 0) {
                    setobj2s(L, L->top.p, l2c_cell_value(cl, k));
                    L->top.p++;
                    return 1;
                }
            }
            lua_pushglobaltable(L);
            return 1;
        }
        {
            int i;
            for (i = 1; ; i++) {
                const char *n = lua_getupvalue(L, 1, i);
                if (n == NULL) {
                    break;
                }
                if (strcmp(n, "_ENV") == 0) {
                    return 1;   /* 值已在栈顶 */
                }
                lua_pop(L, 1);
            }
            lua_pushglobaltable(L);
            return 1;
        }
    }
    if (lua_isthread(L, 1)) {
        lua_pushglobaltable(L);
        return 1;
    }
    return luaL_error(L, "bad argument #1 to 'getfenv'");
}

/* setfenv(f, env)：AOT 写 _ENV cell[1]；Lua 闭包写 _ENV upvalue */
static int l2c_setfenv(lua_State *L) {
    luaL_checktype(L, 2, LUA_TTABLE);
    if (lua_isfunction(L, 1)) {
        if (lua_iscfunction(L, 1)) {
            int pid = l2c_proto_id(lua_tocfunction(L, 1));
            /* light AOT proto：无 upvalue cell，落到「cannot change environment
               of a C function」的原生同形错误，绝不写只读代码段 */
            if (pid >= 0 && !l2c_is_lightcf(L, 1)) {
                CClosure *cl = (CClosure *) lua_topointer(L, 1);
                int k = l2c_find_env(pid, (int) cl->nupvalues);
                if (k >= 0) {
                    /* setfenv 给该函数一个「独立」的新环境：新建 cell 替换它的 upvalue 槽，
                       不修改与父函数共享的原 cell（否则会把调用方的 _ENV 一起改掉）。 */
                    lua_createtable(L, 1, 0);
                    lua_pushvalue(L, 2);
                    lua_rawseti(L, -2, 1);
                    setobj(L, &cl->upvalue[k], s2v(L->top.p - 1));
                    luaC_barrier(L, cl, &cl->upvalue[k]);
                    lua_pop(L, 1);
                    lua_pushvalue(L, 2);
                    return 1;
                }
            }
            return luaL_error(L, "cannot change environment of a C function");
        }
        {
            int i;
            for (i = 1; ; i++) {
                const char *n = lua_getupvalue(L, 1, i);
                if (n == NULL) {
                    break;
                }
                if (strcmp(n, "_ENV") == 0) {
                    lua_pop(L, 1);
                    lua_setupvalue(L, 1, i);
                    lua_pushvalue(L, 2);
                    return 1;
                }
                lua_pop(L, 1);
            }
            return luaL_error(L, "cannot change environment of given function");
        }
    }
    if (lua_isnumber(L, 1)) {
        lua_setglobal(L, "_ENV");
        lua_pushvalue(L, 2);
        return 1;
    }
    return luaL_error(L, "bad argument #1 to 'setfenv'");
}

static void l2c_compat_install(lua_State *L, lua_CFunction const *protos, unsigned int nprotos,
                               const char *const *names, const unsigned short *off) {
    l2c_ptab.protos = protos;
    l2c_ptab.nprotos = nprotos;
    l2c_ptab.names = names;
    l2c_ptab.off = off;

    lua_getglobal(L, "debug");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        /* 1 = 同时写回全局 debug（luaL_requiref 第三参） */
        luaL_requiref(L, "debug", luaopen_debug, 1);
        lua_pop(L, 1);
        lua_getglobal(L, "debug");
    }
    if (lua_istable(L, -1)) {
        lua_pushcfunction(L, l2c_dbg_getupvalue); lua_setfield(L, -2, "getupvalue");
        lua_pushcfunction(L, l2c_dbg_setupvalue); lua_setfield(L, -2, "setupvalue");
        lua_pushcfunction(L, l2c_dbg_upvalueid);  lua_setfield(L, -2, "upvalueid");
        lua_pushcfunction(L, l2c_dbg_upvaluejoin); lua_setfield(L, -2, "upvaluejoin");
    }
    lua_pop(L, 1);

    lua_pushcfunction(L, l2c_setfenv); lua_setglobal(L, "setfenv");
    lua_pushcfunction(L, l2c_getfenv); lua_setglobal(L, "getfenv");
}

/* --debug-shim 专用安装入口：在既有 upvalue/setfenv 垫片之上补 debug.getinfo。
   只在生成侧发射了源池/行号/元数据表时调用（关闭态走 4 参的 l2c_compat_install，
   产物与旧版逐字节一致）。 */
static void l2c_compat_install_ex(lua_State *L, lua_CFunction const *protos, unsigned int nprotos,
                                  const char *const *names, const unsigned short *off,
                                  const char *const *src, const unsigned int *line,
                                  const unsigned char *meta, const unsigned int *lsoff,
                                  const unsigned int *lset) {
    l2c_compat_install(L, protos, nprotos, names, off);
    l2c_itab.src = src;
    l2c_itab.line = line;
    l2c_itab.meta = meta;
    l2c_itab.lsoff = lsoff;
    l2c_itab.lset = lset;
    l2c_getinfo_install(L);
}

#endif /* L2C_AOT_COMPAT_H */
