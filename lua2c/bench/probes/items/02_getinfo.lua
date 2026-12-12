local function f(a, b) return a + b end
local i = debug.getinfo(f, "Snu")
print("getinfo", i.what, i.linedefined >= 0, i.nparams, i.isvararg, i.nups)
print("currentline", debug.getinfo(1, "l").currentline)
