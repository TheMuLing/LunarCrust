-- coro.lua: 协程 yield 状态机全覆盖
-- 覆盖点：OP_CALL 续体、双向传值、wrap、泛型 for 内 yield（TFORCALL）、
--         尾调用内 yield（TAILCALL）、变参 + 协程、pcall + 协程、嵌套协程

-- 1. 最小复现（OP_CALL 续体）
local co = coroutine.create(function() coroutine.yield(42); return 99 end)
print(coroutine.resume(co))
print(coroutine.resume(co))
print(coroutine.status(co))

-- 2. 双向传值 + 多次 yield
local co2 = coroutine.create(function(a)
  local b = coroutine.yield(a + 1)
  local c = coroutine.yield(b * 2)
  return c + 100
end)
print(coroutine.resume(co2, 10))
print(coroutine.resume(co2, 5))
print(coroutine.resume(co2, 7))

-- 3. wrap：结果不带 true 前缀
local gen = coroutine.wrap(function() for i = 1, 3 do coroutine.yield(i) end end)
print(gen(), gen(), gen())

-- 4. 泛型 for 内部 yield（OP_TFORCALL / OP_TFORLOOP 续体）
local co3 = coroutine.create(function()
  local acc = 0
  for _, v in ipairs{1, 2, 3} do
    acc = acc + v
    coroutine.yield(acc)
  end
  return "done:" .. acc
end)
print(coroutine.resume(co3))
print(coroutine.resume(co3))
print(coroutine.resume(co3))
print(coroutine.resume(co3))

-- 5. 尾调用内部 yield（OP_TAILCALL 续体）
local function inner() coroutine.yield("tail"); return "tail-ret" end
local co4 = coroutine.create(function() return inner() end)
print(coroutine.resume(co4))
print(coroutine.resume(co4))

-- 6. 变参 + 协程
local function sum(...)
  local s = 0
  for _, v in ipairs{...} do s = s + v end
  return s
end
local co5 = coroutine.create(function(...)
  local t = sum(...)
  coroutine.yield(t)
  return t * 2
end)
print(coroutine.resume(co5, 1, 2, 3, 4))
print(coroutine.resume(co5))

-- 7. 协程内 pcall 捕获错误后继续 yield
local co6 = coroutine.create(function()
  local ok = pcall(function() error("boom") end)
  coroutine.yield(ok)
  return "after"
end)
print(coroutine.resume(co6))
print(coroutine.resume(co6))

-- 8. 嵌套协程
local co7 = coroutine.create(function()
  local co8 = coroutine.create(function() coroutine.yield("inner") end)
  print(coroutine.resume(co8))
  coroutine.yield("outer")
end)
print(coroutine.resume(co7))
print(coroutine.resume(co7))
