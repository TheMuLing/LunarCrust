-- 递归断点扫描：找出 AOT / 解释器各自在哪一层失败
-- 输出随引擎不同（这正是目的），故不进 run_all.sh 的逐字节 diff 回归
-- 每条先 write+flush：万一 SEGV，最后一行就是断点
local function rec(n) if n == 0 then return 0 end return 1 + rec(n - 1) end

local function scan(label, list)
    print("-- " .. label)
    for _, n in ipairs(list) do
        io.write(n, " ... ")
        io.flush()
        local ok, e = pcall(rec, n)
        print(ok and "OK" or ("ERR " .. (tostring(e):gsub("^.-:%d+: ", ""))))
    end
end

-- 真机断点区（arm64 ~24,500 / v7a ~39,000；旧静态上限 499 作为对照）
scan("断点扫描", {499, 20000, 24000, 24500, 25000, 26000, 27000, 28000,
                30000, 32500, 35000, 37500, 38000, 39000, 40000})

-- 解释器对照区（真正的上限是 LUAI_MAXSTACK = 1,000,000，与 C 栈无关）
scan("解释器对照", {100000, 300000, 900000})
