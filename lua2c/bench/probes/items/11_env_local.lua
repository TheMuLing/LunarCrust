local env = { x = 7 }
local function f()
    local _ENV = env
    return x
end
print("env_local", f())
