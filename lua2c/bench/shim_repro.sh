#!/bin/bash
# 最小复现：build moonlua + 编译/运行 shim_debug_test（debug 缺失场景）
set -euo pipefail
REPO=$REPO
W=/tmp/l2c_shim
rm -rf "$W"; mkdir -p "$W/src"
cp "$REPO"/tools/lua2c/poc/src/*.c "$REPO"/tools/lua2c/poc/src/*.h "$W/src/"
cp "$REPO"/tools/lua2c/poc/bench/shim_debug_test.c "$W/src/"
cp "$REPO"/tools/lua2c/poc/CMakeLists.txt "$W/"
mkdir -p "$W/bench"; cp "$REPO"/tools/lua2c/poc/bench/opcode_probe.c "$W/bench/" 2>/dev/null || true
cmake -S "$W" -B "$W/build" -G Ninja -DLUA_SRC=$WORK/aotbuild/jni/lua -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$W/build" --target moonlua -j"$(nproc)" 2>&1 | tail -2
LIB=$(find "$W/build" -name 'libmoonlua.a' | head -1)
[ -n "$LIB" ] || { echo "moonlua 未产出"; exit 1; }
echo "LIB=$LIB"
gcc -O2 -I $WORK/aotbuild/jni/lua -I "$W/src" "$W/src/shim_debug_test.c" "$LIB" -lm -ldl -o "$W/test_shim" 2>&1 | head -20
"$W/test_shim"
