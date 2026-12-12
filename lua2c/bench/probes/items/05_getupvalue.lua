local up = 5
local function f() return up end
local n, v = debug.getupvalue(f, 1)
print("getupvalue", tostring(n), type(v))
