-- to-be-closed（<close>）语义：作用域结束 / break / error / goto 跳出 时的 __close 触发与顺序。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- LIFO 顺序
do
    local log = {}
    local function mk(n) return setmetatable({}, { __close = function() log[#log + 1] = n end }) end
    do
        local a <close> = mk("a")
        local b <close> = mk("b")
    end
    p("close_lifo", table.concat(log, ","))
end

-- break 提前退出
do
    local log = {}
    local function mk(n) return setmetatable({}, { __close = function() log[#log + 1] = n end }) end
    for i = 1, 3 do
        local x <close> = mk("i" .. i)
        if i == 2 then break end
    end
    p("close_break", table.concat(log, ","))
end

-- error 触发（pcall 捕获）
do
    local n = 0
    local ok = pcall(function()
        local x <close> = setmetatable({}, { __close = function() n = n + 1 end })
        error("boom")
    end)
    p("close_error", ok, n)
end

-- goto 跳出作用域
do
    local log = {}
    do
        local x <close> = setmetatable({}, { __close = function() log[#log + 1] = "g" end })
        goto done
    end
    ::done::
    p("close_goto", table.concat(log, ","))
end

for i = 1, #out do print(out[i]) end
