-- perf.lua: 纯计算热路径；内部循环 10 轮，由外部取中位数
local t = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10}
local N = 200000

-- 预热
local w = 0
for k = 1, 5 do
    local sum, i = 0, 1
    while i <= N do sum = sum + (i % 10) + t[(i % 10) + 1]; i = i + 1 end
    w = w + sum
end

local times = {}
for k = 1, 10 do
    local sum, i = 0, 1
    local t0 = os.clock()
    while i <= N do sum = sum + (i % 10) + t[(i % 10) + 1]; i = i + 1 end
    times[k] = (os.clock() - t0) * 1000
    w = w + sum
end

-- 冒泡排序取中位数
for a = 1, #times do
    for b = a + 1, #times do
        if times[b] < times[a] then times[a], times[b] = times[b], times[a] end
    end
end
print(string.format("median_ms: %.3f  (min %.3f  max %.3f)", times[5], times[1], times[10]))
return w
