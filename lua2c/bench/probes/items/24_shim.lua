-- AOT 兼容垫片验收（直接验证 AOT 产物语义，不依赖与解释器逐行比对）
local function mk()
    local up = 5
    return function() return up end, function() return up end
end
local f, g = mk()

local n, v = debug.getupvalue(f, 1)
print("gu", tostring(n), type(v), v)

print("su", debug.setupvalue(f, 1, 99), f())

print("uid_same", debug.upvalueid(f, 1) == debug.upvalueid(g, 1))

local function reader() return XXX end
setfenv(reader, { XXX = 123 })
print("setfenv_read", reader())
print("getfenv_type", type(getfenv(reader)))

-- setupvalue 后调用不崩（A2 关键点）
print("no_crash", true)

-- 无 _ENV 的函数 setfenv 应报可捕获错误
local function noenv() return 1 end
print("setfenv_noenv_ok", (pcall(setfenv, noenv, {})))
