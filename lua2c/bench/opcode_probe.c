/*
 * opcode_probe — 为 OP_ERRNNIL / OP_GETVARG 生成可执行的验证样本。
 *
 * 这两个 opcode 在HOST_APP fork 里没有生成点：lparser.c 的 checkglobal() 尚未
 * 接线，OP_GETVARG 也只有 lvm.c / ldebug.c 的读取端。Lua 源码写不出它们，
 * 所以这里先正常编译一份源码，再把指定 pc 的指令改写成目标 opcode，
 * 然后走完整的 codegen_proto，让展开器与运行时 helper 都被执行到。
 *
 * 用法: opcode_probe <input.lua> <output.c> <errnnil|getvarg> <pc>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lstate.h"
#include "lobject.h"
#include "lopcodes.h"

#include "codegen.h"
#include "opnames.h"

static void usage(const char *prog) {
    fprintf(stderr,
            "usage: %s <input.lua> <output.c> <errnnil|getvarg> <pc>\n"
            "  errnnil  R[A] 非 nil 即报 \"global '<name>' already defined\"\n"
            "  getvarg  R[A] := vararg[R[C]]\n",
            prog);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        usage(argv[0]);
        return 1;
    }
    const char *input = argv[1];
    const char *output = argv[2];
    const char *opname = argv[3];
    int target_pc = atoi(argv[4]);

    lua_State *L = luaL_newstate();
    if (!L) {
        fprintf(stderr, "luaL_newstate failed\n");
        return 1;
    }
    luaL_openlibs(L);
    /* 与 main.c 一致：Proto 里的调试名不被任何 root 引用，停 GC 防悬空 */
    lua_gc(L, LUA_GCSTOP, 0);

    if (luaL_loadfile(L, input) != LUA_OK) {
        fprintf(stderr, "compile error: %s\n", lua_tostring(L, -1));
        lua_close(L);
        return 2;
    }

    TValue *o = s2v(L->top.p - 1);
    if (!ttisLclosure(o)) {
        fprintf(stderr, "internal: top of stack is not a Lua closure\n");
        lua_close(L);
        return 3;
    }
    Proto *p = clLvalue(o)->p;

    if (target_pc < 0 || target_pc >= p->sizecode) {
        fprintf(stderr, "pc %d out of range (sizecode=%d)\n", target_pc, p->sizecode);
        lua_close(L);
        return 5;
    }

    Instruction old = p->code[target_pc];
    int a = GETARG_A(old);
    fprintf(stderr, "inject: pc=%d %s -> %s (A=%d)\n",
            target_pc, lua2c_opnames[GET_OPCODE(old)], opname, a);

    if (strcmp(opname, "errnnil") == 0) {
        /* A Bx：Bx 是全局名在 K 里的索引 + 1；此处留 0，走默认名 "?" */
        p->code[target_pc] = CREATE_ABx(OP_ERRNNIL, a, 0);
    } else if (strcmp(opname, "getvarg") == 0) {
        /* A B C：R[A] := R[B][R[C]]。R[B] 在 fork 的实现里不被使用，
           索引取 R[C]；这里用 C = 0，即 vararg[R[0]]。 */
        p->code[target_pc] = CREATE_ABCk(OP_GETVARG, a, 0, 0, 0);
    } else {
        fprintf(stderr, "unknown opcode: %s\n", opname);
        usage(argv[0]);
        lua_close(L);
        return 6;
    }

    CodegenCtx ctx;
    if (codegen_init(&ctx, output) != 0) {
        fprintf(stderr, "cannot open output: %s\n", output);
        lua_close(L);
        return 4;
    }
    ctx.line_info = 0;   /* 探针产物不追 Lua 行 */
    codegen_add_module(&ctx, "", "main.lua", p);
    codegen_emit_all(&ctx);
    codegen_finish(&ctx);

    lua_close(L);
    return 0;
}
