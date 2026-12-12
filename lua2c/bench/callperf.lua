-- callperf.lua：调用密集型热路径（每轮 200 万次 Lua 函数调用），
-- 用于测量 ccall 里栈探针的开销（perf.lua 是纯数值循环，压不到探针）。
local function add(a, b) return a + b end
local N = 2000000

local w = 0
for k = 1, 5 do
    local s = 0
    for i = 1, N do s = add(s, i % 7) end
    w = w + s
end

local times = {}
for k = 1, 10 do
    local s = 0
    local t0 = os.clock()
    for i = 1, N do s = add(s, i % 7) end
    times[k] = (os.clock() - t0) * 1000
    w = w + s
end

for a = 1, #times do
    for b = a + 1, #times do
        if times[b] < times[a] then times[a], times[b] = times[b], times[a] end
    end
end
print(string.format("median_ms: %.3f  (min %.3f  max %.3f)", times[5], times[1], times[10]))
return w
