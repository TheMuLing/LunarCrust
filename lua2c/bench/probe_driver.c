/*
 * probe_driver — 跑 lua2c 生成的 app.c。
 *
 * 入口契约：luaopen_app 是包装器，先建常量锚表再返回真正的 chunk 闭包，
 * 所以必须当成普通 C 函数 pcall 一次取出闭包，再 pcall 执行。
 *
 * 命令行剩余参数按整数压栈，作为 chunk 的变参传入。
 * 用法: probe_driver [arg...]
 */
#include <stdio.h>
#include <stdlib.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int luaopen_app(lua_State *L);

int main(int argc, char **argv) {
    lua_State *L = luaL_newstate();
    int rc = 0;
    int i;
    if (!L) {
        fprintf(stderr, "luaL_newstate failed\n");
        return 1;
    }
    luaL_openlibs(L);

    lua_pushcfunction(L, luaopen_app);
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        fprintf(stderr, "open failed: %s\n", lua_tostring(L, -1));
        rc = 2;
        goto done;
    }

    for (i = 1; i < argc; i++) {
        lua_pushinteger(L, (lua_Integer)strtoll(argv[i], NULL, 0));
    }

    if (lua_pcall(L, argc - 1, 1, 0) != LUA_OK) {
        fprintf(stderr, "run failed: %s\n", lua_tostring(L, -1));
        rc = 3;
        goto done;
    }
    printf("result: %s\n", luaL_tolstring(L, -1, NULL));

done:
    lua_close(L);
    return rc;
}
