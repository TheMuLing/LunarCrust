local calls = 0
local function f() return 1 end
debug.sethook(function() calls = calls + 1 end, "c")
f(); f()
debug.sethook()
print("hook_call_fired", calls > 0)
