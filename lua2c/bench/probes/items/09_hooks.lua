local lines, counts = 0, 0
local function w(n) local s = 0; for i = 1, n do s = s + i end; return s end
debug.sethook(function() lines = lines + 1 end, "l")
w(20)
debug.sethook()
debug.sethook(function() counts = counts + 1 end, "", 1000)
w(2000)
debug.sethook()
print("hook_line", lines > 0)
print("hook_count", counts > 0)
