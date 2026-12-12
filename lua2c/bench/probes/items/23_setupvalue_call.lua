local up = 5
local function f() return up end
local ok = pcall(debug.setupvalue, f, 1, 99)
local ok2, v = pcall(f)
print("setup_then_call", ok, ok2, type(v))
