/*
 * runner_threads.c —— 在「指定大小的 pthread」上运行 luaopen_app。
 * 用于验证 App 内 1MB 线程栈下的递归深度（主线程栈通常是 8MB，不具代表性）。
 * 用法: 该可执行程序内部从环境变量 L2C_THREAD_STACK_KB 读取线程栈大小（默认 1024）。
 * 输出格式与 runner.c 一致（"results: N" + "  [i] ..."），便于与解释器比对。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int luaopen_app(lua_State *L);

static void *run(void *arg) {
    size_t sz = 0;
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) == 0) {
        void *addr = NULL;
        if (pthread_attr_getstack(&a, &addr, &sz) == 0) {
            fprintf(stderr, "[mt] thread stack size = %zu bytes\n", sz);
        }
        pthread_attr_destroy(&a);
    }
    lua_State *L = luaL_newstate();
    if (!L) { fprintf(stderr, "cannot create state\n"); return NULL; }
    luaL_openlibs(L);
    lua_pushcclosure(L, luaopen_app, 0);
    lua_call(L, 0, 1);
    lua_setglobal(L, "app");
    lua_getglobal(L, "app");
    if (!lua_isfunction(L, -1)) { fprintf(stderr, "app is not a function\n"); lua_close(L); return NULL; }
    int base = lua_gettop(L);
    int rc = lua_pcall(L, 0, LUA_MULTRET, 0);
    if (rc != LUA_OK) { fprintf(stderr, "runtime error: %s\n", lua_tostring(L, -1)); lua_close(L); return NULL; }
    int nres = lua_gettop(L) - base;
    printf("results: %d\n", nres);
    for (int i = 1; i <= nres; i++) {
        size_t len = 0;
        const char *s = luaL_tolstring(L, base + i, &len);
        printf("  [%d] %.*s\n", i, (int)len, s);
        lua_pop(L, 1);
    }
    lua_close(L);
    return NULL;
}

int main(void) {
    long kb = 1024;
    const char *e = getenv("L2C_THREAD_STACK_KB");
    if (e && *e) kb = atol(e);
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return 2;
    if (pthread_attr_setstacksize(&attr, (size_t)kb * 1024) != 0) {
        fprintf(stderr, "setstacksize(%ld KB) failed\n", kb);
        return 2;
    }
    pthread_t th;
    if (pthread_create(&th, &attr, run, NULL) != 0) { fprintf(stderr, "pthread_create failed\n"); return 2; }
    pthread_join(th, NULL);
    pthread_attr_destroy(&attr);
    return 0;
}
