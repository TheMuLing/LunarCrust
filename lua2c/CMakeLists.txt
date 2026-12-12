cmake_minimum_required(VERSION 3.22)
project(lua2c C)

# HOST_APP lua fork 源码路径；可用 -DLUA_SRC=... 覆盖（Monorepo 相对引用，零复制）
if(NOT DEFINED LUA_SRC)
    set(LUA_SRC "E:/Android/Project/HOST_APP/app/src/main/jni/lua")
endif()
if(NOT EXISTS "${LUA_SRC}/lopcodes.h")
    message(FATAL_ERROR "LUA_SRC 无效: ${LUA_SRC}")
endif()
message(STATUS "lua fork: ${LUA_SRC}")

# LunarCrust T8（dump_priv 私有 dump 头）工具形态：
# lua2c 必须能以 -DL2C_PRIV_DUMP -DL2C_DUMP_RUNTIME_MAGIC 构建，否则
# --dump-magic-hex/--priv-dump-head 只是空旗标——dump 端照发标准头，
# load 端却按私有头识别 → 同类静默降级（构建脚本 assert_dump_priv_flags +
# --version 的 dump_head= 字段会直接拒绝这种组合）。
# 默认 ON：工具恒备私有头能力；关闭态（未传 --priv-dump-head）行为与标准头完全一致
# （l2c_priv_dump_on 默认 0，dumpHeader 走标准分支），产物字节零差异。
option(LUA2C_DUMP_PRIV "构建带私有 dump 头能力的 lua2c（T7/T8 必需）" ON)
if(LUA2C_DUMP_PRIV)
    add_compile_definitions(L2C_PRIV_DUMP L2C_DUMP_RUNTIME_MAGIC)
    message(STATUS "dump head: priv-runtime（可用 --priv-dump-head / --dump-magic-hex）")
else()
    message(STATUS "dump head: std（--priv-dump-head 将不可用）")
endif()

# 与HOST_APP app/src/main/jni/lua/CMakeLists.txt 保持一致的源文件集
# （排除 lua.c / luac.c / ltests.c 三个带 main 的文件）
set(LUA_SRCS
        lapi.c lauxlib.c lbaselib.c lbitlib.c lboolib.c lcode.c lcorolib.c
        lctype.c ldblib.c ldebug.c ldo.c ldump.c lfunc.c lgc.c linit.c liolib.c
        llex.c llibc.c lmathlib.c lmem.c loadlib.c lobject.c lopcodes.c loslib.c
        lparser.c lptrlib.c lstate.c lstring.c lstrlib.c ltable.c ltablib.c
        ltm.c ltranslator.c lundump.c lutf8lib.c lvm.c lvmlib.c lzio.c
        ludatalib.c json_parser.c
)
list(TRANSFORM LUA_SRCS PREPEND "${LUA_SRC}/")

add_library(moonlua STATIC ${LUA_SRCS})
target_include_directories(moonlua PUBLIC ${LUA_SRC})
target_compile_definitions(moonlua PRIVATE
        LUA_COMPAT_5_2
        LUA_COMPAT_5_1
        LUA_COMPAT_MAXN
        LUA_USE_LINUX
        LUA_PROTECT_FLAGS=0x03
        LUA_PROTECT_KEY=0x89ABCDEF
)
target_compile_options(moonlua PRIVATE -O2 -Wall -Wno-unused-parameter)

# 代码生成器核心：CLI 与测试探针共用同一份展开器，避免两套实现漂移
add_library(lua2c_core OBJECT
        src/codegen.c
        src/emit.c
        src/scan.c
        src/seedkdf.c
)
target_include_directories(lua2c_core PUBLIC ${LUA_SRC} src)
target_compile_options(lua2c_core PRIVATE -O2 -Wall)

# ===== W2-b fork 标识符 scrub =====
# fork 是预编译库：符号名由构建种子派生，必须与生成端（lua2c）同 key 重编。
# 开启方式（构建脚本）：
#   FORK_KEY=<16hex>; mkdir -p $BUILD/scrub
#   cc -O2 -o $BUILD/forkscrub_emit src/forkscrub_emit.c
#   $BUILD/forkscrub_emit $FORK_KEY $BUILD/scrub/fork_scrub.h
#   cmake ... -DL2C_FORK_SCRUB_INC=$BUILD/scrub
# 关闭（默认空）：不注入 include 目录/宏 → 产物与旧版逐字节一致。
set(L2C_FORK_SCRUB_INC "" CACHE PATH "W2-b: 生成的 fork_scrub.h 所在目录（空=关闭）")
if(L2C_FORK_SCRUB_INC)
    message(STATUS "W2-b fork scrub: ${L2C_FORK_SCRUB_INC}")
    # fork_scrub.h（关闭态兜底）经 __has_include("fork_scrub_gen.h") 反向
    # 委托生成头 —— 不依赖 -I 顺序（引用者目录优先是 C 标准行为）。
    get_filename_component(L2C_FORK_SCRUB_REAL "${L2C_FORK_SCRUB_INC}" ABSOLUTE)
    include_directories(BEFORE "${L2C_FORK_SCRUB_REAL}")
    add_compile_definitions(L2C_FORK_SCRUB)
endif()

# ===== P0-2/P1-11/P1-12 种子常量生成头 =====
# 构建脚本：seedemit <16hex> $BUILD/seed/l2c_seed_gen.h 然后
#   cmake ... -DL2C_SEED_INC=$BUILD/seed
# 两端（lua2c 内嵌 fork / libmoonlua）吃同一目录；空=关闭，历史常量，
# 产物与基线逐字节一致（硬约束）。
set(L2C_SEED_INC "" CACHE PATH "P0-2: seedemit 生成头目录（空=关闭）")
if (L2C_SEED_INC)
    message(STATUS "P0-2 seed header: ${L2C_SEED_INC}")
    get_filename_component(L2C_SEED_INC_REAL "${L2C_SEED_INC}" ABSOLUTE)
    target_include_directories(moonlua PUBLIC "${L2C_SEED_INC_REAL}")
    target_compile_definitions(moonlua PUBLIC L2C_SEED_HDR)
    target_include_directories(lua2c_core PUBLIC "${L2C_SEED_INC_REAL}")
    target_compile_definitions(lua2c_core PUBLIC L2C_SEED_HDR)
endif ()

# 生成器本体（宿主工具）：不链接 moonlua，只用 seedkdf.c
if (NOT ANDROID)
    add_executable(seedemit src/seedemit.c src/seedkdf.c)
    target_compile_options(seedemit PRIVATE -O2 -Wall)
endif ()

# log/atomic 是 Android 专有；Linux 下由 libgcc 提供原子操作
if(ANDROID)
    set(LUA2C_PLATFORM_LIBS m dl log atomic)
else()
    set(LUA2C_PLATFORM_LIBS m dl)
endif()

add_executable(lua2c src/main.c)
target_link_libraries(lua2c lua2c_core moonlua ${LUA2C_PLATFORM_LIBS})
target_compile_options(lua2c PRIVATE -O2 -Wall)

# 测试探针：把 fork 私有 opcode 注入到已编译的 Proto 里，走完整展开链路。
# 只在宿主构建，交叉编译产物不需要。
if(NOT ANDROID)
    add_executable(opcode_probe bench/opcode_probe.c)
    target_link_libraries(opcode_probe lua2c_core moonlua ${LUA2C_PLATFORM_LIBS})
    target_compile_options(opcode_probe PRIVATE -O2 -Wall)
endif()

