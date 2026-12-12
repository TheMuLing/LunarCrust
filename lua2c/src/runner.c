/*
 * runner.c — 加载 luaopen_app 并执行主 chunk，打印全部返回值。
 *
 * 功能验证专用：不做计时，只断言结果。性能测量见 bench/ 目录。
 *
 * 用法:
 *   runner             直接执行（自包含的 bench 用例）
 *   runner --stub      先注入HOST_APP API 桩（import / activity / require），
 *                      用于跑真实 view 项目，验证「不依赖 API 实现」的
 *                      纯 Lua 语义是否与解释器一致
 */
#include "fork_scrub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dlfcn.h>
#include <sys/mman.h>
/* guard_div 变体正向验证自伤（SELFTRACE/SELFFRIDA_*）：Linux 专用 */
#ifdef __linux__
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int luaopen_app(lua_State *L);

/*
 * 最小桩：只保证「能被调用、能被索引、能返回对象」，不实现任何真实行为。
 * Probe 这类项目只做构造与 pcall，因此足够暴露 AOT 的语义偏差。
 */
/* 与 bench/stub.lua 同源；设备路径固定，避免 PoC 阶段引入参数解析 */
#define LUA2C_STUB_DEFAULT "$DEVICE_DIR/stub.lua"

int main(int argc, char **argv) {
    int use_stub = (argc > 1 && strcmp(argv[1], "--stub") == 0);

    /* ===== anti_hook 正向验证自伤开关（测试宿主侧，不影响产物）=====
     * L2C_SELFHOOK=1  改写自身 libc "open" 序言 4 字节（模拟 Frida inline hook）
     * L2C_SELFANON=1  mmap 256KB 匿名 rx 不释放（模拟注入裸代码） */
    {
        const char *sh = getenv("L2C_SELFHOOK");
        const char *sa = getenv("L2C_SELFANON");
        if (sh && sh[0] == '1') {
void *h = dlsym(RTLD_DEFAULT, "ptrace");   /* patch ptrace：检测列表含之，但 runner 不再调用 → 不崩 */
            if (h) {
                long page = 4096;
                long base = (long)h & ~(page - 1);
                int mr = mprotect((void *)base, page * 2, PROT_READ | PROT_WRITE);
                fprintf(stderr, "selfhook: h=%p base=%lx mp=%d\n", h, base, mr);
                if (mr == 0) {
                    volatile unsigned char *p = (volatile unsigned char *)h;
                    p[0] ^= 0xFF; p[1] ^= 0xFF; p[2] ^= 0xFF; p[3] ^= 0xFF;
                    fprintf(stderr, "selfhook: patched\n");
                }
            }
        }
        {
            const char *sm = getenv("L2C_SELFMAPS");
            if (sm && sm[0] == '1') {
                FILE *f = fopen("/proc/self/maps", "r");
                if (f) {
                    char line[512]; int cnt = 0, withpath = 0; long bytes = 0;
                    while (fgets(line, sizeof line, f)) {
                        cnt++; bytes += (long)strlen(line);
                        if (strchr(line, '/')) { withpath++; if (strstr(line, "ah_hook_base")) fprintf(stderr, "selfmaps: SELF_LINE %s", line); }
                    }
                    fclose(f);
                    fprintf(stderr, "selfmaps: lines=%d withpath=%d bytes=%ld\n", cnt, withpath, bytes);
                } else {
                    fprintf(stderr, "selfmaps: fopen FAILED\n");
                }
            }
        }
        if (sa && sa[0] == '1') {
            void *m = mmap(NULL, 256 * 1024, PROT_READ | PROT_EXEC,
                           MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            (void)m;   /* 故意不释放：maps 里留无路径 rx 大段 */
        }
    }
    /* ===== guard_div 变体正向验证自伤开关（测试宿主侧，不影响产物）=====
     * L2C_SELFTRACE=1       ptrace(PTRACE_TRACEME) → 父进程成为 tracer，
     *                       /proc/self/status 的 TracerPid>0（anti_debug A/B/C
     *                       三变体都应命中 bit0）
     * L2C_SELFFRIDA_PORT=1  绑定 loopback:27042 并保持 fd（anti_frida 端口段
     *                       应命中 bit1——只认本进程持有的 socket）
     * L2C_SELFFRIDA_MEMFD=1 memfd_create + 可执行映射（anti_frida memfd 段
     *                       应命中 bit1；名字不带 jit- 前缀） */
    {
        const char *tr = getenv("L2C_SELFTRACE");
        const char *fp = getenv("L2C_SELFFRIDA_PORT");
        const char *fm = getenv("L2C_SELFFRIDA_MEMFD");
#ifdef __linux__
        if (tr && tr[0] == '1') {
            long r = syscall(SYS_ptrace, 0 /* PTRACE_TRACEME */, 0, 0, 0);
            fprintf(stderr, "selftrace: ptrace(TRACEME)=%ld\n", r);
        }
        if (fp && fp[0] == '1') {
            int s = socket(AF_INET, SOCK_STREAM, 0);
            if (s >= 0) {
                struct sockaddr_in a;
                int one = 1;
                memset(&a, 0, sizeof a);
                a.sin_family = AF_INET;
                a.sin_port = htons(27042);
                a.sin_addr.s_addr = htonl(0x7f000001);
                setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
                if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 &&
                    listen(s, 1) == 0) {
                    fprintf(stderr, "selffrida: listening 127.0.0.1:27042 fd=%d\n", s);
                } else {
                    fprintf(stderr, "selffrida: bind/listen FAILED\n");
                }
                /* fd 故意不关：/proc/net/tcp 里以本进程 inode 存在 */
            }
        }
        if (fm && fm[0] == '1') {
            int fd = (int)syscall(SYS_memfd_create, "l2c_probe", 0);
            if (fd >= 0) {
                void *m = mmap(NULL, 64 * 1024, PROT_READ | PROT_EXEC,
                               MAP_SHARED, fd, 0);
                fprintf(stderr, "selffrida: memfd=%d map=%p\n", fd, m);
                /* 不释放：maps 里留 memfd:l2c_probe 可执行段 */
            } else {
                fprintf(stderr, "selffrida: memfd_create FAILED\n");
            }
        }
#endif
    }

    lua_State *L = luaL_newstate();
    if (!L) {
        fprintf(stderr, "cannot create state\n");
        return 1;
    }
    luaL_openlibs(L);

    if (use_stub) {
        /* chunk 的返回值个数不确定（stub 没有 return 就是 0 个），
           先记下栈顶再恢复，避免误弹已有的值 */
        const char *stub_path = getenv("LUA2C_STUB");
        int top;
        if (!stub_path) stub_path = LUA2C_STUB_DEFAULT;
        top = lua_gettop(L);
        if (luaL_dofile(L, stub_path) != LUA_OK) {
            fprintf(stderr, "stub error (%s): %s\n", stub_path, lua_tostring(L, -1));
            lua_close(L);
            return 4;
        }
        lua_settop(L, top);
    }

    /* luaopen_app 是包装器：建常量锚表 + 返回真正的 chunk 闭包 proto0。
       它自己的 upvalue 不用；proto0 的 upvalue[0] 必须是 _ENV 的 cell。 */
    lua_pushcclosure(L, luaopen_app, 0);
    lua_call(L, 0, 1);               /* -> proto0 闭包（upvalue 已由 luaopen_app 装好） */
    lua_setglobal(L, "app");

    lua_getglobal(L, "app");
    if (!lua_isfunction(L, -1)) {
        fprintf(stderr, "app is not a function (got %s)\n", luaL_typename(L, -1));
        lua_close(L);
        return 2;
    }

    int base = lua_gettop(L);  /* app 自身的位置 */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int rc = lua_pcall(L, 0, LUA_MULTRET, 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1e3
                      + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "elapsed: %.3f ms\n", elapsed_ms);
    if (rc != LUA_OK) {
        fprintf(stderr, "runtime error: %s\n", lua_tostring(L, -1));
        lua_close(L);
        return 3;
    }

    int nres = lua_gettop(L) - base;
    printf("results: %d\n", nres);
    for (int i = 1; i <= nres; i++) {
        size_t len = 0;
        const char *s = luaL_tolstring(L, base + i, &len);
        printf("  [%d] %.*s\n", i, (int)len, s);
        lua_pop(L, 1);
    }

    lua_close(L);
    return 0;
}
