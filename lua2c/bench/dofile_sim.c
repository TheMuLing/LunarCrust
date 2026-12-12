/*
 * dofile_sim.c —— 在宿主上复刻 LuaActivity.doFile 的精确调用序列。
 *
 * 目的：Android 侧集成点（_LloadFile）只要保证「成功时栈上恰好留下 1 个 chunk」，
 * 其余全部由 LuaActivity 的 Java 代码接管。本程序把那段 Java 逻辑逐行翻成 C，
 * 让「AOT 产物 + 加固消息处理器 + 变参传递」这个组合在真机之前先跑通。
 *
 * 对照 Java（view/src/main/java/com/androlua/LuaActivity.java:1546）：
 *   L.setTop(0);
 *   ok = L.LloadFile(filePath);          // ← Android 侧唯一改动点
 *   if (ok == 0) {
 *     pushHardenedMsgHandler();          // [chunk] -> [handler, chunk]
 *     for (arg : args) L.pushObjectValue(arg);
 *     ok = L.pcall(args.length, 1, -2 - args.length);
 *     if (ok == 0) return L.toJavaObject(-1);
 *   }
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int luaopen_app(lua_State *L);

/* 与 LuaActivity.MOONPHASE_MSGHANDLER_SRC 逐字一致 */
static const char *MSGHANDLER_SRC =
    "return function(msg)\n"
    "  local ok, tb = pcall(debug.traceback, msg, 2)\n"
    "  if ok and type(tb) == \"string\" then return tb end\n"
    "  local ok2, s = pcall(tostring, msg)\n"
    "  if ok2 then return s end\n"
    "  return \"unprintable error\"\n"
    "end\n";

/* 复刻 _LloadFile 的 AOT 分支：成功时栈上恰好压入 chunk 并返回 0 */
static int aot_lloadfile(lua_State *L) {
    lua_pushcfunction(L, luaopen_app);
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        return LUA_ERRRUN;   /* 错误对象留在栈顶，交由 doFile 的 toString(-1) */
    }
    return LUA_OK;
}

int main(int argc, char **argv) {
    const char *stub = getenv("LUA2C_STUB");

    lua_State *L = luaL_newstate();
    if (!L) { fprintf(stderr, "cannot create state\n"); return 1; }
    luaL_openlibs(L);

    if (stub) {
        int top = lua_gettop(L);
        if (luaL_dofile(L, stub) != LUA_OK) {
            fprintf(stderr, "stub error: %s\n", lua_tostring(L, -1));
            return 4;
        }
        lua_settop(L, top);
    }

    /* ---- Java: L.setTop(0); ok = L.LloadFile(filePath); ---- */
    lua_settop(L, 0);
    int ok = aot_lloadfile(L);

    if (ok != 0) {
        fprintf(stderr, "load error %d: %s\n", ok, lua_tostring(L, -1));
        return 5;
    }

    /* 栈上必须恰好 1 个值 —— 这是 _LloadFile 的契约 */
    int ntop = lua_gettop(L);
    if (ntop != 1) {
        fprintf(stderr, "契约破坏: 期望栈上 1 个 chunk，实际 %d 个\n", ntop);
        return 6;
    }

    /* ---- pushHardenedMsgHandler() ---- */
    int hsrc = luaL_loadstring(L, MSGHANDLER_SRC);
    if (hsrc != 0) { fprintf(stderr, "handler 加载失败\n"); return 7; }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        fprintf(stderr, "handler 执行失败: %s\n", lua_tostring(L, -1));
        return 8;
    }
    lua_insert(L, -2);          /* [handler, chunk] */

    /* ---- 参数：默认 0 个（LuaActivity 常见路径） ---- */
    int nargs = (argc > 1) ? atoi(argv[1]) : 0;
    for (int i = 0; i < nargs; i++) lua_pushnil(L);

    /* ---- ok = L.pcall(l, 1, -2 - l) ---- */
    ok = lua_pcall(L, nargs, 1, -2 - nargs);
    if (ok != LUA_OK) {
        fprintf(stderr, "runtime error: %s\n", lua_tostring(L, -1));
        return 3;
    }

    /* ---- L.toJavaObject(-1) ---- */
    size_t len = 0;
    const char *s = luaL_tolstring(L, -1, &len);
    printf("dofile result: %.*s\n", (int) len, s);

    lua_close(L);
    return 0;
}
