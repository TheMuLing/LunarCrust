-- 常量混淆边界用例：整数/浮点/字符串的各种极端值。
-- 目的：验证 medium 档把常量改写成随机算术表达式后，运行期还原值与 low 档逐位一致。
local out = {}
local function p(...) out[#out + 1] = table.concat({...}, "\t") end

p("int", 0, 1, -1, 42, -42, 1000000)
p("hex", 0x7fffffffffffffff, 0xffffffffffffffff, 0x0000000000000001, 0xdeadbeefcafebabe)
p("minmax", math.maxinteger, math.mininteger)
p("bigmul", 3037000499 * 3037000499)
p("shift", 1 << 62, (1 << 63), (1 << 63) >> 1)
p("float", 0.0, -0.0, 0.1, 1 / 3, 123.456, 1e308, 1e-308, 2.5, -2.5)
p("fbits", string.format("%a", 0.1), string.format("%a", 1 / 3), string.format("%a", 1e308))

local function sbytes(s)
    local t = {}
    for i = 1, #s do t[#t + 1] = string.format("%02x", string.byte(s, i)) end
    return #s .. ":" .. table.concat(t)
end

p("s_empty", sbytes(""))
p("s1", sbytes("a"))
p("s8", sbytes("12345678"))
p("s9", sbytes("123456789"))
p("s17", sbytes("abcdefghijklmnopq"))
p("s_esc", sbytes("a\"b\\c\td\ne"))
p("s_nul", sbytes("A\0B\0C"))
p("s_utf8", sbytes("PLATFORM🐝"))
p("s_long", sbytes(string.rep("xyz", 100)))

-- 运行期参与运算，确保常量确实被取用而非仅编译期折叠
local acc = 0
for i = 1, 25 do acc = acc + i * 1000000007 end
p("acc", acc)

for i = 1, #out do print(out[i]) end
