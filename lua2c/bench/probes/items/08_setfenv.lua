local function f() return 1 end
print("setfenv", (pcall(setfenv, f, {})))
