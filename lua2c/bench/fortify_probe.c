/* fortify_probe.c —— 验证 bionic __builtin_object_size 对 char[1] 柔性数组成员的推导 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

struct S {
    int len;
    char contents[1];
};

/* 场景 1：与 lgc.c 同构（局部指针 + 逗号表达式 + 宏） */
#define rawget(s)  ((char *)&(s)->contents)

static int probe1 (struct S *s, size_t n) {
    const char *p;
    (void)(p = rawget(s)), (void)(p = memchr(rawget(s), 'k', n));
    return p != NULL;
}

/* 场景 2：与 lstring.c 同构（memcmp 直接内联） */
static int probe2 (struct S *s, const char *str, size_t n) {
    return memcmp(str, rawget(s), n) == 0;
}

/* 场景 3：memcpy 写入 */
static void probe3 (struct S *s, const char *str, size_t n) {
    memcpy(rawget(s), str, n);
}

/* 场景 4：对照组——局部定长数组，必然被 FORTIFY 拦下 */
static void probe4 (const char *str, size_t n) {
    char b[4];
    memcpy(b, str, n);
    printf("probe4 ok %c\n", b[0]);
}

int main (int argc, char **argv) {
    int which = argc > 1 ? atoi(argv[1]) : 1;
    size_t n = argc > 2 ? (size_t)atoi(argv[2]) : 8;
    struct S *s = malloc(sizeof(struct S) + n + 1);
    memset(s, 0, sizeof(struct S) + n + 1);
    if (which == 1) printf("probe1=%d\n", probe1(s, n));
    else if (which == 2) printf("probe2=%d\n", probe2(s, "abcdefgh", n));
    else if (which == 3) { probe3(s, "abcdefgh", n); printf("probe3 ok\n"); }
    else { probe4("abcdefgh", n); }
    free(s);
    return 0;
}
