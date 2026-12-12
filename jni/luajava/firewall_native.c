/******************************************************************************
 * HOST_APP native 防火墙（仅 IDE 主工程编译：LC_HOST_FIREWALL=ON）
 *
 * 设计：
 *  - lua_openlibs 完成后逐页安装（LuaState.installFirewall），替换
 *    io.open / io.output / os.remove / os.rename / os.execute / io.popen
 *    （及 lfs.remove/rmdir/rename，若存在且为 C 函数）为带判定的 C 包装。
 *  - 原函数以 static 函数指针持有（非 Lua upvalue，debug.getupvalue 无法提取）；
 *    重入以注册表私有键标记（脚本不可见）。
 *  - 判定逻辑全在 Java 侧 FirewallGate（checkWrite/checkRename/checkShellCommand，
 *    shell 词法共用同一实现），此处仅经 JNI 转调；网关缺失/未激活 → 直通。
 *  - 产物构建（view-apk / compose-apk，-DLC_HOST_FIREWALL=OFF）整文件不参与
 *    编译，libluajava.so 零防火墙字节。
 ******************************************************************************/

#include <jni.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"

/* luajava.c 导出：每态 JNIEnv 存于注册表（与既有 luajava Java 回调同线程语义） */
extern JNIEnv *getEnvFromState(lua_State *L);

#define FW_REG_KEY "MOONPHASE_FW_INSTALLED"

/* 原函数指针（C 函数无 Lua upvalue，不可被 debug.getupvalue 提取） */
static lua_CFunction orig_io_open;
static lua_CFunction orig_io_output;
static lua_CFunction orig_os_remove;
static lua_CFunction orig_os_rename;
static lua_CFunction orig_os_execute;
static lua_CFunction orig_io_popen;
static lua_CFunction orig_lfs_remove;
static lua_CFunction orig_lfs_rmdir;
static lua_CFunction orig_lfs_rename;

/* FirewallGate JNI 缓存（进程级一次） */
static jclass fg_class = NULL;
static jmethodID fg_check_write_m;   /* (String)String */
static jmethodID fg_check_rename_m;  /* (String,String)String */
static jmethodID fg_check_shell_m;   /* (String)String */

/** 懒加载 FirewallGate 类与方法 ID；缺失（理论不发生，仅防御）→ 返回 0 全放行 */
static int fw_cache_init(lua_State *L) {
    if (fg_class) return 1;
    JNIEnv *env = getEnvFromState(L);
    if (!env) return 0;
    jclass c = (*env)->FindClass(env, "com/androlua/FirewallGate");
    if (!c) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    jmethodID cw = (*env)->GetStaticMethodID(env, c, "checkWrite",
                                             "(Ljava/lang/String;)Ljava/lang/String;");
    jmethodID cr = (*env)->GetStaticMethodID(env, c, "checkRename",
                                             "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    jmethodID cs = (*env)->GetStaticMethodID(env, c, "checkShellCommand",
                                             "(Ljava/lang/String;)Ljava/lang/String;");
    if (!cw || !cr || !cs) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, c);
        return 0;
    }
    fg_class = (*env)->NewGlobalRef(env, c);
    (*env)->DeleteLocalRef(env, c);
    fg_check_write_m = cw;
    fg_check_rename_m = cr;
    fg_check_shell_m = cs;
    return 1;
}

/**
 * 判定并拦截：调 FirewallGate，命中 → 压 (nil, 原因) 并返回 1；放行返回 0。
 * b 仅 checkRename 使用（双侧判定在 Java 内完成）。
 */
static int fw_blocked(lua_State *L, jmethodID mid, const char *a, const char *b) {
    JNIEnv *env = getEnvFromState(L);
    if (!env || !fg_class || !mid || !a) return 0;
    jstring ja = (*env)->NewStringUTF(env, a);
    if (!ja) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    jstring jb = b ? (*env)->NewStringUTF(env, b) : NULL;
    jstring r = (jstring) (*env)->CallStaticObjectMethod(env, fg_class, mid,
                                                         ja, jb ? jb : NULL);
    (*env)->DeleteLocalRef(env, ja);
    if (jb) (*env)->DeleteLocalRef(env, jb);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    if (!r) return 0;
    const char *rs = (*env)->GetStringUTFChars(env, r, NULL);
    lua_pushnil(L);
    lua_pushstring(L, rs ? rs : "blocked by firewall");
    if (rs) (*env)->ReleaseStringUTFChars(env, r, rs);
    (*env)->DeleteLocalRef(env, r);
    return 1;
}

/* ---------- 判定包装：语义与原 firewall.lua 一致（拦截 → nil, 原因） ---------- */

