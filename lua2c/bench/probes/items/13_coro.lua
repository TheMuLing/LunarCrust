local co = coroutine.create(function() coroutine.yield(1); return 2 end)
print("coro1", coroutine.resume(co))
print("coro2", coroutine.resume(co))
