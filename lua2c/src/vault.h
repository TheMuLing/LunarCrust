/* vault.h — LunarCrust W1 值完整性 v1（受控槽 vault）运行期实现（2026-12-05）。
 *
 * 设计基线 docs/lunarcrust.md「受控槽（protected slot）方案」：
 *   - 用户侧 API 表名经构建参数 LC_VAULT_API 配置（默认 vault）；
 *     protect(name,value) = seal 写一次（首次后同名再 protect 返回失败/skip）；
 *   - value(name) = 读时同步校验，返回 (value, trusted)；返回的是 registry 表
 *     里的裸 TValue（type() 保持原类型 boolean/integer/number/string，无包装）；
 *   - 值 + keyed 校验和双份存储：值存 registry 表（GC 天然锚定 string、
 *     lua_rawset 走 ltable 的 luaC_barrierback），校验和存 C 静态区（与值分离），
 *     校验和 key = 构建种子 ^ fnv1a64(name) ^ slot 派生（构建期注入种子）；
 *   - 失配 → 安全兜底值（boolean 槽 false / 其余 nil）+ false，native 侧置
 *     sticky 不可信位（_l2c_traced |= 64，不清除）；
 *   - 升级阶梯（防误杀）：单次失配只标记+兜底不触发 reaction；同槽在窗口内
 *     连续失配 N 次（N = 种子派生 3~5；成功校验一次即回零 = 窗口语义）才调
 *     l2c_react_on_hit() 走既有 R1/R2（r0 档该调用为空操作）；
 *   - 回调 onTamperDetected(category:int) 复用 guard 回调桥，A2 约束：
 *     只报大类枚举（1=值完整性），不传槽名/校验细节；回调仅 UX 非安全门。
 *
 * 本文件全部为 static：vault 关闭（--vault 不给）时不被任何产物引用，
 * 编译器丢弃，产物逐字节不变。
 */
#ifndef L2C_VAULT_H
#define L2C_VAULT_H

#include "fork_scrub.h"
#include <string.h>

#define L2C_VAULT_MAX_SLOTS 64      /* 槽容量上界（v1；超限 protect 返回失败） */
#define L2C_VAULT_NAME_MAX  96      /* 槽名上界（超出截断拒绝） */
/* A2 大类枚举（回调只传 int）：1 = 值完整性（vault 槽失配） */
#define L2C_TAMPER_VALUE 1
/* _l2c_traced 的 vault 位：bit6（64）。guard 既有位：bit0 debug / bit1 frida /
 * bit2 sig / bit3 integrity / bit4 emu / bit5 hook。 */
#define L2C_TBIT_VAULT 64

typedef struct {
    char name[L2C_VAULT_NAME_MAX];          /* 槽名（保护首次 seal 时确定） */
    unsigned long long key;                 /* 本槽 keyed 校验和密钥（种子+name 派生） */
    unsigned long long sum;                 /* seal 时的 keyed 校验和（与值分离存放） */
    unsigned char type;                     /* LUA_TBOOLEAN / LUA_TNUMBER / LUA_TSTRING */
    unsigned char isint;                    /* number 细分：integer=1 / float=0 */
    unsigned char sealed;                   /* 写一次标记 */
    unsigned char sticky;                   /* sticky 不可信位（失配即置，不清） */
    unsigned int fails;                     /* 窗口失配计数（成功校验回零） */
} L2CVaultSlot;

static L2CVaultSlot l2c_vault_slots[L2C_VAULT_MAX_SLOTS];
static int l2c_vault_nslots = 0;
static unsigned long long l2c_vault_seed = 0;   /* 构建种子（codegen 注入；0 = 未初始化） */
static const char *l2c_vault_regkey = NULL;     /* registry 值表键（种子派生，非 l2c 前缀） */
static int l2c_vault_threshold = 4;             /* 升级阈值（种子派生 3~5） */
static unsigned char l2c_vault_reported = 0;    /* 升级回调只报一次（防 freeze 刷屏） */
/* R1 毒化钩子：codegen 在 driver 里发射（reaction==r1 且 keyed_const 构建时），
 * 把全部 K 表过一遍 l2c_react_degrade_consts（升级发生在运行期，K 表早已
 * 初始化——init 期的 degrade 消费不到 vault 升级，必须在这里补）。 */
static void (*l2c_vault_poison_hook)(void) = NULL;

