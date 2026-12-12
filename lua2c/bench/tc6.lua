local log={}
local cap
do local c <close> = setmetatable({},{__close=function() log[#log+1]="c" end})
   cap=function() return "cap" end; log[#log+1]="b" end
print(cap()..":"..table.concat(log,","))
