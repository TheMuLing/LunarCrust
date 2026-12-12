/*
 * scan.c — 静态覆盖率扫描
 *
 * 只读字节码，不生成任何 C。用于回答「当前转换器离跑通真实项目还差多少」：
 * 统计每个 opcode 的出现次数，并对照 lua2c_emitters 标出未实现项。
 * 与生成器共用同一张 emitter 表，避免「扫描说支持、转换却报错」的漂移。
 */
#include "fork_scrub.h"
#include "scan.h"

#include <stdio.h>

#include "emit.h"
#include "lopcodes.h"
#include "lobject.h"
#include "opnames.h"

static long g_counts[NUM_OPCODES];
static long g_total;

static void walk(Proto *p) {
    if (!p) {
        return;
    }
    for (int i = 0; i < p->sizecode; i++) {
        OpCode op = GET_OPCODE(p->code[i]);
        if ((int)op >= 0 && (int)op < NUM_OPCODES) {
            g_counts[op]++;
            g_total++;
        }
    }
    for (int i = 0; i < p->sizep; i++) {
        walk(p->p[i]);
    }
}

void codegen_scan_reset(void) {
    for (int op = 0; op < NUM_OPCODES; op++) {
        g_counts[op] = 0;
    }
    g_total = 0;
}

void codegen_scan_add(Proto *p) {
    walk(p);
}

int codegen_scan_report(void) {
    long covered = 0;
    for (int op = 0; op < NUM_OPCODES; op++) {
        if (lua2c_emitters[op]) {
            covered += g_counts[op];
        }
    }

    printf("total_instructions %ld\n", g_total);
    printf("covered_instructions %ld\n", covered);
    printf("coverage_pct %.2f\n",
           g_total ? 100.0 * (double)covered / (double)g_total : 100.0);

    int missing_kinds = 0;
    for (int op = 0; op < NUM_OPCODES; op++) {
        if (g_counts[op] > 0 && !lua2c_emitters[op]) {
            missing_kinds++;
        }
    }
    printf("missing_kinds %d\n", missing_kinds);

    /* 按出现次数降序输出缺口：先补热路径，收益最大 */
    for (int pass = 0; pass < missing_kinds; pass++) {
        int best = -1;
        for (int op = 0; op < NUM_OPCODES; op++) {
            if (g_counts[op] > 0 && !lua2c_emitters[op]) {
                if (best < 0 || g_counts[op] > g_counts[best]) {
                    /* 已被前面 pass 输出过的跳过：用负值标记 */
                    best = op;
                }
            }
        }
        if (best < 0) {
            break;
        }
        printf("missing %s %ld\n", lua2c_opnames[best], g_counts[best]);
        g_counts[best] = -g_counts[best];
    }

    return 0;
}
