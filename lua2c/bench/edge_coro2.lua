-- 协程进阶压力：深递归 yield、有状态迭代器 yield、running / 多值进出。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- yield 穿透深递归
local function rec(n)
    if n == 0 then
        coroutine.yield("bottom")
        return 0
    end
    local r = rec(n - 1)
    coroutine.yield(n)
    return r + n
end
local co = coroutine.create(function() return rec(3) end)
local seq = {}
while coroutine.status(co) ~= "dead" do
    local ok, v = coroutine.resume(co)
    seq[#seq + 1] = tostring(ok) .. ":" .. tostring(v)
end
p("rec_yield", table.concat(seq, "|"))

-- 有状态迭代器（每次调用返回下一个）在 for 内 yield
local function range(n)
    local i = 0
    return function()
        i = i + 1
        if i <= n then return i end
    end
end
local co2 = coroutine.create(function()
    local s = 0
    for v in range(4) do
        s = s + v
        coroutine.yield(s)
    end
    return s
end)
local seq2 = {}
while coroutine.status(co2) ~= "dead" do
    local ok, v = coroutine.resume(co2)
    seq2[#seq2 + 1] = tostring(ok) .. ":" .. tostring(v)
end
p("iter_yield", table.concat(seq2, "|"))

-- coroutine.running
local mc, ismain = coroutine.running()
p("running_main", type(mc), ismain, coroutine.isyieldable())
local co3 = coroutine.create(function()
    local self_co, m2 = coroutine.running()
    p("running_co", type(self_co), m2, coroutine.isyieldable())
end)
coroutine.resume(co3)

-- 多值进出
local co4 = coroutine.create(function(a)
    local b, c, d = coroutine.yield(a)
    return b + c + d
end)
p("mv1", coroutine.resume(co4, 1))
p("mv2", coroutine.resume(co4, 10, 20, 30))

for i = 1, #out do print(out[i]) end
