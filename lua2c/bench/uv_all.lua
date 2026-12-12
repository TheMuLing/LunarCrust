-- upvalue Cell 装箱综合回归：覆盖真实项目里出现过的闭包模式
local out = {}

-- 1. 自递归局部函数（先声明后赋值，7/15 项目的共同根因）
local function fact(n)
  if n <= 1 then return 1 end
  return n * fact(n - 1)
end
out[#out + 1] = "rec=" .. fact(5)

-- 2. 互递归（两个槽位互相捕获）
local isodd, iseven
function isodd(n) if n == 0 then return false end return iseven(n - 1) end
function iseven(n) if n == 0 then return true end return isodd(n - 1) end
out[#out + 1] = "mutual=" .. tostring(isodd(7)) .. "," .. tostring(iseven(7))

-- 3. 模块表模式（M 被多个闭包捕获 + 闭包内写 M 的字段）
local M = {}
function M.init() M.ready = true; M.n = 0 end
function M.bump() M.n = M.n + 1 end
M.init(); M.bump(); M.bump()
out[#out + 1] = "module=" .. tostring(M.ready) .. "," .. M.n

-- 4. 计数器工厂（同一 upvalue 被多个闭包共享）
local function counter()
  local c = 0
  return function() c = c + 1; return c end,
         function() return c end
end
local inc, get = counter()
inc(); inc(); inc()
out[#out + 1] = "shared=" .. get()

-- 5. 三层嵌套捕获（upvalue 的 upvalue，instack=0 链）
local function lvl1()
  local a = 1
  return function()
    local b = 10
    return function()
      local c = 100
      return function() a = a + 1; b = b + 1; return a + b + c end
    end
  end
end
local g4 = lvl1()()()
out[#out + 1] = "nested=" .. g4() .. "," .. g4()

-- 6. 循环变量捕获（每轮新建闭包）
local sum = 0
local acc = {}
for i = 1, 5 do
  acc[i] = function() return i * i end
end
for i = 1, 5 do sum = sum + acc[i]() end
out[#out + 1] = "loopcap=" .. sum

-- 7. upvalue 存 GC 对象（表/字符串），配合 GC 压力验证写屏障
local slot = nil
local function setslot(v) slot = v end
local function getslot() return slot end
for i = 1, 200 do
  setslot({ i = i, s = string.rep("x", 50) })
  if i % 20 == 0 then collectgarbage("step") end
end
collectgarbage("collect")
local ok = getslot()
out[#out + 1] = "gcobj=" .. tostring(ok ~= nil and ok.i == 200 and #ok.s == 50)

-- 8. 字符串 upvalue 反复改写 + 全量 GC
local str = "a"
local function app() str = str .. "b" end
for _ = 1, 5 do app(); collectgarbage("collect") end
out[#out + 1] = "str=" .. str .. "(" .. #str .. ")"

-- 9. 浮点 / 整数 upvalue 混写
local num = 1
local function addf(x) num = num + x end
addf(2.5)
out[#out + 1] = "num=" .. num

-- 10. pcall 包住捕获闭包（含错误路径）
local boom = nil
local function mkboom()
  local err = "E42"
  boom = function(flag)
    if flag then error(err) end
    return "noerr"
  end
end
mkboom()
local a1 = pcall(boom, false)
local a2, a3 = pcall(boom, true)
out[#out + 1] = "pcall=" .. tostring(a1) .. "," .. tostring(a2) .. "," .. tostring(a3)

-- 11. 变参函数 + upvalue
local function vararg_sum(...)
  local acc2 = 0
  local args = { ... }
  return function()
    for _, v in ipairs(args) do acc2 = acc2 + v end
    return acc2
  end
end
out[#out + 1] = "vararg=" .. vararg_sum(1, 2, 3, 4)()

-- 12. 闭包作为表字段 + 元表 __index
local base = { greet = function() return "hi" end }
local obj = setmetatable({}, { __index = base })
out[#out + 1] = "meta=" .. obj.greet()

for _, v in ipairs(out) do print(v) end
return #out
