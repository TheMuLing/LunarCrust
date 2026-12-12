local function f() return 1 end
print("getfenv_exists", type(getfenv))
local ok, env = pcall(getfenv, f)
print("getfenv_fn", ok, type(env))
