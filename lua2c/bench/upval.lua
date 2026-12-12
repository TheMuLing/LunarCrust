-- 最小复现：先声明后赋值的 upvalue
local f
local function g() return f() end
f = function() return 42 end
print("upval-before-assign:", g())

-- 对照：直接初始化
local h = function() return 7 end
local function k() return h() end
print("upval-direct:", k())
return g()