/* ---- keyed 校验和 ---- */
/* 流式 fnv1a64 + 类型标签：防跨类型碰撞（true/1/"1" 三值同码空间）。 */
static unsigned long long l2c_vault_digest(lua_State *L, int idx, unsigned long long key) {
    const unsigned long long P = 0x100000001B3ULL;
    unsigned long long h = 0xCBF29CE484222325ULL;
    int t = lua_type(L, idx);
    unsigned char tag = 0;
    if (t == LUA_TBOOLEAN) tag = 1;
    else if (t == LUA_TNUMBER) tag = lua_isinteger(L, idx) ? 2 : 3;
    else if (t == LUA_TSTRING) tag = 4;
    else return 0;                              /* 不支持类型：摘要 0 */
    h ^= tag; h *= P;
    if (tag == 1) {
        unsigned char b = (unsigned char)(lua_toboolean(L, idx) ? 1 : 0);
        h ^= b; h *= P;
    } else if (tag == 2) {
        lua_Integer v = lua_tointeger(L, idx);
        int i;
        for (i = 0; i < (int)sizeof(v); i++) { h ^= (unsigned char)(((unsigned char *)(void *)&v)[i]); h *= P; }
    } else if (tag == 3) {
        double d = lua_tonumber(L, idx);
        int i;
        for (i = 0; i < (int)sizeof(d); i++) { h ^= (unsigned char)(((unsigned char *)(void *)&d)[i]); h *= P; }
    } else if (tag == 4) {
        size_t l = 0;
        const char *s = lua_tolstring(L, idx, &l);
        size_t i;
        /* 长度先行：防 "ab"/"a\0b" 类前缀截断歧义（C 串语义下等价于防 NUL 注入混淆） */
        for (i = 0; i < sizeof(size_t); i++) { h ^= (unsigned char)(((unsigned char *)(void *)&l)[i]); h *= P; }
        for (i = 0; i < l; i++) { h ^= (unsigned char)s[i]; h *= P; }
    }
    return h ^ key;
}

/* 槽密钥派生：种子 ^ fnv1a64(name) ^ 常数扭曲（bit0 恒 1 防 0 key） */
static unsigned long long l2c_vault_keyof(const char *nm, int slot) {
    unsigned long long h = l2c_vault_seed
        ^ l2c_fnv1a64((const unsigned char *)nm, (int)strlen(nm))
        ^ (0x9E3779B97F4A7C15ULL * (unsigned long long)(slot + 1));
    return h | 1ULL;
}

/* registry 值表：懒创建（只在首次 seal 时真正落 registry）。
 * 返回时栈顶 +1（调用方负责平衡）；表在 registry 常驻 = string 值 GC 锚定。 */
static void l2c_vault_table(lua_State *L) {
    if (lua_getfield(L, LUA_REGISTRYINDEX, l2c_vault_regkey) != LUA_TTABLE) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, l2c_vault_regkey);   /* registry 锚定 */
    }
    /* 栈顶 = 值表 */
}

static L2CVaultSlot *l2c_vault_find(const char *nm, size_t ln) {
    int i;
    for (i = 0; i < l2c_vault_nslots; i++) {
        if (strlen(l2c_vault_slots[i].name) == ln && memcmp(l2c_vault_slots[i].name, nm, ln) == 0) {
            return &l2c_vault_slots[i];
        }
    }
    return NULL;
}

/* 槽名取参（统一校验：非串/超长/空名 → NULL） */
static const char *l2c_vault_argname(lua_State *L, int idx, size_t *ln) {
    const char *nm;
    if (lua_type(L, idx) != LUA_TSTRING) { return NULL; }
    nm = lua_tolstring(L, idx, ln);
    if (nm == NULL || *ln == 0 || *ln >= L2C_VAULT_NAME_MAX) { return NULL; }
    return nm;
}

/* ---- 失配处置：sticky 位 + 升级阶梯 + 回调 ---- */
static void l2c_vault_notify(lua_State *L) {
    /* 复用 guard 回调桥：require 接收器模块 → onTamperDetected(category)。
     * pcall 全程保护——独立 runner / 无接收器 / 回调抛错均静默跳过。
     * A2：只传大类 int，不传槽名/细节；回调可被吞，安全门在 native 侧
     * （sticky/兜底值/react_on_hit 均不依赖此回调）。 */
    lua_getglobal(L, "require");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pushliteral(L, "com.lunarcrust.shell.muling.guard");
    if (lua_pcall(L, 1, 1, 0) != 0) { lua_pop(L, 1); return; }
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "onTamperDetected");
        if (lua_isfunction(L, -1)) {
            lua_pushinteger(L, L2C_TAMPER_VALUE);
            if (lua_pcall(L, 1, 0, 0) != 0) { lua_pop(L, 1); }
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
}

