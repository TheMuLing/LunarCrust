-- 设备侧解释器启动器：先加载桩，再跑 main.lua
dofile(os.getenv("LUA2C_STUB"))
return dofile("main.lua")
