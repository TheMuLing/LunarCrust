local function rec(n) if n <= 0 then return 0 end return 1 + rec(n - 1) end
local function tail(n) if n <= 0 then return 0 end return tail(n - 1) end
print("rec_100", (pcall(rec, 100)))
print("rec_600", (pcall(rec, 600)))
print("rec_5000", (pcall(rec, 5000)))
print("tail_100", (pcall(tail, 100)))
print("tail_600", (pcall(tail, 600)))
print("tail_5000", (pcall(tail, 5000)))
