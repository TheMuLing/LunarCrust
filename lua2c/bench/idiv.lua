-- 整除/取模边界：对齐 lvm.c 的 luaV_idiv / luaV_mod
local out = {}

-- 1. floor 语义（四组符号组合）
out[#out+1] = table.concat({7//2, -7//2, 7//-2, -7//-2}, ",")
out[#out+1] = table.concat({7%2, -7%2, 7%-2, -7%-2}, ",")

-- 2. mininteger // -1 溢出保护
out[#out+1] = tostring(math.mininteger // -1)
out[#out+1] = tostring(math.mininteger % -1)

-- 3. 除零：必须抛错，不能是 UB
local ok1, e1 = pcall(function() return 1 // 0 end)
out[#out+1] = tostring(ok1) .. ":" .. tostring(e1 ~= nil)
local ok2, e2 = pcall(function() return 1 % 0 end)
out[#out+1] = tostring(ok2) .. ":" .. tostring(e2 ~= nil)

-- 4. 常量折叠路径（OP_IDIVK / OP_MODK）
local a, b, c, d = 7, -7, 2, -2
out[#out+1] = table.concat({a//2, b//2, a//c, b//c}, ",")
out[#out+1] = table.concat({a%2, b%2, a%c, b%c}, ",")

-- 5. 浮点走 floor / fmod
out[#out+1] = tostring(7.5 // 2)
out[#out+1] = tostring(7.5 % 2)
out[#out+1] = tostring(-7.5 // 2)
out[#out+1] = tostring(-7.5 % 2)

-- 6. 浮点除零不抛错（Inf / NaN）
out[#out+1] = tostring(1.0 // 0)
out[#out+1] = tostring(1.0 % 0)

-- 7. 混合类型：整数与浮点
out[#out+1] = tostring(7 // 2.0)
out[#out+1] = tostring(7.0 % 2)

-- 8. 大数不溢出
out[#out+1] = tostring(math.maxinteger // 3)
out[#out+1] = tostring(math.maxinteger % 3)

print(table.concat(out, "|"))
