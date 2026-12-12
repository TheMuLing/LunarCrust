cmake_minimum_required(VERSION 3.31.6)

add_library(luajava SHARED
        luajava.c
        decode.c
)

# native 防火墙：仅 IDE 主工程编译（view-apk / compose-apk 传 -DLC_HOST_FIREWALL=OFF 剥离）
if (LC_HOST_FIREWALL)
    target_sources(luajava PRIVATE firewall_native.c)
    target_compile_definitions(luajava PRIVATE LC_HOST_FIREWALL=1)
endif ()

# 链接 log 和 lua
target_link_libraries(luajava
        log
        lua
)

target_compile_options(luajava PRIVATE
        -DANDROID
        -Wall
        -DJNI_VERSION_1_6
)

# [aot-inject begin] AOT/LunarCrust 转译产物
if (LC_AOT_APP)
    get_filename_component(_aot_dir "${LC_AOT_APP}" DIRECTORY)
    file(GLOB _aot_objs "${_aot_dir}/*.o")
    if (_aot_objs)
        # LunarCrust IR 管线：预编译混淆目标码（Hikari 产物）优先，
        # app*.c 不再参与编译（避免符号重复）。
        target_sources(luajava PRIVATE ${_aot_objs})
    else()
        file(GLOB _aot_srcs "${_aot_dir}/app*.c")
        target_sources(luajava PRIVATE ${_aot_srcs})
    endif()
    target_include_directories(luajava PRIVATE "${LC_AOT_INC}")
endif ()
# [aot-inject end]