static void l2c_vault_on_mismatch(lua_State *L, L2CVaultSlot *s) {
    s->sticky = 1;                              /* sticky：一次失配即不可信，不清除 */
    s->fails++;                                 /* 窗口计数（成功校验回零 → 持续失配才累加） */
    _l2c_traced |= L2C_TBIT_VAULT;
    if (s->fails == 1) {
        l2c_guard_log(L2C_TBIT_VAULT, "vault mismatch");    /* 首次失配留痕（实验取证/遥测） */
    }
    if ((int)s->fails == l2c_vault_threshold) {
        /* 升级（阈值过线瞬间一次）：持续失配 / 写入抖动（GG freeze 特征）→
         * 走既有 R1/R2。r0 档 l2c_react_on_hit() 为空操作。
         * 只在过线瞬间触发一次 —— R2 的 deadline 是"命中+随机延迟"，若每次
         * 失配都重调会把 deadline 无限后推（持续失配的读循环里永远到不了）。
         * 日志/回调同样只报一次（防 freeze 刷屏）。 */
        l2c_react_on_hit();
        if (l2c_vault_poison_hook != NULL) { l2c_vault_poison_hook(); }
        if (!l2c_vault_reported) {
            l2c_vault_reported = 1;
            l2c_guard_log(L2C_TBIT_VAULT, "vault escalate");
            l2c_vault_notify(L);
        }
    }
}

/* ---- 用户侧 API：protect / value / trusted / verify_all ---- */

/* vault.<api>.protect(name, value) → true | false, "reason"
 * seal 写一次：首次成功后同名再 protect 返回 false（skip，不覆盖）。
 * 支持 boolean / integer / number / string；table / function / nil 等返回错误。 */
static int l2c_vault_protect(lua_State *L) {
    size_t ln = 0;
    const char *nm = l2c_vault_argname(L, 1, &ln);
    int t;
    L2CVaultSlot *s;
    unsigned long long key, sum;
    if (nm == NULL) {
        lua_pushboolean(L, 0);
        lua_pushliteral(L, "name");
        return 2;
    }
    t = lua_type(L, 2);
    if (t != LUA_TBOOLEAN && t != LUA_TNUMBER && t != LUA_TSTRING) {
        /* table/function/nil（及 userdata 等）不支持：返回错误（false + 原因） */
        lua_pushboolean(L, 0);
        lua_pushfstring(L, "type %s not supported", lua_typename(L, t));
        return 2;
    }
    s = l2c_vault_find(nm, ln);
    if (s != NULL && s->sealed) {
        /* 写一次：同名已 seal → 返回失败（skip），不覆盖原值/原校验和 */
        lua_pushboolean(L, 0);
        lua_pushliteral(L, "sealed");
        return 2;
    }
    if (s == NULL) {
        if (l2c_vault_nslots >= L2C_VAULT_MAX_SLOTS) {
            lua_pushboolean(L, 0);
            lua_pushliteral(L, "full");
            return 2;
        }
        s = &l2c_vault_slots[l2c_vault_nslots++];
        memset(s, 0, sizeof(*s));
        memcpy(s->name, nm, ln);
        s->name[ln] = '\0';
        s->key = l2c_vault_keyof(s->name, l2c_vault_nslots - 1);
    }
    l2c_vault_table(L);                 /* [+1] 值表 */
    lua_pushvalue(L, 1);                /* name 副本 */
    lua_pushvalue(L, 2);                /* value 副本 */
    lua_rawset(L, -3);                  /* 表[name]=value（ltable 内部走 barrierback：string 值安全锚定） */
    lua_pop(L, 1);                      /* [-1] 值表 */
    key = s->key;
    sum = l2c_vault_digest(L, 2, key);
    s->type = (unsigned char)t;
    s->isint = (t == LUA_TNUMBER) ? (unsigned char)(lua_isinteger(L, 2) ? 1 : 0) : 0;
    s->sum = sum;
    s->sealed = 1;
    s->sticky = 0;
    s->fails = 0;
    lua_pushboolean(L, 1);
    return 1;
}

