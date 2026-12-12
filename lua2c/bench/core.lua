-- core.lua: 覆盖算术 / 比较 / 跳转 / 表 / 字符串 / 全局访问
local t = {10, 20, 30}

local sum = 0
local i = 1
while i <= 3 do
    sum = sum + t[i]
    i = i + 1
end

local f = 1.5
local g = 2.5
local h = f * g - 1.0

local s = "a" .. "b" .. "c"

local r = {}
r.x = sum
r.y = h
r[1] = s

return r.x, r.y, r[1], sum
