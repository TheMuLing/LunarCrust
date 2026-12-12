/* fam_probe.c —— 哪种 char 柔性成员声明能让 __builtin_object_size 变 -1 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

struct A { int len; char contents[1]; };   /* 现状：char[1] */
struct B { int len; char contents[]; };    /* C99 柔性数组 */

/* 各自走「同构宏」 */
#define rawA(s)  ((char *)&(s)->contents)
#define rawB(s)  ((char *)&(s)->contents)

__attribute__((noinline)) int probeA (struct A *s, size_t n) {
    const char *p;
    (void)(p = rawA(s)), (void)(p = memchr(rawA(s), 'k', n));
    return p != NULL;
}

__attribute__((noinline)) int probeB (struct B *s, size_t n) {
    const char *p;
    (void)(p = rawB(s)), (void)(p = memchr(rawB(s), 'k', n));
    return p != NULL;
}

int main (int argc, char **argv) {
    int which = argc > 1 ? atoi(argv[1]) : 0;
    size_t n = argc > 2 ? (size_t)atoi(argv[2]) : 8;
    if (which == 0) {
        struct A *a = malloc(sizeof(struct A) + n + 1);
        memset(a, 'x', sizeof(struct A) + n + 1);
        printf("A(char[1]) = %d\n", probeA(a, n));
        free(a);
    } else {
        struct B *b = malloc(sizeof(struct B) + n + 1);
        memset(b, 'x', sizeof(struct B) + n + 1);
        printf("B(char[]) = %d\n", probeB(b, n));
        free(b);
    }
    return 0;
}
