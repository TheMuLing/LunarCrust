-- mret.lua: 多返回值调用（C==0，即 LUA_MULTRET）在循环里的栈行为。
-- lua_callk 末尾的 adjustresults 会把 ci->top 抬到结果末尾，
-- AOT 侧若不复位，循环里每轮都会再抬一次，最终栈溢出。
local function g() return 1, 2, 3 end
local total = 0
local function run()
  local acc = 0
  local cap = function() return acc end   -- 制造被捕获槽位，逼出慢路径
  for i = 1, 400000 do
    local t = {g()}
    acc = acc + #t + cap()
  end
  return acc
end
total = run()
print("mret=" .. total)
print("mret2=" .. select("#", g()))

-- B == 0 且 C == 0（`f(...)` 的多返回值形态）
local function id(...) return ... end
local function h(...)
  local t = {id(...)}
  local s = 0
  for _, v in ipairs(t) do s = s + v end
  return s
end
print("mret3=" .. h(1, 2, 3, 4))
