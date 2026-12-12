local log={}
do local x <close> = setmetatable({},{__close=function() log[#log+1]="c1" end}); log[#log+1]="b" end
print(table.concat(log,","))
