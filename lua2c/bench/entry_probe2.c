#include <stdio.h>
int lua2c_has_entry(const char *path);
int main(void) {
    const char *cases[] = {
        "/data/user/0/com.app/files/util/x.lua",
        "/data/user/0/com.app/files/main.lua",
        "$WORK/util/x.lua",
        "util/x.lua",
        "main.lua",
        "xutil/x.lua",              /* 前一个字符不是 '/', 应 0 */
        "/data/other/nothere.lua",
        "/a/b/main.lua.bak",        /* 后缀不匹配, 应 0 */
        "/sdcard/proj/ui/main.lua", /* 未编译单元, 应 0 */
        NULL
    };
    for (int i = 0; cases[i]; i++)
        printf("%d %s\n", lua2c_has_entry(cases[i]), cases[i]);
    return 0;
}