/* 读校验 + 取值：命中 → (真值, true) 并回零窗口计数；失配/缺失 → 兜底 + false */
static int l2c_vault_read(lua_State *L, int want_value) {
    size_t ln = 0;
    const char *nm = l2c_vault_argname(L, 1, &ln);
    L2CVaultSlot *s;
    if (nm == NULL) {
        if (want_value) { lua_pushnil(L); }
        lua_pushboolean(L, 0);
        return want_value ? 2 : 1;
    }
    s = l2c_vault_find(nm, ln);
    if (s == NULL || !s->sealed) {
        /* 未 seal 的槽：非篡改（不计窗口），只报 not-trusted */
        if (want_value) { lua_pushnil(L); }
        lua_pushboolean(L, 0);
        return want_value ? 2 : 1;
    }
    l2c_vault_table(L);                             /* [+1] */
    lua_pushvalue(L, 1);                            /* name */
    lua_rawget(L, -2);                              /* 值（nil = 值被抹） */
    if (l2c_vault_digest(L, -1, s->key) != s->sum) {
        /* 失配：sticky + 兜底值 + false；升级阶梯在 on_mismatch 内 */
        int boolslot = (s->type == LUA_TBOOLEAN);
        l2c_vault_on_mismatch(L, s);
        lua_pop(L, 2);                              /* 值 + 表 */
        if (want_value) {
            if (boolslot) { lua_pushboolean(L, 0); } else { lua_pushnil(L); }
        }
        lua_pushboolean(L, 0);
        return want_value ? 2 : 1;
    }
    /* 校验通过：窗口计数回零（偶发单次抖动不累积 → 防误杀） */
    s->fails = 0;
    if (want_value) {
        /* 栈：..., 表, 值 → 压 true 后移除表，得 (值, true) */
        lua_pushboolean(L, 1);
        lua_remove(L, -3);
        return 2;
    }
    lua_pop(L, 2);                                  /* 值 + 表 */
    lua_pushboolean(L, 1);
    return 1;
}

/* vault.<api>.value(name) → (value, trusted) */
static int l2c_vault_value(lua_State *L) {
    return l2c_vault_read(L, 1);
}

/* vault.<api>.trusted(name) → bool（只查可信，不返值本体；供周期性复核） */
static int l2c_vault_trusted(lua_State *L) {
    return l2c_vault_read(L, 0);
}

/* vault.<api>.verify_all() → (ok, bad_count)
 * 批量复核全部 sealed 槽；bad_count = 当前失配槽数。
 * 显式审计路径：只报告，不触发升级阶梯（trusted() 同样只查不改计数策略）。 */
static int l2c_vault_verify_all(lua_State *L) {
    int i, bad = 0;
    for (i = 0; i < l2c_vault_nslots; i++) {
        L2CVaultSlot *s = &l2c_vault_slots[i];
        if (!s->sealed) { continue; }
        l2c_vault_table(L);
        lua_pushstring(L, s->name);
        lua_rawget(L, -2);
        if (l2c_vault_digest(L, -1, s->key) != s->sum) {
            bad++;
            s->sticky = 1;
            _l2c_traced |= L2C_TBIT_VAULT;
        }
        lua_pop(L, 2);                              /* 值 + 表 */
    }
    lua_pushboolean(L, bad == 0);
    lua_pushinteger(L, bad);
    return 2;
}

/* 注册入口：lua2c_init_state 里由 codegen 发射（--vault 时）。
 * api_name = LC_VAULT_API 配置的用户侧全局表名（默认 vault）。 */
#ifdef L2C_VAULT_TEST
/* 测试模式（-DL2C_VAULT_TEST，仅实验构建）：返回槽值 TValue 的地址
 * （lightuserdata），供 vault_attacker 精确定位改写（等价 GG 的定点改值）。
 * 生产构建不定义该宏 → 无此函数，暴露面零增长。 */
static int l2c_vault_addr(lua_State *L) {
    size_t ln = 0;
    const char *nm = l2c_vault_argname(L, 1, &ln);
    const TValue *slot;
    Table *t;
    TString *k;
    if (nm == NULL || l2c_vault_find(nm, ln) == NULL) { lua_pushnil(L); return 1; }
    /* 取表节点里的真实 TValue 地址（luaH_getstr 返回指向 Node 数组内部的
       指针，不是栈上副本）——攻击者改这里才是真正改「存储」。 */
    l2c_vault_table(L);
    t = hvalue(s2v(L->top.p - 1));
    k = luaS_newlstr(L, nm, ln);
    slot = luaH_getstr(t, k);
    lua_pop(L, 1);   /* 值表 */
    if (slot == NULL || ttisnil(slot)) { lua_pushnil(L); return 1; }
    lua_pushinteger(L, (lua_Integer)(uintptr_t)slot);
    return 1;
}
#endif

static void l2c_vault_install(lua_State *L, const char *api_name) {
    lua_newtable(L);
    lua_pushcfunction(L, l2c_vault_protect);
    lua_setfield(L, -2, "protect");
    lua_pushcfunction(L, l2c_vault_value);
    lua_setfield(L, -2, "value");
    lua_pushcfunction(L, l2c_vault_trusted);
    lua_setfield(L, -2, "trusted");
    lua_pushcfunction(L, l2c_vault_verify_all);
    lua_setfield(L, -2, "verify_all");
#ifdef L2C_VAULT_TEST
    lua_pushcfunction(L, l2c_vault_addr);
    lua_setfield(L, -2, "_addr");
#endif
    lua_setglobal(L, api_name);
}

#endif /* L2C_VAULT_H */
