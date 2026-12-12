local ok, tb = xpcall(function() error("E") end, function(m) return debug.traceback(m) end)
print("traceback", ok, tostring(tb):find("stack traceback") ~= nil)
