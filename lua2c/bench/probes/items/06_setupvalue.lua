local up = 5
local function f() return up end
print("setupvalue", (pcall(debug.setupvalue, f, 1, 99)))
