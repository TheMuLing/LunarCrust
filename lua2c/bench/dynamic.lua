-- 运行期动态代码：验证 AOT 产物里是否仍依赖 Lua 编译器/解释器（兜底能力的真实边界）。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- 1. 运行期编译并执行字符串
local f, err = load("return 1 + 2")
p("load_simple", type(f), f and f(), err == nil)

-- 2. 语法错误路径
local g, e2 = load("return +")
p("load_syntaxerr", g == nil, type(e2))

-- 3. 带参数与自定义环境
local h = load("local a, b = ...; return a * b + y", "chunk", "t", { y = 100 })
p("load_vararg_env", h(6, 7))

-- 4. 运行期编译出「带循环的函数」并执行（真正走 luaV_execute）
local maker = load("return function(x) local s = 0 for i = 1, x do s = s + i end return s end")
local fn = maker()
p("dyn_exec", type(fn), fn and fn(10))

-- 5. 字节码 dump + load 往返（走 luaU_dump / luaU_undump）
--    用「运行期拼接」的源串，确保不被构建期常量 load 转译（转译后是 C 闭包，
--    无法 dump —— 那是 AOT 不可逆的固有结果，见第 6 条）。
local suffix = ""
local dyn = load("return function(x) return x * 2 + 1 end" .. suffix)()
local dumped = string.dump(dyn)
local restored, e3 = load(dumped)
p("dump_load", type(dumped), restored ~= nil, restored and restored(20), e3 and type(e3) or "nil")

-- 6. 对 AOT 函数做 string.dump：预期失败（AOT 函数是 C 闭包，三档一致）
local function aotfn(x) return x + 1 end
local ok, e4 = pcall(string.dump, aotfn)
p("dump_aot_fn", ok, ok and "ok" or (tostring(e4):find("unable to dump") ~= nil))

for i = 1, #out do print(out[i]) end
