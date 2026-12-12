-- crash.lua: 在已知行号调用必然崩溃的 C 函数
local out = {}
out[#out + 1] = "before"
print(table.concat(out, ","))
boom()                 -- ← 第 5 行，崩溃应定位到这里
print("unreachable")
