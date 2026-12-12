-- 栈深度语义等价：AOT 与解释器必须逐字节一致
-- 深度全部落在两边共同安全区内（AOT 断点 ~24,500，解释器 ~1,000,000）
-- 真正的断点扫描见 bench/depth_scan.lua —— 两边必然分歧，故不进 diff 回归
--
-- 覆盖 8 种形态：非尾递归 / 尾递归 / 互递归 / 语句位置递归 /
--               尾调用多返回值 / 嵌套 pcall / __index 代理链 / 链表
local out = {}

local function chk(tag, f)
    local ok, e = pcall(f)
    if ok then
        out[#out+1] = tag .. "=OK"
    else
        out[#out+1] = tag .. "=" .. tostring(e):gsub("^.-:%d+: ", "")
    end
end

local function each(list, tag, f)
    for _, n in ipairs(list) do
        chk(tag .. "(" .. n .. ")", function() return f(n) end)
    end
end

-- 1. 普通（非尾）递归
local function rec(n) if n == 0 then return 0 end return 1 + rec(n - 1) end
each({100, 480, 490, 495, 496, 497, 498, 499, 500, 510, 1000}, "rec", rec)

-- 2. 尾递归
local function tail(n) if n == 0 then return 0 end return tail(n - 1) end
each({100, 400, 490, 495, 498, 499, 500, 1000, 5000}, "tail", tail)

-- 3. 互递归（两个函数交替，状态机典型写法）
local a, b
function a(n) if n == 0 then return 0 end return 1 + b(n - 1) end
function b(n) if n == 0 then return 0 end return 1 + a(n - 1) end
each({100, 490, 498, 500}, "mut", a)

-- 4. 语句位置递归（不是 return walk(...)，树遍历 / 递归下降解析器写法）
local depth = 0
local function walk(n)
    if n == 0 then return end
    depth = depth + 1
    walk(n - 1)
end
each({100, 400, 499, 500, 1000}, "walk", walk)

-- 5. 尾调用带多返回值
local function t3(n) if n == 0 then return 1, 2, 3 end return t3(n - 1) end
for _, n in ipairs({400, 480, 1000}) do
    local x, y, z = t3(n)
    out[#out+1] = string.format("t3(%d)=%s,%s,%s", n, tostring(x), tostring(y), tostring(z))
end

-- 6. 嵌套 pcall（pcall 是 C 函数，吃 nCcalls —— 解释器上限就是 500，故封顶 490）
local function np(n)
    if n == 0 then return 0 end
    local ok = pcall(np, n - 1)
    if not ok then error("inner") end
    return 0
end
each({100, 200, 300, 400, 490}, "pcall", np)

-- 7. __index 代理链（元方法走 luaT_callTM，同样是 C 调用，封顶 490）
local function idxchain(n)
    local t = setmetatable({}, {__index = function() return 0 end})
    for _ = 1, n do
        local prev = t
        t = setmetatable({}, {__index = function(_, k) return prev[k] end})
    end
    return t.missing
end
each({100, 200, 300, 400, 490}, "idx", idxchain)

-- 8. 真实场景：600 节点单向链表求长
local function listlen(node)
    if not node then return 0 end
    return 1 + listlen(node.next)
end
local head
for _ = 1, 600 do head = {next = head} end
chk("list(600)", function() return listlen(head) end)

print(table.concat(out, "\n"))
