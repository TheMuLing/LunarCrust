-- 协程/边缘语义专项：AOT（尤其 high 控制流平坦化）后必须与解释器逐字节一致。
-- 重点覆盖会与 lua_callk 续体 / 状态机恢复交互的场景：yield 在循环内、嵌套调用内、
-- 泛型 for 内、pcall 内、嵌套协程、wrap、close、错误传播。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- 1. 基本 create/resume/yield，含 upvalue 共享（p 通过 upvalue 访问 out）
local co
co = coroutine.create(function(a, b)
    p("co_start", a, b, coroutine.isyieldable())
    local c = coroutine.yield(a + b)
    p("co_got", c, coroutine.status(co))
    local d, e = coroutine.yield(c * 2)
    return d + e
end)
p("status0", coroutine.status(co))
p("resume1", coroutine.resume(co, 3, 4))
p("status1", coroutine.status(co))
p("resume2", coroutine.resume(co, 10))
p("status2", coroutine.status(co))
p("resume3", coroutine.resume(co, 5, 6))
p("status3", coroutine.status(co))
p("resume_dead", coroutine.resume(co))
p("close_dead", coroutine.close(co))

-- 2. wrap
local gen = coroutine.wrap(function()
    for i = 1, 3 do coroutine.yield(i) end
end)
p("wrap", gen(), gen(), gen())

-- 3. yield 在普通 for 循环内
local co2 = coroutine.create(function()
    local s = 0
    for i = 1, 5 do
        s = s + i
        coroutine.yield(s)
    end
    return s
end)
local acc = {}
while coroutine.status(co2) ~= "dead" do
    local ok, v = coroutine.resume(co2)
    acc[#acc + 1] = tostring(ok) .. ":" .. tostring(v)
end
p("loop_yield", table.concat(acc, "|"))

-- 4. yield 在嵌套函数调用内
local function inner(x) return coroutine.yield(x) end
local co3 = coroutine.create(function()
    local r = inner(42)
    return r
end)
p("nested_resume1", coroutine.resume(co3))
p("nested_resume2", coroutine.resume(co3, "back"))
p("nested_status", coroutine.status(co3))

-- 5. yield 在泛型 for 体内（TFORCALL 续体）
local co4 = coroutine.create(function()
    local t = { 10, 20, 30 }
    local s = 0
    for _, v in ipairs(t) do
        s = s + v
        coroutine.yield(s)
    end
    return s
end)
local acc4 = {}
while coroutine.status(co4) ~= "dead" do
    local ok, v = coroutine.resume(co4)
    acc4[#acc4 + 1] = tostring(ok) .. ":" .. tostring(v)
end
p("genfor_yield", table.concat(acc4, "|"))

-- 6. 协程内 error
local co5 = coroutine.create(function() error("boom") end)
local ok, e = coroutine.resume(co5)
p("error_resume", ok, type(e), coroutine.status(co5))

-- 7. wrap 内 error
local w = coroutine.wrap(function() error("we") end)
local ok2, e2 = pcall(w)
p("wrap_error", ok2, (tostring(e2):find("we") ~= nil))

-- 8. close 一个 yield 挂起的协程
local co6 = coroutine.create(function() coroutine.yield() end)
coroutine.resume(co6)
p("close_susp", coroutine.close(co6), coroutine.status(co6))

-- 9. isyieldable：主体 vs 协程
p("isyieldable_main", coroutine.isyieldable())

-- 10. yield 穿越 pcall（5.5 可让渡 pcall）
local co7 = coroutine.create(function()
    local okp, v = pcall(function()
        coroutine.yield("inpcall")
        return "done"
    end)
    return okp, v
end)
local a1, b1 = coroutine.resume(co7)
p("pcall_yield1", a1, b1)
local a2, b2, c2 = coroutine.resume(co7)
p("pcall_yield2", a2, b2, c2)

-- 11. 嵌套协程
local outer = coroutine.create(function()
    local c = coroutine.create(function()
        coroutine.yield("inner")
        return "id"
    end)
    local okn, vn = coroutine.resume(c)
    p("nested_inner", okn, vn, coroutine.status(c))
    coroutine.yield("outer")
    return "outerdone"
end)
p("nested_outer1", coroutine.resume(outer))
p("nested_outer2", coroutine.resume(outer))

-- 12. 从另一协程观察 status=normal
local cA, cB
cA = coroutine.create(function()
    p("status_b_from_a", coroutine.status(cB))
end)
cB = coroutine.create(function() coroutine.yield() end)
coroutine.resume(cB)
coroutine.resume(cA)

-- 13. 多值 yield / 多值 return
local co8 = coroutine.create(function()
    coroutine.yield(1, 2, 3)
    return 4, 5
end)
p("multi1", coroutine.resume(co8))
p("multi2", coroutine.resume(co8))

-- 14. yield 在 while + 累加器（状态机 + 回边）
local co9 = coroutine.create(function()
    local n, tot = 1, 0
    while n <= 6 do
        tot = tot + n * n
        coroutine.yield(tot)
        n = n + 1
    end
    return tot
end)
local acc9 = {}
while coroutine.status(co9) ~= "dead" do
    local okv, v2 = coroutine.resume(co9)
    acc9[#acc9 + 1] = tostring(okv) .. ":" .. tostring(v2)
end
p("while_yield", table.concat(acc9, "|"))

for i = 1, #out do print(out[i]) end
