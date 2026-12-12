local function rec(n) if n == 0 then return 0 end return 1 + rec(n - 1) end
for _, n in ipairs({20000, 30000, 35000, 38000, 40000, 42000, 45000}) do
  io.write(n, " ... "); io.flush()
  local ok = pcall(rec, n)
  print(ok and "OK" or "FAIL")
end
