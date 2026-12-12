-- AOT 语义边界探针：逐项对比「解释器 vs AOT」。只打印归一化结果。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- 1. 错误位置信息
local ok1, e1 = pcall(function() error("X") end)
p("err_pos", ok1, type(e1), tostring(e1):find(":%d+:") ~= nil)
local ok1b, e1b = pcall(function() error("X", 0) end)
p("err_level0", ok1b, tostring(e1b) == "X")

-- 2. traceback
local ok2, tb = xpcall(function() error("E") end, function(m) return debug.traceback(m, 1) end)
p("traceback", ok2, tostring(tb):find("stack traceback") ~= nil, tostring(tb):find(":%d+:") ~= nil)

-- 3. debug.getinfo
local function f2(a, b) return a + b end
local i2 = debug.getinfo(f2, "Snu")
p("getinfo", i2.what, i2.linedefined >= 0, i2.nparams, i2.isvararg, i2.nups)
local i2l = debug.getinfo(1, "l")
p("getinfo_line", i2l.currentline)

-- 4. debug.getlocal / setlocal
local function f4(a, b)
    local ok, nm = pcall(debug.getlocal, 1, 1)
    return ok, type(nm)
end
p("getlocal", f4(1, 2))
local function f4b()
    local ok = pcall(debug.setlocal, 1, 1, 99)
    return ok
end
p("setlocal_ok", f4b())

-- 5. debug.getupvalue / setupvalue
local up5 = 5
local function f5() return up5 end
local n5, v5 = debug.getupvalue(f5, 1)
p("getupvalue", tostring(n5), type(v5))
local ok5 = pcall(debug.setupvalue, f5, 1, 99)
p("setupvalue_ok", ok5)

-- 6. getfenv / setfenv（5.1 兼容）
p("fenv_exists", type(getfenv), type(setfenv))
local function f6() return 1 end
local ok6, env6 = pcall(getfenv, f6)
p("getfenv_fn", ok6, type(env6))
p("setfenv_fn", (pcall(setfenv, f6, {})))

-- 7. debug 钩子
local hook_lines, hook_counts = 0, 0
local function worker(n)
    local s = 0
    for i = 1, n do s = s + i end
    return s
end
debug.sethook(function() hook_lines = hook_lines + 1 end, "l")
worker(20)
debug.sethook()
debug.sethook(function() hook_counts = hook_counts + 1 end, "", 1000)
worker(2000)
debug.sethook()
p("hook_line_fired", hook_lines > 0)
p("hook_count_fired", hook_counts > 0)

-- 8. 递归深度（AOT 每次 Lua 调用消耗 C 调用槽，上限 LUAI_MAXCCALLS=500）
local function rec(n) if n <= 0 then return 0 end return 1 + rec(n - 1) end
local function tail(n) if n <= 0 then return 0 end return tail(n - 1) end
local function depth_ok(fn, n) local ok = pcall(fn, n); return ok end
p("rec_100", depth_ok(rec, 100))
p("rec_600", depth_ok(rec, 600))
p("rec_5000", depth_ok(rec, 5000))
p("tail_100", depth_ok(tail, 100))
p("tail_600", depth_ok(tail, 600))
p("tail_5000", depth_ok(tail, 5000))

-- 9. string.dump 静态函数（单独放在 probes/dump_probe.lua：与 traceback 同跑会
--    触发本 fork 解释器的堆损坏 bug，与 AOT 无关，故此处不混跑）

-- 10. upvalue 共享（cell 装箱）应当正常
local function counter()
    local n = 0
    return function() n = n + 1; return n end, function() return n end
end
local inc, get = counter()
inc(); inc()
p("upval_share", get())

-- 11. 局部 _ENV 重绑定
local env11 = { x = 7 }
local function f11()
    local _ENV = env11
    return x
end
p("env_local", f11())

-- 12. 协程 / to-be-closed / 动态 load
local co = coroutine.create(function() coroutine.yield(1); return 2 end)
p("coro", coroutine.resume(co), coroutine.resume(co))
local log12 = {}
do
    local x <close> = setmetatable({}, { __close = function() log12[#log12 + 1] = "c" end })
end
p("close", #log12)
local s12 = "return " .. tostring(40 + 2)
p("load_dyn", load(s12)())

for i = 1, #out do print(out[i]) end
