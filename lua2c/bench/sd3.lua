local function rec(n) if n == 0 then return 0 end return 1 + rec(n - 1) end
for _, n in ipairs({21000, 23000, 25000, 26000, 27000, 28000, 29000}) do
  io.write(n, " ... "); io.flush()
  local ok = pcall(rec, n)
  print(ok and "OK" or "FAIL")
end
