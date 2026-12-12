-- harness.lua: 原 Lua 侧的对照执行器（与 runner 输出格式严格一致）
--
-- runner 用 lua_pcall 执行 luaopen_app 并打印「results: N」+ 每个返回值；
-- 这里用同样的 pcall + 展开，保证 diff 只反映真正的语义偏差。
local stub   = arg[1]
local target = arg[2]

dofile(stub)

local f = assert(loadfile(target))
local r = { pcall(f) }
local n = #r - 1
print("results: " .. n)
for i = 2, #r do
    print("  [" .. (i - 1) .. "] " .. tostring(r[i]))
end
