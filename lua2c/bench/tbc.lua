-- to-be-closed 变量回归：对齐 lvm.c 的 OP_TBC / OP_CLOSE / OP_RETURN(k)
-- 每个用例独立成函数：槽位复用会让 TBC 槽与其它用例的 Cell 装箱撞车
-- （见 PROGRESS.md §六 的已知限制）
local out = {}

-- 1. 块结束时关闭
local function case1()
    local log = {}
    do
        local x <close> = setmetatable({}, {__close = function() log[#log+1] = "closed1" end})
        log[#log+1] = "body1"
    end
    return table.concat(log, ",")
end
out[#out+1] = case1()

-- 2. 函数返回时关闭（OP_RETURN 的 k 位）
local function case2()
    local log = {}
    local function f()
        local y <close> = setmetatable({}, {__close = function() log[#log+1] = "closed2" end})
        log[#log+1] = "body2"
        return "ret"
    end
    return f() .. ":" .. table.concat(log, ",")
end
out[#out+1] = case2()

-- 3. nil 值不注册
local function case3()
    local log = {}
    do
        local z <close> = nil
        log[#log+1] = "body3"
    end
    return table.concat(log, ",")
end
out[#out+1] = case3()

-- 4. 多个 TBC 逆序关闭
local function case4()
    local log = {}
    do
        local a <close> = setmetatable({}, {__close = function() log[#log+1] = "a" end})
        local b <close> = setmetatable({}, {__close = function() log[#log+1] = "b" end})
        log[#log+1] = "body"
    end
    return table.concat(log, ",")
end
out[#out+1] = case4()

-- 5. __close 收到错误对象（正常退出时为 nil）
local function case5()
    local got = "sentinel"
    do
        local w <close> = setmetatable({}, {__close = function(_, e) got = tostring(e) end})
    end
    return got
end
out[#out+1] = case5()

-- 6. 非 nil 的普通值（数字）必须报「non-closable」
local function case6()
    local ok, err = pcall(function()
        local n <close> = 42
        return n
    end)
    return tostring(ok) .. ":" .. tostring(err ~= nil)
end
out[#out+1] = case6()

print(table.concat(out, "|"))
