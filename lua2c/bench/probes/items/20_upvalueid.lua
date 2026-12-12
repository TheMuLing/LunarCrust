local x = 1
local function f() return x end
local function g() return x end
local id1 = debug.upvalueid(f, 1)
local id2 = debug.upvalueid(g, 1)
print("upvalueid_type", type(id1))
print("upvalueid_same", id1 == id2)
