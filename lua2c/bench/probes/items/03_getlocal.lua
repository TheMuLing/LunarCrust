local function f(a, b)
    local name = debug.getlocal(1, 1)   -- 直接调用，level 1 = f 自身
    return tostring(name)
end
print("getlocal1", f(10, 20))
