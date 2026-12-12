local ok, e = pcall(function() error("X") end)
print("err_pos", ok, type(e), tostring(e):find(":%d+:") ~= nil)
local ok2, e2 = pcall(function() error("X", 0) end)
print("err_level0", ok2, tostring(e2) == "X")
