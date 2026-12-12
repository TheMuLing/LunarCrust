/* 多入口分派探针：验证 lua2c_has_entry / lua2c_open_entry 的路径匹配与返回值。
   用法: entry_probe <绝对路径> [<绝对路径> ...]
   每行输出 "<path>\t<has>\t<type>"，type 为 chunk 类型（应为 function）或 miss。 */
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

extern int lua2c_open_entry(lua_State *L, const char *path);
extern int lua2c_has_entry(const char *path);

int main(int argc, char **argv) {
    lua_State *L;
    int i;

    L = luaL_newstate();
    luaL_openlibs(L);

    for (i = 1; i < argc; i++) {
        int has = lua2c_has_entry(argv[i]);
        int rc = lua2c_open_entry(L, argv[i]);

        printf("%s\thas=%d\tn=", argv[i], has);
        if (rc > 0) {
            printf("%d\ttype=%s\n", rc, lua_typename(L, lua_type(L, -1)));
            lua_pop(L, rc);
        } else {
            printf("0\tmiss\n");
        }
        lua_settop(L, 0);
    }

    lua_close(L);
    return 0;
}
