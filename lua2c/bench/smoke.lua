-- lua2c smoke test：覆盖方言糖与常见 opcode
-- 糖：$ / when / case / ::label::
$ a = 1
$ b = 2
$ t = { x = 10, y = 20 }

$ function add(p, q)
  return p + q
end

when a > 0 then
  a = add(a, b)
case a == 0 then
  a = -1
else
  a = 0
end

$ f = function(c)
  return c * 2
end

$ s = "hello" .. " " .. "world"
$ ok, err = pcall(function() error("boom") end)

::done::

return a, f(3), t.x, s, ok
