-- 统一边缘测试：协程 × load/loadfile/dofile/require × string.dump。
-- 只打印确定性结果（布尔/数字/类型），不依赖错误消息文本，便于跨档位比对。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end
local function attempt(tag, f)
    local ok, v = pcall(f)
    p(tag, ok, type(v))
    return ok, v
end

-- ============ A. 协程 × load ============
-- A1. 常量 load 出的 chunk 里 yield（medium/high 会构建期转译成 AOT chunk）
local co_src = "return function() coroutine.yield('from-loaded'); return 'loaded-done' end"
local maker = load(co_src)
local co = coroutine.create(maker())
p("A1_resume1", coroutine.resume(co), coroutine.status(co))
p("A1_resume2", coroutine.resume(co), coroutine.status(co))

-- A2. 动态串 load 出的 chunk 里 yield（回退 VM）
local sfx = ""
local m2 = load("return function() coroutine.yield(1); coroutine.yield(2); return 3 end" .. sfx)
local co2 = coroutine.create(m2())
local acc2 = {}
while coroutine.status(co2) ~= "dead" do
    local ok, v = coroutine.resume(co2)
    acc2[#acc2 + 1] = tostring(ok) .. ":" .. tostring(v)
end
p("A2_yield_seq", table.concat(acc2, "|"))

-- A3. 常量 load 出的 chunk 里「泛型 for 内 yield」（TFORCALL 续体 + 状态机）
local it_src = "return function(t) local s=0 for _,v in ipairs(t) do s=s+v; coroutine.yield(s) end return s end"
local mkiter = load(it_src)
local runner = mkiter()   -- 取出 chunk 返回的迭代函数（不要把函数值本身打进输出）
local co3 = coroutine.create(function() return runner({ 10, 20, 30 }) end)
local acc3 = {}
while coroutine.status(co3) ~= "dead" do
    local ok, v = coroutine.resume(co3)
    acc3[#acc3 + 1] = tostring(ok) .. ":" .. tostring(v)
end
p("A3_genfor_yield", table.concat(acc3, "|"))

-- ============ B. dofile / loadfile ============
-- 临时目录：宿主机 /tmp，Android 上 $TMPDIR（如 $DEVICE_DIR）
local TMPDIR = os.getenv("TMPDIR")
if not TMPDIR or TMPDIR == "" then TMPDIR = "/tmp" end
local TMP = TMPDIR .. "/hive_edge_runtime_%s.lua"
local function write_file(path, body)
    local fh = io.open(path, "wb")
    fh:write(body)
    fh:close()
end

local p_ret = string.format(TMP, "ret")
write_file(p_ret, "local a, b = ...\nreturn 1 + 2, 'dofile', a, b\n")
p("B1_dofile_ret", dofile(p_ret, "argA", 9))
local lf = loadfile(p_ret)
p("B2_loadfile", type(lf), lf("argB", 8))
p("B3_loadfile_missing", (loadfile(TMPDIR .. "/hive_edge_runtime_nope.lua")) == nil)

local p_bad = string.format(TMP, "bad")
write_file(p_bad, "return +\n")
attempt("B4_dofile_syntaxerr", function() return dofile(p_bad) end)

local p_yield = string.format(TMP, "yield")
write_file(p_yield, "coroutine.yield('in-dofile')\nreturn 'never'\n")
local co4 = coroutine.create(function()
    local ok, e = pcall(dofile, p_yield)
    return ok, type(e)
end)
p("B5_coro_dofile_yield", coroutine.resume(co4))

-- ============ C. require（运行期文件模块） ============
local mod = TMPDIR .. "/hive_edge_mod.lua"
write_file(mod, "local M = {}\nM.v = 7\nM.f = function(x) return x + M.v end\nreturn M\n")
package.path = TMPDIR .. "/?.lua;" .. package.path
local okc, M1 = pcall(require, "hive_edge_mod")
p("C1_require", okc, type(M1), okc and M1.f(1))
local M2 = require("hive_edge_mod")
p("C2_require_cached", rawequal(M1, M2))
package.loaded["hive_edge_mod"] = nil
os.remove(mod)

-- ============ D. string.dump ============
-- D1. AOT 静态函数（C 闭包）不可 dump —— 三档一致，解释器可 dump（既存差异）
local function static_fn(x) return x + 1 end
attempt("D1_dump_static", function() return string.dump(static_fn) end)
-- D2. C 函数不可 dump
attempt("D2_dump_cfunc", function() return string.dump(print) end)
-- D3. 运行期 load 出的 Lua 闭包可 dump，且字节码可回载执行
local dyn = load("return function(x) return x * 2 end" .. sfx)()
local okd, dumped = pcall(string.dump, dyn)
p("D3_dump_dynamic", okd, type(dumped), okd and #dumped > 0)
p("D4_bytecode_roundtrip", okd and load(dumped)(21))
-- D5. strip 让字节码更小
local okds, dumped_s = pcall(string.dump, dyn, true)
p("D5_dump_strip_smaller", okds, okds and (#dumped_s < #dumped))
-- D6. dump 不保存 upvalue 值：回载后调用会失败
local g = load("local up = ...; return function(x) return x + up end" .. sfx)(100)
local okg, dg = pcall(string.dump, g)
p("D6_dump_upval", okg, okg and #dg > 0)
attempt("D7_call_restored_upval", function() return load(dg)(1) end)

-- ============ E. load 的 mode / env ============
p("E1_mode_text", type(load("return 1", "c", "t")))
local bytecode = string.dump(load("return 2" .. sfx))
p("E2_mode_binary", type(load(bytecode, "c", "b")))
local txt_in_b, e_txt = load("return 1", "c", "b")
p("E3_text_in_b_mode", txt_in_b == nil, type(e_txt))
p("E4_env", load("return y", "c", "t", { y = 42 })())

-- 清理
os.remove(p_ret)
os.remove(p_bad)
os.remove(p_yield)

for i = 1, #out do print(out[i]) end
