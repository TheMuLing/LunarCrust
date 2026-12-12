local log={}
do local a <close> = setmetatable({},{__close=function() log[#log+1]="a" end})
   local b <close> = setmetatable({},{__close=function() log[#log+1]="b" end}); log[#log+1]="body" end
print(table.concat(log,","))
