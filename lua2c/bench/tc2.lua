local log={}
local function f() local y <close> = setmetatable({},{__close=function() log[#log+1]="c2" end}); log[#log+1]="b"; return "r" end
print(f()..":"..table.concat(log,","))
