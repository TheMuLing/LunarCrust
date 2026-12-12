#ifndef LUA2C_SCAN_H
#define LUA2C_SCAN_H

#include "lobject.h"

/* 多文件用：先对每个文件调 codegen_scan_add 累加，最后调一次 report。 */
void codegen_scan_add(Proto *p);
int codegen_scan_report(void);

/* 清空累计计数（同一进程内扫多批项目时用） */
void codegen_scan_reset(void);

#endif /* LUA2C_SCAN_H */
