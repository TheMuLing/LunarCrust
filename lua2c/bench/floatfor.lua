-- 浮点 for 循环回归：与 lvm.c 的 forprep/floatforloop 逐语义对齐
local out = {}

-- 1. 基本浮点步长
local s = 0
for i = 0, 1, 0.1 do s = s + i end
out[#out+1] = string.format("%.6f", s)

-- 2. 浮点限值（步长整数）
local t = {}
for i = 1, 3.5 do t[#t+1] = i end
out[#out+1] = table.concat(t, ",")

-- 3. 负数浮点步长
local u = {}
for i = 10, 1, -2.5 do u[#u+1] = i end
out[#out+1] = table.concat(u, ",")

-- 4. 首轮即不满足 → 跳过
local n = 0
for i = 1, 0.5, 0.1 do n = n + 1 end
out[#out+1] = tostring(n)

-- 5. 负向空循环
local m = 0
for i = 0, 1, -1 do m = m + 1 end
out[#out+1] = tostring(m)

-- 6. 整数循环不受影响
local v = 0
for i = 1, 10 do v = v + i end
out[#out+1] = tostring(v)

-- 7. 浮点循环里捕获控制变量（Cell 装箱路径）
local fns = {}
for i = 0, 0.5, 0.25 do fns[#fns+1] = function() return i end end
out[#out+1] = tostring(#fns) .. ":" .. string.format("%.2f", fns[1]() + fns[2]() + fns[3]())

-- 8. 大数浮点
local big = 0
for i = 1e15, 1e15 + 3, 1 do big = big + 1 end
out[#out+1] = tostring(big)

-- 9. 限值是数字字符串（forlimit 的 luaV_tointeger 路径）
local sc = {}
for i = 1, "3" do sc[#sc+1] = i end
out[#out+1] = table.concat(sc, ",")

-- 10. 三者都是数字字符串
local ss = {}
for i = "1", "3" do ss[#ss+1] = i end
out[#out+1] = table.concat(ss, ",")

-- 11. 浮点步长 + 数字字符串限值
local sf = {}
for i = 1, "2.5", 0.5 do sf[#sf+1] = i end
out[#out+1] = table.concat(sf, ",")

print(table.concat(out, "|"))
