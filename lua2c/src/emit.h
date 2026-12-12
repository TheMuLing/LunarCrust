#ifndef LUA2C_EMIT_H
#define LUA2C_EMIT_H

#include "codegen.h"

/*
 * 每种 opcode 一个 emitter：把单条指令展开成 C 语句。
 * 表索引即 OpCode，NULL 表示未实现——由 codegen.c 统一报错退出，
 * 不在产物里留任何 TODO 痕迹。
 */
typedef void (*Emitter)(CodegenCtx *ctx, Proto *p, int pc);

extern const Emitter lua2c_emitters[];

/* 指令 pc 之后若紧跟 OP_MMBIN，返回跳过它的目标 label */
int lua2c_skip_mmbin(Proto *p, int pc);

/* 为 proto id 生成 Cell 装箱代码（被闭包捕获的槽位） */
void emit_cell_box(FILE *out, CodegenCtx *ctx, int id);

/* 生成 C 字符串字面量（含转义），写往 out */
void lua2c_emit_cstring(FILE *out, const char *s, size_t len);

#endif /* LUA2C_EMIT_H */
