-- weak.lua: 弱表 + 字符串内部化 + 外部字符串 + userdata + 闭包
-- 目标：覆盖所有「柔性数组成员进入 FORTIFY 检查函数」的路径，
--       任何一处 __builtin_object_size 被推导为 1 都会在这里 SIGABRT。
local out = {}
local function say(s) out[#out + 1] = s end

-- 1. 四种 __mode 都要能建表并通过一次 GC
for _, mode in ipairs{"k", "v", "kv", "s", "ks", "vs", ""} do
    local t = setmetatable({}, {__mode = mode})
    t[1] = "one"
    t["two"] = 2
    collectgarbage()
    say(("mode=%-2s  keep=%s"):format(mode, tostring(t[1] == "one")))
end

-- 2. 弱键表：对象被回收后键消失（只断言不崩、且弱键语义成立）
do
    local t = setmetatable({}, {__mode = "k"})
    local k = {}
    t[k] = "v"
    k = nil
    collectgarbage()
    collectgarbage()
    local n = 0
    for _ in pairs(t) do n = n + 1 end
    say("weak-key collected=" .. tostring(n == 0))
end

-- 3. 弱值表
do
    local t = setmetatable({}, {__mode = "v"})
    t.a = {}
    collectgarbage()
    collectgarbage()
    say("weak-value collected=" .. tostring(t.a == nil))
end

-- 4. 短字符串内部化：各长度都走 internshrstr 的 memcmp/memcpy
do
    local ok = true
    for len = 0, 48 do
        local s = string.rep("x", len)
        for _ = 1, 3 do
            local t = string.rep("x", len)
            if t ~= s then ok = false end
        end
        if #s ~= len then ok = false end
    end
    say("intern 0..48 = " .. tostring(ok))
end

-- 5. 长字符串（> 40，走 lngstr 分配）
do
    local s = string.rep("abcdefghij", 10)     -- 100 字节
    say("longstr len=" .. #s .. " sub=" .. s:sub(1, 5))
end

-- 6. memchr 路径：find / gsub / format / rep / gmatch
do
    say("find      = " .. tostring(("hello world"):find("wor")))
    say("find-p    = " .. tostring(("a.b.c"):find(".", 1, true)))
    say("gsub      = " .. tostring(("a,b,c"):gsub(",", "-")))
    say("format    = " .. ("%s-%d"):format("x", 42))
    say("rep       = " .. ("ab"):rep(3))
    local cnt = 0
    for _ in ("a1b2c3"):gmatch("%a") do cnt = cnt + 1 end
    say("gmatch    = " .. cnt)
    say("match     = " .. tostring(("k=v"):match("(%w+)=(%w+)")))
end

-- 7. userdata（Udata.uv[1] 柔性成员）；Lua 5.5 已移除 newproxy，用 io 句柄
do
    local ok, u = pcall(function() return io.stdout end)
    say("userdata  = " .. tostring(ok and type(u) == "userdata"))
end

-- 8. 闭包 + upvalue（CClosure.upvalue[1] / LClosure.upvals[1]）
do
    local acc = 0
    local function inc(n) acc = acc + n; return acc end
    local fns = {}
    for i = 1, 12 do
        fns[i] = function() return inc(i) end
    end
    local sum = 0
    for i = 1, 12 do sum = sum + fns[i]() end
    say("closures  = " .. tostring(sum))
end

-- 9. 表 resizing + 元表 __mode 在 resize 后仍生效
do
    local t = setmetatable({}, {__mode = "kv"})
    for i = 1, 200 do t[i] = i * 2 end
    collectgarbage()
    say("resize    = " .. tostring(t[200]))
end

-- 10. 字符串作为表键（luaH_getstr 走 memcmp 快路径）
do
    local t = {}
    for i = 1, 100 do t["k" .. i] = i end
    local ok = true
    for i = 1, 100 do if t["k" .. i] ~= i then ok = false end end
    say("strkey    = " .. tostring(ok))
end

print(table.concat(out, "\n"))
return #out
