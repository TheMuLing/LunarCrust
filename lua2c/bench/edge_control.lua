-- 边缘控制流/语义专项：状态机平坦化、块洗牌后必须与解释器一致。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- 数值 for 边界 / 负步长 / 浮点步长
do
    local c = 0
    for _ = math.maxinteger - 2, math.maxinteger do c = c + 1 end
    p("for_maxint", c)
    local seq = {}
    for i = 5, 1, -2 do seq[#seq + 1] = i end
    p("for_neg", table.concat(seq, ","))
    local cs = 0
    for i = 1, 2, 0.5 do cs = cs + 1 end
    p("for_float", cs)
end

-- goto continue / 嵌套 break
do
    local sum = 0
    for i = 1, 10 do
        if i % 2 == 0 then goto continue end
        sum = sum + i
        ::continue::
    end
    p("goto_sum", sum)
    local s2 = 0
    for i = 1, 5 do
        for j = 1, 5 do
            if j == 3 then break end
            if i == 4 then goto out2 end
            s2 = s2 + i * j
        end
    end
    ::out2::
    p("nested_break", s2)
end

-- repeat-until / while
do
    local n, acc = 0, 0
    repeat
        n = n + 1
        acc = acc + n
    until n >= 4
    p("repeat", acc)
    local m, w = 1, 0
    while m <= 64 do
        w = w + m
        m = m * 2
    end
    p("while", w)
end

-- 多值返回 / varargs / pack / unpack
do
    local function va(...) return select("#", ...), select(2, ...) end
    p("vararg", va(10, 20, 30))
    local pk = table.pack(1, nil, 3)
    p("pack", pk.n, tostring(pk[1]), tostring(pk[2]), tostring(pk[3]))
    p("unpack", table.unpack({ 7, 8, 9 }))
    local function mr() return 1, 2, 3 end
    local a, b, c = mr()
    p("multi", a, b, c)
end

-- 整数除法/取模 负数语义、位运算
p("idiv", 7 // 2, -7 // 2, 7 // -2, -7 // -2)
p("mod", 7 % 2, -7 % 2, 7 % -2, -7 % -2)
p("bit", 0xF0 | 0x0F, 0xFF & 0x3C, 1 << 4, 256 >> 2, 5 ~ 3, ~0)
p("coerce", "10" + 5, "3" * "4", 10 .. 20)
p("len", #({ 1, 2, 3 }), #{})

-- 元方法全家桶
do
    local mt = {}
    mt.__index = function(_, k) return "idx:" .. k end
    mt.__newindex = function(t, k, v) rawset(t, k, v * 2) end
    mt.__call = function(_, x) return x + 1 end
    mt.__add = function() return 100 end
    mt.__unm = function() return 999 end
    mt.__len = function() return 7 end
    mt.__concat = function() return "CC" end
    mt.__tostring = function() return "OBJ" end
    mt.__eq = function() return true end
    mt.__lt = function() return false end
    mt.__le = function() return true end
    local o = setmetatable({}, mt)
    p("mm_index", o.foo)
    o.x = 5
    p("mm_newindex", rawget(o, "x"))
    p("mm_call", o(41))
    p("mm_arith", o + o, -o, #o, o .. "z", tostring(o))
    p("mm_cmp", o == setmetatable({}, mt), o < o, o <= o)
    local mp = {
        __pairs = function()
            local i = 0
            return function()
                i = i + 1
                if i <= 3 then return i, i * 10 end
            end
        end,
    }
    local keys = {}
    for k in pairs(setmetatable({}, mp)) do keys[#keys + 1] = k end
    p("mm_pairs", table.concat(keys, ","))
end

-- 字符串处理
do
    local s2, n2 = ("a1b2c3"):gsub("%d", "#")
    p("gsub", s2, n2)
    local parts = {}
    for w in ("a,b,c"):gmatch("[^,]+") do parts[#parts + 1] = w end
    p("gmatch", table.concat(parts, "|"))
    p("fmt", string.format("%d|%5.2f|%s", 42, 3.14159, "hi"))
end

-- 排序（自定义比较器）
do
    local arr = { 5, 2, 9, 1, 7, 3 }
    table.sort(arr, function(x, y) return x > y end)
    p("sort", table.concat(arr, ","))
end

-- 错误处理
do
    local ok, r = xpcall(function() error("E") end, function(m) return "H:" .. tostring(m):match("E") end)
    p("xpcall", ok, r)
    local ok2, r2 = pcall(function() return nil + 1 end)
    p("pcall_err", ok2, type(r2))
end

-- 深控制流平坦化压力：多层分支 + 循环 + 函数调用
do
    local function classify(x)
        if x < 0 then
            return "neg"
        elseif x == 0 then
            return "zero"
        elseif x < 10 then
            return "small"
        elseif x < 100 then
            return "mid"
        else
            return "big"
        end
    end
    local buckets = {}
    for i = -2, 120, 7 do
        local b = classify(i)
        buckets[b] = (buckets[b] or 0) + 1
    end
    local names = { "neg", "zero", "small", "mid", "big" }
    local parts = {}
    for _, nm in ipairs(names) do parts[#parts + 1] = nm .. "=" .. tostring(buckets[nm] or 0) end
    p("classify", table.concat(parts, ","))
    local tot = 0
    for i = 1, 50 do
        for j = 1, 50 do
            if (i + j) % 3 == 0 then
                tot = tot + i * j
            elseif (i * j) % 5 == 0 then
                tot = tot + 1
            end
        end
    end
    p("deepsum", tot)
end

for i = 1, #out do print(out[i]) end
