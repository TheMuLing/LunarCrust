/*
 * shim_debug_test.c —— AOT 垫片「debug 缺失」最小复现/回归测试（宿主 x86-64）
 *
 * 复现：宿主只开 base 库（不开 debug），模拟裁剪运行时/AOT 产物可能遇到的全局环境。
 * 旧行为：消息处理器里 `debug.traceback` 直接索引 nil → 抛 "attempt to index a nil value"，
 *         把真正的错误原文吞掉（用户侧看到的就是这条假错误）。
 * 新行为：aot_compat 的 l2c_compat_install 会补开 debug；消息处理器 rawget 判空后回退
 *         tostring(msg)，始终保留原始错误文本。
 */
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lobject.h"
#include "lstate.h"
#include "ltable.h"
#include "lgc.h"

/* 生成侧符号：本测试没有真实 proto，用空表即可（install 只做 debug/setfenv 替换）。 */
static lua_CFunction const L2C_PROTO_LIST[] = {0};
static const unsigned int L2C_PROTO_COUNT = 0;
static const char *const L2C_UPNAMES[] = {""};
static const unsigned short L2C_UPNAME_OFF[] = {0};

#include "aot_compat.h"

/* 新处理器（与 LuaActivity.MOONPHASE_MSGHANDLER_SRC 逐字一致） */
static const char *NEW_MSGH =
    "return function(msg)\n"
    "  local d = rawget(_G, \"debug\")\n"
    "  local tb = nil\n"
    "  if type(d) == \"table\" and type(d.traceback) == \"function\" then\n"
    "    local ok, r = pcall(d.traceback, msg, 2)\n"
    "    if ok and type(r) == \"string\" then tb = r end\n"
    "  end\n"
    "  local ok2, s = pcall(tostring, msg)\n"
    "  if not (ok2 and type(s) == \"string\") then s = \"unprintable error\" end\n"
    "  if tb then return tb end\n"
    "  return s\n"
    "end\n";

static lua_State *fresh_state(int with_debug_lib) {
  lua_State *L = luaL_newstate();
  luaL_requiref(L, "_G", luaopen_base, 1);
  lua_pop(L, 1);
  if (with_debug_lib) {
    luaL_requiref(L, "debug", luaopen_debug, 1);
    lua_pop(L, 1);
  }
  return L;
}

/* 用给定 msgh 跑 error("boom")，返回处理器产出的消息（malloc 到 out） */
static int run_with_msgh(lua_State *L, const char *msgh_src, char *out, size_t cap) {
  if (luaL_loadstring(L, msgh_src) != LUA_OK) return -1;
  lua_call(L, 0, 1); /* [handler] */
  if (luaL_loadstring(L, "error('boom')") != LUA_OK) return -2; /* [handler, chunk] */
  int rc = lua_pcall(L, 0, 0, -2); /* msgh = handler */
  const char *msg = lua_tostring(L, -1);
  snprintf(out, cap, "%s", msg ? msg : "(nil)");
  lua_pop(L, 1);
  lua_pop(L, 1); /* handler */
  return rc;
}

int main(void) {
  int fails = 0;
  char buf[1024];

  /* 1) 前置：无 debug 库（模拟裁剪运行时）。旧处理器在无 debug 时会在错误处理里再次出错
     （某些 Lua 版本会直接 LUA_ERRERR 递归/崩溃），因此这里只断言前置条件，不运行旧处理器。 */
  lua_State *A = fresh_state(0);
  lua_getglobal(A, "debug");
  int debug_before = lua_istable(A, -1);
  lua_pop(A, 1);
  printf("[pre] debug_isset=%d (期望 0)\n", debug_before);
  fflush(stdout);
  if (debug_before != 0) { printf("FAIL: 前置条件应为 debug 缺失\n"); fails++; }
  lua_close(A);

  /* 2) 修复：install 后 debug 被补开，新处理器保留 boom */
  lua_State *B = fresh_state(0);
  l2c_compat_install(B, L2C_PROTO_LIST, L2C_PROTO_COUNT, L2C_UPNAMES, L2C_UPNAME_OFF);
  lua_getglobal(B, "debug");
  int debug_after = lua_istable(B, -1);
  lua_getfield(B, -1, "traceback");
  int tb_after = lua_isfunction(B, -1);
  lua_pop(B, 2);
  printf("[new,no-debug] debug_isset=%d traceback=%d\n", debug_after, tb_after);
  fflush(stdout);
  if (!debug_after || !tb_after) { printf("FAIL: 垫片未补开 debug/traceback\n"); fails++; }
  run_with_msgh(B, NEW_MSGH, buf, sizeof(buf));
  printf("[new,no-debug] msg=%s\n", buf);
  if (strstr(buf, "boom") == NULL) { printf("FAIL: 新处理器仍丢失原文\n"); fails++; }
  lua_close(B);

  /* 3) 正常含 debug 的场景：新处理器仍返回带栈的 traceback（含 boom） */
  lua_State *C = fresh_state(1);
  run_with_msgh(C, NEW_MSGH, buf, sizeof(buf));
  printf("[new,with-debug] msg=%s\n", buf);
  if (strstr(buf, "boom") == NULL) { printf("FAIL: 正常场景丢原文\n"); fails++; }
  lua_close(C);

  printf(fails == 0 ? "RESULT: PASS\n" : "RESULT: FAIL(%d)\n", fails);
  return fails == 0 ? 0 : 1;
}
