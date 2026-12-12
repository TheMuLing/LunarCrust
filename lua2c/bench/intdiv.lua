-- 整数除法/取模的边界：除零、MIN//-1 溢出、负数取整方向、
-- 浮点除零（inf/nan）、常量形式 OP_IDIVK/OP_MODK
-- 对应 lvm.c:luaV_idiv / luaV_mod
local out = {}

local function err(f)
    local ok, e = pcall(f)
    if ok then return "NOERR" end
    -- 只取消息主体，去掉位置前缀，避免 AOT/解释器的行号格式差异
    return (tostring(e):gsub("^.-:%d+: ", ""))
end

-- 1. 除零
out[#out+1] = err(function() return 1 // 0 end)
out[#out+1] = err(function() return 1 % 0 end)
out[#out+1] = err(function() local z = 0; return 7 // z end)
out[#out+1] = err(function() local z = 0; return 7 % z end)

-- 2. MIN // -1 溢出（结果回绕成 MIN，不报错）
out[#out+1] = tostring(math.mininteger // -1)
out[#out+1] = tostring(math.mininteger % -1)
out[#out+1] = tostring(math.mininteger // 1)
out[#out+1] = tostring(math.mininteger % 1)
out[#out+1] = tostring(math.maxinteger // -1)
out[#out+1] = tostring(math.maxinteger % -1)

-- 3. 负数取整方向（floor 而非 trunc）
out[#out+1] = tostring(5 // -2) .. "," .. tostring(5 % -2)
out[#out+1] = tostring(-5 // 2) .. "," .. tostring(-5 % 2)
out[#out+1] = tostring(-5 // -2) .. "," .. tostring(-5 % -2)
out[#out+1] = tostring(-6 // 3) .. "," .. tostring(-6 % 3)

-- 4. 常量形式（OP_IDIVK / OP_MODK）
local function kform(x)
    return x // 3, x % 3
end
out[#out+1] = table.concat({kform(10)}, ",")
out[#out+1] = table.concat({kform(-10)}, ",")

-- 5. 浮点除零
out[#out+1] = tostring(1.0 // 0.0)
out[#out+1] = tostring(-1.0 // 0.0)
out[#out+1] = tostring(0.0 // 0.0)
out[#out+1] = tostring(1.0 % 0.0)

-- 6. 混合类型走浮点
out[#out+1] = tostring(7 // 2.0)
out[#out+1] = tostring(7.0 % 2)
out[#out+1] = tostring(-7.5 // 2)
out[#out+1] = tostring(-7.5 % 2)

-- 7. 浮点取模：必须用非常量，否则会被编译期常量折叠（折叠后直接算对，测不到发射器）
local v = -7.5
out[#out+1] = tostring(v % 2) .. "," .. tostring(v // 2)
out[#out+1] = tostring(7.5 % -2) .. "," .. tostring(7.5 // -2)
out[#out+1] = tostring(v % 2.5) .. "," .. tostring(v // 2.5)
out[#out+1] = tostring(v % -2.5)
local w = 7.5
out[#out+1] = tostring(w % 2) .. "," .. tostring(w % 4) .. "," .. tostring(w % 0.5)

-- 8. 非数值走元方法
local mt = {__mod = function(a, b) return "mod" end}
out[#out+1] = (setmetatable({}, mt) % 2)
out[#out+1] = err(function() return {} // 2 end)

print(table.concat(out, "|"))