static int fw_io_open(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING && lua_type(L, 2) == LUA_TSTRING) {
        const char *path = lua_tostring(L, 1);
        const char *mode = lua_tostring(L, 2);
        /* 写模式：mode 含 w/a/+ 任一即视为写（r 读放行，r+ 读写拦截） */
        if (path && mode && strpbrk(mode, "wa+") && fw_blocked(L, fg_check_write_m, path, NULL))
            return 2;
    }
    return orig_io_open(L);
}

static int fw_io_output(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        const char *p = lua_tostring(L, 1);
        if (p && fw_blocked(L, fg_check_write_m, p, NULL)) return 2;
    }
    return orig_io_output(L);
}

static int fw_os_remove(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        const char *p = lua_tostring(L, 1);
        if (p && fw_blocked(L, fg_check_write_m, p, NULL)) return 2;
    }
    return orig_os_remove(L);
}

static int fw_os_rename(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING && lua_type(L, 2) == LUA_TSTRING) {
        if (fw_blocked(L, fg_check_rename_m, lua_tostring(L, 1), lua_tostring(L, 2)))
            return 2;
    }
    return orig_os_rename(L);
}

static int fw_os_execute(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        const char *cmd = lua_tostring(L, 1);
        if (cmd && fw_blocked(L, fg_check_shell_m, cmd, NULL)) return 2;
    }
    return orig_os_execute(L);
}

static int fw_io_popen(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        const char *cmd = lua_tostring(L, 1);
        if (cmd && fw_blocked(L, fg_check_shell_m, cmd, NULL)) return 2;
    }
    return orig_io_popen(L);
}

static int fw_lfs_remove(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        const char *p = lua_tostring(L, 1);
        if (p && fw_blocked(L, fg_check_write_m, p, NULL)) return 2;
    }
    return orig_lfs_remove(L);
}

static int fw_lfs_rmdir(lua_State *L) {
    if (lua_type(L, 1) == LUA_TSTRING) {
        const char *p = lua_tostring(L, 1);
        if (p && fw_blocked(L, fg_check_write_m, p, NULL)) return 2;
    }
    return orig_lfs_rmdir(L);
}

/* lfs.rename 语义同原 firewall.lua：仅判新路径 */
static int fw_lfs_rename(lua_State *L) {
    if (lua_type(L, 2) == LUA_TSTRING) {
        const char *p = lua_tostring(L, 2);
        if (p && fw_blocked(L, fg_check_write_m, p, NULL)) return 2;
    }
    return orig_lfs_rename(L);
}

/* ---------- 安装 ---------- */

/** 取表内 C 函数并替换为包装；非 C 函数（Lua shim）不动，返回 NULL。
 *  tbl 可传任意形式索引：入口 lua_absindex 固化为绝对索引，
 *  后续 getfield/setfield 不受本函数压栈影响（相对索引会被压栈挤偏）。 */
static lua_CFunction fw_swap_cfunc(lua_State *L, int tbl, const char *name, lua_CFunction repl) {
    int t = (int) lua_absindex(L, tbl);
    lua_getfield(L, t, name);
    lua_CFunction orig = lua_tocfunction(L, -1);
    lua_pop(L, 1);
    if (!orig) return NULL;
    lua_pushcfunction(L, repl);   /* 0 upvalue：原函数在 static 指针里 */
    lua_setfield(L, t, name);
    return orig;
}

static void fw_wrap_lfs(lua_State *L) {
    lua_getglobal(L, "lfs");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    orig_lfs_remove = fw_swap_cfunc(L, -1, "remove", fw_lfs_remove);
    orig_lfs_rmdir = fw_swap_cfunc(L, -1, "rmdir", fw_lfs_rmdir);
    orig_lfs_rename = fw_swap_cfunc(L, -1, "rename", fw_lfs_rename);
    lua_pop(L, 1);
}

/** 逐页安装（幂等）；io/os 库必须已 open（页面 LuaState 建立即 openLibs） */
void fw_install(lua_State *L) {
    lua_pushliteral(L, FW_REG_KEY);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_isnil(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pop(L, 1);

    if (!fw_cache_init(L)) return;

    lua_getglobal(L, "io");
    if (lua_istable(L, -1)) {
        orig_io_open = fw_swap_cfunc(L, -1, "open", fw_io_open);
        orig_io_output = fw_swap_cfunc(L, -1, "output", fw_io_output);
        orig_io_popen = fw_swap_cfunc(L, -1, "popen", fw_io_popen);
    }
    lua_pop(L, 1);

    lua_getglobal(L, "os");
    if (lua_istable(L, -1)) {
        orig_os_remove = fw_swap_cfunc(L, -1, "remove", fw_os_remove);
        orig_os_rename = fw_swap_cfunc(L, -1, "rename", fw_os_rename);
        orig_os_execute = fw_swap_cfunc(L, -1, "execute", fw_os_execute);
    }
    lua_pop(L, 1);

    fw_wrap_lfs(L);

    lua_pushliteral(L, FW_REG_KEY);
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
}
