local function f() return 1 end
print("dump_static", (pcall(string.dump, f)))
