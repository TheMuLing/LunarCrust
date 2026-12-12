local log = {}
do
    local x <close> = setmetatable({}, { __close = function() log[#log + 1] = "c" end })
end
print("close", #log)
