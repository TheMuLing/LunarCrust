local ok, e = pcall(function() assert(false, "boom") end)
print("assert_ok", ok)
print("assert_has_pos", tostring(e):find(":%d+:") ~= nil)
