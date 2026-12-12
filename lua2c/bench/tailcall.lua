-- 尾调用栈：AOT 不省栈，测出实际可承受深度
local function count(n, acc)
    if n == 0 then return acc end
    return count(n - 1, acc + 1)
end

local function attempt(n)
    return pcall(function() return count(n, 0) end)
end

-- 二分找上限
local lo, hi = 1, 400000
while lo < hi do
    local mid = (lo + hi + 1) // 2
    local ok = attempt(mid)
    if ok then lo = mid else hi = mid - 1 end
end
print("max_tail_depth=" .. lo)

-- 互递归尾调用
local function even(n) if n == 0 then return true end return odd(n - 1) end
function odd(n) if n == 0 then return false end return even(n - 1) end
local ok2, r2 = pcall(function() return even(lo) end)
print("mutual=" .. tostring(ok2) .. ":" .. tostring(r2))
