local s = 0
for i = 1, 5 do s = s + i end
print(s)
local t = {}
for j = 1, 3 do t[j] = j * 10 end
print(t[1], t[2], t[3])
return s
