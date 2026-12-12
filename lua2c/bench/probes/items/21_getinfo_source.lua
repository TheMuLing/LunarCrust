local function f() return 1 end
local i = debug.getinfo(f, "S")
print("source_is_c", i.source == "=[C]")
print("short_src", i.short_src)
