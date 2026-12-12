-- stub.lua: HOST_APP API 最小桩
--
-- 目标不是实现行为，而是让「构造对象 / 调方法 / 算数值」都能继续往下走，
-- 从而暴露 AOT 与解释器在纯 Lua 语义上的偏差。
-- 原 Lua 侧和 AOT 侧必须加载同一份文件，否则对比无意义。
package.loaded['import'] = true

local MT = {}
MT.__index = function() return setmetatable({}, MT) end
MT.__newindex = function(t, k, v) rawset(t, k, v) end
MT.__call = function() return setmetatable({}, MT) end
MT.__mul = function() return 0 end
MT.__add = function() return 0 end
MT.__sub = function() return 0 end
MT.__div = function() return 0 end
MT.__mod = function() return 0 end
MT.__unm = function() return 0 end
MT.__concat = function() return "" end
MT.__lt = function() return false end
MT.__le = function() return false end
MT.__eq = function() return false end
MT.__tostring = function() return "<stub>" end

function import(name) return setmetatable({}, MT) end
-- 真实项目会 require "cjson"；测试机没有这个库，两端都补桩，
-- 否则对比退化成「谁先报 require 失败」而不是语义差异。
package.loaded['cjson'] = setmetatable({}, MT)
activity = setmetatable({}, MT)
android = setmetatable({}, MT)

-- 兜底：任何未定义的全局都返回一个可索引、可调用的桩对象，
-- 这样真实项目的顶层构造代码能一路走到底，暴露纯 Lua 语义偏差。
setmetatable(_G, { __index = function() return setmetatable({}, MT) end })
