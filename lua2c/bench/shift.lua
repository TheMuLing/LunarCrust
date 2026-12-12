local function p(...) print(string.format(...)) end
local w = 0x12345678
p("%08x", w >> 8)
p("%08x", w << 8)
p("%08x", (w >> 8) & 0xff)
p("%08x", (w >> 16) & 0xff)
p("%08x", (w >> 24) & 0xff)
p("%08x", 0x11 << 8 | 0x22)
p("%d", 1 << 0)
p("%d", 1 << 4)
p("%d", 0x100 >> 4)
p("%d", -1 >> 1)
p("%d", -1 << 1)
p("%s", tostring(1 << 63))
p("%d", 8 << -2)
p("%d", 8 >> -2)
local a = 5
p("%d", a << 3)
p("%d", a >> 1)
local t = {v = 0xdeadbeef}
p("%08x", (t.v >> 12) & 0xffff)
local s = 0
for i = 0, 31 do s = s | (((w >> i) & 1) << (31 - i)) end
p("%08x", s)
