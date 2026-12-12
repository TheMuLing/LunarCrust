local function inner() return debug.traceback("TB") end
local function outer() return inner() end
local tb = outer()
print("tb_has_stack", tb:find("stack traceback") ~= nil)
print("tb_has_line", tb:find(":%d+:") ~= nil)
