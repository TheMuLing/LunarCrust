/* 通用 backtrace 驱动：先跑 luaopen_app 的 chunk，崩溃时打印栈。
   配合 -g -O0 -fno-omit-frame-pointer -rdynamic -no-pie 使用。 */
#include <execinfo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lstate.h"
#include "lobject.h"
#include "ldo.h"

extern int luaopen_app(lua_State *L);

static void handler(int sig) {
    void *buf[64];
    int n = backtrace(buf, 64);
    fprintf(stderr, "\n=== signal %d ===\n", sig);
    backtrace_symbols_fd(buf, n, 2);
    _exit(128 + sig);
}

int main(void) {
    lua_State *L;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);

    L = luaL_newstate();
    luaL_openlibs(L);
    lua_pushcfunction(L, luaopen_app);
    lua_call(L, 0, 1);
    lua_setglobal(L, "app");
    lua_getglobal(L, "app");
    if (lua_pcall(L, 0, LUA_MULTRET, 0) != LUA_OK) {
        fprintf(stderr, "error: %s\n", lua_tostring(L, -1));
        return 1;
    }
    return 0;
}
