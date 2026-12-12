-- string.dump 行为探针（用于说明，不进回归判定）。只打印 ok/类型/归一化说明，
-- 不打印二进制字节码本体。
local function rep(tag, ok, v)
    local kind = type(v)
    local note = ""
    if kind == "string" then
        note = (v:find("unable to dump") and "unable-to-dump") or ("len=" .. #v)
    elseif kind == "number" then
        note = "n=" .. tostring(v)
    elseif kind == "boolean" then
        note = tostring(v)
    end
    print(tag, ok, kind, note)
end
local function chk(tag, f)
    local ok, v = pcall(f)
    rep(tag, ok, v)
end

-- 1) AOT 编译出的函数（C 闭包）
local function aotfn(x) return x + 1 end
chk("dump_aot_fn", function() return string.dump(aotfn) end)

-- 2) C 函数
chk("dump_c_fn", function() return string.dump(print) end)

-- 3) 运行期 load 出的真实 Lua 闭包（动态串，避免被构建期转译）
local suffix = ""
local dyn = load("return function(x) return x * 2 end" .. suffix)()
chk("dump_dyn_fn", function() return #string.dump(dyn) end)
chk("dump_dyn_strip", function() return #string.dump(dyn, true) end)
local d = string.dump(dyn)
chk("load_bytecode", function() return load(d)(21) end)

-- 4) 带 upvalue 的运行期闭包：dump 不保存 upvalue 值
local g = load("local up = ...; return function(x) return x + up end" .. suffix)(100)
chk("dump_upval_fn", function() return #string.dump(g) end)
chk("call_restored_upval", function() return load(string.dump(g))(1) end)

-- 5) 常量 load：low 档是 Lua 闭包（可 dump），medium/high 已构建期转译成 C 闭包
local cl = load("return 5")
chk("dump_constload_fn", function() return #string.dump(cl) end)
