-- 常量 load 构建期转译 vs 动态 load 运行期回退（VM 必须仍在产物里）。
-- 断言与解释器完全一致：AOT 的常量 load 结果（C 闭包）行为必须等同 Lua 闭包。
local out = {}
local function p(...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    out[#out + 1] = table.concat(t, "\t")
end

-- 1. 纯常量 load（构建期转译目标）
local f = load("return 1+2")
p("const_load", type(f), f())

-- 2. 常量 load 出「带循环的函数」并执行（验证转译后的语义）
local mk = load("return function(x) local s=0 for i=1,x do s=s+i end return s end")
local fn = mk()
p("const_fn", type(fn), fn(10))

-- 3. 常量串 + chunkname（CALL B==3 形状）
local g = load("return 1/0 == 1/0", "mychunk")
p("const_name", type(g), g())

-- 4. 带 env 的常量 load（v1 不拦截 → 运行期 VM 回退）
local h = load("return y", "c", "t", { y = 42 })
p("const_env", h())

-- 5. 动态串（回退 VM）
local src = "return " .. tostring(6 * 7)
local d = load(src)
p("dyn_load", d())

-- 6. 语法错误常量（构建期编译失败 → 回退运行期 load：nil+err，消息一致）
local bad, err = load("return +")
p("bad_load", bad == nil, type(err))

-- 7. loadstring 兼容别名（若存在）
if loadstring then
    local l2 = loadstring("return 5")
    p("loadstring", type(l2), l2 and l2())
else
    p("loadstring", "absent")
end

-- 8. 转译出的函数可重复调用
p("reuse", fn(4), fn(5))

for i = 1, #out do print(out[i]) end
