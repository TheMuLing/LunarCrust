local got="s"
do local w <close> = setmetatable({},{__close=function(_,e) got=tostring(e) end}) end
print(got)
