/*
 * crashtest.c —— 验证 #line + -g 能让 AOT 代码的原生崩溃定位回 .lua 行。
 *
 * 做法：注册一个必然段错误的 C 函数 `boom`，从 Lua 侧调用它。
 * SIGSEGV 处理器里 backtrace()，栈上会有一帧返回到 proto0，
 * 用 addr2line 解这一帧即可验证是否指向调用 boom() 的那一行。
 *
 * 必须 -no-pie 编译，否则 ASLR 让 backtrace 的地址无法直接喂给 addr2line。
 */
#include <execinfo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int luaopen_app(lua_State *L);

static int boom(lua_State *L) {
    (void)L;
    *(volatile int *)0 = 1;   /* 必崩 */
    return 0;
}

static void on_segv(int sig) {
    void *buf[64];
    int n = backtrace(buf, 64);
    (void)sig;
    fprintf(stderr, "=== SIGSEGV (%d frames) ===\n", n);
    backtrace_symbols_fd(buf, n, 2);
    _exit(139);
}

int main(void) {
    /* ASan 自带 SIGSEGV 处理器（能直接打源码行），装了我们的就抢不到。
       用 CRASHTEST_ASAN=1 跳过安装。 */
    if (getenv("CRASHTEST_ASAN") == NULL) {
        struct sigaction sa;
        sa.sa_handler = on_segv;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_NODEFER;
        sigaction(SIGSEGV, &sa, NULL);
    }

    lua_State *L = luaL_newstate();
    luaL_openlibs(L);
    lua_register(L, "boom", boom);

    lua_pushcclosure(L, luaopen_app, 0);
    lua_call(L, 0, 1);
    lua_setglobal(L, "app");

    lua_getglobal(L, "app");
    lua_pcall(L, 0, 0, 0);
    return 0;
}
