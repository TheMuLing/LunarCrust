local function f()
    local a = 1
    debug.setlocal(1, 1, 99)
    return a
end
print("setlocal1", f())
