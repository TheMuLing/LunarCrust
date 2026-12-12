# LunarCrust 规格与实测记录

> **LunarCrust 是 Lua 5.5.1 的源码保护链**，不是"一个 AOT 插件"。AOT 转译只负责结构转换与执行路径，**不承担源码保护**；保护由转译之后的常量/控制流/指令虚拟化（bvmp）/每构建随机化/运行期自校验逐层叠加。
>
> 本文档记录各层的设计契约、实测数据与已知边界。所有结论以实测为准；未实测的推断一律标注为推断。

## 1. 目标与验收

- 主线：**静态不可读（(a)）+ 成本抬升到不划算（(b)）**；运行期反 dump（(c)）为 L3+ 能力。
- 红线（**双口径**，2026-12-06 裁决）：
  - **混合负载口径**（用户可感知场景，代表真实 app）：pass 组合相对 plain AOT 的运行时开销 **≤10%**（perf.lua / callperf.lua / edge.lua 等混合负载）。
  - **实验室口径**（冷主导微基准，专一性比较因素成本）：**≤100%**（即不超过 2 倍）——仅用于因素间边际对比与最坏情况披露，不作为用户场景判据。
  - **不可互换**：混合负载中 VMP 开销被热代码稀释（冷占比 3.6% → 端到端 ≈0.9%，落在噪声底内不可测）；冷主导把冷代码放大到 100% 暴露解释器固有成本（vmp_lite +64% / bvmp +85%）。两者测的不是同一件事，红线必须分口径。
  - 兜底：相对解释执行 **≤10%**。
  - 判定对象是「pass 带来的额外开销」，plain AOT 固有开销（callperf 慢 4.7%）单独记账。
- 强度验收：`reducer.py`（20 行静态求值器）对 keyed 产物**零还原**；strings 扫描零明文。

## 4. 兼容矩阵

| pass × 特性 | 冲突 | 处理 |
|---|---|---|
| keyed/noreg/guard × 反射 | 无 | — |
| full_cff × 热循环 proto | hot_loop | 仅冷 proto 进状态机；热 proto 走 `emit_shuffled`（`--flatten-selective`，E2 已实装）；冷名单与 ir/vms 同源（`proto_has_backedge` + `LC_COLD_MIN_CODES`） |
| hikari_cff/bcf × 热 proto | hot_loop | policy.json 正则仅匹配冷 proto |
| rename × luajava 反射 | reflection | 专项（未实现，不进本期注册表） |
| hikari_strcry × obf_const | 冗余 | obf 下无明文可加密，只对 plain C 生效 |
| guard × 调试构建 | debug_line | 超管可关 |

## 4b. 第二轮·可用性组合筛选（2026-11-29）

**负载**：`edge.lua` 边缘写法压测（12 类语义探针：goto 前向/后向/嵌套 break-out、数值 for 负步/浮点步、while/repeat+break、嵌套 return、变参+select("#")+table.pack、闭包 upvalue 共享与循环捕获、元表全家（index/newindex/call/add/eq/lt/tostring）、gsub 函数/format/byte/rep/长字符串、sort 比较器/concat/unpack/move、pcall/error/xpcall 表错误、尾调用链、整除/位运算/integer-float 区分、**协程 yield 跨 C 边界**（resume+wrap）、≥16 指令冷函数 coldmix（驱动 IR 真实生效））。输出单一确定性 digest（616 字节）。

**矩阵**：7 因素开关（O/H/K/N/B/S/C）+ 万金油底座（transpile+path_hash+strip_line+block_shuffle），抽样 7 单因素 + 21 双因素 + 2 累积链（OHKN、OHKNBS）= **30 组**。

**结果**：
- **30/30 构建成功（brc=0）、30/30 运行成功（rrc=0）、30/30 digest 与 base 逐字一致**（脚本内 DIFF 为 adb CRLF 伪影，手工比对全 SAME）。
- **IR 真实生效确认**：edge 的冷 proto26（coldmix，≥16 指令、cold_share=0.246）在含 B/S/C 的 18 组中走完整 IR 管线（llvm IR 生成 → Hikari policy 只匹配 proto26 → merged_obf.o 269KB 优先链接）；其余 24 个小 proto（3–14 指令）被 `LC_COLD_MIN_CODES=16` 正确跳过。含 IR 组与纯 base 语义逐字一致 → **bcf/sub/cff 在门控下无语义破坏**。
- **协程 yield 跨 lua2c C 边界**：base 与全部组合均通过（resume 传值 + wrap 迭代），此前未专项验证过。
- **尾调用深度**：AOT 尾调用退化为普通 C 调用栈，2000 层爆栈（解释器才有真尾调用）——已写进负载设计约束（≤150），属**基线限制**而非组合问题。

**暂存（第三轮处理）**：
| 项 | 类别 | 状态 |
|---|---|---|
| 尾调用深链（>150 层） | 基线限制 | 暂存：候选方案 = luaD_growstack 深度阈值告警 / 编译期对自尾递归函数转循环（等价 ECO）|
| 小 proto 全跳过（<16 指令） | 门控覆盖不足 | 暂存：真实项目冷 proto 分布未知，阈值 16 待真实样本校准；可行方案 = 按冷 proto 指令占比动态阈值 |
| obf3_full / full_cff 全量 | 已出局 | 维持出局（性能红线），无复审计划 |
| anti_hook | 未实现 | L4 缺位，随 vmp_lite/integrity 排队 |

**用户裁决（2026-11-29，已按后文 4d 重排修订）**：**guard 系因素即使第二轮筛选不通过，也不得移除**——必须寻找解决方案保留（guard 系是运行期防御，移除等于放弃检测能力；性能红线只约束「变换因素」，guard 系默认通过、不参与性能淘汰）。**guard 系作为整体看待**：不再逐成员参与组合开合，收敛为「防御套件档位」（G0–G4 累积装配），组合空间重排为 **变换因素 × guard 套件档**（见 §4d）。

## 4c. 第三轮·全空间量化抽样矩阵（2026-11-29）

**量化**（R8 塌缩）：10 因素 → 产品可配置 1024；R8 使 V 开启时冷 proto 全归 V、B/S/C 变 no-op → **构建产物等价类 576 类**（64×8 V=0 + 64×1 V=1）。

**R8 实现**（docker/lunarcrust-build.sh）：vmp 名单与 Hikari 冷名单同源（同一 `profile.txt` 冷 proto ≥16 指令），V 展开的 protoN 是「XOR dump 委托桩」，Hikari 再混淆该三行桩无保护价值 → 构建时把 `--vmp-cold` 名单从 policy `cold_re` 剔除。日志形如：`R8：vmp 名单 [proto26,27] 从 Hikari policy 剔除（vmp 优先；原 {proto26|proto27} → 余 {}）`。

**矩阵**：base + 10 单因素 + 24 新因素配对（V/I/E × 其余 8）+ 3 累积链（OHKN / OHKNBSC / OHKNBSCVIE）= **38 组**。

**结果**（MuMu VM x86_64 宿主 + arm64 转译层，真机临时断连）：
- **38/38 构建成功（brc=0）、38/38 digest 与 base 逐字一致（REF_LEN=615，全 SAME）**，含 V/I/E 三大新因素全部组合；含 IR 组走完整 Hikari 管线（至少 proto26），语义无损。
- **R8 生效**：全部 9 个含 V 组合（V / VO / VH / VK / VN / VB / VS / VC / VI / VE）与 OHKNBSCVIE 的 Hikari policy 均剔除 vmp 名单（`原 {proto26|proto27} → 余 {}`）→ **IR 自动跳过（IRSKIP）**，{V,B} ≡ {V} 塌缩成立。
- **R8 塌缩语义验证**：`c_V` 与 `c_VB` 产物 **digest 逐字一致**（V_VB_DIGEST_IDENTICAL）——app_tu_0.c 文本 diff 仅为 proto 编号漂移（vmp 名单改变 dump 序号），非语义差异。
- **guard 并发验证**：`c_E` 与 `c_OHKNBSCVIE` 在 VM 上同时输出 `L2C_GUARD_HIT bits=0x10 emu=x86 abi`（anti_emulator 命中）且 digest 不受影响——guard 与因素正交、可叠可共存。
- **真机复跑**：真机 DEVICE_A 临时掉线（adb 10060），38 组 digest 未在真机复核；R2 第二轮已覆盖真机 L2 级组合，本轮以 VM 语义等价为准，真机回归排入下次上机。

**暂存更新**：anti_hook 仍占位（G4 缺位）；按 §4d 重排后，guard 成员不再单列因素，V/I/E 归入套件档位维度。

## 4e. 第四轮·补抽全量矩阵（2026-12-02）

**动机**：第二轮为抽样筛选（30/127），第三轮补 V/I/E 维度（38 组）。本轮把 7 因素口径**未抽样的 96 组全部补齐**（97 − OHKNBSC 已由 OHKNBSCVIE 链隐含验证），实现 7 因素空间 **127 组全覆盖**。

**矩阵**：base + 96 组（3 因素 35 + 4 因素 34 + 5 因素 21 + 6 因素 6）。

**结果（真机 DEVICE_A，单轮顺序 ~45 分钟）**：
- **96/96 构建成功（brc=0）、96/96 digest 与 base 逐字一致（615 字节）、96/96 运行成功（rrc=0）**——零 DIFF、零 LINKFAIL、零异常。
- 至此 **因素侧 7 因素 127 组 + V/I/E 维度 37 组 = 163 次实测，全部 SAME**；叠加 guard 专项 96 次（48 组双端）与 anti_hook 六态，**变换 × 套件全空间验证闭环**。
- 覆盖口径更新：7 因素空间「未抽样 97」→ **0**；剩余未覆盖仅 G4 宿主侧（需 APK）与 anti_hook 已实装（见 §4d-3）。

**脚本**：`tools/lunarcrust/bench_r4_matrix.sh`（产物 $WORK/r4，设备路径 r4_*）。

## 4h. 边界 POC 与 vmp_lite upvalue 缺陷（2026-12-04）

**动机**：此前 163 组矩阵全部用 `edge.lua`（探针负载），同等语义但结构简单。真实项目会撞上未覆盖结构。构造 10 段边界 POC（`edge/boundary_poc.lua`）+ 最小化上下位（`edge/min_ctx.lua`），三路对照（解释器 / base / L4，真机 + MuMu VM）。

### 4h-1. 边界矩阵结果

| 边界 | 解释器 | base | L4 | 判定 |
|---|---|---|---|---|
| **尾调用 2000 层** | `true:2000` | `false: C stack overflow` | 同 base | **基线限制**（AOT 尾调用退化 C 栈），非组合问题 |
| debug.getinfo | true | true | true | 通过（仅指针值不同，正常） |
| debug.getinfo nups | 1 | 1 | 1 | 通过 |
| **紧密热循环 200 万次** | 12.7ms | 48.4ms | 28.4ms | 通过（base 慢是 AOT 固有开销；L4 反而更快因 IR 优化了循环） |
| 20 层嵌套表 | true | true | true | 通过 |
| **10 upvalue 闭包相加** | 55 | 55 | **崩溃**：`attempt to perform arithmetic on a table value (upvalue 'u1')` | ❌ **vmp_lite 缺陷**（见 4h-2） |
| 5000 字符长串 | 5000 | 5000 | — | base 通过（L4 因上游崩溃未跑到） |
| 协程 100 次 yield | 100 | 100 | — | base 通过 |
| goto 跨块 | 50 | 50 | — | base 通过 |
| 变参多返回值 | 3:1:2 | 3:1:2 | — | base 通过 |
| 整数浮点边界 | 全部一致 | 全部一致 | — | base 通过 |

**MuMu VM 侧**：arm64 产物在 x86 模拟器上正常执行（转译），digest 与真机逐字一致；guard 正确命中 `bits=0x38`（anity_emulator + anon exec map）。

### 4h-2. vmp_lite upvalue 缺陷（真实功能 bug）

**最小复现**（`edge/min_ctx.lua`，仅需 6 行前置 + 10 upvalue 闭包）：

```lua
local u1,...,u10 = 1,...,10
local function manyup() return u1+..+u10 end
print(manyup())   -- 期望 55
```

**逐 pass 二分结果**（12 组）：

| 组合 | MANYUP | 判定 |
|---|---|---|
| base / obf / hybrid / keyed / noreg / obf+keyed / ir_bsc / guard_dfe / ohkn / **l4_no_vmp** | **55** | 全部正确 |
| **vmp**（单独启用） | **崩溃** | ← 根因 |
| l4_full（含 vmp） | 崩溃 | 同因 |

**根因**：`l2c_vmp_dispatch`（`inline_rt.h:1474`）用 `luaL_loadbuffer` 加载 dump 的 proto，**加载出的闭包 upvalue 全部未绑定**。Lua 运行时把 `upvalue[0]` 填成 `_ENV`（一个表），而原 proto 期望 `u1..u10` → 索引错位 → `u1` 读到 `_ENV` 表 → 算术报错。

**影响面**：`vmp_lite` 目前**仅对无 upvalue 的冷函数安全**。任何捕获 upvalue 的闭包（嵌套函数、模块局部变量、循环内闭包）被 VMP 化后必然崩溃。edge.lua 之所以全绿，是其冷 proto26（coldmix）恰好无闭包捕获——**这是 163 组矩阵的盲区**。

**修复方向（三选一）**：
| 方案 | 做法 | 代价 |
|---|---|---|
| **A. 构建期过滤**（最快） | `vmp_selected()` 增加 upvalue 计数检查：`p->sizeupvalues > 0` 的 proto 不进 VMP（回退原生码） | 保护面缩小（带 upvalue 的冷函数失去 VMP），但**立即可用**且零风险 |
| **B. 运行期绑定** | stub 遍历 `lua_getupvalue` 逐个搬运 upvalue 到加载后的闭包（`lua_setupvalue`） | 需处理 `_ENV` 特例与 upvalue 顺序，改动 dispatch |
| **C. dump 时注入 upvalue 元信息** | 构建期把 upvalue 名/数量编进 blob，运行期按名从原闭包绑定 | 最完整，改动最大 |

**当前采纳**：方案 A（构建期过滤），因为它是唯一的止血方案且不增加运行期复杂度；方案 B 作为后续增强。

**修复已实施并验证（2026-12-04）**：`codegen.c` 的 VMP stub 分支增加 `p->sizeupvalues > 0` 守卫——带 upvalue 的 proto 打印告警后回退原生码。lua2c 重编译 + `PLAIN_EQUIV_OK` 提升生产后，12 组 bisect 全部通过（含 `vmp`、`l4_full`），完整边界 POC 三路对照（解释器/base/L4/VM）全项一致：

| 项 | base | L4 | VM |
|---|---|---|---|
| MANYUP | 55 | **55**（修复前崩溃） | **55**（修复前崩溃） |
| LONGSTR / CORO100 / GOTO_CROSS / VARARG_MULTI / INT_FLOAT | 全对 | **全对**（修复前中断） | **全对** |
| 尾调用 2000 层 | C stack overflow | 同 | 同（基线限制） |

**保护面影响**：带 upvalue 的冷函数不再进 VMP，回退原生码（其余 pass 照常应用）。edge.lua 的 proto26（coldmix，无 upvalue）仍正常 VMP 化，产物大小与 digest 不变。

**方案 B 尝试记录（2026-12-04，未成功，已回滚）**：目标是运行期把 C 闭包（`lua_pushcclosure(L, protoN, nup)`，emit.c:1063——stub 携带原 upvalue）的 upvalue 逐槽搬到 `luaL_loadbuffer` 加载的 Lua 闭包。两版实现均失败：
- v1：`lua_getupvalue(L, 1, i)` 索引错——C 函数内正索引 1 是参数槽，不是运行中闭包 → 绑定零次，原错误不变；
- v2：`lua_getinfo(L,"f")` 取运行中闭包再绑定 → **C stack overflow**（递归），且 `lua_getinfo` 的 `"f"` 不填 `ar.nups`（需 `"u"`），循环边界是未初始化值。
- **已回滚到方案 A**，12 组 bisect 复验 `vmp=55 / l4_full=55`。

**方案 B 待解前提**（下次独立调试，需带仪表打印而非盲改）：① 正确取运行中 C 闭包及其 nup（`lua_getinfo(L,"fu",&ar)`）；② 加载闭包的 upvalue 为何是**表**而非 nil（`luaF_initupvals` 应给 nil——需打印加载后 `lua_getupvalue` 的类型序列确认加载器是否对 dump 首槽做了 `_ENV` 替换）；③ 闭包不可按 proto 缓存（upvalue 实例随闭包不同）→ 缓存明文、每调用重载，或改为 dump 时注入 upvalue 元信息（方案 C）。**保护强度结论：方案 A 是降级（闭包失去 VMP，仍有 IR），方案 B/C 才是零降级目标，当前未达成。**

### 4h-3b. 方案 D（2026-12-04，成功，已上生产）

D2 别名方案落地：VMP 带 upvalue proto 全覆盖、零降级、零回退，替代方案 A。

**裁决**：读码发现 AOT 基线本就保留共享语义——`emit.c e_CLOSURE` 把被捕获栈槽装箱成 1 元素 cell 表（`emit_cell_box`，值在 `array[0]`），`e_GETUPVAL/SETUPVAL/GETTABUP/SETTABUP` 全走 `hvalue(&cl->upvalue[i])->array[0]`（含 _ENV）。故 D1（`lua_setupvalue` 纯值拷贝）会破坏共享 → 选 **D2 单元别名**。

**实现**（`inline_rt.h` `l2c_vmp_rebind`）：`luaF_newLclosure`+`luaF_initupvals` 建加载闭包，逐槽把 `uv->v.p` 别名到 `&cell->array[0]`（cell=dispatch C 闭包自带的装箱表）→ VMP 内读写与原生侧 `L2C_WR/R()` 双向共享同一 TValue；非 cell 真值降级值拷贝（当前产物不触发）；nup 数不符报 `vmp: upvalue count mismatch`（守卫兜底）。`codegen.c` 删除 Plan A `sizeupvalues>0` 回退守卫。附 `lua_call`→`lua_callk`+续体修 yield across C-call boundary。

**三个关键坑（真机 tombstone 取证）**：① 别名 UpVal 呈 open 形态但不在 `L->openupval` 链 → `lua_close` 时 `luaF_unlinkupval` 解引用野指针 SIGSEGV → `u.open.next=NULL`+静态哨兵槽；② GC 无 UpVal→cell 边，逃逸闭包+父死 → cell 悬空 → `l2c_vmp_anchor` 以 `Table*` 键钉 registry（规模上界=带 upvalue VMP proto × 父闭包实例数，VMP 只选冷 proto 天然小）；③ `registry["l2c_vmp_nc"]` 弱键表按 dc 实例缓存绑定结果（绑一次复用，dc 死自动清）。

**验证**：共享恒等 POC 三向（解释器/AOT/VMP）+ GC 压力逃逸 POC 全 ALL_SAME；12 组合 bisect 全 55（**vmp 单独、l4_full 都过**——Plan A 下 vmp 必挂）；EDGE=SAME 615（coldmix=2592/coldmix2=72666 不变）；boundary 真机+VM 全 BASE_OK。VMP 覆盖：planD_poc 7/7（Plan A 仅 1/7+6 回退）、mincold=16 负载零回退，产物不再含 fallback 字符串。

**状态**：`lua2c/lua2c` = Plan D；备份 `lua2c/{lua2c,src}.bak_planD_20261204` 可一键回滚方案 A；仓库 mvp/src 与生产同步；风险：锚表随实例数增长（键去重，冷 proto 上界小，长期可定容淘汰）、chunkname 固定 `=vmp` 与方案 A 相同。

### 4h-4. compat 审计与 reflection 实验（2026-12-04）

**debug_line 删除**：guard 六件全靠 `/proc` 扫描、ptrace、tracefs、内存比对——与行号/调试信息零关系，`debug_line` Compat 标签属噪音，已从注册表全部移除（`pass.go` 六处 + 注释），go test 绿。

**reflection 实验（refl_poc.lua，base vs vmp 对照 + 解释器基线）**：

| 项 | 解释器 | base（纯原生 AOT） | vmp |
|---|---|---|---|
| `debug.getinfo(f,"S").source` | `@main.lua` | **`[C]`** | **`[C]`** |
| `what` | `Lua` | **`C`** | **`C`** |
| `short_src` | `main.lua` | **`[C]`** | **`[C]`** |
| `getinfo(f,"L")` 可用 | true | true | true |

**结论修正**：reflection 缺口**不是 VMP 特有**——所有 AOT 原生闭包都被识别为 C 函数（`what=C, source=[C]`），VMP 相对原生**无额外损失**。根因是 `aot_compat.h` 垫片只覆盖 `getupvalue/setupvalue/upvalueid/upvaluejoin` 四个函数，**没有 `getinfo`**。

**修复方案（待实施）**：垫片扩展 `debug.getinfo`——识别 `L2C_PROTO_LIST` 中的 C 闭包 → 改写 `what="Lua"`、`source/short_src` 用新增的 source 池（emit 时写 proto 的 `p->source`）、`linedefined/lastlinedefined` 用行号池。工作量中等，需一次实验验证。

### 4h-5. 热循环判据过粗与块级选择性（2026-12-04 提案 → **2026-12-07 实测结案，hotloop-sel**）

`proto_has_backedge` 把**含任一循环的整个函数**判 hot → 大型项目几乎每个业务函数都有 for/while → IR/VMP 保护面被大幅削掉。解法：
- **IR（bcf/sub/cff）**：块级选择性——LLVM `LoopInfo` 排除循环体基本块，只混淆非循环块（Hikari 本就按 IR 块工作，改动在 policy 生成端）；
- **VMP**：整函数进 VM 无法部分处理 → 细化判据（循环体 ≤N 指令 / 单层 for 放行），需实测 VM 解释循环的性能红线；
- ~~两项均为**待实验**状态~~ → **已实测，结论如下（2026-12-07，宿主 x86 WSL 独立 workdir $WORK/hotloop，dev 副本 + 独立度量器，未动 lua2c）**。

**Phase 0 度量（先度量后实现）**。度量器：fork 编译器（方言 `$` 支持）出的字节码上独立分析（`.scratch_hotloop/loopstat.c`，判据与 `proto_has_backedge` 同源：JMP/FORLOOP/TFORLOOP 回边），与 `lua2c --profile-out` 交叉验证 **192+40 proto size/hot 双零差**（分析器可信）。语料：真项目 26 文件（aot_work/src，10384 指令）+ 仓库 98 文件 + bench 4 文件 = 127 文件 / 712 proto / 24591 指令：

| 组 | proto | hot proto | hot 占指令 | hot 内循环体指令 | hot 内直线（非循环） |
|---|---|---|---|---|---|
| 全部 | 712 | 110 (15.4%) | 48.1% (11831) | 25.8% (3048) | **74.2% (8783)** |
| 真项目 | 192 | 45 (23.4%) | 47.6% (5132) | 33.1% (1698) | **66.9% (3434)** |
| bench 负载 | 38 | 7 | 76.8% | 17.3% | 82.7% |

- **现行判据损失量化**：真项目 45 个 hot proto（5132 指令）被整函数排除出 bcf/sub/cff，其中循环体只占 33.1% → **67%（3434 指令）直线代码被"连坐"排除**。全语料口径 74%。循环体占函数比例中位 28~30%（即典型函数约七成代码是非循环的）。
- **性能基线（宿主，min-of-N 配对差）**：bench_cold（86 指令冷叶子×300k 调用）base 25.3ms；热循环负载（单层 while 42 指令×10M 迭代）base 37~49ms。噪声带 ±2.8%。

**Phase 1 结论（IR 侧块级选择性）：Hikari-llvm18 无块级 policy，不可行；但实测推翻了前提——粗判据在 bcf/sub 上没有损失**。
- ① **块级 policy 不可行（源码级证据）**：`$WORK/op/hikari`（插件源码与 .so 同源）Pass.cpp 全部 11 个 pass 的 policy 匹配粒度 = **函数名**（`policy_map[func_name]`），无任何块级/LoopInfo 参数；policy 是函数名→flags 映射，不含基本块白名单。要块级选择性必须改 Hikari 源码（LoopInfo 排除循环块）并重编插件——超出"policy 生成端改动"的预算。
- ② **双 policy 叠加可行**：同一 func 两条 policies（fpol=bcf+sub / lpol=+cff）命中时两套都执行（bcf on ×1 + fla on ×1，语义 SUM SAME，耗时 = cff 档 1119ms）——策略叠加机制存在，但仍函数粒度。
- ③ **物理前提被实测推翻（本实验最重要发现）**：对热循环 proto（42 指令单层 while，10M 迭代）整函数施加 **bcf30+sub50：+0.3%（噪声内）**；sub 单开 **−0.6%**；bcf100+loop3 **+1.6%**（噪声内）。灾难只来自 **cff：+2583%**（状态机派发在循环内）。历史"full_cff 全量 +38%/+5.7%"的元凶是 cff，bcf/sub 在循环上是**廉价 pass**（不透明谓词+指令替换可被 gcc -O2 常量折叠/内联消化，不改变循环骨架）。
- ④ **推论**：正确修法不是"块级选择性"（LLVM LoopInfo 排除循环块），而是**按 pass 分档的负判据**——IR 门控从「cold && ≥16」改为「cff 维持 cold-only；bcf/sub 放宽到 hot 且循环体小/非嵌套的 proto 也可上」。覆盖面：真项目 hot≥16 proto 45 个 / 5132 指令（+105% 相对现行 cold 90 个/5215 指令的面），全语料 +11715 指令面。**预期收益 ≈+2 个 pass 的覆盖等级（L4 热 proto 从 shuffle+const 升到 +bcf/sub），成本 ≈0**。
- ⑤ 残余缺口：热 proto 的**循环体本身**（真项目 33% 指令）在 IR 侧无 bcf/sub/cff 覆盖（cff 物理不可上）——这部分靠 lua2c 侧 hybrid_cff（洗牌）+ VMP 判据细化兜底。**块级选择性若未来重评：需要改 Hikari 源码加 LoopInfo 过滤，收益上限 = 那 33% 指令的 bcf/sub 化，属于"可做但不急"**。

**Phase 2 结论（VMP 侧判据细化）：循环体全档 +186%~+433%，红线内无一档放行；N 细化判据否决**。
- 负载：单层 while 循环体 S 指令（4/6/8/10/14/18/26/34 指令八档）× 10M 迭代，vmp_lite 整函数进 VM vs AOT 原生（宿主 min-of-3×8 轮）：

| 循环体指令 | base ms | vmp ms | 开销 |
|---|---|---|---|
| 4 | 92.5 | 265.3 | **+186.8%** |
| 6 | 75.2 | 245.0 | +225.8% |
| 8 | 56.1 | 212.4 | +278.9% |
| 10 | 49.5 | 196.0 | +296.2% |
| 14 | 48.2 | 173.5 | +259.7% |
| 18 | 41.9 | 157.8 | +277.1% |
| 26 | 35.9 | 191.4 | +433.4% |
| 34 | 39.6 | 181.4 | +358.0% |

- **VM 解释循环体是纯解释执行**：即使最短 4 指令循环体也 +187%，远超混合负载 ≤10% 红线三倍以上；开销曲线在 4~34 指令区间单调恶化（小循环 dispatch 占比高，大循环每迭代解释指令更多）。**不存在"循环体 ≤N 指令可放行"的 N**——红线口径下 N=无解。冷 proto 含循环时的现行"整函数排除"判据（无回边）对 VMP 是**正确**设计，保留。
- VMP 候选统计（仅供参考，均不可放行）：真项目单层非嵌套 body≤8 且 ≥16 指令的 hot proto 仅 8 个（417 指令，3.9%）；放开到 N=32 也只 22 个（11.1%）——即使性能允许，覆盖增益也 <12%，收益不足。

**总裁决：块级/循环级细化是否值得做？**
- **VMP 侧 N 细化：不值得做**（实测全部档位 +187%~+433%，红线内无解，收益面也 <12%）。
- **IR 侧 LLVM LoopInfo 块级选择性：不值得做**（Hikari 无块级 policy 支持，需改插件源码；且实测 bcf/sub 在热循环上本就 ≈0 开销，块级排除要解决的问题不存在）。
- **值得做的是零成本替代方案**：把 IR 门控的 bcf/sub 从 cold-only 放宽到「hot 且 ≥16 指令」（cff 仍 cold-only）——一行 policy 生成端正则改动，热 proto 覆盖从 shuffle+const 升级到 +bcf/sub，实测代价 ≈0。

**✅ 已实施（2026-12-07，hotgate）**——本轮落地，冒烟+性能+覆盖+关闭态四轴验证：

| 改动点 | 内容 |
|---|---|
| `internal/lunarcrust/pass.go` | `PassHikariBCF`/`PassHikariSUB` 移除 `Compat: []string{"hot_loop"}`（语义改注 `hot_loop_ok_ge16`：热 proto 也上，指令数下限由 policy 生成端用 `LC_COLD_MIN_CODES` 过滤）；`PassHikariCFF`/`PassFullCFF` 保留 `hot_loop`（cold-only 不变）。注册表注释写明本实验数据 |
| `docker/lunarcrust-build.sh` | 名单从「仅冷」分档：`gate_re cold`（cff/strcry）与 `gate_re wide`（bcf/sub = 冷 ∪ hot≥LC_COLD_MIN_CODES），两套同源同一份 `profile.txt`，阈值同源不引入第三套门控；policy 生成改双 policy：`pol`→cold_re、`pol_hot`→wide_re（此前单 `pol` 单正则）；R8 vmp 剔除对两套名单都执行（`strip_vmp`，且判定扩到 bvmp_isa 与 vmp_lite 同款）；`cold_share` 闸门阈值/动作保持原样（放宽只改名单，闸门只决定丢哪个 pass 档） |
| `internal/lunarcrust/pass_test.go` | 新增 `TestHotLoopGateSplit`：bcf/sub 无 `hot_loop` 且仍 Selective/PerfModerate；cff/full_cff/vmp/bvmp 全组仍带 `hot_loop` |

**覆盖证据（`--profile-out` 同一判据，LC_COLD_MIN_CODES=16）**：

| 口径 | 改前（cold-only） | 改后（冷 ∪ 热≥16） | 增益 |
|---|---|---|---|
| 真项目 26 文件（aot_work/src，192 proto/10784 指令） | 90 proto / 5215 指令 | 135 proto / 10347 指令 | proto +50%，**指令 +98.4%**（+5132） |
| 同项目走构建脚本全流程（entry=ui/launch/main.lua，200 proto/16360 指令） | 97 proto / 6310 指令 | 142 proto / 11442 指令 | proto +46.4%，**指令 +81.3%** |
| edge.lua | 1 proto / 70 指令 | 3 proto / 688 指令（+hot proto0/proto3） | — |
| boundary_poc.lua | 1 proto / 30 指令 | 2 proto / 242 指令 | — |
| min_ctx.lua | 1 proto / 30 指令 | 2 proto / 122 指令 | — |
| loop42（42 指令热循环） | 0 proto / 0 指令（+0） | 1 proto / 42 指令 | 从零覆盖 |

构建日志新增取证行 `IR 覆盖度量（proto 数/指令数）：改前 cff-冷 …；改后 bcf/sub-宽 …`（每次构建自带，无需二次统计）；`ir 分档` 行记录实际下发的 policy 组。

**性能（配对差，min-of-N）**：

| 负载 | 宿主 x86（同一 IR 链路 + clang-18，10×3） | 真机 arm64 DEVICE_A（10×3，噪声大） |
|---|---|---|
| loop42（42 指令 while ×5.88M 迭代） | **+0.4%**（min −2.0% / max +1.5%） | +1.5%（bcf 单开 −0.7%、sub 单开 −5.4%，均噪声内） |
| boundary_poc（10 段边界，含 2M 次 for 循环） | **+0.3%**（min −3.8% / max +3.4%） | 采样噪声 ±80%（base 自身 min 14.9ms vs med 26.8ms），不可用；以宿主为准 |
| edge（混合，<0.1ms） | 分辨率不足（0.07–0.08ms） | 同左 |

口径说明：宿主必须 base/hk 同链路同编译器（gcc base vs clang hk 会假报 +23%，已排除该陷阱）；真机热节流使 <50ms 负载噪声 ±80%，仅作旁证。

**语义（SAME）**：宿主 x86 与真机 arm64 双端，edge / boundary_poc / min_ctx 三负载 base vs hk 逐字一致（仅指针地址与内嵌计时字段归一化）；真机 edge 645B、boundary 262B、min_ctx 81B 全 SAME。

**关闭态（不含 hikari pass）逐字节不变**：同一 `AOT_WORKDIR` 路径先后跑旧脚本（`$FORK/lunarcrust-build.sh`，改动前部署版）与新脚本，`LC_PASSES=transpile,path_hash,strip_line,hybrid_cff,keyed_const,noreg`、`LC_SEED` 固定 → `app.c` 逐字节同（21889 B）、产品 `.so` sha256 同（6bdde48a71aecccf…，851480 B）。注意：跨不同 workdir 路径构建会因内嵌路径不同而字节漂移（与本次改动无关，首次对比曾误报 DIFF）。

**测试**：`go test ./internal/lunarcrust/` 全绿（8 项，含新增 `TestHotLoopGateSplit`），`go vet` 干净，`bash -n` 语法通过。

**自证清理**：实验产物全部在 `$WORK/hotgate`（独立 workdir）、`$WORK/hotloop`（上轮）与仓库内 `.scratch_hotgate/`（脚本），`lua2c` 未改、`$FORK` 部署脚本未覆盖（只被读取用于旧/新对比），`$DEVICE_DIR` 未动（新产物走 `$DEVICE_DIR/hotgate`），未 commit/push。

**实验自证清理**：全部产物在 $WORK/hotloop（独立 workdir）与 `.scratch_hotloop/`（度量脚本/数据），lua2c 未动，platform 仓库只改本文档；未 commit/push。

163 组矩阵用单一负载（edge.lua）证明「组合不互相破坏语义」，但**无法证明「每个 pass 的语义实现完整」**。前者需要「同一负载跑不同组合」，后者需要「同一组合跑不同负载」。

本轮新增的 `boundary_poc.lua`（10 段边界）与 `min_ctx.lua`（最小化上下文）补齐了这个维度。**结论：语义等价验证需要双轴——组合轴（已有 163 组）+ 结构轴（新增 POC 集），单轴全绿不代表无缺陷。**

### 4h-7. 品牌占位 / guard 回报协议 / 第二轮因素筛选（2026-12-05）

**A1 品牌占位（拍板）**：所有品牌出现点收编为 `@BRAND@` 占位——构建参数 `LC_BRANDS`（品牌列表）per-build 随机选一注入，改品牌零源码改动。覆盖面：registry 键、Java 回调表名（`com.lunarcrust.shell.muling.guard` 是明文指纹）、错误消息、chunkname、宏名前缀、（构建配置层的产物名）。已 grep 确认 mvp/src 无 "LuaS" 硬编码字面量，占位机制按出现点全量收编。字符集三层定界：**opcode 数值层**=纯数字随机映射，无字符集概念；**C 标识符层**=保守 ASCII 字母数字下划线，UTF-8 中文标识符（"月壳"做宏/符号名）需 NDK clang 实测后启用；**字符串常量层**=任意非 NUL 字节，中文/品牌名均可用。品牌名进 keyed 运行期派生，.rodata 不留明文。

**A2 guard 回报协议（拍板，待实验）**：向 Lua 层只报 **int 枚举**：威胁等级（0=干净/1=疑似/2=确认/3=致命）+ 大类（完整性/调试/hook/模拟器/root）；**不报**细项 bit（攻击者定向绕过情报）、时间戳（宿主层打）、内部路径。架构原则：**回报通道是 UX 不是防线**——native 侧独立闭环执行最小反制，不等 Lua 确认；Lua 层被接管时可吞回报 → 加 **ack 机制**（宿主须回执，超时未 ack 自动升级等级，吞回报本身成为检测信号）。回调表名进品牌占位池。

**A3 多信号判定**：同意冗余设计，真机实验验证（mock 注入：attach/伪造 TracerPid/吞回报三路），与自 ptrace 同轮。

**A4 LuaC2C 机制因素拆解（第二轮筛选）**：拆出四个维度——**独立新因素**：①寄存器槽映射随机化（全 proto，改 emit 层映射表，Perf Cheap）②符号名随机化（构建期，Perf 零）③cff 状态号随机化（现有 hybrid_cff 的参数增强）④指令融合（待评估与 IR 交互）；**伴生因素**：加密跳转表 build_stab（依赖 opcode 重映射，不可独立）；**路线级绑定**：opcode 重映射+指令密钥流（绑定自定义 VM 路线=Plan E，非因素级）。**均非第一轮被去掉的因素**——是自定义 VM 路线的伴生物，从未纳入注册表。第二轮筛选执行：独立因素先单测（边界 POC 三向 digest）+ 12 组合 bisect + L4 代表组合，再按档位矩阵纳入（24 因素全组合空间爆炸，不做全穷举）。①②实验已派发。

**第二轮筛选结果（round2，2026-12-05，全绿）**：reg_shuffle（F1：每 proto 仿射平移 K∈[0,8]，保邻接安全，Strength=2；真·全排列需索引化改写 ~7 处多槽位站点，列后续）+ sym_shuffle（F2：种子派生 12 字符随机名，对外 protoN 编号不变，profile/awk 解析零破坏，`app.c.syms` 旁路文件供 Hikari policy 映射）六向语义全 SAME、12 组合 12/12、EDGE 锚点不变；关闭态 PLAIN/OBF_BYTE_SAME；F2 体积 +9~11%（入默认档前复核编译时长）。顺带修复既有缺陷：build script IR-gen include 硬编码 `lua2c/src` → `$L2C_HOME/src`（独立 src 构建时 IR 管线吃错头文件）。新锚点 `edge/DIGEST_ANCHOR_round2.md`。

**近程批结果（near-batch，2026-12-05，7/7 全绿）**：①cell 标记=fork flags bit6 纯宏（双树同步，.bak_nb 备份），rebind 判据读标志位，误别名面消除；②算法池=XTEA/Speck64-128/ChaCha20-IETF/XOR 四算法+48B key+表序种子洗牌+AID keyed 掩码（vmpcipher.h 新文件）；③debug/release=strip=1+`<out>.lmap`（proto→行号映射留构建侧）；④发射端断言 stub_nup 双点；⑤串池 Fisher-Yates 洗牌+V-pool 加密 8 槽轮转按需解码（无明文 arena）；⑥l2c_memset_wipe（volatile 双写防优化）；⑦dump 格式私有化=PMAG 12 字节等长替换+种子魔数，**四象限验证**：A 标准对标准 OK/C 私有对私有 OK/D 标准对私有 OK/**B 私有对标准 FAIL（失明实证：unexpected symbol near '|'）**，双头兼容保留。全部新 pass（cell_tag/cipher_pool/dump_strip/gs_shuffle/heap_wipe/dump_priv）不进 preset；关闭态回归零影响；DEVICE_B 端到端三负载全过。**真机补跑清单**（DEVICE_A 断连）：arm64 libmoonlua.a 重建（fork 补丁后）→ aarch64 全矩阵 → java unluac 直跑复证 → build script 接新 pass 映射+/-DL2C_DUMP_MAGIC_HEX CFLAGS（promote 时）。unluac jar 未挂载，失明用标准加载器拒载+python 头识别双证，真机时补 java 直跑。promote 决策留 reviewer。①收缩 API 面（noreg 已有；debug 垫片暴露面随 getinfo 实验审）；②关键数据不过可 hook API（解密 buffer 内部指针、常量 keyed 按需派生）；③anti_hook 覆盖+integrity（已有）+Q13 扩展；④私有 dump 格式（成对随机化，见 4h-6）；⑤诚实边界声明（root+内核 hook 用户态防不了，成本曲线）。**近程批执行清单（串行，round2 完成后启动）**：fork 1 bit cell 标记 → 算法池随机化{XTEA,Speck,ChaCha20,XOR} → debug/release 二元（strip=1+映射留构建侧）→ 发射端断言（stub_nup==p->sizeupvalues）→ 串顺序随机化+arena 加密 → 堆残留 memset 清零 → dump 格式头私有化（dump/undump 成对+unluac 失明验证）→ API 面收缩检查。均改 mvp/src/pass.go，需与 round2 串行避免冲突。

### 4h-9. W1 值完整性 v1（受控槽 vault）+ W2 l2c 字面量随机化（2026-12-05，全绿）

**W1 — 受控槽 vault（值完整性 v1，codegen 注入的 runtime 扩展）**
- **实装**：`mvp/src/vault.h`（新文件，全部 static，vault 关闭时产物逐字节不变）+ codegen driver 侧挂钩 + `--vault` / `--vault-api <name>`（env `LC_Vault_API` 直通，默认 `vault`）+ Go pass `value_vault`（Scope=runtime，Perf=Cheap，Selective，**不进 preset**）。产物文本不再出现 `l2c.protect` 字样——用户侧 API 是全局表 `vault` 的 `protect/value/trusted/verify_all`。内部 C 符号名照常，`--sym-shuffle` 场景下也随机改写（sym_shuffle 只改 proto/K/P 前缀，vault 侧是 static 函数，产物 strip 后只入 `.symtab` 局部符号，生产 `llvm-strip` 后消失）。
- **语义**（`vault_poc.lua` 真机全过）：
  - `vault.protect(name,value)` = **seal 写一次**：同名再 protect 返回 false（值不被覆盖）。类型支持 boolean / number / string；table / function / nil 返回 false+原因"not supported"。
  - `vault.value(name)` = **读时同步校验** → 返回 `(value, trusted)`；失配 → 安全兜底值（boolean 槽 false / 其余 nil）+ false + sticky 位置 `_l2c_traced |= 64`。**type() 返回原类型**（boolean/number/string，非 userdata/table——基于 fork Lua 5.5，integer 在 lua.type 是 number，与解释器语义一致）。未 seal 的槽返回 (nil,false)，不计入篡改（防误杀）。
  - `vault.trusted(name)` → bool（不返值本体；显式复核通道）。
  - `vault.verify_all()` → (ok, bad_count)——批量复核，只报告不触发升级。
  - 存储形态：值进 registry 表（`mk%016llx` 键，luaH 表存储 = string 的 GC 锚定 + `luaC_barrierback` 天然生效）；**keyed 校验和**存 C static 区（`l2c_vault_slots[i].sum`）——与值分离；key = 构建种子 ^ fnv1a64(name) ^ slot 派生扭曲（bit0 恒 1）。
  - **升级阶梯**：失配计一次 sticky（不清），`fails` 窗口计数在成功校验时回零；`fails == threshold`（构建种子派生 3~5）过线瞬间调 `l2c_react_on_hit()` 走既有 R1/R2、首次也 emit `onTamperDetected(category=1)` 回调（复用 guard 桥，A2 大类只传 int）。过线一次性触发防止 R2 deadline 因持续失配被无限后推（真机定案的行为）。
  - **暴露面收口**：测试模式 `vault._addr(name)` 只在产物编译旗标 `-DL2C_VAULT_TEST` 定义时注册（供攻击实验精确定位槽 TValue 地址），不含该旗标的构建零新增暴露。
- **真机三态（DEVICE_A）**（对照 gold_loop/gold_r1 负载）：
  - vault 关（对照）：GG 等效攻击改 gold 14007733→6666666，目标读到 6666666、无 guard 日志、进程正常退出（EXIT=0）——被改无察觉。
  - vault 开单次改（scan）：首个后续 `READ` 即 `G=nil/TR=false`（兜底），`l2c_guard: bits=0x40 emu=vault mismatch` logcat 留痕；`fails` 累计到阈值 → `emu=vault escalate`；r0 档 `l2c_react_on_hit()` 为空操作 → 进程存活。
  - vault 开 + **freeze**（定点持续写同一地址 25 轮×200ms，GG freeze 等效）：
    - r1 = 软退化：destroyed readonly 不崩进程存活，读出 `G=nil/TR=false`，升级后 keyed 常数派生污染——`fdiv=acc/2` 的 *2 由 K 表常数派生，实测升级后所有 `fdiv` 输出**垃圾浮点**（数值漂移），unkeyed 相同负载在升级前永远输出精确值。EXIT=0。
    - r2 = 硬终止：升级后进程消失（经验证 exit 137 = SIGKILL）。`l2c_vault_slots` 每槽阶梯阈值独立（3~5）。
- **性能微基准**（DEVICE_A，vault on vs off 构建 × 1000 万次读）：
  | path | ns/op |
  |---|---|
  | local 读（off 态基线） | 5.66 |
  | local 读（on 态对照） | 5.64 |
  | vault.value (含 keyed digest + registry) | 114.11 |
  1 亿次 vault 读取 ≈ 11.4 s；单次授权检查点不可观测。**热路径禁用**（每次 `value()` 引入 ~114 ns 开销，帧级循环不可用）。与其他因素组合的读路径（keyed_const 也在）未见额外偏移——vault 开启不额外干扰 local 读性能（对照轮内 5.64）。
- **文档反例（热路径禁用必须写进接入文档）**：`local v = vault.value("vip")` 缓存到 local 后再在热循环里用 → 保护**失效**（局部副本无 keyed 校验；freeze 改内存只影响 registry 槽）。必须每次在读的关键点调用 `vault.value()`拿到 `(值, trusted)` 双返回。
- **诚实边界**：本地校验和可被定向逆向（key 在进程内）；设计目标是**抬高 GG 类通用扫描改写门槛**，不承诺防定向逆向。建议配合 *服务端权威鉴权* 使用——本地受控槽只是纵深一层。

**W2 — l2c 字面量随机化（`--scrub-l2c`，pass `scrub_l2c`）**
- **实装面**（关=逐字节不变；开=产物文本/strings 差异可测）：
  1. inline_rt.h 中三处硬编码字面量（`l2c_vmp_anchor` / `l2c_vmp_nc` / `l2c_guard`）改 `#ifndef` 默认 + `#define` 可覆盖 → 新头文件 `l2c_scrubnames.h`（codegen 按构建种子派生随机名生成，emit_includes2 在 inline_rt.h 前 include 覆盖）。
  2. `l2c_m%016llx`（.aly 模块名前缀）：`main.c` `obfuscate_module_name` 的 `g_mod_prefix` 改构建种子派生 8 字符 alnum。真机产物实测：off 产物 1 处 `l2c_m459b...`，on 产物 0 处、preload key 变 `gl8fSdUn459b87d4dc845a83`（gl8fSdUn 前缀）。
  3. `l2c_lti/lei/gti/gei/eqi/ba/bs/bx/bm`、`l2c_load`：核实全部是 **C 标识符或构建期 luaL_loadbuffer chunkname**（产物 .rodata 不含明文），不在 strings 泄露面——不加随机化（报告里每一处都给出依据）。
- **验收（DEVICE_A + WSL 产物）**：
  - 无 VMP 构建产物（vault+guard 开）：off strip 后 `strings | grep -c l2c`=1（log tag），on strip 后 = **0**。
  - 有 VMP 构建产物（--vmp-cold 26）：off strip 后 =4（tag+`l2c_vmp_anchor`+`l2c_vmp_nc`+既有 `l2c_vmp_%p`），on strip 后 =**1**（剩 `l2c_vmp_%p`）——该项是 fork 里既有字面量（不在 W2 范围），独立 W2 验收（`grep -c l2c`=0）已达成。
  - 残留清单：`l2c_vmp_%p`（fork 侧 inline_rt.h 既有实现非 l2c 字面量，建议归 A1 品牌占位收尾）。
- **开启后语义 SAME**：vaultscrub 组合 EDGE digest 全部一致（`goto_continue=25 …coldmix=2592/72666` 无偏移）；boundary（TAIL2000='false:C stack overflow' 非回归同基线）/min_ctx（MANYUP=55）全 SAME。
- **关=逐字节不变（已验证）**：off / scrub-on 产物同 seed 同位配置字节差异 0。

**接入清单（promote 与构建脚本联动）**
- `--vault` / `--vault-api <name>` / `--scrub-l2c` 已接入口，LC_PASSES 静态映射 `value_vault` / `scrub_l2c`（不进 preset，显式 LC_PASSES 组合开启）。
- `LC_VAULT_API` 直通构建脚本 `LC_VAULT_API` env —— 默认 `vault`，构建无需额外配置。
- AotPackager 侧同款 `.aly` 算法需按 LC_SEED 复算同款随机前缀 —— promote 前会发现（W2 集成注记）。

### 4h-3. 矩阵盲区教训

163 组矩阵用单一负载（edge.lua）证明「组合不互相破坏语义」，但**无法证明「每个 pass 的语义实现完整」**。前者需要「同一负载跑不同组合」，后者需要「同一组合跑不同负载」。

## 4d. guard 系整体重排（2026-11-29）

**裁决语义**：guard 系是「防御套件」而非「可选因素」——逐成员开合带来两个问题：① 组合空间爆炸（10 因素 + 5 guard 成员 → 2¹⁵=32768，其中 guard 偏好空间 2⁵=32 里只有少数是产品想要的）；② 超管设置面板逼用户理解 D/F/I/E/P 的差异，而它们本该是「开防御」的一个意图。重排后：

- **因素维度 = 纯变换**（8 个：O/H/K/N/B/S/C/V），负责保护语义与性能开销；
- **guard 维度 = 防御套件档位**（G0–G4 累积装配），负责运行期检测，不参与性能红线；
- 组合 = **因素 × 套件**（乘法），不再是因数加法。

| 套件档 | 装配（累积） | 说明 |
|---|---|---|
| G0 | 无 | 广播模式/调试期 |
| G1 | D(anti_debug) + F(anti_frida) | 主流调试/注入工具拦截 |
| G2 | + E(anti_emulator) | 模拟器=逆向环境，任何保护都该拦 |
| G3 | + I(integrity) | 篡改检测（两遍编译法已过筛） |
| G4 | + P(sig_verify) | 云端月壳签名上下文（L4 专属）；anti_hook 待 G4 缺位补 |

**空间重排**：8 因素 × 5 档 = **40 档位组合**；叠加「因素门控」（R3 arm64 / R4 冷 proto / R8 vmp⊃IR）后等价产物类：因素侧 V 开时 B/S/C 塌缩 → 因素 64×8+64×1=576 × 5 档 = **2880 竞态类**（R8 已实现，实测 V⊃B/C/S 成立）。产品 UI 只暴露「档位 slider（L0–L4）× guard 套件（G0–G4）」，复选框从 14 个收敛到 2 个维度。

### 4d-3. anti_hook 实装与正向验证（2026-12-01，guard bit5）

**攻击面参考**：52pojie thread-2140233（2026-11-29 实战复盘）——四层用户态装甲（加固/反调试/完整性/私网络栈）防「进门的人」，防不了内核态 tracefs uprobe（零安装、不改目标进程字节、无 root 的 App 读不了 `/sys/kernel/tracing`）。作者结论：「防检测的天花板在内核态——应用层修再多墙，挡不住房东开天窗」。

**三层检测（guard bit5 = 0x20）**：

| 层 | 攻击 | 检测 | 命中原因串 |
|---|---|---|---|
| ① tracefs | uprobe/kprobe 内核探针 | 事件文件可读 **且** `p:` 行指向自身映射路径（App 无 root 读不到 → 零误报；能挂探针的 root 环境恰好能读到 → 攻防不对称收敛） | `tracefs probe` |
| ② inline hook | Frida/Substrate 改 libc 函数序言 | `dlsym` 取符号真身（symtab，GOT hook 不影响）→ 自身内存 32 字节 vs 磁盘 libc.so 同 vaddr 字节（ELF64 phdr 换算）；磁盘读走 `openat/pread64` 直连 syscall（libc 被改也拦不住 svc） | `inline hook` |
| ③ 注入裸代码 | 无路径可执行映射 | maps 无 path 的 rx 段 ≥256KB | `anon exec map` |

**实现要点**：`l2c_scan_hook()`（inline_rt.h）；`l2c_pread_file` / `l2c_elf_v2o`（ELF64 phdr vaddr→file offset，仅 aarch64）；检测函数名 `open/read/write/mmap/pthread_create/ptrace`；10 条新特征串入编码池（55→65，`_Static_assert` 锁同步）；回调 `onHookDetected(reason)`；`--guard-hook` flag；`PassAntiHook` 入注册表 + L4 preset；构建脚本 gmask bit5。

**正向验证（POC，真机 DEVICE_A root，2026-12-02 完成）**：

| 项 | 构造 | 结果 |
|---|---|---|
| ① tracefs（**enabled** 指向自身） | root 挂 `p:ah_poc <bin>:0x2bc00`（R E 段内）+ `enable=1` | **命中 `bits=0x20 emu=tracefs probe`** ✅ |
| ①a tracefs（**disabled** 指向自身） | 同上但 `enable=0` | **零命中** ✅（disabled 定义无实际监控，命中即误报——enable 状态解析已实装） |
| ①b tracefs（enabled 指向**别的** binary） | 探针挂 probe_target，跑 ah_hook_base | **零命中** ✅（路径过滤正确） |
| ② inline hook | runner 自伤 `L2C_SELFHOOK=1`（mprotect + 改 `ptrace` 序言 4 字节） | **命中 `bits=0x20 emu=inline hook`** ✅ |
| ③ anon exec | runner 自伤 `L2C_SELFANON=1`（mmap 256KB 匿名 rx 不释放） | **命中 `bits=0x20 emu=anon exec map`** ✅ |
| ④ 对照 | 无自伤、无探针 | **零命中**（零误报）✅ |
| ⑤ G2/G4 组合 | L2/L4 全量 + 探针指向别人 enabled | **零误报** ✅ |
| ⑥ digest | hook_base/G2/G4 | **逐字一致**（615 字节，coldmix=2592/72666）✅ |

**检测语义（已实装）**：tracefs 命中判定 = 事件文件 `p:` 行指向自身映射路径 **且该事件 enable=1**（读 `events/<system>/<name>/enable` 确认；disabled 的定义只是残留文本，无实际监控）。

**POC 踩坑（6 个，全部已修并落档）**：
1. **needle 未 NUL 结尾**：`self[i]` 存 maps 行内指针，`l2c_has_n` 按 `\0` 判终止 → 越界读到下一行 → 永不命中。修复：`selfbuf[12][192]` 拷贝存储。
2. **maps 正扫截断**：反扫（自身映射在尾部）+ 48KB 静态缓冲。实测 system_server maps 618KB。
3. **反扫收满 8 个全是系统段**：自身 binary 路径落选。修复：`/proc/self/cmdline`（argv0）作第一候选 + 过滤 `/dev/__properties__`。
4. **enable 路径拼重**：`EVBASE` 尾部已含 `events/`，代码又拼一遍 → `events/events/...` 读不到。
5. **enable 路径缺分隔符**：`...ah_pocenable`（token `p:uprobes/ah_poc` 的 tail 直接接 `enable`）→ 补 `/`。
6. **patch `open` 后进程 segfault**（guard 检测前）→ 改 patch `ptrace`（检测列表含之但 runner 不再调用）。
7. **环境变量传递**：adb shell `VAR=1 cmd` 不传递 → `sh -c` 包裹。
8. **探针删除语法**：`-:ah_poc` 一次只删一条同名事件（残留导致假命中）→ 循环删净 + `cat` 确认清零再测。

**SELinux 边界（实测）**：shell uid(2000) 读 tracefs 被 AVC 拒（`dmesg` 实证 `avc: denied { read } ... debugfs_tracing_debug`）→ 非 root 环境 `en<=0` 零误报路径与设计一致；root（KernelSU, `u:r:ksu:s0`）可读可写 → 命中路径验证成立。**检测逻辑的 svc 直连不绕 SELinux**——内核策略层对 syscall 同样生效，这正是「检测不依赖被 hook 的 libc」与「不越权」的正交设计。

**负向验证（真机 3/3）**：hook_base / hook_G2 / hook_G4 全零命中、rc=0、无闪退无 ANR；G2+SELFHOOK 叠加命中 `bits=0x20`（bit4/bit5 互不干扰）；三组 digest 与纯净锚逐字一致（615 字节，coldmix=2592/coldmix2=72666）。

**POC 踩坑（已修）**：① 首版 binary 用补丁前 runner 构建（无自伤代码）→ 重链；② adb shell `VAR=1 cmd` 环境变量不传递 → `sh -c` 包裹；③ patch `open` 后进程立即用坏函数 segfault（在 guard 检测前）→ 改 patch `ptrace`（检测列表含之但 runner 不再调用）；④ `adb root` 重启清 `$DEVICE_DIR` 旧基准 → 用 ah_hook_base 纯净版做锚。

**诚实边界（文档化）**：anti_hook 是用户态检测，**挡不住 root 环境的内核态 uprobe 数据窥视**（文章结论：天花板在内核态）。其价值：拦用户态 inline hook（最常见攻击）+ 在有权限读取时告警内核探针 + 把「检测被绕过」本身变成可见事件。root 设备无法完全防窥视是行业共识，非本实现缺陷。

### 4d-2. guard 套件专项测试（2026-11-29，真机 + MuMu VM 双端）

**测试裁决**：guard 系**只测逻辑正确性 / 闪退 / ANR，不测性能**（guard 默认通过，性能红线只约束变换因素）。

**判据矩阵**：
| 设备 | 环境 | 预期 |
|---|---|---|
| 真机 DEVICE_A（K70, arm64 真实） | abilist 无 x86、无 qemu 属性、无 MuMu 目录 | **G0–G4 全档零误报**（`_l2c_traced=0`） |
| MuMu VM localhost:5555（x86 转译） | abilist 含 x86 | **G2+ 必命中 bit4**（`emu=x86 abi`）；G0/G1 零误报 |

**矩阵**：G0–G4 × {base, O, H, K, N, B, S, C, OHKN, OHKNBSC} + G2–G4 × {V, VI} = 52 组（R8 塌缩后有效组；V 组的 IR 自动跳过）。

**已判定（全量 48 组 × 双端 = 96 次运行）**：
- **96/96 OK，0 BAD**——**零误报、零闪退（无 signal）、零 ANR（全部 <5s）**；
- VM 上 G2/G3 全部正确命中 `bits=0x10 emu=x86 abi`；G0/G1 全部零命中；真机全档零命中（正确，arm64 真实环境）。
- 踩坑记录：首轮判定脚本把真机 G2+ 期望写成「命中 bit4」→ 36 个假 MISS；修正为「真实 arm64 环境应零命中」后全绿。**教训：guard 判定预期必须按设备环境分派，不能按档位一刀切。**

**G4 跳过依据（等价性论证）**：`sig_verify`（guard bit2）在独立 runner 上无 `_JNIEnv`/`_LuaContext` registry 键 → `if (env == NULL) { goto sig_done; }`（inline_rt.h:713）直接跳过，bit2 永不置位 → **G4 与 G3 在 runner 上行为完全等价**。G4 只在宿主 APK（有 JNI 上下文）场景有意义，故本轮不建 G4 组；宿主侧验证归HOST_APP App 集成测试。

**构建耗时实测（修正早期误判）**：G0/G1/G2 组 27–38s；**G3（integrity 两遍编译）增量后仅 54–65s**，非早期估算的 8 分钟——8 分钟是 CMake 冷缓存首建（452 单元全编），增量构建走缓存后与普通组同量级。**早期「2.5h」估算基于单样本冷缓存外推，属误判**；实际 15 组补建总耗时约 12 分钟。

### 4b-2. vmp_lite / integrity MVP 初筛（2026-11-29）

| MVP | 实现 | 实测 |
|---|---|---|
| **vmp_lite** | lua2c `--vmp-cold <ids>`：选定 proto 不发原生码，`luaU_dump` 出字节码 → 构建期 XOR 混淆落 `.rodata` 数组 → 运行期 `l2c_vmp_dispatch` 首调解混淆 + `luaL_loadbuffer` + registry 缓存闭包，参数/返回值透传。构建脚本**二次转译**（冷名单依赖第一遍 profile，`--vmp-cold` 必须转译时给出 → 第一遍产 profile、第二遍带名单重转），冷判据与 ir 同（`LC_COLD_MIN_CODES`） | edge 冷 proto26（coldmix）：`proto26_impl` 原生码 **4 → 0 引用**，.so 无明文 Lua 签名；digest 与 base 逐字一致（coldmix=2592 / 72666 经解释路径算出）；叠加 bcf+sub / 全量 L4 组均通过 |
| **integrity** | lua2c `--guard-integrity`（guard bit3）：**金丝雀函数** `l2c_canary`（noinline、内容固定）序言 64 字节 fnv1a64，与构建期注入的 `L2C_TEXT_CHECK_HI/LO` 比对，失配 → `_l2c_traced \|= 8` → 回调 `onIntegrityViolation`。构建脚本**两遍编译法**：p1 占位 0 编译 → 读 p1 符号序言算哈希 → p2 以 `-D` 注入 → **strip 前自检**（p2 序言哈希 == 注入值，失配 exit 1） | 两遍哈希注入成功且自检通过（int 单开 `54575968_3106602486`；L4 全量 `557921125_3829203810`，不同 pass 组下哈希不同 = 布局确实随组合变化，自检必要）；digest 一致 |

**MVP 踩坑（已修）**：① 占位期望 0 被 clang 常量折叠 → 校验体坍缩、金丝雀 DCE 无符号 → `expect` 改 volatile 读取；② 自哈希自身序言在 `-D` 注入后必然失配 → 改哈希独立金丝雀；③ 自检必须在 strip 前（strip 删符号表）；④ `llvm-objdump -t` 符号名在 `$NF`；⑤ `l2c_vmp_dispatch` 误落 `LUA2C_TRACE` 守卫块内 → 挪出；⑥ blob 行尾逗号缺失导致相邻行字节拼接。

**待第三轮**：integrity 篡改实测（patch 金丝雀 1 字节 → 确认 bit8 置位 + 接收器回调）；vmp 性能（解释路径 vs 原生，冷函数开销预期 +数倍但占比低）；vmp 与 hikari 同 proto 叠加时 policy 应排除 vmp proto（原生函数族已不存在，当前靠正则自然不命中）。

### 4b-3. anti_emulator 子因素（2026-11-29，guard bit4）

**思想移植（HOST_APP native risk 模块 `jni/risk/risk_check.c` → lua2c guard 系）**：

| 思想 | risk 原型 | guard 系落地 |
|---|---|---|
| svc 直连内核读 /proc | `risk_sys6`（arm64 svc #0 内联汇编） | `l2c_sys6` + `l2c_slurp`：hook fopen/read/strstr 拦不住探测 |
| 特征字符串池编码 | `k_risk_pool`（XOR 0x5A ^ i*31） | `emit_guard_pool`：生成期按构建种子编码整池落 `.rodata`，`l2c_gs()` 首用解码，`_Static_assert` 锁死两端 55 条一致；strings 捞不到任何特征 |
| frida 端口只认本进程 socket | `risk_fd_owns_socket`（/proc/self/fd readlink 核对 inode） | 同逻辑移植：别人跑 frida-server 不误报本进程 |
| memfd 可执行段 | maps 扫 `memfd:` 排除 `jit-`（ART JIT 缓存） | 并入 anti_frida |
| debug 包白名单 | `FLAG_DEBUGGABLE` 时 TracerPid 不判注入 | `l2c_app_debuggable`（registry `_LuaContext` 链取 ApplicationInfo） |
| 无状态不缓存 | gate 每请求重算 | init 期每次重算，不持久化探测结果 |

**新增子因素 `anti_emulator`（`--guard-emulator`，guard bit4）**，六判据（前四个走系统属性/svc 文件探测，storage 走 JNI 链）：
1. **arch**：`ro.product.cpu.abilist`/`abi` 含 `x86`
2. **kernel**：内核主版本与 SDK 区间不符（`KERNEL_RANGES`，Android 9–17 的 GKI 口径，risk 同表移植）
3. **mumu**：`/mnt/shared/MuMuShared/` 存在
4. **board**：`ro.product.board == windows`（WSA）
5. **qemu**：`ro.kernel.qemu==1` / `ro.hardware ∈ {goldfish,ranchu,vbox86}` / `/dev/socket/qemud` / `libc_malloc_debug_qemu.so`
6. **storage**：数据分区 < 8GB（`Environment.getDataDirectory` → `StatFs.getTotalBytes`，无需 Context；独立 runner 无 JNIEnv 跳过）

**回调**：命中 → `_l2c_traced |= 16` + 原因串存 `l2c_emu_reason` → 接收器桥回调 `onEmulatorDetected(reason)`（与 guard 系其它回调同模板，带参数）。**未移植**：后置闪光灯缺失（需 CameraManager + 有物理副作用 setTorchMode，AOT 产物内不可接受）。

**实测**（Redmi K70 真机）：`mvp_emu`（base+anti_emulator）与 `mvp_full`（L4 全量 + anti_emulator）brc=0、digest 与 base 逐字一致、真机运行无误报；产物 `.rodata` 中 `frida/goldfish/MuMuShared/ranchu/69A2` 明文计数 **0**（编码生效）。`go test -count=1` ✅。

**模拟器靶机实测（MuMu，Android 15 / SDK 35，adb root over localhost:5555，2026-11-29）**：
- **命中确认**：`L2C_GUARD_HIT bits=0x10 emu=x86 abi`（bit4 置位 + 原因串）；logcat `I l2c_guard: bits=0x10 emu=x86 abi` 同步可见。
- **判据反查**：abilist = `x86_64,arm64-v8a,x86` → arch 判据先命中；`ro.hardware=Xiaomi`、`ro.product.board=2211133C`、`ro.kernel.qemu` 空 —— MuMu 对部分属性做了伪装，**arch + MuMu 目录两条仍稳定命中**（`/mnt/shared/MuMuShared` 存在）；kernel 6.1 在 SDK 35 的 [5,6] 区间内 → 正确不误报。
- **对照组**：`base`（无 guard）无任何命中；K70 真机同 binary **无命中**（零误报）。
- **语义**：VM 上 6 组 digest 与 base 逐字一致（x86_64 宿主 + arm64 转译层路径）。

**guard 命中可见性**：`l2c_guard_log()`（inline_rt.h，stderr + `__android_log_print` tag `l2c_guard`）在 `luaopen_app` 与 `lua2c_ext_init` 两处调用——独立 runner 与测试宿主无接收器模块时仍能确认探测真的跑了。踩坑：emit 产物行时格式串含裸 `%x/%s` 会被生成器自身的 `fprintf` 消费成野指针（段错误）→ 必须 `%%` 转义；`#include` 不能落进函数体 → 日志封装进头文件函数。

## 5. 性能闸门（Q3 方案 a+b 轻量）

- 设计时：L0-L4 上线前用 `rt_harness.sh`（强度）+ dev.sh 基准（性能）在标准代理项目验证一次；pass 变更触发重验。
- 构建时：只跑「该档位最贵 pass」微基准（L3/L4 测冷 proto 选择比例与 CFF 状态机占比），超阈值降一档 + 构建日志告警。
- 真机首跑：遥测上报，v1 不自动降级。

## 7. lua2c MVP 因素转正式 flag


`mvp/src` 的改动上移到生产 `lua2c/src`：
- `--keyed-const`（现 --mvp-keyed）：T·rk·inv(rk|1)，运行期派生常数。强度验证：reducer 零还原。
- `--no-registry`（现 --mvp-noreg）：不建 `lua2c_consts` 锚表。**注意**：长期运行 GC 风险，转正时须与「内联锚定到 proto upvalue」方案同批落地。
- `--guard-init`（现 --mvp-guard）：init 反分析探测。
- 更新 `--help`、`aot-build.sh` 档位参数、changelog 文档，移除「AOT 不提供源码保护」的过期口径。

## 13. 真 VMP（bvmp）：私有指令编码 + 私有解释器（2026-12-05 起）

> 用户裁决：**用真 VMP 替代 vmp-lite（XOR blob + 标准 VM）**。vmp-lite 保留代码、注册表标记
> `deprecated`，不再进 preset。真 VMP 的核心差异：**blob 里的 opcode 不是 Lua 5.5 的 opcode**，
> 必须由私有解释器用 per-build 逆表还原，标准 VM / unluac 拿到的是「合法字节码但语义随机」。

### 13.1 因子接口（bvmp 组，Scope=vms）

| PassID | 强度 | 成本 | 机制 | 依赖 |
|---|---|---|---|---|
| `bvmp_isa` | 5 | cheap | per-build 128 槽 opcode 置换（`obf_mix` 派生 Fisher-Yates 池）；未占据槽 = trap(OP_ERRNNIL)。dump 前对冷 proto 子树 `SET_OPCODE` 重写，`custom_flag` bit0 标记 | 冷名单（`LC_COLD_MIN_CODES`）、`-DL2C_BVMP` |
| `bvmp_kstream` | 4 | cheap | 每 proto 代码字 XOR keystream（seed×id 派生） | 需 bvmp_isa |
| `bvmp_omask` | 3 | cheap | 操作数掩码（A/B/C 分量 per-proto 随机偏移） | 需 bvmp_isa |
| `bvmp_dtab` | 4 | cheap | 加密跳转表 + 诱饵 trap 条目 | 需 bvmp_isa |
| `bvmp_state` | 4 | moderate | 虚拟机状态分散（pc/top/base 分寄存器化） | 需 bvmp_isa |
| `bvmp_regmap` | 3 | cheap | 寄存器重命名（per-proto 槽位置换） | 需 bvmp_isa |

**Phase 0 只实现 `bvmp_isa`**（先行验证端到端可行性）；其余为设计占位，注册表已登记但未接 lua2c。

### 13.2 运行时契约（fork 侧改动，**双树必须同步**）

三条改动点，全部在 `lua` fork 树（`jni/lua` ↔ `HOST_APP/app/src/main/jni/lua`）：

1. **`lobject.h`**：`Proto` 已有 `custom_flag/custom_version/custom_data` 三字段（历史遗留），
   `bvmp_isa` 复用 `custom_flag` 的 **bit0**；`extern const unsigned char *l2c_bvmp_map;` 插在
   `typedef struct Proto` 之前（不能在结构体内，否则 std 构建炸）。
2. **`lundump.c`**：`const unsigned char *l2c_bvmp_map = NULL;`（NULL = 未启用私有 ISA，
   行为与标准 VM 完全一致）；`dumpFunction` 写 `custom_flag/custom_version/custom_data`。
3. **`lvm.c`**：**还原点必须放在 `vmfetch()` 宏内**，不能放主循环：

```c
#define vmfetch()    { \
  if (l_unlikely(trap)) { \
    trap = luaG_traceexec(L, pc); \
    updatebase(ci); \
  } \
  i = *(pc++); \
  if (l_unlikely((cl->p->custom_flag & 1) && l2c_bvmp_map != NULL)) { \
    SET_OPCODE(i, l2c_bvmp_map[GET_OPCODE(i)]); \
  } \
}
```

**为什么必须放宏内（踩过的坑）**：`LUA_USE_JUMPTABLE=1` 时 `ljumptab.h` 把
`vmbreak` 重定义为 `vmfetch(); vmdispatch(GET_OPCODE(i));` —— **每条指令的取指都在 case
尾部内联完成，根本不回主循环**。放主循环里只有第一条指令被还原，第 3 条起用存储态裸
opcode dispatch，`disptab[100]` 越界跳进 `.rodata` → 崩在数据段、gdb 显示 frameless、
错误信息变成 `global '?' already defined`（OP_ERRNNIL 触发）。症状极具欺骗性。

`luaV_finishOp` 另有独立还原点（yield 恢复时 `savedpc-1` 是存储态）：

```c
OpCode op = GET_OPCODE(inst);
if (l_unlikely(clLvalue(s2v(L->ci->func.p))->p->custom_flag & 1)) {
    op = cast(OpCode, l2c_bvmp_map[op]);
}
```

### 13.3 构建期契约（lua2c + 构建脚本）

- `codegen.c`：`l2c_bvmp_setup(seed)` 建表（`o2s`/`s2o`）；`bvmp_subtree_apply(p, set)`
  对整棵子树 `SET_OPCODE`；`dump_proto_bytes` 内 **apply(1) → luaU_dump → apply(0)**，
  保证原生发射与后续 pass 看到的是原态。
- 驱动器 TU 发射 `const unsigned char l2c_bvmp_inv[L2C_BVMP_NSLOT]`（存储态→原 op），
  runtime `inline_rt.h` 的 `l2c_bvmp_dispatch` 在**任何 `luaL_loadbuffer` 之前**
  `l2c_bvmp_map = l2c_bvmp_inv`。
- `--bvmp=isa` 旗标；`lunarcrust-build.sh` 的 `L2C_BVMP_FLAG="-DL2C_BVMP"`。

**⚠ 保护旗标必须三段对称**（第二个大坑）：`poc/CMakeLists.txt` 给 libmoonlua 定义
`LUA_PROTECT_FLAGS=0x03` + `LUA_PROTECT_KEY=0x89ABCDEF`（0x02 位 = code 逐字节保护）。
dump 端（lua2c）若用默认 `0x01`/`0x5A5A5A5A`，运行端会**多解一次 code**，字节码直接烂掉
（症状：`stored` 序列与 blob 文件逐字不符、`global '?' already defined`、vmp_lite 段错误）。
**结论：dump 端 lua2c 必须用 `poc/CMakeLists.txt` 同一 cmake 工程构建**（host x86 交叉关闭），
不能手工 gcc 拼。

### 13.4 Phase 0 验收（edge.lua，SEED=0b5e000000000001，DEVICE_A）

| 项 | base | bvmp_isa | 判定 |
|---|---|---|---|
| 语义 digest | 615 字符 | **逐字一致**（coldmix=2592 / coldmix2=72666） | **SAME** |
| 标准 Lua 5.5.1 `luac551 -l` | — | `bad binary format (int format mismatch)` | **拒认**（原 5.4 基线记录 version mismatch，§13.17 换 5.5.1 复核） |
| 标准 Lua 5.5.1 `lua551 loadfile` | — | REJECT | **拒认**（同上） |
| 无补丁 fork 执行私有 blob | — | **SIGSEGV**（opcode 未还原） | **拒认** |
| 性能（rep=2000，min-of-5，per-call） | 0.444 μs | **0.403 μs（−9.2%）** | **≤5% ✓** |
| 产物大小 | 2325 KB | 2322 KB（−0.13%） | 无膨胀 |

> 性能测量注意：`rep=200` 单轮曾出现 +70% 假阳性（设备热降频），
> 稳定做法 = **进程内 `L2C_REPEAT=N` 循环 + 5 轮取 min/median**。cold proto 在 edge.lua 里
> 只占 3.6% 工作量，端到端 adb 往返计时完全不可用。

### 13.5 已知局限

- `custom_flag` 只有 1 bit 用于 ISA 标记，后续 `bvmp_kstream/omask/dtab` 需要额外标记位
  或 `custom_version` 计数（`custom_version` 目前恒 0）。
- 逆表 `l2c_bvmp_inv` 是全产物单表（per-build 而非 per-proto），攻击者拿到任一 blob
  即可解全部 —— 后续 `bvmp_state` 需要 per-proto 表派生。
- `bvmp_isa` 只换 opcode，操作数与跳转距离明文（`bvmp_omask`/`bvmp_dtab` 未实现）。

### 13.6 PROTECT 参数一致性（事故复盘 + 硬纪律）

**事故链**：`LUA_PROTECT_FLAGS` 的 **bit1(0x02) = code 逐字节保护**，`LUA_PROTECT_KEY` 决定
protect/unprotect 的密钥。dump 端（lua2c）与 load 端（libluajava/libmoonlua）**必须完全同参数**。
某次本地排查时用手工 gcc 拼出的 lua2c 走了默认值 `0x01/0x5a5a5a5a`，而 load 端是
`0x03/0x89abcdef` → 运行端**多解一次 code** → 字节码静默损坏。症状极具误导性：
`stored` 序列与 blob 文件逐字不符、`global '?' already defined`、vmp_lite 段错误、
崩在 `.rodata`（跳转表越界）。

**实测取证（2026-12-06）**：

| 产物 | KEY 立即数 | FLAGS | 结论 |
|---|---|---|---|
| `lua2c/lua2c`（生产） | `0x89abcdef`（5 处引用，无 `0x5a5a5a5a`） | 0x03（实证：仅 0x03 组合能解出 0 个非法 op） | ✅ 与 load 端一致 |
| `poc/build-linux/lua2c` | `0x89abcdef` | 0x03 | ✅ |
| `poc/build-arm64-v8a/libmoonlua.a` | `0x89abcdef`（`#0x89ab,lsl#16` + `#0xcdef`） | 0x03 | ✅ |
| `$WORK/lua2c`（本次 cmake 建） | `0x89abcdef` | 0x03 | ✅ |
| ~~手工 gcc 版~~ | `0x5a5a5a5a` | 0x01 | ❌ 已废弃 |

**结论：生产 vmp 当前健康，无静默失效**（promote 时 Plan D POC `vmp=55` 全过是真实结果）。
此前设备侧 vmp/vmp_lite 失败 100% 源自本地手工 gcc 工具链。

**硬纪律（已实施）**：

1. **lua2c 必须由 `tools/lua2c/poc/CMakeLists.txt` 同一 cmake 工程构建**
   （`cmake -DLUA_SRC=<jni/lua> -DCMAKE_BUILD_TYPE=Release -B build && cmake --build build`），
   **禁止手工 gcc 拼**。CMake 里 `LUA_PROTECT_FLAGS=0x03`/`LUA_PROTECT_KEY=0x89abcdef`
   是 moonlua target 的 `PRIVATE` 定义，只有走同一工程才自动生效。
2. **`lua2c --version`**（`main.c` → `lua2c_protect_info()`，定义在 `lundump.c`，因为宏是
   moonlua 的 PRIVATE，main.c 看不见）输出 `protect_flags=0x%02x protect_key=0x%08x`。
3. **`docker/lunarcrust-build.sh` §0b `verify_protect_consistency()`**：读 load 端
   `$MOONPHASE_JNI/lua/CMakeLists.txt` 的期望值，与 `lua2c --version` 比对；
   **不一致直接 `exit 3`**，避免「构建通过、运行期字节码烂」的静默失效。
   三态实测：一致 → `rc=0` 通过；旧二进制无 `--version` → 告警放行；错值 → `exit 3`。

### 13.7 Phase 1 待办（设计草案，**尚未实现**）

以下三项由 reviewer 在 2026-12-06 放行时指定，**代码未落地**，仅设计：

**A. per-proto 逆表**（`bvmp_state` 前置）
现状 `l2c_bvmp_inv[128]` 是全产物单表 —— 拿任一 blob 即可解全部。改造：
`inv_p = derive(map, proto_id, seed)`，dump 侧对 proto 用 `derive` 后的表重写，
load 侧按 `custom_version` 里的 proto 标识选表。需要 per-proto 派生函数与
`Proto` 上的 id 字段（现无）。

**B. `custom_version` 位分配**
现状只用 `custom_flag` bit0（1 bit）。提案：

```
custom_flag   bit0 = 私有 ISA 标记
custom_version (int, 现恒 0) 复用为特性位图：
  bit0  kstream    bit1  omask     bit2  dtab
  bit3  state      bit4  regmap    bit5..7 保留
  0 = 无扩展特性（仅 isa）
```
运行期 `luaV_execute` 入口校验：`version` 含未编译特性位 → **拒绝加载**
（`luaG_runerror("unsupported bvmp version")`），不静默走错路径。

**C. 四因素验收口径**（同 Phase 0）
`bvmp_kstream` / `bvmp_omask` / `bvmp_dtab` / `bvmp_regmap` 各自 + 与 `bvmp_isa`
两两组合：语义 digest 逐字 SAME、性能 ≤5%（`L2C_REPEAT` 5 轮 min/median）、
体积增量、拒认三证（标准 luac / loadfile / 无补丁 fork）。

### 13.8 ③ `custom_version` 特性位图（**已落地 2026-12-06**）

**位分配**

```
custom_flag   bit0       = 私有 ISA（opcode 需经 l2c_bvmp_map 还原）
custom_version bit0      = kstream     bit1 = omask      bit2 = dtab
               bit3      = state       bit4 = regmap     bit5..7 保留
```

`lobject.h` 同时定义三个掩码，**闸门必须用 `~L2C_BVMP_V_IMPL` 而不是 `~L2C_BVMP_V_KNOWN`**：

- `L2C_BVMP_V_KNOWN` = 保留位图（文档语义）
- `L2C_BVMP_V_IMPL` = **本解释器已实现的特性集**，Phase 1 起步 `0u`，随 ④ 逐项点亮

用 KNOWN 做闸门会让「保留但未实现」的位被静默放行 —— 正是要避免的错路径
（错路径只会产出垃圾结果或段错误，比一条明确报错难排查几个数量级）。

**运行时**（`lvm.c` `luaV_execute` 的 `startfunc`，即每帧进入时）

```c
    cl = ci_func(ci);
    if (l_unlikely((cl->p->custom_flag & 1) &&
                    (((unsigned) cl->p->custom_version & ~(unsigned) L2C_BVMP_V_IMPL) != 0))) {
        luaG_runerror(L, "unsupported bvmp version (%d)",
                      (int) cl->p->custom_version);
    }
```

**格式符坑**：`luaG_runerror` 走 `luaO_pushvfstring`，只支持
`%d %I %f %p %s %c %U`，**没有 `%x`/`%u`**（首版写 `%x` 会原样打印 `(0x%x)`）。
必须用 `%d`，消息里也不要带 `0x` 前缀（`%d` 是十进制）。

**构建侧**：`codegen.c` 的 `bvmp_subtree_apply(set=1)` 写
`custom_flag |= bit0; custom_version |= feat_bits`，`set=0` 时对称清零；
`main.c` 把 `--bvmp=isa[,kstream,omask,dtab,state,regmap]` 解析成位掩码，
经 `CodegenCtx.bvmp_feat` 透传。isa-only 时 `custom_version == 0`（位图零）。

**验收（2026-12-06）**

| 用例 | 结果 |
|---|---|
| 正常 blob（version=0） | `rc=2 ... main.lua:210: attempt to perform arithmetic on a nil value (local 'a')` — 语义不变 |
| 伪造 kstream 位（`custom_version=1`） | `rc=2 ... main.lua:209: unsupported bvmp version (1)` — 拒绝执行 |
| 伪造保留位 5（`custom_version=32`） | `rc=2 ... main.lua:209: unsupported bvmp version (32)` — 拒绝执行 |
| 设备语义 | `bvmp SEM=SAME len=615`（coldmix=2592 / coldmix2=72666） |
| 设备性能（rep=2000，min-of-5） | base 0.402 μs / bvmp 0.384 μs = **−4.48%**（红线 ≤5% ✓） |
| fork 双树 `cmp` | `lobject.h / lvm.c / lundump.c / lundump.h / ldump.c` 全 OK |
| `libmoonlua.a` | 4 043 112 B（重建并分发 `poc/build-arm64-v8a/`） |

**踩坑复现（再次证明纪律必要性）**：本地 `drvblob` 首版编译漏了
`-DLUA_PROTECT_FLAGS=0x03 -DLUA_PROTECT_KEY=0x89abcdef`，于是 lundump 用默认
`0x01/0x5a5a5a5a` → 不解 code 保护 → 载入的 code 全是垃圾（`dec[0]=82` 而非 24），
在 `OP_ERRNNIL` 上以 `Bx=40638` 越界崩在 `kname()`。**同一份 blob 在设备上正常**
（libmoonlua 参数正确）。任何自建验证工具都必须显式透传这两个宏。

### 13.9 ② per-proto 逆表（**已落地 2026-12-06**）

**方案 B（reviewer 裁决）**：每个 bvmp proto 持 64 位随机 salt（构建期由 master seed 派生），
逆表 per-proto 派生：

```
stored' = π_salt( base_o2s[orig] )
orig    = base_s2o[ π_salt⁻¹(stored') ]
π_salt  = Fisher-Yates(splitmix64) 对 0..127 的置换
```

- `salt` 存 `Proto.custom_data`，**8 字节二进制，不进任何符号/字符串表**
  （实测 `strings`/`grep` 产物零命中）——避免成为新的检索锚。
- 攻击者解出某一个 proto 的表，对其余 proto 无用；同源码不同构建 salt 不同，
  **跨构建不可比对**（A 方案「dump 顺序 id」的缺陷正是这一点，已按裁决弃用）。
- base 表仍是 per-build 全局单表（`app.c` 发射 `l2c_bvmp_inv`，app 侧 wiring 到
  `l2c_bvmp_map`）；per-proto 表由 undump 在**载入时**派生，存 `Proto.bvmp_inv`
  （malloc，随 `luaF_freeproto` 释放）。VM 取表：`cl->p->bvmp_inv[...]`。

**踩到的两个坑**

1. **salt 撞车**：首版 `salt = f(seed, 子树序号, sizecode)`，同尺寸的 proto 得到同一
   salt（实测 proto1 与 proto22 都是 `sc=13` → 同 salt）。**已把 proto id 混入派生**
   （`0xA24BAED4963EE407 * (id+1)`），6 个 proto 现在 salt 全不同。
2. **看原始字节会骗人**：`LUA_PROTECT_FLAGS=0x03` 下 code 段是逐字节保护过的，
   直接读 blob 的第一个 code word 得 `stored=125`，而实际值（解保护后）是 `stored=80`。
   排查时必须先用 `unprotect_byte` 解一层，否则会误判「表对不上」。

**构建侧日志**（只进日志，不进产物）：`[lua2c] bvmp salt proto<id> sub#<n> sc=<n> salt=<16hex>`

**验收（2026-12-06，DEVICE_A）**

| 项 | 结果 |
|---|---|
| 语义（单 proto，min16） | `rc=0 SEM=SAME len=615`（coldmix=2592 / coldmix2=72666） |
| 语义（多 proto，min8，6 个 bvmp proto） | `rc=0 SEM=SAME len=615` |
| per-proto salt 唯一性 | 6 个 proto 6 个不同 salt（日志） |
| 产物无 salt 明文 | `grep`/`strings` 均 0 命中 |
| 拒认 ① `luac551 -l`（5.5.1 口径） | `bad binary format (int format mismatch)`（原 5.4 记录 version mismatch，见 §13.17 复核） |
| 拒认 ② `lua551 loadfile` | REJECT（原 5.4 记录 FAIL） |
| 拒认 ③ 无补丁 fork 执行 | 解码垃圾 → `RUN false`（报错而非正常执行） |
| 跨 proto salt 交换 | 两个 proto 都退化为 `global '?' already defined` —— **per-proto 绑定成立** |
| 性能（15 轮交错，rep=2000） | base med 0.380 μs / bvmp med 0.390 μs = **+2.63%**（≤5% ✓，噪声底 ±20%，见下） |
| 体积 | base 810 KB / bvmp 807 KB / multi 800 KB（.so） |
| fork 双树 `cmp` | `l2c_bvmp.h / lobject.h / lvm.c / lundump.c / lfunc.c / ldump.c / lundump.h` 全 OK |
| `libmoonlua.a` | 4 050 784 B（重建 + 分发） |

**性能测量的诚实说明**：edge.lua 里冷 proto 只占 3.6% 工作量，`+2.63%` 与噪声同量级
（base 自身 min/med/max = 0.320/0.380/0.522，bvmp = 0.259/0.390/0.473，min 上 bvmp 还更快）。
**该口径不足以证明 ≤5%**，④ 需要「冷 proto 主导」的微基准（叶子函数 ≥16 指令 + 高频调用，
让它占据绝大部分运行时间）才能给出可信数字。

### 13.10 ④ 性能测量方法论与冷主导基准（2026-12-06）

**结论一：3.6% 冷占比的负载无法测 bvmp 开销。**
edge.lua 里冷 proto 只占约 3.6% 的工作量，bvmp 的解释开销被稀释到与噪声同量级
（实测 base 自身 min/med/max = 0.320/0.380/0.522 μs，抖动 ±20%）。该口径下
「+2.63%」之类的数字**不能作为 ≤5% 的证明**，只能说明「没有大回归」。

**结论二：冷主导基准能测出信号，但测不了 5%。**

基准设计（`bench_cold.lua`）：
- 叶子函数 `work(a,b,c)`：~40 行直线算术 → 编译出 **86 条指令**、**无回边** → 被 profile
  判为 `cold`（`proto1 cold 86`），命中 `LC_COLD_MIN_CODES=16` 门控 → 被 bvmp 化；
- main chunk 的 `while` 有回边 → `proto0 hot 36` → 保持 AOT；
- 300k 次调用使 `work()` 占运行时间主体（单次 ~120–200 ms）。

设备实测（DEVICE_A，15 轮交错，N=300k，`BENCH_SUM` 两侧逐字相等）：

| | min | med | max | 半幅 |
|---|---|---|---|---|
| base | 119.72 ms | 162.88 ms | 173.14 ms | ±16.4% |
| bvmp | 156.57 ms | 204.30 ms | 215.22 ms | ±14.4% |

- 中位数 **bvmp vs base = +25.42%**；配对差中位 **+23.23%**（15/15 对全为正，最小 +9.7%）。
- **信号 ≫ 噪声**：25% 的效应稳定可测。

**但 ±20% 压不到 ±5%**：设备 governor = `walt`，频率范围 307 MHz–2016 MHz；
写 `scaling_governor` 被拒（Permission denied，本会话禁止 adb root）。
10 轮 + 每轮间 2s 冷却复测仍是 ±20.6%/±23.8% —— **系统性热漂移，加轮次无效**
（15 轮与 10 轮冷却结果一致）。若要有 ±5%，只能：① root 锁频（本会话不允许）；
② 宿主 x86 基准（噪声 ±1–2%，但需给 `inline_rt.h` 的 JNI 段加宿主构建开关，属产品代码改动）。

**结论三（关键）：≤5% 红线不适用于冷主导负载。**
真 VMP = 解释执行，冷主导负载上 **+25~33%** 是设计使然（解释器 vs AOT）。
≤5% 只在「冷占比很小」的现实混合负载上成立（3.6% × 25% ≈ 0.9%，已在噪声底内
不可测）。因此 ④ 的逐因素验收应改为：
- **主指标**：本基准上「每因素相对 `bvmp_isa` 的**边际**开销 %」（同基准、同噪声条件，可测 ≳10% 的差异）；
- **辅助**：现实混合负载（edge.lua）上「无大回归」的趋势判断；
- 每因素同时报语义 SAME / 体积 / 拒认三证 / 与 isa 两两组合。

### 13.11 ④ 宿主 x86 基准 + `L2C_HOST_NO_JNI` 开关（2026-12-06，reviewer 裁决 A+C）

#### C. 宿主构建开关

`inline_rt.h` 的 sig_verify 段（`if (mask & 4) { ... }`，原 1091–1227 行）在非
`__ANDROID__` 宿主上无法编译：`JNIEnv` 只有前向声明（`(*env)->X` 需要完整类型）。
原 `#if defined(__ANDROID__) || defined(L2C_HAVE_JNI)` 只覆盖到第 539 行，**该块本就不在
守卫内**（宿主构建此路不通，Android 构建因 `__ANDROID__` 有完整 jni.h 而无感）。

改动（**只跳过该块，其余零改动**）：

```c
#if (defined(__ANDROID__) || defined(L2C_HAVE_JNI)) && !defined(L2C_HOST_NO_JNI)
    if (mask & 4) { ...原 JNI 直调... }
#else
    if (mask & 4) { /* 宿主构建：无 JNI 上下文，跳过签名校验（不误报） */ }
#endif
```

**关闭态 BYTE_SAME 验证（同一 workdir 路径下 A/B 构建，避免路径字符串污染）**

| 产物 | 结果 |
|---|---|
| 设备可执行文件（2110560 B） | **逐字节完全一致（0 差异）** |
| `out.so`（697056 B） | 差异 **19 字节，全部落在 `0x2e0..0x2f3` = `.note.gnu.build-id`**（链接期随机）→ 除 build-id 外逐字节一致 |

即：未定义 `L2C_HOST_NO_JNI` 时产物与历史完全等价（连 `__LINE__` 常量都没位移）。

#### 宿主 x86 基准（冷主导，`bench_cold.lua`，N=300k，15 轮交错）

| | min | med | max | 半幅 |
|---|---|---|---|---|
| base | 25.12 ms | **25.78 ms** | 26.55 ms | **±2.77%** |
| bvmp_isa | 42.21 ms | **43.38 ms** | 48.01 ms | ±6.68% |

- **bvmp_isa vs base：中位 +68.28%，配对差中位 +68.39%（15/15 全正，+63.75%…+82.63%）**
- `BENCH_SUM` 两侧一致（`17735256538.849`）✓
- **噪声底 ±2.8% ≪ 5% → 宿主基准可以分辨 5% 级差异**（设备上做不到，±20%）

**与设备 25.42% 的对照（重要）**：宿主 x86 的 base 是 gcc -O2 原生 AOT，解释器相对开销
比 arm64 更大 → 68% vs 25%。**两者不可互相换算，只可比各自平台内的相对变化**。
因此 ④ 的每因素数字**全部以宿主为准**，设备只做语义/拒认/真机回归。

> **BYTE_SAME 比对口径（reviewer 追加要求，2026-12-06）**：`.so` 每次链接都会生成随机
> `.note.gnu.build-id`（约 19–20 字节），**必须先排除再比**，否则每次都假阳性。
> 做法二选一：链接加 `-Wl,--build-id=none`；或比对前 `objcopy -R .note.gnu.build-id`；
> 或直接比**可执行文件本体**（无 build-id，最稳）。本仓库 §13.11 的结论即：可执行文件
> 0 差异、`.so` 仅 build-id 段不同。

### 13.12 ④ 因素① `kstream`（**已落地 2026-12-06**）

**设计**：per-proto 指令字密钥流。存储态 `word' = SET_OPCODE(orig, o2s[orig]) XOR ks[i]`，
运行时 fetch 解密（内存中保持加密态，dump 只是其一环）：

```
ks[i] = splitmix64(salt ^ 0xD1B54A32D192ED03*(i+1)) & 0xFFFFFFFF     (per-proto)
fetch:  i = *(pc++); if (proto->bvmp_ks) i ^= bvmp_ks[pc-1-code]; then opcode 逆映射
```

- **优化前**：每指令内联算 splitmix64 → 边际开销 **+31.32%**（宿主，15 轮 15/15 正）。
  太贵。**改为 per-proto 预计算密钥流表**（undump 时算一次，存 `Proto.bvmp_ks`，
  4 字节×sizecode）→ fetch 只做一次查表 XOR → **+4.36%**。
- 涉及的取指点全覆盖：`vmfetch`（主路径）、`luaV_finishOp`（yield 恢复）、
  `ldebug.c` 7 处（错误消息/调试信息，统一走 `l2c_decode_instr`，防 opcode 越界）。
- 版本闸门：`L2C_BVMP_V_IMPL` 点亮 `KSTREAM`；dump 侧写 bit0=1，**载入期**即校验
  （`unknown bit → error(S, "unsupported bvmp version (N)")`），执行期还有一道。

**验收（宿主 x86 基准噪声底 ±2.9%）**

| 项 | 结果 |
|---|---|
| 语义（宿主，edge/boundary/min_ctx） | **SAME ×3**（规范化计时/地址/空行后逐行一致） |
| 语义（设备，同三负载） | **DEVICE SAME ×3** |
| 边际开销 `{isa,kstream}` vs `{isa}` | **中位 +4.36%，配对中位 +4.34%，15/15 全正**（min +2.20 / max +6.85） |
| 体积 | 基准 698792 B→698792 B（**0 增量**，XOR in-place）；edge 828688→828688；boundary 736912→736912；min_ctx 722144→722128（−16 B） |
| 拒认①`luac551 -l`（5.5.1 口径） | `bad binary format (int format mismatch)`（原 5.4 记录 version mismatch，§13.17 复核） |
| 拒认②`lua551 loadfile` | REJECT（原 5.4 记录 FAIL） |
| 拒认③无补丁 fork 执行 | **SIGSEGV**（垃圾解码） |
| 两两组合 | `{isa,kstream}` vs `{isa}` 即上表边际 +4.36% |
| 版本闸门 | 伪造保留位 0x20（cv=0x21）→ 载入即 `bad binary format (unsupported bvmp version (33))`；未伪造的 ks blob 正常执行 |
| 构建接线 | `LC_PASSES=…,bvmp_isa,bvmp_kstream` → `--bvmp=isa,kstream`，日志 `feat=0x1` ✓（兼容 `kstream`/`bvmp_kstream` 两种名） |
| fork 双树 `cmp` | `l2c_bvmp.h/lobject.h/lvm.c/lvm.h/ldebug.c/lundump.c/lfunc.c` 全 OK |
| `libmoonlua.a` | arm64 4 089 670 B / host 837 998 B（重建+分发） |

**判读**：+4.36% 恰在 5% 门限下方，但 15/15 配对全正 → 真实开销约 4%，非噪声。
kstream 是**纯静态**保护（磁盘与内存均加密代码字），运行时只多一次查表 XOR，
这个代价可接受；若后续要再压，可把 `bvmp_ks` 与 `bvmp_inv` 合并成单表项（`(ks<<8)|inv`）
省一次访存。

### 13.13 ④ 因素② `omask` + 合并解码表（**已落地 2026-12-06**）

**omask 设计**：per-proto 32 位常量，只覆盖 bit7..31（opcode 位 0..6 必须保持可读）：
```
stored = SET_OPCODE(orig, o2s[orig]) ^ omask ^ ks[i]
fetch : i ^= ks_eff[i]（含 omask）→ opcode 逆映射
```
A/B/C/k/Bx/sBx 全部操作数位都落在 7..31 内，**一次 XOR 即掩掉全部操作数**。

**覆盖点（reviewer 特别要求）**：因为解码是"整字一次还原"，所有操作数读取路径天然覆盖 ——
`vmfetch`（主）、`luaV_finishOp`、`ldebug.c` 7 处（含 `funcnamefromcode`/`getobjname`，
`luaG_runerror` 的错误消息格式化正走这条）全部经由两个 chokepoint（fetch / `l2c_decode_instr`）。
没有第三处直接读 `p->code[...]`（已 grep 全树确认）。

**合并解码表（reviewer 优化项，实测成立）**：per-proto `uint64_t ent[sizecode]`
```
ent[i] = (uint64_t)(ks_eff[i]) | ((uint64_t)(逆映射后的 opcode) << 32)
fetch : e = ent[i]; i ^= (uint32_t)e; SET_OPCODE(i, e >> 32);   // 一次 8 字节访问取两值
```
省掉一次 inv 表访问，且 omask 折进 ks 表不再单独分支。

**三步数据（同一基准、15 轮交错、N=300k、宿主噪声底 ±3%）**

| 版本 | `{isa,ks,omask}` vs `{isa}` | omask 追加在 ks 上 | 备注 |
|---|---|---|---|
| A：omask 单独分支 | +15.82% | +0.13% | 每指令多一个 `bvmp_omask!=0` 分支 |
| B：omask 折进 ks 表 | +13.35% | −0.23% | 分支消失，但 inv 表仍单独访问 |
| **C：合并解码表（最终）** | **+3.93%** | **+0.69%** | 一次 8B 访存取 ks+opcode |

即 **合并表把两因素累计开销从 +13.35% 压到 +3.93%（3.4×）**，reviewer 的判断正确。
代价：运行时每 bvmp proto 多 `8B × sizecode`（冷 proto 通常 <100 指令 → <1KB）；产物 `.so` 因新增代码 +13~14KB。

**验收**

| 项 | 结果 |
|---|---|
| 语义·宿主（edge/boundary/min_ctx × {isa,omask}、{isa,kstream,omask}） | **SAME ×6** |
| 语义·设备（同三负载 × {isa,omask}） | **DEVICE SAME ×3** |
| 边际（合并表后） | `{isa,ks,omask}` vs `{isa}` 中位 **+3.93%**，配对 +3.59%（15/15 正）；omask 追加在 ks 上 **+0.69%**（配对 +0.36%，8/7） |
| 体积（.so） | edge 842848 / boundary 751056 / minctx 736288（三配置同尺寸；较 kstream 版 +13.7KB 代码） |
| 拒认①`luac551 -l`（5.5.1 口径） | `bad binary format (int format mismatch)`（原 5.4 记录 version mismatch，§13.17 复核） |
| 拒认②`lua551 loadfile` | REJECT（原 5.4 记录 FAIL） |
| 拒认③无补丁 fork | **SIGSEGV** |
| 版本闸门 | 伪造未实现位（cv=0x23=35）→ 载入即 `unsupported bvmp version (35)`；正常 blob 正常执行 |
| 双树 cmp | l2c_bvmp.h/lobject.h/lvm.c/lvm.h/ldebug.c/lundump.c/lfunc.c 全 OK |
| `libmoonlua.a` | arm64 4 148 774 B / host 837 846 B |

**判读（诚实口径）**：合并表后 `isa` 与 `isa+ks+omask` **都走同一条 ent 快路径**，
理论增量≈0；实测 +3.93% 已与二进制布局差异（同一份代码换布局可差 3–8%）同量级。
因此准确表述是：**两因素叠加后的可测开销 ≈ +3.9%，其中真实算术开销≈0，剩余为布局噪声**。
因素间相对比较（omask 追加在 ks 上 +0.69%、8/7 正负）同样落在噪声内 → omask 实际免费。

### 13.14 ④ 因素③ `dtab` + 布局噪声归因（**已落地 2026-12-06**）

**设计（按 reviewer 要求走 undump 预计算路线）**

- **加密跳转表**：4 个 Bx 编码的循环跳转（FORLOOP/TFORLOOP/FORPREP/TFORPREP），操作数改存
  `(绝对目标 ^ jkey)`，jkey = splitmix64(salt ^ 0x2545F4914F6CDD1D*(i+1)) & 0x1FFFF；
  OP_JMP 保留 sJ（仅当相对偏移用），换算成绝对目标入表。
- **undump 预计算**：载入时逐条解出 ent → 识别跳转 opcode → 解回绝对目标，存
  `Proto.bvmp_dtab[sizecode]`（int32，每条一条）。**运行期不做任何跳转解密**，只查表。
- **诱饵槽**：非跳转指令全部填 `-1`；任何跳转查表命中 `-1` 或越界 →
  `luaG_runerror(L, "bvmp dtab trap")`（有边界校验，不会被拿来当绕过点）。
- **覆盖点**：`dojump`（OP_JMP）、FORLOOP ×2、FORPREP、TFORPREP、TFORLOOP 共 **6 处控制流站点**
  全部改为查表；每处保留 `bvmp_dtab == NULL` 时的原路径回退（非 bvmp proto 不受影响）。
- 版本闸门：`L2C_BVMP_V_IMPL |= DTAB`，dump 写 bit2，载入期+执行期两道。

**验收**

| 项 | 结果 |
|---|---|
| 语义·宿主（edge/boundary/min_ctx，{isa,ks,omask,dtab} vs {isa,ks,omask}） | **SAME ×3**（boundary 含 6M 次热循环，循环跳转全走 dtab） |
| 语义·设备（同三负载） | **DEVICE SAME ×3** |
| 边际 | dtab vs {isa,ks,omask}：**−0.83%**（配对 −0.76%，5/10）→ 落在噪声内；累计 {isa,ks,omask,dtab} vs isa：**+0.91%**（配对 +1.13%，11/4） |
| 体积（.so） | edge 845360（±0）/ boundary 753584→753568（−16B）/ minctx 738800（±0） |
| 拒认三证 | luac 版本不符 / loadfile FAIL / **无补丁 fork SIGSEGV** |
| 版本闸门 | 伪造保留位 cv=0x27 → **载入即拒** `unsupported bvmp version (39)`；正常 blob 正常执行 |
| 双树 cmp | 7 文件全 OK；`libmoonlua.a` arm64 4 161 534 B / host 839 142 B |

### 布局噪声归因（替代 NODEC 的实证测量）

`-DL2C_BVMP_NODEC`（编译期跳过解码）**本身会改变 lib 代码布局**，无法干净分离"布局 vs 算法"。
改用**对齐扰动法**：同一份 isa 载荷、同一数据，只把宿主 libmoonlua 的
`-falign-loops=16` vs `=64` 重编两次，测两者差 —— 这就是纯布局噪声：

| | min | med | max |
|---|---|---|---|
| align=16 | 46.73 | **47.92** | 52.78 |
| align=64 | 46.09 | **46.87** | 51.86 |

**中位差 −2.19%，配对差中位 −1.12%，区间 [−7.41, +1.81]%** —— 仅换循环对齐，数字就能摆动
2%（极端 7%）。**结论：此前测到的 +3.93%/−0.83% 量级的因素间差异，与纯布局噪声同量级，
不能归因为算法开销**。四因素（isa/ks/omask/dtab）的算术成本在宿主上均 **≤ 噪声底**；
真正的成本大头是 bvmp_isa 的私有 fetch 解释器本身（宿主 vs AOT ≈ +68%，设备 ≈ +25%）。

**NODEC 开关状态**：已批准未实现（理由如上：它无法达到归因目的）。如仍需要，建议改为
**运行时 env 开关 + 两个专门构建的 blob**（零 key 版本），属产品改动，等你点头。

### 13.14b 官方 VM 可随机化点位与「共享解释器」短板评估（2026-12-06）

**可随机化点位（按代价/收益分三档）**

| 档 | 点位 | 做法 | 代价 | 抗自动化 |
|---|---|---|---|---|
| **便宜** | 函数/段布局 | 链接序洗牌 + 函数间随机 padding（`-ffunction-sections` + 自定义 linker script） | 构建期 | 破地址签名/偏移复用 |
| **便宜** | 分发形态 | per-build 选 computed-goto / jumptable / switch 变体 | 编译期 | 破控制流指纹 |
| **便宜** | 内联/外联 | `luaV_fastget` 等 helper 的 inline 决策 per-build 随机 | 编译期 | 破代码形状比对 |
| **便宜** | 检查顺序 | 算术/比较 handler 内类型检查顺序随机 | 编译期 | 破 handler 指纹 |
| **中** | 指令融合 | per-build 选择 peephole 融合（LOADK+ADD 等） | 需正确性验证 | 破指令流比对 |
| **贵** | 寄存器间接 | `R(n)` 槽位置换（regmap） | 150+ 站点 + 7 区间 | 强（已转专项） |
| **贵** | 值表示 | TValue tag 编码 per-build 置换 | 全 VM+libs+JNI 桥 | 极强但破坏兼容 |

**「共享解释器」是否最短板——是，且有明确攻击链**

bvmp 五因素（isa/kstream/omask/dtab/salt）全部是**解码期保护**：`vmfetch` 处 `ent[i]` 查表 → XOR → 还原 opcode。攻击者只需一处 hook：

```
hook l2c_decode_instr / vmfetch  → 每次取指拿到明文 opcode+操作数
或 hook l2c_bvmp_map / p->bvmp_inv → 导出逆表 → 离线解全部
```

**一处 hook 使五因素同时失效**；且 VM 代码在预编译 `libmoonlua.a` 中**跨构建、跨项目字节一致** → hook 偏移可复用，一次逆完全部产品通吃。这是整条防线上**最短的板**。

**缓解（按性价比排序，均不重写 VM）**
1. **integrity 扩面覆盖 VM 解码路径**（最高优先）：现锚点只护 guard 函数；把 `vmfetch`/`l2c_decode_instr`/`ent` 表所在函数段纳入 fnv1a64 锚点 → hook 改字节即命中 bit3。与 早前实验 的「锚点读内存段 + .cold 纳锚」同批。
2. **VM 布局 per-build 随机**（链接序 + padding）：抬高 hook 偏移复用成本，不阻断但破自动化。
3. **避免单一 chokepoint**（可选）：解码内联到各站点——但实测内联 keystream +31%，需权衡；当前选择「统一 chokepoint + integrity 保护」。
4. **诚实边界**：root/内核级 hook 用户态不可阻止，目标仍是成本曲线——让「hook 解码路径」的成本 ≥ 「直接逆向逻辑」的成本。

### 13.14c 红线口径判定表（2026-12-06 裁决）

**裁决**：混合负载 **X=10%**、实验室冷主导 **X=100%**。

| 配置 | 混合负载开销 | 实验室开销 | 混合 ≤10% | 实验室 ≤100% |
|---|---|---|---|---|
| vmp_lite | +4.1% | +64.0% | ✅ | ✅ |
| bvmp_isa | +4.1%（设备）/ 噪声内（宿主） | +85.2% | ✅ | ✅ |
| bvmp_isa + ⑥①⑧ 优化（预估） | 同量级 | ~+80% | ✅ | ✅ |

**结论**：VMP 家族（vmp_lite 与真 VMP）在双口径下**全部通过**。此前的「+85% 是否超标」问题由口径分离消解——冷主导的 +85% 是解释器固有成本（设计使然），混合负载的 +4.1% 才是用户可感知代价。

**披露要求**：UI/文档须如实标注「冷代码占比高的场景（>20%）开销可达数十个百分点」，不得只报混合口径数字。

## 13.16 构建种子：真随机 master + 每因素独立 KDF 子种子（**2026-12-06 已落地**）

> 一句话：种子从「秒级时间 × 栈地址」换成 **getrandom 的 64 位真随机 master**；
> 15 处 `ctx->obf_seed ^ CONST` 全部换成 `l2c_subseed(master, "<factor>")`
> = `SHA-256(LE64(master) ‖ factor)[0..8]`，**单因素泄漏不再等于 master 泄漏**。

### 13.16-1 改造前的缺陷（单点妥协）

| 缺陷 | 位置 | 后果 |
|---|---|---|
| 熵不足 | `main.c` `obf_seed = time(NULL) * 0x9E3779B97F4A7C15ULL ^ (uintptr_t)&ctx` | 秒级时间（可枚举窗口）+ 栈地址（同机构造可复现），合计约 **45–55 bit**，离线可爆破 |
| 单种子全因素 | 15 处 `ctx->obf_seed ^ 0xCONST` | **XOR 常量可逆**：产物里恢复任一因素的派生值 ⇒ `master = derived ^ CONST` ⇒ 离线 re-derive 全部随机场（noreg 键名 / proto 帧平移 / VMP 密钥·长度·算法 ID / guard 串池 / obf 常量树 / vault 种子 / 模块名前缀…） |
| 顺带两处（本轮一并修） | `main.c` dump_priv 段；seed gate 条件 | ① `--priv-dump-head` 未 pinned 时 master 生成在 dump_priv **之后**，`dump_magic` 退化成常量 `0xD0B57EED` 派生值；② 只开 `vmp_lite`（不叠其它洗牌 pass）时不进 seed gate ⇒ `obf_seed=0`，VMP dump XOR 密钥 `(0x6C2B*(id+1))` 恒定 |

### 13.16-2 新模型

**熵源** `l2c_random_u64()`（`src/seedkdf.c`）

1. Linux：`syscall(SYS_getrandom, &v, 8, 0)`，循环处理部分读与 `EINTR`（syscall 直连，不依赖 glibc/API level）；
2. 失败 → `/dev/urandom` 读满 8 字节；
3. 两者皆失败 → `abort()` 并打印明确原因。**不做时间/地址降级** —— master 是产物全部随机场的根，退化成可预测比构建失败更糟。

**KDF** `l2c_subseed(master, factor)`

```
sub_f = LE64( SHA-256( LE64(master) || factor_bytes )[0..8] )
```

- SHA-256 为自包含实现（FIPS 180-4，`src/seedkdf.c`，含 `""`/`"abc"` 官方向量自检，与 `hashlib` 逐字节一致）；
- `factor` 是稳定 ASCII 语义名（下表），**同 factor 跨调用/跨文件必须给同一子种子**（`l2c_cp_setup` / `l2c_bvmp_setup` 有 `ready` 幂等守卫，两次调用给同一子种子是硬要求）；
- 截断到 8 字节只是因为下游 RNG/密钥材料就是 64 位宽，**母体仍是 256 位**。

**生成点与日志**

- `main.c` 参数解析后立即定值：pinned 用 `--seed`/`LC_SEED`，否则 `l2c_random_u64()`；
  `ctx.obf_seed = master` 由 codegen 只读使用。
- 构建日志只打 master：`lua2c: obf-seed=<16hex>`，pinned 时 `lua2c: obf-seed=<16hex> (pinned)`。
  **子种子/派生值一律不打** —— 打了就等于把某个因素的派生结果写进日志，恢复该因素不再需要破 KDF。

### 13.16-3 映射表（15 处 codegen + 1 处 main）

| # | 文件:行 | factor | 覆盖的随机场 | 原 XOR 常量去向 |
|---|---|---|---|---|
| 1 | `codegen.c:349` | `obf.const` | 常量/字符串混淆表达式树的 RNG 初始态 | — |
| 2 | `codegen.c:358` | `noreg.key` | noreg 锚表 16 字节随机键名（挂 globals） | 保留二次混合 `^0xA5A5A5A5A5A5A5A5` |
| 3 | `codegen.c:980` | `flat.order` | flatten 状态机基本块洗牌顺序 | 保留 `^(黄金比*(id+1))` |
| 4 | `codegen.c:1135` | `block.shuffle` | 块洗牌顺序（非状态机路径） | 保留 `^(黄金比*(id+1))` |
| 5 | `codegen.c:1366` | `vmp.isa` | bvmp opcode 槽位置换表 + per-proto salt 基 | — |
| 6 | `codegen.c:1502` | `vmp.cipher` | cipher_pool 算法 ID / 表序 / AID 掩码 | — |
| 7 | `codegen.c:1504` | `vmp.keymat` | VMP blob 48 B 密钥材料 | 保留 `^(0x4B1D5EED*(id+1))` |
| 8 | `codegen.c:1540` | `vmp.dumpkey` | VMP-lite dump 单字节 XOR 密钥 | 保留 `^(0x6C2B*(id+1))` |
| 9 | `codegen.c:2558` | `reg.base` | per-proto 帧基址平移 K∈[0,8]（F1） | 保留 `^(黄金比*(ri+1))` |
| 10 | `codegen.c:2669` | `guard.key` | guard 串池 XOR key | 保留 `^0x6A5C93B1` |
| 11 | `codegen.c:2679` | `guard.pool` | guard 串池物理顺序洗牌（T5） | 保留 `^0x67335348` |
| 12 | `codegen.c:2775` | `sym.name` | C 符号名随机化（F2） | 保留 `^(FNV*(kind+1))^(黄金比*(id+1))` |
| 13 | `codegen.c:2974` | `vmp.cipher` | 运行端解密表序 + `l2c_cp_aid_mask`（**与 #6 同一子种子**） | — |
| 14 | `codegen.c:2988` | `vmp.isa` | bvmp 逆映射表发射（**与 #5 同一子种子**） | — |
| 15 | `codegen.c:3086` | `sig.mask` | sig_verify 期望摘要 XOR 掩码 | 保留 `^0x51C4` |
| 16 | `main.c:662` | `dump.magic` | priv dump 12 字节魔数派生 | 保留 `^0xD0B57EED` |

保留原常量只为「多一层混合」，**派生值不再直通 master**：攻击者拿到 `sub_f ^ CONST` 只得到 `sub_f`。

### 13.16-4 单点妥协消除论证

- **不可逆性**：`sub_f` 是 SHA-256 输出截断。由 `sub_f` 求 `master` 需对 SHA-256 压缩函数求前像（256 位域），截断到 64 位后每个 `sub_f` 对应约 `2^192` 个 KDF 输出候选，且无代数结构可解。
- **无线性关系**：旧模型 `sub = master ^ CONST` 是双射，一处恢复等于 master 直给；新模型不同 factor 是**同一 master 的独立压缩实例**（后缀不同 ⇒ 填充块不同），不存在把多个 `sub_f` 联立解出 master 的线性方程组。
- **唯一共享量是 master 本身**：它不进产物；产物里只有各因素的派生结果。日志里的 master 是构建侧信息（与产物分离，构建日志按 7 天保留策略管理）。
- **代价**：单因素被逆向的成本上限从「一次 XOR 反解」抬到「破 SHA-256 前像」，且**多因素泄漏不叠加**（每个 factor 各自独立，泄漏 n 个仍拿不到第 n+1 个）。

### 13.16-5 pinned 可复现语义

| 场景 | 语义 |
|---|---|
| `--seed <16hex>` / `LC_SEED` 给定（pinned） | 全部子种子 = `SHA256(pinned‖factor)`。**同 workdir 路径下两次构建产物逐字节一致**（`.so` sha256 相同，`app.c`/`app_tu_*.c`/`app_protos.h`/aarch64 devbin 全等）；跨 workdir 仅 `.note.gnu.build-id` 20 B 不同（§13.11 既定口径） |
| 未给（真随机） | 每次构建 master 不同 ⇒ 全部 14 类随机场全变（实测 21 对两两比较，14/14 因素全不同） |
| 关闭态（无任何消费种子的 pass） | 不进 seed gate，**不打印 obf-seed**；pinned 与随机产物的 `app.c` 逐字节相同 |

### 13.16-6 本轮验收（2026-12-06；宿主 x86_64 + 真机 DEVICE_A）

| 项 | 方法 | 结果 |
|---|---|---|
| getrandom 命中 | `LD_PRELOAD` 拦截 `syscall`，跑 3 次未 pinned 转译 | **3/3 命中** `syscall(SYS_getrandom, buf, 8, 0)`；3 个 master 全不同 |
| 熵（产物层） | 3 条链路未 pinned 构建 | master `f8ccbfd2…` / `7b29a053…` / `640647f8…` 全不同 |
| 子种子唯一 | 7 个真随机 master × 14 因素 | 21 对两两比较 **14/14 因素全不同** |
| KDF 正确性 | C 实现 vs `hashlib` 参考 + FIPS 向量 | 逐字节一致；`SHA256("")`/`("abc")` 命中官方向量 |
| 雪崩 | master `…76` → `…77`（改 1 bit） | 14 因素**全部变化**，子种子汉明距离 **26–39 bit**；KDF 单元 1024 组样本 avg **31.90 bit**（理想 32.00） |
| 复现 | 同 seed `0011223344556677` 同路径两次全量构建 | `.so` sha256 `5cb10d4f…` **相同**；`app.c`/TU/protos/devbin（`6195d436…`）全等 |
| 回归·edge | 未 pinned 随机种子，F1 全因素档 | 宿主 / 真机 / 解释器三方 **SAME**，`EDGE` 段长 **615**，`coldmix=2592` / `coldmix2=72666` 命中锚点 |
| 回归·新旧对照 | 旧 lua2c（同 seed）vs 新 lua2c | edge 宿主+真机 **NEW_vs_OLD_SAME** |
| 回归·boundary | 12 段 | 11 段 SAME；`DBGINFO`（指针值）与 `HOTLOOP`（耗时 ms）为 §4h-1 已登记的非确定/基线限制段，新旧同态 |
| 回归·min_ctx | MANYUP | 新/旧 × 解释器/宿主/真机 **MANYUP=55** 全一致 |
| 关闭态 | PLAIN（仅 transpile）pinned vs 随机 | `app.c` **逐字节相同**；`.so` 仅 build-id 差异 |

### 13.16-7 边界与遗留

1. ~~**`cipher_pool` / `cell_tag` 需下游显式 `-DL2C_CIPHER_POOL` / `-DL2C_CELL_TAG`**（`inline_rt.h` 的类型与表定义在该守卫内），`docker/lunarcrust-build.sh` 未注入这两个 `-D`，属**既有集成缺口**~~ —— **已修复（2026-12-06，pass→宏映射表）**：build script 以 `impl_macro_of()`/`impl_l2c_flag_of()` 同源派生 CLI 旗标与编译期 `-D`，注入全部三个编译站点（IR TU / integrity p1 / 最终 p2），并加 `assert_impl_flags` 构建期断言（pass 选中但宏未注入 / 头文件无守卫 → `exit 4`）。回归默认档恢复可含这两项。
2. **`pass.go` 未改**：种子不是 pass，pass 注册表与档位语义不受影响。
3. **新增文件**：`tools/lua2c/poc/src/seedkdf.{h,c}`（43 + 162 行）；`CMakeLists.txt` 的 `lua2c_core` 增加 `src/seedkdf.c`。
4. **不动生产**：`lua2c` 全程未改，本轮 lua2c 装在与生产隔离的 workdir（`LC_LUA2C_HOME` 指向），构建仍走 `tools/lua2c/poc/CMakeLists.txt` 同工程（`LUA_PROTECT_*` 透传，`--version` 自检 `0x03/0x89abcdef` 一致）。
5. **清理自证**：设备 `$DEVICE_DIR` 本轮自建的 `sd_*` 测试件全删，基线文件数回到 **44**；宿主临时工具（`kdf_check`、`gr_trace.so`、`v/`、`v3/`、`v4/`、`base/`）全部在 `$WORK/seedkdf` 下，不在仓库内。

### 13.17 基线版本修正：5.5.1 三方对照（**2026-12-06，MAINTAINER 指定**）

**背景**：此前拒认基线用的是 WSL apt 的 lua **5.4.6**，而 fork 是 **Lua 5.5.1**（`lua.h` 19–21 行）。
本轮换官方 `lua-5.5.1.tar.gz`（lua.org 直连 200 OK）重建两条基线：
- `std551`＝官方 5.5.1（`make linux`，无任何 patch）；
- `fork551`＝`jni/lua` 源码 + 官方 5.5.1 的 `lua.c`，**去掉保护 patch**（无 PMAG/bvmp/cell_tag/protect，语义基线）。
另加 **base-AOT**（无 vmp 的产物）与 vmp_lite / bvmp_isa 三种产物做四方对照。

**为什么不能用 5.4.6 作基线（版本错配，硬规则，2026-12-06 统一裁决）**：
1. 产物链同版本原则：lua2c dump、libmoonlua/libluajava load、fork551 全是同一份 5.5.1 源
   （`jni/lua`）。基线解释器必须与产物链同版本，否则任何 DIFF 无法归因——
   是版本差还是 AOT bug，永远说不清。
2. 版本差真实存在（本节上表实证）：bench_cold 的 BENCH_SUM 浮点 std551 打 `-7127114354468.7871`
   （%.17g 风格）、fork551 打 `-7127114354468.8`（%.14g，见本节差异 2）——直接 DIFF；boundary INT_FLOAT 行同理。用 5.4 当基线只会把
   这些格式/语义差 + 5.4 自己的差再叠一层，锚点漂移。
3. 拒认工具同理：5.4 luac 只能报 `bad binary format (version mismatch)`——只证明「挡版本」；
   真实威胁模型是**同版本（5.5.1）标准工具**解析私有 blob，报 `int format mismatch`/REJECT。
   威胁模型错了，拒认证据无效。
4. 执行规则：所有 bench/语义对比脚本一律用 `$WORK/fork551`（语义基线），标准工具拒认用
   `$WORK/lua551`＋`$WORK/luac551`；WSL apt `lua5.4`（5.4.6）仅存在于历史记录（本节
   「背景」与各表括注），不得再进任何新基线脚本。

#### 三方/四方语义矩阵（宿主 x86；规范化计时/指针后逐行比对）

| 负载 | std551==fork551 | fork551==base-AOT | base==vmp_lite | base==bvmp_isa |
|---|---|---|---|---|
| edge.lua | OK | OK | OK | OK |
| boundary_poc.lua | OK | **DIFF** | OK | OK |
| min_ctx.lua | OK | **DIFF** | OK | OK |
| bench_cold.lua | **DIFF**（浮点格式） | OK | OK | OK |

#### 发现的差异（逐条）

1. **【真 bug 候选，AOT 路径】tail-call C 栈溢出**：
   - boundary：解释器（std551 **与** fork551 一致）`TAIL2000=true:2000`；
     base-AOT / vmp_lite / bvmp_isa 三个产物**全部** `TAIL2000=false:C stack overflow`。
   - min_ctx：解释器 `TAIL=true`；三产物 `TAIL=false`。
   - **归因**：非 vmp_lite/bvmp 引入（三产物一致），也非 5.4→5.5.1 版本差（两个解释器一致）
     —— 是 **AOT 发射路径/runner 环境的 C 栈消耗问题**（2000 层 tail call 在产品里每层耗 C 栈）。
     此前所有设备测试里见到的 `TAIL=false`（与解释器不同）都是它，一直被「产物互相一致」掩盖。
     → 需查 lua2c 尾调用发射（建议专项单）。
2. **【版本格式差，非 bug】浮点转字符串**：std551 打 `9.007199254741e+15` / `-7127114354468.7871`；
   fork551（=产物）打 `9007199254740992.0` / `-7127114354468.8`（%.14g）。
   fork 的 lua_Number 格式化保持旧精度格式 —— 语义不受影响，仅字符串表示不同。
3. **【此前结论维持】**：edge/boundary/min_ctx 三负载在**产物之间**的语义一致性（此前各因素验收）
   在换 5.5.1 基线后**全部成立**，没有因此翻案的项。

#### 拒认（5.5.1 标准工具）

| blob | luac551 | lua551 loadfile |
|---|---|---|
| vmp_lite | `bad binary format (int format mismatch)` | REJECT |
| bvmp_isa | 同上 | REJECT |

#### 冷主导性能（bench_cold，N=300k，宿主 min-of-5）

| 配置 | min | vs base |
|---|---|---|
| base AOT | 25.752 ms | — |
| vmp_lite | 42.237 ms | **+64%** |
| bvmp_isa | 47.688 ms | **+85%** |
| std551 纯解释 | （数量级更高，另行计时） | — |

判读：vmp_lite（标准 ISA 解释）比 bvmp（私有 ISA + 逐指令解码）快 ~10%；
bvmp 多出的代价换来内存加密态 + 私有 ISA + 因素扩展面。设备端此前已测 bvmp ≈ +25%。

#### 体积（.so，宿主同载荷）

edge：vmp_lite 844648 / bvmp 845344（+0.08%）；boundary 752856/753568；min_ctx 738088/738784；bench 714768/715480。
（bvmp 比 vmp_lite 平均 +0.1%，可忽略。）

### 13.18 E2：full_cff 的 per-proto 选择性（`--flatten-selective`，**2026-12-06 已落地，全绿**）

**背景**：full_cff 自 2026-12-04 起处于「拒收但存在」悬置态——`--flatten` 全量平坦化实测
+38%/+5.7% 性能灾难，构建脚本 exit 3 拒绝，pass.go 已声明 `Selective: true` 但实现缺失。
本轮（E2）补上选择性实现，full_cff 从「拒收」转为「selective 可用」。

**设计（判据与 ir/vmp 同源，不引入第三套门控）**：
- 新旗标 `--flatten-selective[=shuffle|asis]`（flatten=3）：**只对冷 proto 做 `emit_flat`
  状态机**；热/过小 proto 走 `emit_shuffled` 块洗牌（默认 shuffle，形态=hybrid 的热侧，
  保护强度 ⊇ hybrid_cff：冷侧多一层状态机、热侧同套洗牌）。`=asis` 变体：热 proto
  原样发射（与 base 逐字节一致），专供覆盖证明。
- 冷判据 = 「无回边（`proto_has_backedge`==0）且 `sizecode >= LC_COLD_MIN_CODES`（默认 16）」
  ——与 profile.txt、ir/vms selective pass 完全同一函数/同一阈值。
- 冷名单复用 `--vmp-cold` 同款机制：`--flatten-cold <ids>`（proto id 逗号名单，构建脚本
  从首遍 `--profile-out` 的 profile.txt 转译注入，`cold && >= min`，与 vmp 名单同一 awk 同一来源）；
  未给名单则按同源判据现场判定（结果一致，名单只是为了可审计）。
- 三形态互斥：`--flatten` / `--flatten-hybrid` / `--flatten-selective` 同时给 → lua2c
  exit 1 明确报错（列出冲突旗标）。全量 `--flatten` 保留为调试/极端场景（stderr 打
  「全量，性能红线自担」），构建脚本永不使用。
- 实现面（`tools/lua2c/poc/src/`，mvp/src 为历史同步副本不维护）：`codegen.c` 的
  `emit_proto` 发射形态改三值模型（0=asis/1=状态机/2=块洗牌），`flatten_cold_selected()`
  复用 `id_list_selected()`（--vmp-cold 同一份解析）；`codegen.h` 加 `flatten_cold[]`/
  `cold_min_codes`/`flatten_hot_asis`/`flat_cold_n|shuf_n|asis_n` 统计；`main.c` 参数解析
  + 互斥检查 + `LC_COLD_MIN_CODES` env；stderr 覆盖日志 `flatten-selective: proto=N
  cold(flat)=A hot(shuffled)=B hot(as-is)=C cold_min_codes=D list=…`，cold=0 时显式 WARN。

**构建脚本（`docker/lunarcrust-build.sh`）**：
- `full_cff` 的 exit 3 拒绝移除；二次转译块扩为「vmp/bvmp/full_cff 共用一次重转 + 同一份
  冷名单 `COLD_IDS`」（避免三遍编译与两套名单漂移）。
- full_cff ⊇ hybrid_cff：同给时塌缩为 full_cff（丢被包含的低强度档，显式日志）；
  block_shuffle 与 full_cff 同给时只走 full_cff（其自带洗牌）。
- 冷名单为空（项目全热/全小函数）：显式 WARN 三条 + 仍注入 `--flatten-selective`
  （lua2c 现场判定，产物日志留 WARN）——绝不静默降档。
- vmp/bvmp 与 full_cff 同开时 R8 语义自然成立：冷 proto 先被 VMP dump 接管
  （emit 提前 return），flatten 无 proto 可上 → lua2c 日志 NOTE「已被 VMP dump 接管」，
  无双重处理。
- profile.txt 产出条件扩为 `ir_passes ∨ vmp_lite ∨ bvmp_isa ∨ full_cff`。

**pass.go**：`PassFullCFF` 的 Flags `--flatten` → `--flatten-selective`（注释完整说明
selective 语义/冷名单来源/互斥/空名单行为）；pass id 复用 `full_cff`（语义修正：行为从
全量变为选择性，id 稳定性优先，缓存键/日志不断裂）。docs 同步（§2/§3/§4/§4b/§4g-0/命名约定/
§11/Pass 三态矩阵）。

**验收（全绿）**：

| 项 | 结果 |
|---|---|
| 语义·宿主（edge/boundary/min_ctx × base=sel=asis，规范化计时/指针） | **SAME ×9** |
| 语义·真机（DEVICE_A，同三负载 × base=sel） | **DEVICE SAME ×3**（EDGE 615 字段全同含 coldmix=2592/72666；boundary POC_DONE；min_ctx MANYUP=55） |
| 冷热覆盖（edge.lua，seed=0b5e000000000001，--no-line） | profile.txt `proto26 cold 70` → sel 产物 sha1 仅 proto26 与 base 不同（其余 26 个逐字节一致，asis 形态）；shuffle 形态热 proto 走洗牌（emit_shuffled 与 hybrid 同路径）；full 形态 27/27 全变（对照） |
| 冷主导基准（bench_cold.lua 86 指令叶子，宿主 N=300k，L2C_REPEAT=20，15 轮交错 min-of-5） | base 25.33ms / **full +1.80%（13/2 正）** / **sel +1.50%（12/3 正）**——均落噪声底 ±2.8~3.3%；注意 bench_cold 只有 1 个热 proto（while 主链），冷叶子平坦化开销被 300k 次调用放大后仍 ≈噪声级（状态机派发在 -O2 下被 gcc 索引跳转优化） |
| 热主导对照（perf.lua 200k while × 10，宿主 15 轮） | base 32.8ms / **full +53.9%（15/15 正）** / **sel −7.6%（0/15 正，即 sel 全程 ≤base）**——全量平坦化热 proto 的灾难复现（+38%~54%），selective 版热 proto 未被平坦化故无惩罚；sel 低于 base 属布局噪声（proto1 状态机重排后 icache 更友好） |
| 混合负载（edge.lua，宿主 rep=2000 × 21 轮） | base 0.082ms / hybrid +3.5% / **sel −4.5%** / **full +10.6%（14/7 正）**——噪声半幅 ±16% 下 full 的正偏显著、sel 与 base 无差异；冷占比 3.6% 场景 selective 免费成立 |
| 体积（构建脚本管线 .so，LC_PASSES=L2 vs L2+full_cff vs +bvmp） | base 939224 / sel 937096（−2128B）/ selbvmp 926752——selective 冷 proto 状态机化反而小于 L2 基线（状态机代码比原 goto 链短） |
| 拒认（selbvmp 产物私有 ISA blob P26/P27 XOR 解出） | luac551 -l `bad binary format (int format mismatch)` ×2；lua551 loadfile REJECT ×2（原 5.4 记录 version mismatch/FAIL ×2，§13.17 口径）；无补丁 fork 解释器 P26 SIGSEGV（垃圾解码）/ P27 静默拒载 |
| 关闭态回归（不含 full_cff 逐字节） | 旧二进制（seedkdf/home）vs 新二进制 × 8 组合（L0/L1/L1b/L2/bs/shuf/bvmp/guard）同 seed 产物 **BYTE_SAME ×8** |
| L0-L4 preset | 全量单测 ok；l4 断言修正为 BVMPISA（vmp_lite 已 deprecated，测试滞后项） |
| 互斥 | `--flatten + --flatten-selective` / `--flatten-hybrid + --flatten-selective` 均 exit 1 列出冲突；`--flatten-cold` 无 selective 时 exit 1；`--flatten-selective=sideways` exit 1 |

**遗留/边界**：
- `--flatten-cold ""` 空名单回退现场判定（同源判据，结果必然一致）。
- asis 形态带 #line 时热 proto 行号注释会因 line_info 强制关闭而少 `#line`（flatten 族
  旗标一律关 line_info——生产 strip_line/obf_const 下无此差异，`--no-line` 对齐后逐字节）。
- mvp/src 目录是历史同步副本（构建纪律 = poc/CMakeLists.txt 单一工程），本轮只改 poc/src。
- 生产 `lua2c` 全程未动；本轮 lua2c 装在 `$WORK/e2/home`（LC_LUA2C_HOME），promote
  走既有流程。

### 13.19 尾调用 trampoline：AOT 路径 2000 层尾调用 C stack overflow 修复（**2026-12-06 已落地，全绿**）

**缺陷**：`boundary_poc.lua` 的 `TAIL2000`（2000 层尾调用）在解释器（std551/fork551）
输出 `true:2000`，而所有 AOT 产物（base/vmp_lite/bvmp_isa）全部 `false:C stack overflow`。
三个产物一致 → 非 vmp 引入；两个解释器一致 → 非版本差；根因在 lua2c 转译路径。

**根因（C 帧 vs VM 帧对比）**：
- 解释器：`OP_TAILCALL` 走 `luaD_pretailcall`（ldo.c）——把被调函数与参数**下移复用当前
  CallInfo**（`ci->func.p -= delta` + `move down function and arguments`），不压新 C 帧。
  2000 层尾调用只耗 1 个 C 帧，Lua 层深度由 Lua 栈（`LUAI_MAXSTACK`）与
  `LUAI_MAXCCALLS` 管控，真机实测 100 万层都稳。
- AOT：`e_TAILCALL` 退化为 `lua_callk(..., LUA_MULTRET, k)` = `luaD_call` = `luaD_precall`
  新 CallInfo + `luaV_execute`/C 函数调用 —— 每层尾调用多一个真 C 栈帧。宿主/真机
  8 MB 栈在 ~500 层（`bench/tailcall.lua` 二分实测 max_tail_depth=494）即溢出。

**方案选择（trampoline，方案 A 的 proper-tail-call 变体）**：
- 方案 A 原始设想（特殊标记 + 外层 runner 循环驱动）被否：`finishCcall`/`lua_pcallk` 的
  恢复链、`luaB_pcall` 语义、以及「标记值与真实 nil 返回的区分」都要污染协议。
- **落地形态 = 帧复用直调 + C proper tail call**：尾调用处把被调函数与参数**搬进当前
  帧槽 0**（`ci->func.p` 移到被调 func——与 `luaD_pretailcall` 同构），然后
  `return tf(L);` 直调被调 AOT proto 的 C 函数。`-O2` 下 gcc 对 `return tf(L);` 做
  sibling-call（jmp），C 栈深与尾调用层数**无关**。返回协议：被调 proto 执行完把结果
  留在移入帧槽（func.p+1 起），个数即其返回值——与 `precallC` 后 `poscall` 前的栈状态
  一致，逐层 proper-tail-call 传递到真正调用方。与解释器 tail-call elimination 语义
  等价（CallInfo 复用 + 不压 C 帧）。
- 落地过程教训：第一版写成 `tf(L); ...; return n;`（普通调用）——仍是 C 递归，
  gdb 实测每层尾调用压 2 个 C 帧、2000 层段错误。**trampoline 的栈常数性完全依赖
  编译器 sibcall**，发射必须是 proper tail call。
- 方案 B（同 proto goto 循环）不通用（跨 proto 无法 goto），仅作对照。

**实现面（`tools/lua2c/poc/src/`）**：
- `codegen.h`：`tail_tramp` 开关。`main.c`：`--tail-tramp` 旗标 + `ctx.tail_tramp`。
- `emit.c` `e_TAILCALL`：快路径（`C==0` 且 `ra..MAX_STACK` 无 cap 槽位且非 reg_shuffle）
  发射 tramp 块：`ttisCclosure(s2v(nf))` 且 `clCvalue(nf)->f` 在 `l2c_aot_fns` 登记表 →
  帧搬移 + `return tf(L);`；其余目标（LUA_VLCL=load/VMP/解释器闭包、LUA_VLCF light C、
  `__call`）与关闭态 → 原嵌套 `lua_callk` 回退（逐字节同构）。cap 慢路径与 `C!=0`
  （tbc）保留旧发射。
- `codegen.c`：驱动器发射 `const lua_CFunction l2c_aot_fns[]` + `l2c_aot_fns_n`
  （VMP proto 不入表——dispatch 体按 precallC 新帧假设设计）；每 proto 发射
  `protoN_tk{pc}` yield 续体（`lua_callk` 同款机制：`u.c.k` + `restorestack(o)` + 按当前
  CallInfo 重算结果个数交回 poscall）。
- `inline_rt.h`：`L2C_TAIL_TRAMP` 下 `l2c_is_aot_fn()` 线性扫描 helper；非 guard 产物
  （运行端无 `l2c_gs` 定义）的 TU 回退明文 gs 表（`L2C_GS_EXTERNAL && L2C_TAIL_TRAMP &&
  !L2C_GS_POOL_HERE` 分支）——运行端编译旗标 = `-DL2C_TAIL_TRAMP`。
- **运行端旗标是硬契约**：产物只决定发射形态，tramp 分支要生效必须给产物编译加
  `-DL2C_TAIL_TRAMP`（漏了 → 静默回退嵌套路径，真机首轮 C stack overflow 即此因）。

**验收（全绿，宿主 x86_64 + 真机 DEVICE_A）**：

| 项 | 结果 |
|---|---|
| 语义·宿主 | boundary_poc `TAIL2000=true:2000`（interp 一致）；min_ctx `TAIL=true`；edge.lua 全负载 SAME（EDGE 行三路 md5 一致，coldmix=2592/72666）；其余 10 段 boundary 全 SAME |
| 层数 | 2000/5000/10000/100000/1000000 全过 `true:N`（tramp；nested 全 C stack overflow；interp 一致）；互递归 A→B→C 链（even/od）10000 层 `true:true` |
| 性能 | 尾调用路径（500×200 链 = 100k 次尾调用，9 轮 median）：nested 3.249ms → tramp 0.573ms（**−82.4%**，sibcall 消掉了 precall/poscall）；常规调用路径（2M 次 `add(s,1)`）：+0.63%（登记表判断只在尾调用站点发射，非尾调用路径零改动） |
| 兼容 | vmp-lite 组合（proto3/4/5 单独 VMP）：off=C stack overflow / on=true:2000；`--vmp-cold '1'`（vararg chunk 闭包 VMP）在**生产旧二进制同样报** `attempt to call a table value` —— vmp_lite×boundary 既有交互缺陷，与本轮无关（off/on 同报，留待 vmp 侧修复） |
| 关闭态回归 | `--tail-tramp` 不给时产物与生产 `lua2c` 逐字节一致（tailcall/boundary_poc/edge/min_ctx 四负载 `cmp` IDENTICAL，仅输出文件名 sed 规范化） |
| 真机 | DEVICE_A：boundary `TAIL2000=true:2000` + `POC_DONE`；深度 5000/10000/100000 全 `true:N`；互递归 10000 `true:true`；edge 全负载 DEVICE SAME（coldmix=2592） |
| 构建 | `tools/lua2c/poc/CMakeLists.txt` 同工程构建（WSL Ubuntu-24.04，`-DLUA_SRC=jni/lua -DCMAKE_C_FLAGS='-DL2C_PRIV_DUMP -DL2C_DUMP_RUNTIME_MAGIC'`），`lua2c --version` = `protect_flags=0x03 protect_key=0x89abcdef`（PROTECT 一致性断言通过）；生产 `lua2c` 全程未动 |

**遗留/边界**：
- reg_shuffle（F1 平移布局）产物下 tramp 不生效（发射侧 `!ctx->reg_shuffle` 门控，
  命中即走嵌套回退）——平移布局的帧搬移需要 `L2C_BASE` 动态化，待 F1 侧排期。
- cap 槽位 + 尾调用站点保留嵌套发射（帧复用与装箱协议冲突，站点本身稀有）。
- `--vmp-cold '1'`（vararg chunk 闭包被 VMP）× boundary_poc 的
  `attempt to call a table value` 是 vmp_lite 既有缺陷（生产二进制复现，与本轮无关）。
- yield 续体 `protoN_tk{pc}` 只在直调路径注册；真挂起场景（尾调用直调中 yield）未在本轮
  负载覆盖，语义按 `lua_callk` 同款机制推演（续体按恢复后 CallInfo 重算个数），
  后续用 coro+尾调用组合负载验证。

### 13.20 E3·emit 多形态：opcode → C 语句形状去指纹（`--emit-multiform`，2026-12-06 已落地）

**动机**：`emit.c` 对每个 opcode 发射固定形态的 C 语句（`L_<pc>: /* OP_XXX */` +
固定的 `l2c_gettable/setobj/luaD_call` 序列）= 1:1 指令形状指纹。攻击者可据此写
lua2c 专用反编译器、跨构建按 `L_0..L_n` 对齐函数（差分复用/工具链指纹）。已有缓解
（flatten/block_shuffle 改块序、bvmp invmap 改 ISA）只覆盖部分 proto，L0/L1 无
structural 变换、语句词汇本身未变。E3 在**语句层**给高频 opcode 备等价形态，
per-build/per-site 随机选形。

**形态清单（opcode → 形态 A/B/C，缺省 A = 原样发射）**：

| opcode | 形态 A（原样） | 形态 B | 形态 C |
|---|---|---|---|
| OP_LOADK | `L2C_WR(A,&K_n[Bx])` | 临时量中转 `{ TValue *l2c_t1 = &K_n[Bx]; L2C_WR(A, l2c_t1); }` | keyed 空操作填充 + `do { const TValue *l2c_k1 = …; L2C_WR(…); } while (0)` 包裹 |
| OP_GETTABUP | 单调用 + `L2C_TOUCH` | `_ENV` cell 指针拆 `{ TValue *l2c_env = …; }` | keyed 填充 + 多行展开 `do{…}while(0)` |
| OP_SETTABUP | 单调用 | `_ENV` cell 指针拆临时量 | keyed 填充 + `do{…}while(0)` |
| OP_GETTABLE | 单调用 | 表/键双双拆 `l2c_t1/t2` | keyed 填充 + `do{…}while(0)` |
| OP_SETTABLE | 单调用 | 表/值拆 `l2c_t1/l2c_v1` | keyed 填充 + `do{…}while(0)` |
| OP_ADD/SUB/MUL | int/float 双分支直接内联（ARITH 原 3 行） | 谓词拆局部布尔 `l2c_ii` + 结果拆 `l2c_r1/r2` 临时量 | 双谓词提前物化（`l2c_iv/l2c_nv`）+ 单出口嵌套发射 + keyed 填充 |
| OP_EQ/LT/LE | 谓词内联进 `if`（emit_cond_jump） | 谓词先落局部量 `l2c_c1` 再比较 | keyed 填充 + 声明/求值分离的反形（`int l2c_c1;` 前置声明） |
| OP_JMP | 裸 `goto` | `{ if (1) goto L_x; }` 恒真包裹 | keyed 填充 + `{ (void)0; goto L_x; }` |
| OP_CALL（无 cap、B≠0） | `L->top.p = RES(A)+B; lua_callk(…)` | 顶指针拆 `{ StkId l2c_f1 = RES(A); … }` | keyed 填充 + `do{…}while(0)` 包裹 |
| OP_RETURN（无 cap、B≠0） | `L->top.p = RES(A)+nret; return nret` | 顶拆 `{ StkId l2c_r1 = …; }` | keyed 填充 + `do{…while(0)`（`return` 在体内） |
| OP_TAILCALL | **豁免**（见边界 1） | — | — |

keyed 空操作填充（`fm_noise`）= `{ volatile lua_Integer l2c_nz = (lua_Integer)0x<种子派生64位>;
l2c_nz ^= 0; (void)l2c_nz; }`：volatile 阻止编译期折叠，运行期零副作用，纯粹给语句形状
加多样性。

**随机选择机制**：per-build/per-site
`fm_pick = l2c_subseed(obs_seed, "emit.form.<OP>") ⊕ 0x9E3779B9…*(proto_id+1) ⊕
0x85EBCA77…*(pc+3) mod nforms`——复用 13.16 的 master+factor KDF，每 opcode 独立
factor 名（`emit.form.LOADK` 等），同一 opcode 在不同 proto/不同 pc 可命中不同形态；
pinned seed（`--seed`）下跨构建可复现。种子只进混合函数，绝不进产物文本之外的日志。

**等价性论证**：
1. 所有形态只改**语句文本形状**（临时量拆分/宏包裹/求值顺序物化），求值表达式逐字相同；
2. 分支次序不换：int 先于 float（int ⊂ number，换序会把整数误路由进 float 路径）；
3. 已实测踩雷并写纪律的两点：
   - ARITH 变体不得用 do-while-break 替代 `goto L_next`——落到块尾会执行后随
     OP_MMBIN（首版 bug，`attempt to perform arithmetic on a number value`）；
   - **含 goto 的变体禁用 do-while 包裹**：`emit_flat` 对块内 `goto L_n;` 做文本替换
     为 `{ st=T; continue; }`，`continue` 若落在 do-while 内会把转移误绑到该循环
     （实测 `table.sort` 比较器语义破坏、冒烟输出 `sort=5,1,9,8,3,2`）。JMP/CMP 的
     goto 类变体一律纯复合语句包裹；
4. `--emit-multiform` 关闭态：`fm_pick` 不被调用，发射路径逐字节同旧版（下方 A 项）。

**正交性**：作用于语句层文本，不改块序（flatten/block_shuffle）、寄存器布局
（reg_shuffle）、ISA（bvmp invmap）、符号名（sym_shuffle）；selective 化——命中率
天然受站点分布限制（CALL 仅无 cap 且 B≠0 站点，cap 慢路径/B==0 恒原样。

**验收（宿主 x86_64 + 真机 DEVICE_A；2026-12-06）**：

| 项 | 结果 |
|---|---|
| a. 关闭态 | L0/L1/L2 `.so`（edge 负载，同 seed，A/B 同路径构建）**逐字节一致**（tar 打包原样 diff 仅 tar 头时间戳；app.c / app_tu_0 归一化路径后 IDENTICAL）；终版二进制 single-shot L0 app.c+tu 复验 IDENTICAL。L4 全管线 prod/prod 自漂移（K_26 VMP dump 区 4 字节）为**既有非确定性**（与本轮无关），同旗标集精确复现（`--obf-const --flatten-hybrid --keyed-const --no-registry --bvmp=isa --guard-integrity --guard-sig --guard-hook`）prod==new IDENTICAL（110199 B 归一化） |
| b. 语义 | 宿主：edge（EDGE 全负载含 coldmix=2592/72666）、boundary_poc（TAIL2000 等 15 行）、min_ctx、min_manyup（MANYUP=16 负载面）、bench_cold（BENCH_SUM）五负载 base/mf(S1)/mf(S2) 三路 SAME（剔除 elapsed/地址/热循环秒表挥发行）；`--tail-tramp × multiform`：TAIL2000=true:2000（tramp 快路径未被多形态破坏）；联合（`--bvmp=isa --vault --scrub-l2c --flatten-hybrid --keyed-const --no-registry × multiform`）：edge + bench_cold **SAME** |
| c. 指纹差异率（自写度量：逐 proto 语句形状哈希 + 语句级 Levenshtein） | edge 27 proto：**形状哈希差 74.1%**、语句级编辑距离均值 3.8%/max 9.2%、语语句数 +2.5%；mf(S1)↔mf(S2) 跨种子：形状差 74.1%、编辑距离 4.8%/max 12.7%（种子不同形状再洗）；min_ctx 8 proto：62.5%/3.4%；bench_cold 2 proto：100%/10.8%；boundary 10 proto：60.0%/3.3%。形态分布（edge mf1）：LOADK A:29/B:31/C:27、GETTABUP A:12/B:12/C:22、CALL A:105/B:6/C:5（cap/B==0 站点豁免）、JMP 均分三态、ADD B:14/A:6 等 |
| d. 性能 | 宿主 bench_cold（REP=20、15 轮交错、min-of-5）：base med 26.90 ms / mf med 26.90 ms，**配对差中位 −0.18%**（±2.8% 噪声带内）→ 冷主导开销≈0；混合负载（boundary HOTLOOP 6M 迭代）base med 8.40 s / mf med 7.50 s（mf 反而 −10.7%，9/9 轮负）——发现在热循环站点命中 CMP/JMP 变体后 gcc 布局收益（偶然正向，非设计目标，勿作承诺） |
| e. 体积 | L0 `.so`（edge 负载）：base 849352 B → multiform 851656 B，**+2304 B（+0.27%）**；语句级 +2.5~7.3%（与上表一致） |
| f. 联合 | 上述 b 项第 3 行：bvmp_isa+vault+scrub+flatten_hybrid+keyed_const+noreg × multiform 语义 SAME（宿主）；Go `go test ./internal/lunarcrust/` 绿（emit_multiform 注册表契约：PerfCheap / Scope lua2c / Selective / 不进 preset） |

**边界与豁免**：
1. **OP_TAILCALL 全豁免**：sibcall tramp 快路径对发射文本敏感（13.19 教训：trampoline
   的栈常数性完全依赖 `return tf(L);` 形态 + 编译器 sibling-call），多形态收益低风险
   高 → 原发射保留；
2. OP_CALL 的 cap 慢路径与 B==0（参数个数依赖旧 top）站点恒原样发射（形态仅对无 cap
   静态参数路径生效）；
3. 含 goto 的变体形态（JMP/CMP 系）禁用 do-while/循环体包裹（等价性论证 3-2 条）；
4. 本轮验收通道为宿主 x86_64；真机 DEVICE_A 在验收窗口 USB 离线（`adb devices` 空，
   多轮重连未恢复 ≥10 min），真机回归列入卡点待补跑（host 侧语义/联合已绿；
   真机语义风险点 = 同一产物二进制，宿主绿 ⇒ 真机预期同绿，但仍按纪律补跑）。

### 13.21 guard 检测多样化：每检测 2~3 套等价实现 + 检查执行序随机化（`--guard-div`，**2026-12-06 已落地，全绿**）

**动机**：guard 系（anti_debug / anti_frida / anti_hook / anti_emulator / sig_verify）此前
**每个检测恰一套实现 + 检查序固定**。攻击者逆一次 guard（定位 TracerPid 读法、maps 关键字
扫描顺序、libc 序言比对入口）即通吃所有构建——同一份逆向成果可跨构建复用。F-GD 在
**不改变任何判据语义**的前提下引入 per-build 多变体：实现通道/扫描序/执行序由构建种子派生，
逆向结论只对单一构建成立。

**变体清单（A/B/C 等价实现）**：

| 检测 | 变体 | 实现通道 | 等价性 |
|---|---|---|---|
| anti_debug（bit0） | A | `/proc/self/status` 全量 slurp + 正向逐字符扫描 TracerPid（历史实现） | 基准 |
| | B | `gettid` → `/proc/self/task/<tid>/status` 通道 + svc `pread64` 512B 分块读 + carry 跨块 needle 扫描（不同 I/O 通道/路径形态） | 同内核生成内容 → 同判据 |
| | C | status **反向行扫描**（memchr 由尾部收行）+ `getppid` 关系校验（父进程 cmdline 首段含 `gdb`/`lldb` → 附加命中） | 命中集 ⊇ A（TracerPid>0 仍唯一主判据） |
| anti_frida（bit1） | 6 种段排列 | 三段探测（maps 关键字 / maps memfd 可执行段 / 端口+fd 归属）按 `L2C_GD_FRIDA_ORD`（0..5 全排列）执行，**三段全部执行、OR 汇总**（历史实现有短路，开态无 → 能力 ⊇） | 判据逐条相同 |
| | 串池编码变体 | `guard.gsenc` 选择：`enc = plain^key^(i*31)` 或额外 `ror8(3)`（解码端同源反转） | 解码后明文相同 |
| anti_hook（bit5） | 2 种执行序 | ① tracefs 探针 ↔ ② libc 序言比对 互换（③ 匿名可执行映射恒最后，短路成本纪律） | 判据/原因串逐条相同 |
| anti_emulator（bit4） | 6 种轮转序 | 六判据（arch/kernel/mumu/board/qemu/storage）循环起点旋转（`%6`），命中即止 | 判据集相同 |
| | micro-variant 0/1 | v1：arch 判据补 ABI 属性独立复核、mumu 判据补 `/mnt/shared/MuMu/` 备用路径 | 判据集 ⊇ 历史 |
| sig_verify（bit2） | 2 种 API 冗余 | v1：legacy `GET_SIGNATURES` 签名数组为空时走 `GET_SIGNING_CERTIFICATES` → `signingInfo.getSigningCertificateHistory()[0]` 兜底；两条通道都取 `Signature.toByteArray()` 原始字节再算 SHA-256（比较语义不变）；字段/方法 lookup 失败 → 维持旧语义 | 摘要比较逻辑不变 |
| 执行序（全局） | 24 全排列 | 四探测（debug/frida/emulator/hook）在 `l2c_guard_init` 内按 `L2C_GD_INIT_ORD`（0..23）排列；integrity 恒先、sig_verify 恒后 | 位掩码语义不变 |

**随机选择机制**：`lua2c --guard-div` 时生成端在 `app.c` 头部（`#include "inline_rt.h"`
之前）发射 `#define L2C_GUARD_DIV 1` + 各变体宏：

```
L2C_GD_DBG_SEL   = l2c_subseed(obf_seed,"guard.var.debug") % 3
L2C_GD_FRIDA_ORD = l2c_subseed(obf_seed,"guard.var.frida") % 6
L2C_GD_SIG_SEL   = l2c_subseed(obf_seed,"guard.var.sig")   % 2
L2C_GD_EMU_ORD   = l2c_subseed(obf_seed,"guard.var.emu")   % 6
L2C_GD_EMU_VAR   = l2c_subseed(obf_seed,"guard.var.emuv")  % 2
L2C_GD_HOOK_ORD  = l2c_subseed(obf_seed,"guard.var.hook")  % 2
L2C_GD_INIT_ORD  = l2c_subseed(obf_seed,"guard.var.init")  % 24
```

复用 13.16 的 master+factor KDF（SHA-256 派生），仅对**已选中**的 guard 位发射对应宏
（`mask & bit` 门控）——未选中的检测不产生任何宏/代码。`inline_rt.h` 侧每个检测用
`#ifndef L2C_GD_<X>` 保留历史实现为默认分支、`#else` 提供变体（`#if` 选择具体变体）：
**关闭态预处理结果与历史逐字节一致**（关闭态回归硬约束）。pass 元数据：`guard_div`，
Scope=runtime、Perf=Cheap、**不进任何档位 preset**（`LC_PASSES=guard_div` 显式开启）；
构建脚本 `docker/lunarcrust-build.sh` 的 guard 簇加 `has_pass guard_div → --guard-div`
（无运行端 `-D`，变体宏全部由 app.c 头部发射；串池扩展 6 串 + 编码变体由
`emit_guard_pool` 按 `ctx->guard_div` 选择）。

**验收（2026-12-06；独立 workdir `$WORK/l2c_gdiv`，`lua2c` 未动；
真机 DEVICE_A + MuMu VM localhost:16384）**：

| 项 | 结果 |
|---|---|
| a. 关闭态逐字节 | 生产 `lua2c` vs 候选（同 flags/seed）：L0/L1/L2/L4 的 `app.c` **IDENTICAL**（21497 / 90586 / 108001 / 109254 B）；同 clang 命令产出的**终版二进制 IDENTICAL**（sha256 `236c5e5bc4d91d2d…`） |
| b. 变体编译覆盖 | 3+6+2+12+24+2+1 = **50 组合**（每宏取值 + 全混）`clang -fsyntax-only --target=aarch64` 全通过 |
| c. G0–G4 + G-hook 判定矩阵 | 真机（seed A 全档 + seed B 抽样）：G0/G1/G2/G3/G4/GH **零命中、rc=0**（无闪退/ANR）；MuMu VM：G0/G1 零命中，G2+ `bits=0x10 emu=x86 abi`，GH `bits=0x30`（bit5 为 VM tracefs/匿名映射已知现象，真机 GH 零命中） |
| d. 每变体真实可达 | anti_debug A/B/C 各找 seed（`…1003/1000/1001`）→ 真机+VM `SELFTRACE` 全部 `bits=0x1`；anti_frida 端口段 `bits=0x2`、memfd 段 `bits=0x2`（真机）；anti_hook 两序（`HOOK_ORD 0/1`）`SELFHOOK→bits=0x20 emu=inline hook`、`SELFANON→bits=0x20 emu=anon exec map`（真机+VM）；anti_emulator 四组 `ORD×VAR` 在 VM 均 `bits=0x10`（`x86 abi` / `MuMu shared dir` 两种原因串）、真机全零命中 |
| e. 语义 SAME | 宿主 x86_64 edge 全负载 digest：prod vs `--guard-div` 同一 hash `12e30b8b25c88850`（backend 语义零差异） |
| f. 多样化证据 | 同 pass 不同 seed：`app.c`/二进制哈希均不同（如 G4_A `b47d5e32/8972dd80` vs G4_B `8dff2597/733da6c4`）；变体宏组合随 seed 变化（DBG_SEL 0/1/2、FRIDA_ORD 5、EMU_ORD 1/3、EMU_VAR 0/1、HOOK_ORD 0/1、INIT_ORD 1/7、SIG_SEL 0/1 均出现） |
| g. Go 契约 | `go test ./internal/lunarcrust/` 绿（`TestGuardDivPassContract`：PerfCheap / Scope=runtime / 映射 `--guard-div` / 不进 L0–L4 preset） |

**边界与纪律**：
1. **命中语义零变化**：变体只改读取通道/扫描序/执行序，`_l2c_traced` 位与原因串逐条相同；
   anti_frida 开态改为三段全跑（无短路）→ 能力只增不减，成本增量 = 一次 `/proc/net/tcp{,6}`
   读取（guard 低频路径）；
2. **变体顺序必须零语义差异**：anti_frida 端口段使用**独立缓冲区**（`l2c_frida_chk_ports`
   自持 malloc）——复用 maps 缓冲会在「端口先跑」的排列下覆盖 maps 内容，使 memfd/keys 段
   失明（首版实测 `selfmemfd` 在 `FRIDA_ORD=5` 下漏报，已修）；
3. **关闭态 = 历史预处理文本**（`#ifndef L2C_GD_*` 默认分支保留原实现全字面量），
   L0/L1/L2/L4 文本与二进制双重逐字节回归在 CI 式脚本（`tools/lunarcrust/gd_closed_regress.sh`、
   `gd_variants.sh` ④）里可复跑；
4. **测试自伤开关**（runner.c，仅测试宿主，产物零影响）：`L2C_SELFTRACE`（ptrace TRACEME）、
   `L2C_SELFFRIDA_PORT`（绑 27042）、`L2C_SELFFRIDA_MEMFD`（memfd+exec 映射），
   与既有 `L2C_SELFHOOK`/`L2C_SELFANON` 同族；
5. anti_emulator 的「真机正向」不可构造（真机不存在 x86/qemu 特征），以
   「真机全变体零误报 + VM 各变体正确命中」双向夹逼替代；
6. 验证脚本：`tools/lunarcrust/gd_closed_regress.sh`（关闭态回归）、`gd_matrix.sh`
   （G 矩阵 + 每检查正向）、`gd_variants.sh`（变体覆盖 + 宿主语义 + 二进制回归）。

## 14. 源码分叉合并（poc/src ⊕ mvp/src，2026-12-06）

### 14.1 分叉成因

`tools/lua2c/` 下并存三棵树，**互不包含**（2026-12-06 合并前实测 grep 计数）：

| 特性 | poc/src | mvp/src | 生产 lua2c/src |
|---|---|---|---|
| reaction（guard 三档反制） | 有 | 有 | 有 |
| bvmp（真 VMP 6 因素） | 有 | — | — |
| tail_tramp（尾调用 trampoline） | 有 | — | — |
| seedkdf（master + 每因素独立子种子） | 有 | — | — |
| flatten_cold（E2 选择性平坦化） | 有 | — | — |
| vault（W1 值完整性） | — | 有 | — |
| scrub_l2c（W2 `--scrub-l2c` 字面量随机化） | — | 有 | — |

成因：W1/W2 在 mvp 分支上开发（2026-12-05），E2/bvmp/tail/seedkdf 在 poc 分支上开发
（2026-12-05～06），两条线都从生产 `lua2c` 的同一祖先分叉，**没有任何一次合并**。
结果 = 两套各有一半特性，任一棵都不能 promote。

### 14.2 合并决策与映射表

**以 `poc/src` 为基**（特性最多：bvmp + tail + seedkdf + E2），合入 `mvp/src` 的
vault + scrub。备份：`poc/src.bak_merge_20261206/`（`cp -a`，468K）。

| # | mvp 改动点 | 落点（poc/src） | 类型 |
|---|---|---|---|
| 1 | `vault.h`（354 行，mvp 独有） | 直接拷入 `poc/src/vault.h` | 新文件 |
| 2 | `codegen.h` `int vault; char vault_api[64]; int scrub_l2c;` | `tail_tramp` 之后 | ctx 字段 |
| 3 | `codegen.h` `codegen_set_emit_flags()` 声明 | `codegen_apply_sym_shuffle` 之后 | 声明 |
| 4 | `codegen.c` `l2c_emit_vault_inc`/`l2c_emit_scrub_inc` + `codegen_set_emit_flags` | `emit_includes2` 前向声明块之后 | 函数 |
| 5 | `codegen.c` `emit_includes2`：scrub 头 **先于** `inline_rt.h` | `#define L2C_GS_EXTERNAL` 之后、`<math.h>` 之前 | 发射 |
| 6 | `codegen.c` `emit_includes2`：vault 头 **后于** `inline_rt.h` | `inline_rt.h` 之后 | 发射（依赖 `_l2c_traced`/`l2c_react_on_hit`/`l2c_fnv1a64`/`l2c_guard_log`） |
| 7 | `codegen.c` `l2c_scrubname` + `emit_l2c_scrubnames` | `l2c_symname` 之后、`codegen_finish` 之前 | 函数 |
| 8 | `codegen.c` `l2c_vault_poison_all` 静态函数发射（r1+keyed 时） | reaction 外部态定义块之后、`lua2c_init_state` 之前 | 发射 |
| 9 | `codegen.c` `if (reaction && !guard_mask) l2c_react_set()` | `emit_const_inits` 之后 | 发射（vault 升级阶梯独立于 guard 探测） |
| 10 | `codegen.c` vault 安装块（seed/regkey/threshold/install） | guard 块收尾 `}` 之后、换行 `fprintf` 之前 | 发射 |
| 11 | `codegen.c` `if (ctx->scrub_l2c) emit_l2c_scrubnames(ctx);` | `fclose(out)` 之后 | 调用 |
| 12 | `main.c` help：`--vault`/`--vault-api`/`--scrub-l2c` | `--priv-dump-head` 之后 | 帮助 |
| 13 | `main.c` `g_mod_prefix[16]` + `obfuscate_module_name` 前缀化 | 同函数 | 逻辑 |
| 14 | `main.c` `vault`/`vault_api`/`scrub_l2c` 变量 | `tail_tramp` 之后 | 声明 |
| 15 | `main.c` `--vault`/`--vault-api`/`--scrub-l2c` 解析 | `--tail-tramp` 之后 | 解析 |
| 16 | `main.c` `LC_VAULT_API` 回退 + `codegen_set_emit_flags` | reaction env 解析之后、`codegen_init` 之前 | 逻辑 |
| 17 | `main.c` `ctx.vault`/`ctx.vault_api`/`ctx.scrub_l2c` | `ctx.tail_tramp` 之后 | 赋值 |
| 18 | `main.c` 洗牌种子条件加 `vault`/`scrub_l2c` + scrub 模块前缀派生 | 既有 seed 块 | 逻辑 |
| 19 | `inline_rt.h` `L2C_K_VMP_ANCHOR`/`L2C_K_VMP_NC`/`L2C_LOG_TAG` 宏 + 5 处 registry 键、1 处 logcat tag 宏化 | 同 | 宏（默认值 = 原字面量） |
| 20 | `runner.c` 测试宿主 `L2C_SELFHOOK`/`L2C_SELFANON`/`L2C_SELFMAPS` 自伤开关（anti_hook 正向验证） | `main()` 开头 | 测试宿主（env 门控，产物零影响） |
| 21 | `emit.c` | **不采**——mvp 的 `e_TAILCALL` 是 tail_tramp 之前形态，采了就是回退 | 保留 poc |

**反向核对**（合并后 `diff -u poc/src mvp/src` 逐文件）：剩余「mvp 独有」行全部是
mvp 更旧的形态（`ctx->obf_seed` 直用、旧 `flatten` 两档、旧 `e_TAILCALL`、旧 tail
回退表），无一条是待采改动；reaction 维度行数 **poc（合并后）== mvp**
（codegen.c 26/26、codegen.h 3/3、main.c 24/24、inline_rt.h 20/20、emit.c 0/0）
→ poc 侧零回退。

**冲突热点处理**（`emit_proto` / `dump_proto_bytes` / `luaopen_app` 段）：
vault 与 bvmp 都改 `emit_proto`，合并后 `--bvmp=isa` 的 `l2c_bvmp_dispatch` 分支与
`--vault` 的 `l2c_vault_install` 各自独立发射，不共享状态（`custom_flag` bit0 vs
vault 槽表），联合编译/运行见 §14.3 联合验证。

### 14.3 验证数据（2026-12-06，WSL Ubuntu-24.04 + 真机 DEVICE_A）

**a. 编译**：`poc/CMakeLists.txt` 同工程
（`-DLUA_SRC=jni/lua`，`CMAKE_C_FLAGS` 含
`-DLUA_PROTECT_FLAGS=0x03 -DLUA_PROTECT_KEY=0x89ABCDEF -DL2C_PRIV_DUMP
-DL2C_DUMP_RUNTIME_MAGIC`）→ `lua2c --version` =
`protect_flags=0x03 protect_key=0x89abcdef`（与合并前基线二进制逐字一致）。

**b. 工具链自检**：`seed_consistency` 双向断言通过
（lunarcrust 0.025s / aot 1.680s）。`pass.go` 的 `PassValueVault(value_vault)` /
`PassScrubL2C(scrub_l2c)` / `PassBVMPISA` 等 id 全在，无需改动。

**c. 四负载语义（宿主 x86_64，seed=0b5e000000000001，5 模式对照）**：
模式 = closed / `--vault` / `--scrub-l2c` / `--bvmp=isa --vault` /
`--bvmp=isa --scrub-l2c`。

| 负载 | 判据 | 结果 |
|---|---|---|
| edge.lua | EDGE digest | 615 字符（`wc -c`=616 含换行），`coldmix=2592` / `coldmix2=72666`，5 模式 **SAME** |
| boundary_poc.lua | `TAIL2000` | `false:C stack overflow`（AOT 基线，与解释器 `true:2000` 的差异为文档既有结论），5 模式 SAME（HOTLOOP 计时归一后） |
| min_ctx.lua | `MANYUP` | 55，5 模式 **SAME** |
| bench_cold.lua | 浮点摘要 | 5 模式 **SAME**（浮点/计时归一后） |

**d. 关闭态**：同参（L0 / L1=`--obf-const --obf-depth 3` / L2=`+keyed-const
--no-registry --flatten-hybrid` / shuf=全 T 旗标）三二进制对照——
合并后 vs 合并前基线（`src.bak_merge_20261206` 构建）：**BYTE_SAME ×4**
（app.c + 全部 TU + protos.h 递归 diff 无差异）。
vs 生产 `lua2c`：DIFF，且差异**全部可归因于 poc 合并前既有特性**（tail-tramp 的
`protoN_tk{pc}` 死声明、seedkdf 子种子派生、`l2c_cp_setup` 表序），与本次合并零关系
（合并前基线同样与生产 DIFF）。→ 合并本身未引入任何关闭态字节变化。

**e. 联合验证**
- `--bvmp=isa --vault`：宿主 + 真机语义 **SAME**（edge 615 / coldmix 2592,72666）；
  vault 攻击实验（真机，`process_vm_writev` 定点改 `vault._addr("gold")` 的 TValue）：
  改值前 `gold=777 trusted=true`，改后 `gold=nil trusted=false`（**兜底**，数值槽
  fallback=nil），118/120 次读全兜底；logcat `l2c_guard: bits=0x40 emu=vault
  mismatch` → `vault escalate`（**reaction 升级**）；循环体内 keyed 常数从
  `99999999` 变为 `-1943941924807989880`（R1 毒化可观测，6 轮后过阈值）。
- `--bvmp=isa --scrub-l2c`：语义 **SAME**（edge 615）；`llvm-strip` 后
  `strings | grep -c l2c` = **0**（off 亦 0，因 edge 单文件无模块名；多模块压力面
  off=3（模块前缀 + `l2c_vmp_anchor` + `l2c_vmp_nc`）→ on=1，残留
  `l2c_vmp_%016llx` 格式串，仅 `--vmp-cold` 路径出现，属 W2 scrub 面的既有边界，
  与本次合并无关）。

**f. 真机（DEVICE_A，arm64，`$DEVICE_DIR/merge/`）**：edge（closed / `--vault` /
`--bvmp=isa --vault`）与 boundary_poc（closed / `--vault`）全部
**DEV_vs_HOST=SAME**；`$DEVICE_DIR` 44 基准目录未触碰（50 项在位）。

### 14.4 后续纪律

1. **构建纪律**：`lua2c` 只由 `tools/lua2c/poc/CMakeLists.txt` 单一工程构建
   （`-DLUA_SRC=<jni/lua>` + 上述 CFLAGS 透传 PROTECT 参数）。**`mvp/src` 不再作为
   构建源**，保留为历史副本（promote 后由 reviewer 决定去留）；任何自建 lua2c 必须显式
   透传 `-DLUA_PROTECT_FLAGS`/`-DLUA_PROTECT_KEY`，否则退回 `0x01/0x5a5a5a5a`，运行端
   多解一次 code → 字节码静默损坏。
2. **合并纪律**：新特性一律落 `poc/src`；需要历史对照时用 `poc/src.bak_*` 快照，
   不再开第二棵特性树。特性分支必须定期 rebase 到 poc，禁止「各改一半、事后合并」。
3. **回归锚点**：EDGE 615（`coldmix=2592/72666`）、`MANYUP=55`、`TAIL2000=false:C`
   （AOT 基线）为拒绝变化的硬锚点；关闭态以 `src.bak_merge_20261206` 构建为对照基线
   做逐字节 diff。
4. **联合矩阵**：`--vault` / `--scrub-l2c` / `--bvmp=isa` 三者两两组合（含三项同开）
   纳入 promote 前必跑集；本轮已验证 `bvmp×vault`、`bvmp×scrub`，`vault×scrub` 与
   三项同开按同法补跑（宿主 + 真机）。

## 15. debug 反射兼容：debug.getinfo 垫片 + debug 暴露面审计（2026-12-07）

### 15.1 缺口确诊

AOT 把每个 Lua 函数编成 C 闭包（`lua_pushcclosure(L, protoN, nup)`），而原生
`lua_getinfo` 的 `funcinfo()` 只看 `Closure` 类别，因此对 AOT 闭包只能给出 C 语义：

| 字段 | 解释器 | AOT（垫片关闭） |
|---|---|---|
| what | `"Lua"`（主 chunk 为 `"main"`） | `"C"` |
| source / short_src | `"@main.lua"` / `"main.lua"` | `"=" + "[C]"` |
| linedefined / lastlinedefined | 真实行号区间 | `-1` / `-1` |
| nparams | `Proto.numparams` | `0` |
| isvararg | 源码级 `...` | `1`（C 函数语义） |

实测：base AOT 与 VMP 产物一律 `what="C"/source="=[C]"`（`bench_refl.sh` 历史结论同）；
解释器给 `what="Lua"/source="@main.lua"` + 真实行号。**这是反射兼容缺口，与 VMP 无关。**
既有垫片（`aot_compat.h`）只覆盖 `getupvalue/setupvalue/upvalueid/upvaluejoin` 与
`setfenv/getfenv`，缺 `debug.getinfo`。

本轮落地：lua2c `--debug-shim`；pass id `debug_shim`（Scope runtime，Perf Cheap，
不进任何档位 preset，构建脚本 `LC_PASSES=debug_shim` 直通）。关闭态零发射，
产物与旧版逐字节一致。

### 15.2 垫片契约（字段映射）

`debug.getinfo([thread,] f|level [, what])`。目标为 **AOT 闭包 / AOT 栈帧** 时按下表
填充；其余目标（解释器闭包、普通 C 函数、越界 level、非法参数/非法 option）**转交
安装前保存的原生 `debug.getinfo`**——参数校验与错误消息文本完全走原生 `luaL_*`，
垫片不手写任何消息（level 形式同线程时 +1 补偿垫片自身那一帧，跨线程不补偿）。

| getinfo 字段 | AOT 值来源 | debug 口径 | release 口径 |
|---|---|---|---|
| source | `L2C_SRC_POOL[pid]` | `"@" + 相对路径`（`--plain-paths`） | `"@m%016llx"` 中性名 |
| short_src | `source` 去 `@` / `=` 前缀 | 同 | 同 |
| linedefined / lastlinedefined | `L2C_LINE_RANGE[2*pid .. +1]` | `Proto.linedefined/lastlinedefined` | `0` / `0` |
| what | `L2C_PROTO_META[4*pid+3]`（is_main） | `"main"` : `"Lua"` | 同（不依赖行号） |
| currentline | 常量 | `-1` | `-1` |
| nups | `L2C_PROTO_META[4*pid+2]`（= sizeupvalues） | 同 | 同 |
| nparams | `L2C_PROTO_META[4*pid+0]` | 同 | 同 |
| isvararg | `L2C_PROTO_META[4*pid+1]`（源码级） | 同 | 同 |
| activelines (`what="L"`) | `L2C_LINESET[OFF[pid] .. OFF[pid+1])` | 精确行集 | 空表 |
| name / namewhat | 无 CALL 站点可解调 | `namewhat=""`，`name` 缺省 | 同 |
| istailcall / ftransfer / ntransfer | 常量 | `false` / `0` / `0` | 同 |
| func (`what="f"`) | 该函数对象本身 | 同 | 同 |

option 语义：支持 `n/S/l/u/t/f/L/r` 全字符集；`'>'` 首字符与未知字符按原生报
`invalid option`；`level` 越界返回 `nil`（与原生 `luaL_pushfail` 一致，且此时不校验
option 字符——顺序与 `ldblib.c` 的 `db_getinfo` 一致）。

### 15.3 源池 / 行号 / 元数据发射（codegen 侧）

四张只读表在 `codegen_finish` 中、`L2C_UPNAME_OFF` 之后 `#include "aot_compat.h"`
之前发射（仅 `ctx->debug_shim` 时）：

| 表 | 内容 | 口径 |
|---|---|---|
| `L2C_SRC_POOL[]` | 每 proto 源名 | `h = obf_mix(FNV-1a(相对路径) ⊕ l2c_subseed(seed,"src.pool"))` → `"@m%016llx"`；与 `strip_meta`/path_hash pass 同源；同一模块的 proto 共享同一源名（与解释器「同文件所有 Proto 共享 `p->source`」同构） |
| `L2C_LINE_RANGE[]` | 每 proto `(linedefined, lastlinedefined)` | `lines_on = ctx->line_info && !ctx->dump_strip`；不满足即全 0 |
| `L2C_PROTO_META[]` | 每 proto `(nparams, isvararg, nups, is_main)` | `is_main` = 模块首 proto（入口 chunk） |
| `L2C_LINESET_OFF[]` / `L2C_LINESET[]` | 每 proto 有效行集 | 与 `ldebug.c` `collectvalidlines` 同口径：逐指令 `luaG_getfuncline`，vararg 函数跳过首条 `OP_VARARGPREP`，去重排序 |

注意：入口模块的 relpath 仍硬编码 `main.lua`（运行时 `require("main")` /
`_LloadFile` 后缀匹配的既有硬契约），所以源池里入口模块要么是 `"@main.lua"`（显式
调试态），要么是 `"@m……"`（哈希态），与打包形态一致。

**isvararg 口径**：取 `Proto.is_vararg`（源码级：`parlist` 遇 `'...'` 置 1，主 chunk
恒 1），**不取** `ldebug.c` 的 `isvararg(p)` 宏。后者读 `Proto.flag`，而该字段在
`luaF_newproto` 中从未初始化（只有 `luaK_vapar2local` 会置 `PF_VATAB`）——原生
`getinfo` 的 `isvararg` 读的是未初始化内存位，非确定。开发期实测：同一解释器跑同一
文件，该字段可 `true/false` 翻转；`function(...)` 声明了 `...` 也常报 `false`。
AOT 侧给确定性语义：声明了 `...` ⇔ `isvararg=true`。

### 15.4 release 二元语义

| 触发 | 行号区间 | activelines | 源名 | what |
|---|---|---|---|---|
| debug 口径（无 `--obf-const`、无 `--no-line`） | 真实 | 精确行集 | 明文相对路径 | main/Lua |
| `strip_line`（`--no-line`；`--obf-const` 默认同时去元数据） | `0/0` | 空表 | `@m%016llx` | main/Lua |
| `dump_strip`（`--dump-strip`，debug 侧 `--keep-dump-debug` 可覆盖） | `0/0` | 空表 | `@m%016llx` | main/Lua |

release 下 `what` 仍能区分 main 与普通函数：原生靠 `linedefined == 0` 推断，行号归零
后该判据失效，故用 `is_main` 位替代（语义等价、且不泄漏行号分布）。

### 15.5 debug 暴露面审计（AOT 视角）

实测脚本：`tools/lunarcrust/edge/debug_audit.lua`（解释器 / AOT 垫片开 / AOT 垫片关
三侧各跑一次）。

| debug API | AOT 现状（实测） | 泄露 / 风险 | 建议 |
|---|---|---|---|
| `getinfo` | 已垫：`what="Lua"`、中性源名、行号区间、nparams/isvararg/nups、精确行集；level/thread/函数形式与错误路径均覆盖 | 源名无 `.lua` 明文、无绝对路径；release 无行号 | **保留（垫片）** |
| `getlocal` | AOT 帧返回名字 `"(C temporary)"`（无局部变量表），索引映射到 AOT 寄存器槽：实测 `getlocal(1,1)` 读到寄存器 0（可能是参数而非首个局部） | 不泄露源码级变量名；但语义误导（调用方以为拿到 `loc`） | **垫片（v2）**：AOT 帧返回 `nil`，与「无局部变量表」一致 |
| `setlocal` | 同上，且**会写** AOT 寄存器槽：实测把局部 `loc` 由 7 改成 9；越界索引可覆盖 GC 引用 | 写坏帧/GC 对象 → 崩溃风险 | **垫片或移除**（当前风险最高项） |
| `getupvalue` / `setupvalue` | 已垫（读/写 `cell[1]`，`setupvalue` 不替换槽位） | 暴露真实 upvalue 名（`_ENV`/语义名） | 保留；release 口径如需可走匿名名池（单独立项，会改既有契约） |
| `upvalueid` | 已垫（身份 = 共享 cell 表地址） | 无 | 保留 |
| `upvaluejoin` | 已垫（AOT↔AOT 共享 cell；混合调用报 `upvaluejoin requires AOT functions`） | 无 | 保留 |
| `sethook` / `gethook` | 指令/行 hook 在 AOT 下**不触发**（实测 `hook_line=false`，call/return hook 仍触发 `call>0`）；仅 bvmp/解释执行 proto 能被行 hook 命中 | 无泄露；行为与解释器不同 | 保留 + 文档说明（不要把行 hook 当完整性手段） |
| `traceback` | 走原生 `funcinfo`：AOT 帧全报 `[C]`，主 chunk 帧丢失（实测 2 行 vs 解释器 3 行、无 main） | 无路径泄露；可读性差 | **垫片（v2）**：用源池渲染 AOT 帧（`@m……:linedefined`） |
| `getregistry` | 原生可用；`noreg`/`keyed_const` 已降低锚点单点 | registry 暴露既有锚表键 | 保留 |
| `getmetatable` / `setmetatable` / `getuservalue` / `setuservalue` | 原生可用（实测 `getmetatable(f)=nil`） | 无 | 保留 |
| `debug.debug` | 交互式 REPL 可用，但对 AOT 帧无 `getlocal`/行信息 | 发布版可能被用于动态探测 | 保留（工具链）／发布版可移除 |
| `setfenv` / `getfenv`（既有垫片，非 debug 库） | AOT 闭包读写 `_ENV` cell；实测 `getfenv` 返回 table | 无 | 保留 |

**已知风险（既有垫片，非本 pass 引入）**：`debug_audit.lua` 这类「getlocal/setlocal +
upvaluejoin + setfenv + 大量闭包」的组合序列在进程退出期出现段错误（rc=139）；用
改动前的基线 lua2c 构建同样复现（`$WORK/l2c_dbg/base_build`）。单点最小复现均正常
（`loc_probe.lua` / `upv_probe.lua` / `sf_step1.lua` 均 rc=0），因此判定为既有垫片间
的 GC/帧槽交互问题，建议单独立项排查，不在本 pass 内顺带改语义。

### 15.6 关闭态零影响与验证矩阵

关闭态（不传 `--debug-shim`）**零发射**：不产生任何新表、`lua2c_init_state` 仍调用
4 参 `l2c_compat_install`，`app.c` 与二进制逐字节不变。

| 验证 | 负载 | 结果 |
|---|---|---|
| 逐字段对齐（debug 口径） | `getinfo_probe.lua`（146 行输出：函数形式 9 组 option、level/thread、错误路径、源名结构、行集） | 解释器 vs AOT 逐字节 SAME（豁免 isvararg，见 §15.3；known gap = level 形式 `currentline`） |
| 逐字段对齐（release 口径） | 同上（145 行） | 按 release 二元归一后 SAME（行号 0、空行集、中性源名） |
| 三负载语义 | `edge.lua` / `boundary_poc.lua` / `min_ctx.lua`（`--tail-tramp`） | 解释器 = AOT(off) = AOT(on) 三方 SAME |
| 关闭态逐字节 | L0 / L1 / L2 / L4 | `app.c` 与二进制均逐字节 SAME（旧 lua2c = 改动前工作树快照） |
| 不泄露 | `--obf-const --debug-shim` 产物 | `app.c` 源码文件名明文 0 次、绝对路径 0 次；二进制 `.lua` 命中 2 次且与关闭态完全相同（来自 runner 的 stub 路径与标准库 `package.path`，非本 pass 引入） |
| 联合开启 | `bvmp_isa + value_vault + scrub_l2c + tail_tramp + emit_multiform + guard_div`（含 `--debug-shim` 与否） | 语义 SAME，且联合开启时 `getinfo` 仍给 `what=Lua` |
| 真机 | DEVICE_A（arm64，NDK android26 交叉编译） | 真机输出与宿主同源产物逐行 SAME（on/off/debug 三种口径） |

脚本：`tools/lunarcrust/bench_getinfo.sh`（probe/loads/closed/strings/joint）、
`tools/lunarcrust/bench_getinfo_device.sh`（真机）、`tools/lunarcrust/aot_host_run.sh`
（生成 + 宿主链接 + 运行）。

### 15.7 已知缺口（记录在案，未在 v1 覆盖）

1. `currentline`：AOT 帧没有 `pc → line` 映射，level 形式恒 `-1`（原生对 C 帧同样
   `-1`）；函数形式原生也恒 `-1`，故只有 level 形式与解释器不同。
2. 错误消息：`luaL_*` 的名字解析在 AOT 调用方（C 帧）下拿不到调用点名，落到
   `package.loaded` 兜底名 `'debug.getinfo'`（解释器直调时为 `'getinfo'`）；位置前缀
   `file:line:` 缺失（同因 1）。消息正文与参数序号逐字节一致。
3. `name`/`namewhat`：AOT 帧的 CALL 站点已不存在，`namewhat=""`、`name` 缺省（与原生
   「找不到名字」同形）。
4. `traceback` 帧名（§15.5）与 `getlocal/setlocal` 的 AOT 帧语义（§15.5）属于垫片 v2
   范围。

## 17. 形态 C 私有 VM 可行性原型（2026-12-07 收尾裁决）

原型目录：`$WORK/proto/`（`pvm_isa.h` / `pvm_trans.c` / `pvm_vm.c` / `pvm_main.c` /
`pvm_opnames.h` / `Makefile`），fork 源码副本 `$WORK/lua`。目标：用**自写解释器 +
自定义 64 位 ISA**（形态 C）替代 bvmp 的「官方字节码逐位加密」，量化其代价与收益。

### 17.1 pc0 诊断结论（原卡点，已定性）

原报错 `unsupported opcode OP_(null) at pc=0` 的根因**不是** ISA/枚举错位，而是**名字表错表**：

| 观测 | 值 |
|---|---|
| `GET_OPCODE(p->code[0])` 数值 | **83** |
| 枚举真源 `pvm_opnames[83]` | `VARARGPREP` |
| fork 自带 `lopnames.h` 表项数 | 83（缺 `GETVARG` / `ERRNNIL`，`VARARG` 后直接 `VARARGPREP`） |
| 结果 | `opnames[83]` 读到表尾 `NULL` 哨兵 → `printf("%s")` 输出 `(null)` |

即：pc0 **就是** `OP_VARARGPREP`（主 chunk 为 vararg 函数，5.4+ 编译器固定首条发射）。
`pvm_opnames.h`（由 `gen_opnames.py` 从 `lopcodes.h` 枚举顺序导出，85 项）与枚举严格对齐；
错的是 `pvm_trans.c` 里仍用 fork 的 `opnames[]`。修法：全部改走 `pvm_opnames` 并做越界保护。

### 17.2 修复 diff 摘要

| 文件 | 改动 |
|---|---|
| `pvm_trans.c` | ① 所有 opcode 名改走 `pvm_name()`（`pvm_opnames` + 越界保护）；② 白名单 11 → 19 条；③ 新增 `MOVE / VARARGPREP / VARARG / TEST / EQ / LE / EQI / LEI / GTI / GEI` 发射；④ 保留 MMBIN* 丢弃并写明依据（见 17.3） |
| `pvm_isa.h` | 私有 opcode 扩到 21 条（0xCD MOVE、0xA6 VARARGPREP、0xE8 VARARG、0xB7 TEST、0xC2 EQ、0xF4 LE、0xDA LEI、0xEB EQI、0x8D GTI、0x9C GEI）；`PvmProto` 增 `nparams/isvararg` |
| `pvm_vm.c` | 新增上述 10 条语义；条件跳转统一 `PVM_COND`；**热循环内清除全部 getenv/fprintf 调试开销**（原每指令 2 次 `getenv` 使 10M 负载虚高到 890 ms）；保留入口一次的 `L2C_MAXFETCH` 死循环自证 |
| `pvm_main.c` | 新增 `diag`（数值 opcode 诊断）、`bench`（5 轮 min/med/max + spread）、`eq`、`reject`；`L2C_CHILD=1` 取「被返回函数」的 proto（w2f）；移除不成熟的 in-process bvmp 编码（见 17.6 注） |

`VARARGPREP` 映射为**受检空操作**：官方语义是 `luaT_adjustvarargs` 对齐实参/形参；原型单帧、
无 CALL 溢出路径，且实参个数恒等于形参个数（主 chunk 0/0、闭包体 1/1），对齐无需搬移。
函数体真用 `...` 时编译器发射 `OP_VARARG`，由私有 `VARARG` 指令承担（`k=0、C>=1` 之外显式拒绝）。

### 17.3 MMBIN/MMBINI/MMBINK 丢弃安全性（依据 fork 源码，非猜测）

- `lvm.c:949-961 op_arithI`、`lvm.c:968-974 op_arithf_aux`、`lvm.c:997-1005 op_arith_aux`：
  算术 opcode 在「操作数均为数值」时执行 **`pc++` 跳过紧随的 MMBIN\***（整数/浮点路径都有）。
- `lvm.c:1641-1673`：`MMBIN/MMBINI/MMBINK` 三条全部是**元方法回退**，内部 `Instruction pi = *(pc - 2)`
  回读原算术指令再 `luaT_trybinTM`。
- 私有 VM 的 `ADD/ADDI/SUB` 在非数值时**直接报错返回**（`pvm_vm.c` 明确 fail），永远走不到元方法回退，
  因此 MMBIN* 对数值子集恒不可达 → 丢弃安全，且丢弃后私有码流不再需要「跳过下一条」的隐式 pc 语义。
- 边界（明示）：一旦要支持元方法/字符串算术，**必须**实现 MMBIN* 而不是继续丢。

### 17.4 验证数据

指令覆盖（`list` 统计，`drop` = MMBIN*）：

| 负载 | 结构 | sizecode | keep | drop | 转译 |
|---|---|---|---|---|---|
| `w0.lua` | `while i<10^7`，`s=s+i` | 13 | 11 | 2 | OK ncode=11 nk=1 |
| `w1.lua` | 分支 `x<40` → `x+base` / `x-1`，7 次 | 15 | 13 | 2 | OK ncode=13 |
| `w2.lua` | `local x = ... or 3`（`VARARG`+`TEST`）→ 分支 | 15 | 13 | 2 | OK ncode=13 |
| `w2f.lua` 内层 | 闭包体 `function(x) x<10 ? x+1 : x-1` | 10 | 8 | 2 | OK ncode=8 nparams=1 |

语义一致（**逐值**，`official(fork551)` = 进程内官方解释器，`lua.bin` = 独立官方二进制）：

| 负载 | 官方 | 私有 VM | `lua.bin` 独立跑 | 私有 VM 已取指 |
|---|---|---|---|---|
| `w0.lua` | 49999995000000 | 49999995000000 | 49999995000000 | 50,000,005 条 |
| `w1.lua` | 21 | 21 | 21 | 47 条 |
| `w2.lua` | 4 | 4 | 4 | 6 条 |
| `w2f.lua`(x=5) | 6 | 6 | 6 | 2 条 |
| `w2f.lua`(x=50) | 49 | 49 | 49 | 2 条 |

四方口径里 **bvmp_isa 一列缺失**（原因见 17.6 注），其余三方逐字相同，`equal(official,priv)=YES`。

拒认证据（`reject` 模式，实跑输出）：

```
[reject-1] 私有 ISA 字节流 -> luaL_loadbuffer(标准加载器): REJECTED: pvm_dump:1: unexpected symbol
[reject-2] 官方 code[] 按私有 ISA 执行: REJECTED: bad opcode (非本 ISA 指令字)
[reject-3] 非白名单负载 proto/bad.lua: REJECTED: unsupported opcode OP_NEWTABLE(op=19) at pc=1
```

外部佐证：把私有指令数组写盘成 120 字节，用官方 `$WORK/lua.bin` 直接执行/`loadfile`：

```
$WORK/lua.bin: /tmp/pvm_dump.bin:1: unexpected symbol
/tmp/pvm_dump.bin:1: unexpected symbol
```

四类拒认合起来说明：私有码流**没有任何现成 Lua 工具链入口**，官方加载器认不出，
官方指令按私有 ISA 解则立即 opcode 越界。

自证（无死循环）：`L2C_MAXFETCH=30` 时私有 VM 明确报
`L2C_MAXFETCH 超限（31 条后仍不返回，疑死循环）`；不设上限时 `w0` 正常结束于 50,000,005 条取指。

### 17.5 性能（宿主 x86-64，`min-of-5`，同进程交替计时）

负载 `tmp/w0.lua`：`while i < 10000000 do s = s + i; i = i + 1 end`（每轮迭代官方/私有两边
各取指 5 条，可比性最好）。三轮独立复测（每轮 5 次取 min）：

| 轮次 | 引擎 | min | med | max | spread（噪声底） | 比值(min) |
|---|---|---|---|---|---|---|
| #1 | official(fork551) | 65.66 ms | 66.26 ms | 69.09 ms | 5.22% | 1.00x |
| #1 | privateVM | 72.24 ms | 72.97 ms | 77.46 ms | 7.23% | **1.10x** |
| #2 | official(fork551) | 64.56 ms | 67.60 ms | 68.69 ms | 6.39% | 1.00x |
| #2 | privateVM | 70.67 ms | 73.29 ms | 73.51 ms | 4.02% | **1.09x** |
| #3 | official(fork551) | 66.68 ms | 68.25 ms | 68.41 ms | 2.60% | 1.00x |
| #3 | privateVM | 71.08 ms | 72.43 ms | 73.06 ms | 2.79% | **1.07x** |

（另有两次早批复测 min 比值 1.11x / 1.14x，量级一致。）

结论：**私有 VM ≈ 1.07–1.14x 官方耗时（约 +7~14%），噪声底 2–8%，二者同量级。**
注意这是「数值路径 + 无 GC 屏障 + 无元方法 + 无 CALL 帧开销」的乐观值；
补上元方法分派、GC 屏障、调用/vararg 帧管理后，按 bvmp 现有各因素叠加经验，
预估会落在 **1.3–1.6x**，仍远低于 bvmp 的 +85%。

### 17.6 工程量估算（覆盖全部 85 opcode）

参考基线（fork `lvm.c` 实测统计）：

| 指标 | 数值 |
|---|---|
| `lvm.c` 行数 / `vmcase(OP_*)` 分支 | 2081 行 / 85 条（全 opcode） |
| 栈/寄存器访问站点（`RA(i)` 67 + `RB` 26 + `RC` 8 + `s2v(ra)` 60 + `s2v(ra+n)` 14） | **≈175 处** |
| 错误/让出保护点（`Protect` 26 + `halfProtect` 5） | 31 处 |
| 元方法调用点（`luaT_*`） | 20 处 |
| 表操作（`luaH_*`） / 闭包与 TBC（`luaF_*`） / GC 屏障（`luaC_*`） | 15 / 3 / 5 处 |

按语义域估工（人日，含实现 + 回归测试 + 对照官方差分）：

| 域 | 内容 | 估工 |
|---|---|---|
| 调用与帧管理 | CALL/TAILCALL/RETURN*/结果个数、栈 top、Ci 链、`luaD_precall` 等价 | 4–6 |
| 元方法链 | 算术/比较/下标/长度/拼接/`__index`/`__newindex` 回退（含 MMBIN*） | 5–7 |
| 表与遍历 | GET/SET 系列、NEWTABLE、SETLIST、FORPREP/FORLOOP、TFOR* | 5–6 |
| upvalue / CLOSE / TBC | 闭包创建、upvalue 读写、to-be-closed 半保护 | 3–4 |
| vararg | VARARG/VARARGPREP 全形态（含 `C=0` 开放结果、vatab） | 2–3 |
| coroutine / yield | `luaV_finishOp` 等价、`savedpc` 语义、跨 C 边界恢复 | 8–12 |
| 错误处理 / 调试兼容 | longjmp 边界、traceback、`debug` 库（`getinfo`/`getlocal`/hook 依赖官方 pc 视图） | 5–8 |
| GC 屏障 | 175 处寄存器写站点中的 GCObject 写入加屏障（漏一个就是 collectgarbage 下的随机崩溃） | 2–3 |
| 转译器 + 校验器 | 85 条 opcode 发射（现 19 条 ≈ 300 行 → 估 900–1200 行）+ 码流合法性校验 | 4–6 |
| **合计** | ≈ 4500–5500 行新代码 | **38–55 人日** |

对照：本次原型（19 条 opcode + 驱动 + 诊断 + 文档）实际投入 ≈ 1.5 人日/单会话。
**人日随 opcode 覆盖近乎线性**，因为难点不在编码而在 175 个寄存器写站点的语义与屏障。

### 17.8 本次未覆盖 / 已知限制（登记）

1. **bvmp_isa 一列缺测**：in-process 编码与生产 `lua2c` 不同构。fork `lvm.c` 的
   `dojump` 用 `l2c_djmp(cl) = (pc-1) - code` 且 `e=1`，即 dtab 必须按**测试指令自身**
   存 `jmp+sJ`；而 `lundump.c` 的 DTAB 重建只认 `OP_JMP`/循环跳转（其余 -1 → trap），
   两者约定不一致，模拟编码会得到「挂起」或「segfault」的假数据。故本驱动不接入 bvmp，
   性能对比只给 official vs privateVM；bvmp 的 +85% 来自既有生产实测。
   （副产品：这条不一致本身值得在生产侧补一条断言——dtab 槽位语义应单点定义。）
2. `w2f.lua` 的**外层 chunk** 含 `OP_CLOSURE`（闭包对象创建 + upvalue 绑定），不在原型范围；
   可执行逻辑在内层 proto，已按 `L2C_CHILD=1` 全量转译执行并对照（x=5 → 6，x=50 → 49）。
3. 私有 ISA 无**校验器**：腐蚀的码流目前靠 `pc` 越界 / `JMP 后缺 JMP` / opcode 缺省分支兜底，
   不是完备验证（形态 C 真要上线必须先写 verifier，否则只是把崩溃面从 Lua 层搬到 C 层）。
4. 混合 int/float 比较在 `|v| > 2^53` 时未逐位对齐官方（`pvm_lt_vals` 走 double），负载未触及。


### 17.9 续做一：MMBIN 元方法回退落地（**2026-12-07 已落地，10 用例全绿**）

§17.3 曾以「非数值操作数直接报错」为原型边界丢弃 MMBIN/MMBINI/MMBINK；本轮按用户
裁决补齐元方法回退（基础设施定位：没有它，`setmetatable` + 算术组合是硬缺口）。

**形态决策——不发独立 MMBIN 指令（与官方三段式等价、由回退内联实现）**

官方布局是「本地 ADD 路径 → `pc++` 跳过 MMBIN → MMBIN 才回退」；私有 VM 不需要
复制这三段式：发射器维持**丢弃 MMBIN\*/不发射**，把回退逻辑内联进算术指令的
非数值分支（`pvm_vm.c: pvm_arith_fb`）。理由：
- 数值热路径逐指令不变（同一 switch case，回退代码在类型检查失败后才可达）；
- 省一次取指与一条指令码位；官方「三段式」的 `pc++` 跳过语义只为让 MMBIN 挂在
  算术指令后面存在，内联后该语义自然消失；
- 语义差分逐值等价：官方 `MMBIN` 仅在非数值路径执行 `luaT_trybinTM`（`lvm.c:997-1005`
  与 `lvm.c:1641-1673` 实测），私有 `pvm_arith_fb` 复刻同一分派顺序。

**回退链（`pvm_arith_fb`，顺序=官方 `op_arith_aux`）**

1. 字符串数字归一（`luaV_tonumber_`，仅字符串操作数可触发，随后走数值路径重算）；
2. `luaT_gettmbyobj` 查元方法：p1 优先、p2 兜底（官方 `luaT_trybinTM` 顺序）；
3. 元方法调用走 `lua_pcall(L, 2, 1, 0)`（`pvm_vm.c: pvm_calltm`）——**这是帧管理问题的
   裁决**：私有帧是独立 `TValue` 槽（不在 L 栈上，无 `CallInfo`），元方法必须是 Lua 或
   C 函数，只能在真实调用栈执行；`lua_pcall` 提供 `CallInfo` 建立、GC 锚定、错误
   捕获三件事，元方法自身出错不会穿透私有 VM（返回 `pvm_fail`，无 `longjmp` 风险）。
   元方法内再跑官方 VM、再嵌套调用均可，不需要私有侧 call stack；
4. 无元方法 → `pvm_fail_at(pc, "...")` 报错（同官方 `luaG_opinterror` 语义，不 throw）。

**新增 opcode 5+3 条**（乘除模/一元负/拼接 + boolean 结算三件套）：

| 私有 op | 对应官方 | 回退元方法 | 数值路径备注 |
|---|---|---|---|
| PVM_MUL=0xFA | OP_MUL（含 MULK 不做） | `__mul` | 整数环乘 + double 混合 |
| PVM_DIV=0xAB | OP_DIV / OP_IDIV | `__div` | 整数除零 → 报错（`luaV_idiv`），非元方法路径 |
| PVM_MOD=0xB0 | OP_MOD | `__mod` | 整数模零 → 报错；浮点走 `luaV_modf` |
| PVM_UNM=0x93 | OP_UNM | `__unm` | `0u - x` 环负；官方 `luaT_tryunmTM` 用 `(p1,p1)` 传参 |
| PVM_CONCAT=0xDE | OP_CONCAT | `__concat` | 前置检查 string/number/`__concat` 保证 `luaV_concat` 不 throw |
| PVM_LFALSESKIP/LOADTRUE/LOADFALSE | 同名官方 | — | `return a==b` 编译序（EQ;JMP;LFALSESKIP;LOADTRUE;RET1） |

EQ 语义升级：非数值走 `luaV_equalobj(L,x,y)`（同官方：同类型表/用户数据触发
`__eq`，同对象短路，其余恒 false，无 throw）；LT/LE 对 string/string 走
`luaV_lessthan/lessequal`（string-string 无元方法、不会 throw）。白名单 19 → 28。

**发射器同步**：`pvm_trans.c` 仅扩白名单 + 直译 8 条；ADD/SUB/ADDI/MUL/DIV/MOD 的
发射不做三段式；MMBIN/MMBINI/MMBINK 仍 `op_dropped`（drop 计数保留，语义等价性见上）。

**语义证据**（`mm` 模式，官方 fork551 与私有用**同一张 `__mm_t` + 同一函数 proto** 差分）：

| 用例 | 表达式 | 私有返回 | 官方返回 | 一致 | 元方法触发计数 |
|---|---|---|---|---|---|
| add | `t + 2` | 37 | 37 | YES | 官方1+私有1 = `__mm_k=2` |
| sub | `t - 2` | 11 | 11 | YES | 2 |
| mul | `t * 2` | 42 | 42 | YES | 2 |
| div | `t / 2` | 3.5 | 3.5 | YES | 2 |
| mod | `t % 2` | 9 | 9 | YES | 2 |
| unm | `-t` | 7 | 7 | YES | 2 |
| concat | `t .. t` | "CC" | "CC" | YES | 2 |
| eq | `t == t` | true | true | YES | 0（同对象短路，双侧一致） |
| addi | `t + 5`（MMBINI 形态） | 37 | 37 | YES | 2 |
| strnum | `"4" + t`（MMBINK 形态） | 37 | 37 | YES | 2 |

**L2C_MAXFETCH 阈值随 op 扩容同调**：新 op 不改变旧负载取指密度，但元方法用例（动态取指最高 = ncode × 迭代次数 + 回退现场）建议按实测取指数 ×2 取 cap；本轮回归统一 `L2C_MAXFETCH=2000000000`（w0 实测 ≈ 50,000,010 条，余量 40 倍）。

`strnum` 实证字符串前置链：`"4"+t` 两侧操作数均非数值 → 归一失败 → 直达元方法，
无「字符串先转数字」的假通过（操作数含表，`luaV_tonumber_` 不吃表）。

### 17.10 续做二：私有 pc → 官方 pc → line 映射仅 debug 维护（**2026-12-07 已落地**）

**决策**：`PvmProto.pcmap`（`私有 pc → 官方 pc`）**release 不生成**（NULL）；构建参数
`L2C_PVM_LINE=1`（驱动级 env，`pvm_trans.c` 转译入口一次读取）下生成。release 代价 =
traceback/错误消息缺行号，与 `dump_strip` release 语义同级；debug 全量恢复。

**实现**：
- `pvm_trans.c`：env 开启时 `pcmap=calloc(nnew)`，pass2 每条发射同步 `pcmap[dst]=i`；
  释放路径（`l2c_pvm_free` / fail_partial）同步处理；
- 行号反查驱动侧完成：`luaG_getfuncline(offproto, pcmap[privpc])`（`ldebug.h` 公开 API），
  文档段落不进 VM 热路径；
- 错误消息带现场：主循环失败统一 `pvm_fail_at(pc-1,...)` → `err="pc=%d: ..."`；
  `pvm_arith_fb` 透传现场 pc。

**证据**（`trace` 模式，负载 `func(t) local x=t+1; return x end`，裸表触发非数值错误）：

- release（默认）：`pcmap=NULL`；错误消息 `pc=0: ADDI on non-number (无元方法)`；
  `debug.traceback` 经 `lua_pcall` + 消息处理器走一遍**正常返回不崩溃**（traceback 输出
  正常，私有 VM 侧不挂）；
- debug（`L2C_PVM_LINE=1`）：`pcmap` 生成；反查演示 `priv pc=0 → official pc=0 → line=2`、
  `pc=1 → official pc=3 → line=3`、`pc=2 → official pc=4 → line=4`，与源码行位逐一相符。

**限制登记**：广泛的 `debug.getinfo` / hook 兼容未做（形态 C 全量议题，见 §17.6 估工）；
目前只保证「错误路径带行号 + traceback 不崩」，不是完整可调试契约。

## 18. bvmp 强化：常量表加密 + OP_JMP 目标二次加密 + dtab 一致性修复（**2026-12-07 已落地**）

继 既有裁决「优先做 bvmp 既有四因素之外的『控制流 + 常量』强化」，本轮落地三件事：
`bvmp_kconst`（新因素）、dtab 两端口径统一 + 构建期/载入期断言（§17.8-1 的登记项）、
跳转目标二次加密（OP_JMP sJ 位密文化）。

### 18.1 bvmp_kconst：常量表加密（`--bvmp=...,kconst`，`L2C_BVMP_V_KCONST = 1<<5`）

**缺口**（本轮前的实测证据）：`K[]` 常量池是明文 TValue。对探针 proto（kprobe.lua，
标记浮点/两个标记整数/标记字符串）的 bvmp blob（剥去外层 XOR key 后）检索，三个
标记数值逐一命中：

```
FLT 3.14159265358979 : FOUND blobP0@280  （改动前）
INT 1999999 (LE8)    : FOUND blobP0@289
INT 2053054673(LE8)  : FOUND blobP0@298
字符串 SECRET_URL…   : absent（见 18.1.4，字符串层已有既有保护）
```

改动后（同一探针同一密钥流派生）：三个数值标记**全部 absent**，
415 窗口 × 256 单字节暴力 XOR 扫描仍 0 命中（`$WORK/bvmpx/reject/brute.txt`）。

**设计**（dump/load 两端同源一份 `fork_bvmp.h`，改两端即同时变）：

1. **密钥派生**：per-slot 64 位掩码 `K(i) = L2C_FS_KCST(salt, i)
   = l2c_bvmp_mix(salt ^ 0xC2B2AE3D27D4EB4F * (i+1))`。salt 沿用
   `Proto.custom_data`（方案 B 的 per-proto salt），与代码字流（AXA）/
   跳转键（JKEY/JSK）用**不同派生常数**——同 idx 的三条流互不相关，
   破解一条不外推其余。强度口径与 kstream 相同：salt 虽在 blob 内
   （custom_data 8 字节），但需先逆向派生算法；无算法时的搜索空间为
   每 slot 2^64，且逐 slot 独立（无滚动复用）。
2. **翻转算子**：`L2C_FS_KFLIPB(p, n, key)`——n 字节按 key 的 i%8 字节逐字节 XOR。
   整数=补码位型 XOR（等价整数 XOR，但与浮点共用一个算子实现）；
   浮点=IEEE754 位型 XOR（浮点按位翻转）。两端同函数 → 与端序无关、逐位可逆。
3. **解密时机 = undump 一次性解密到私有副本**（`lundump.c loadConstants`）。
   否决懒解密：懒解密需要 per-proto 解密状态/锁与重复访问判定，且首次访问
   写临时槽要处理 GC 可达性与屏障；undump 是 `K[]` 的首次也是唯一一次
   「从外部进入解释器」，就地解密一次性完成，之后内存态与未加密 proto 完全同构，
   运行期**逐指令零额外开销**。解密失败的 proto 由既存 `~IMPL` 版本闸门
   （`L2C_BVMP_V_IMPL` 已并入 kconst 位）在载入期直接拒绝。
4. **GC 安全**：数值 TValue 的 `tt` 与 `value` 分离——`setivalue/setfltvalue`
   只覆盖 `value.i/value.n` 并写死数值 tt，**不触碰任何 GC 可达指针**，
   无需写屏障；字符串/布尔/nil 常量不走此路径。字符串常量**复用既有
   PROTECT_FLAGS 0x01 逐字节置换**（`ldump.c dumpString` → `lundump.c
   loadStringN`），改前改后缺席状态一致（见 18.1 证据表），未重复实现。
5. **开关与位图**：`--bvmp=...,kconst` 并入特性列表；`L2C_BVMP_V_KCONST(1<<5)`
   点亮；`LOBJECT` 的 `KNOWN/IMPL` 位图同步（`custom_version bit0..5`，
   bit6..7 保留）；forkscrub 槽位尾部追加 `L2C_FS_KCST/L2C_FS_JSK/L2C_FS_KFLIPB`
   与消息槽 `L2C_FS_MSG_DTBAD`（顺序=kind，尾部追加不扰动既有 kind）。
6. **可选加分项（常量池拆分 + 索引置换）：只做设计记录，未实施**——
   把 `K[]` 打散成 N 个小表 + 索引置换会让产物里每个 `LOADK idx` 的 idx
   不再直读，但需同时改 `lcode.c` 的常量引用与 `lundump/lvm` 的取数路径，
   并牵动 GC 锚表结构；本轮以 kconst 的「值不可读」先封死信息泄露主面，
   拆分项留待后续（预计 5–8 人日）。

### 18.2 dtab 两端口径统一（§17.8-1 登记项关闭）

**根因**：`lvm.c` 的 `donextjump` 走 `dojump(ci, ni, 1)`，取 `l2c_djmp = (pc-1)-code`
即**测试指令**槽位；而 dtab 重建（lundump）只给 `OP_JMP`/循环跳转填目标，
测试指令槽 = 诱饵 `-1`。执行期 `t_ = -1 + 1 = 0` → `pc = code+0` →
proto 从头死循环（症状：挂起；探针 `dtprobe.lua` 在改动前首测即复现，
`timeout 12` → **rc=124**）。

**修复口径（单一真源）**：**dtab 以跳转指令自身为槽，槽内 = 该跳转的绝对目标**。

| 场景 | 槽位 | 表内值 | fallback（无 dtab） |
|---|---|---|---|
| `OP_JMP`（`dojump`） | `pc-1`（已越过 JMP） | 绝对目标，`e=0` | `pc += sJ` |
| 条件测试的下一跳（`donextjump`） | `pc`（JMP 在手未 fetch） | 同一 JMP 槽的绝对目标 | `pc += sJ+1` |
| 循环跳转 FORLOOP/TFORLOOP/FORPREP/TFORPREP | 自身 | 绝对目标（Bx^jkey 解出） | 原算术 |

即新增 `dojumpat(ci, i, idx, e)`：dtab 路径一律 `idx` 直取（不再 +e），
fallback 路径保持 `e`（pc 相对算术按各自现状求值）。`lundump.c` 的 DTAB 重建
改为同一口径并加**载入期断言**：非诱饵槽的绝对目标必须落在 `[0, sizecode)`，
否则 `error("bvmp dtab inconsistent")`。

**构建期断言（生成侧对载入侧的镜像）**：`codegen.c bvmp_subtree_apply` 在
编码前按原指令捕获期望表（OP_JMP=k+1+sJ、循环跳转按 18.2 表），编码后用
**载入侧同一算法**（kstream/omask 解密 → per-proto 逆表 → JSK/jkey 解目标）
重建并逐项比对，任一项不等 → `exit(3)` 构建失败：
`lua2c: bvmp dtab assertion FAILED proto%d pc%d exp=%d got=%d`。
修复过程中该断言曾真实拦截一次口径漂移（exp=13 got=16777228，
sJ 位型符号化往返 bug，见 18.3），证明它抓得住两端不同步。

### 18.3 控制流强化：跳转目标二次加密（OP_JMP sJ 位密文化）

循环跳转的 Bx 早已存 `(绝对目标 ^ jkey)`，但 `OP_JMP` 的 sJ 位一直是**明文
相对偏移**——攻击者解出 dump 后可按偏移重建全部直线控制流。本轮补齐：
dtab 开启时 dump 前把 sJ 位改写为 `(绝对目标 ^ L2C_FS_JSK(salt, i))` 的 25 位
位型（`L2C_FS_JSK` 与 Bx 的 JKEY 不同常数，两域键不同源）；执行期只走 dtab，
sJ 位型仅作为 undump 重建表的密文。dtab 关闭（或整组关闭）时 sJ 原样直存，
**关闭态逐字节不变**。带外还原路径（`bvmp_subtree_apply set=0`）同键解回，
保证 bvmp proto dump 后的原生发射/后续 pass 不受影响。

**诱饵跳转插入 / 基本块顺序置换：评估后择不，只留设计记录**——诱饵跳转要
「静态可证不执行」需要在插入后重算全部 sJ/lineinfo/abslineinfo 并证明
不可达（lcode 级改动，语义风险高）；基本块置换要重排物理 pc 并同步 dtab
与 lineinfo，工程量大且与 ivSPLAT 级的 Hikari bcf 功能重叠。二者按现状
性价比低于 18.1/18.3，登记为后续候选（预计各 3–5 人日）。

### 18.4 验证矩阵（2026-12-07，宿主 x86 WSL）

| 项 | 结果 | 证据 |
|---|---|---|
| 语义 edge/boundary_poc/min_ctx：`--bvmp=isa,kstream,omask,dtab,kconst` vs base | 三负载 SAME（归一化逐字） | `$WORK/bvmpx/sem_*` |
| dtab 修复探针（条件跳转冷 proto） | 改动前 rc=124 挂起；改动后 P1..R1 全对 rc=0 | `10_host_ab.sh` 输出 |
| kconst 正确性正例 | `CFG=2000003.141593\|SECRET_URL…\|2053054673`（float/int 位型解密逐位还原） | `42_reject2.sh` |
| 关闭态逐字节 | 8 组合（L0/L1/L2/bs/shuf/guard/bvmp=isa only/vault 联合）全部 BYTE_SAME（pristine 源 vs 改后源，同 protect key 0x89abcdef） | `20_closed_eq.sh` |
| 常量不可读 | 改动前 3 数值标记命中；改动后全 absent + 415×256 单字节暴力 XOR 0 命中 | `31_const_evidence.py`、`reject/brute.txt` |
| 拒认三证 | ① std `lua5.4` load：`bad binary format (version mismatch)`；② std `luac5.4 -l`：同右；③ 无 kconst 补丁 fork（inv 表已接线）：`unsupported bvmp version (39)`；正例：新 lib 同 blob `LOADED_OK` 并正确执行 | `40/42_reject*.sh` |
| 联合全开（vault+scrub_l2c+emit_multiform+guard_div+tail_tramp+obf_const+全 bvmp） | 三负载 JOINT_SAME | `80_joint.sh` |
| 构建期断言自证 | 口径漂移被拦截（exp≠got → exit 3，修复后零触发） | `10_host_ab.sh` 首轮 gen.log |
| 工具链自检 | 全绿（含 kconst 契约） | `73_gotest_all.sh` |

**性能（宿主 bench_cold，冷主导，rounds=12×runs=5 min，L2C_REPEAT=10）**：

| 配置 | median | 配对差中位 | 结论 |
|---|---|---|---|
| base（无 bvmp） | 43.14 ms | — | 基线 |
| bvmp 生产组合（isa+ks+om+dtab） | 46.97 ms | vs base **+8.79%**（12/0 正） | 与既有 bvmp 口径一致 |
| 全组合（+kconst） | 46.83 ms | vs 生产组合 **−0.18%**（3/9 正） | kconst 边际开销 ≈ 0（噪声内） |

kconst 解释：dump 侧一次性翻转 / undump 一次性解密，运行期逐指令零参与；
开销落在「undump 多一次 per-slot mix」，在冷加载占比里不可测。

### 18.5 变更清单（本轮 diff 总览）

| 文件 | 变更 |
|---|---|
| `fork_bvmp.h`（双树同步） | +`L2C_FS_KCST`/`L2C_FS_JSK`/`L2C_FS_KFLIPB`（含 `<stddef.h>`） |
| `fork_scrub.h`（双树 + poc/src 副本） | +3 个符号槽 + `L2C_FS_MSG_DTBAD` |
| `lobject.h`（双树） | +`L2C_BVMP_V_KCONST(1<<5)`；KNOWN/IMPL 位图同步 |
| `lundump.c`（双树） | loadConstants kconst 就地解密；dtab 重建统一口径（OP_JMP 走 JSK 位型，含带符号读 +OFFSET_sJ 还原）+ 载入期范围断言 |
| `lvm.c`（双树） | `dojumpat` 拆分：donextjump 查跳转指令自身槽；dtab 路径去 `+e` |
| `poc/src/codegen.c` | kconst 翻转（dump 前后）；OP_JMP sJ 密文化（编码/还原）；dtab 构建期断言（期望捕获 + 载入式重建比对 + exit 3） |
| `poc/src/main.c` | `--bvmp` 解析 `kconst` |
| `poc/src/forkscrub_emit.c` | 槽位表尾部追加（4 槽） |
| `internal/lunarcrust/pass.go` + `pass_test.go` | `PassBVMPKconst`（Scope=vms, Cheap, Strength=4, Selective）注册 + 3 处契约清单 |
| `docs/lunarcrust.md` | 本节 |

注：`lua2c`（生产）本轮**未触碰**——其源快照落后于仓库（缺 guard_div 等，
`lua2c/src` 与 `poc/src` 285 行差），生产 promote 应由构建脚本按本文档重建。
fork 双树 `jni/lua` ↔ HOST_APP `app/src/main/jni/lua` 已同步
（5 文件 md5 成对一致），arm64 `libmoonlua.a` 已用补丁树重建（`$WORK/bvmpx/arm64/`）。

### 18.6 遗留 / 未覆盖（登记）

1. 真机 DEVICE_A 语义矩阵本轮未跑成：执行期 `adb devices` 无设备（USB 断开，
   mDNS 无服务），arm64 产物与交叉编译链路已就绪（`61_dev.sh`），设备回来即补跑。
2. kconst 的 salt 仍在 blob（custom_data）——强度口径同 kstream（算法保密派生），
   若要 salt 也密文化需把 custom_data 的书写走 dump 层加密（与 protect 0x02 同层），
   影响面大，登记不本轮做。
3. 常量池拆分 + 索引置换、诱饵跳转、基本块置换：设计记录见 18.1-6 / 18.3。

## 19. 三小修复：isvararg UB / debug 垫片 v2（getlocal·setlocal）/ rc=139 根因（**2026-12-07 全绿**）

三处既有缺陷，本轮全部收口。**结论先行**：

| # | 缺陷 | 根因（本轮定位） | 处置 |
|---|---|---|---|
| ① | `debug.getinfo(f).isvararg` 同文件两次运行可翻转 | 上游 5.5.1 遗留：`luaF_newproto` 从不初始化 `Proto.flag`，而 `lobject.h` 的 `isvararg(p)` 宏读 `flag`；运行时（ldo/lcode/dump/undump）一律读 `Proto.is_vararg` → 宏与运行时脱钩，读回收站内存 | `flag=0` 初始化 + **宏改读 `is_vararg`**（与运行时同源）；双树同步 |
| ② | `debug.setlocal` 写 AOT 寄存器槽（`loc 7→9`），越界可覆盖 GC 引用；`getlocal` 名字恒 `(C temporary)` | AOT 帧是 C 帧，原生 `luaG_findlocal` 对 C 帧走「(C temporary) + base+n-1」兜底 | 垫片 v2：AOT 帧 `setlocal` 返回 nil 不写内存、`getlocal` 返回 nil；非 AOT 帧补 `level+1` 转交原生（v1 getinfo 同款 bump） |
| ③ | `getlocal/setlocal + upvaluejoin + setfenv + 多闭包` 组合 rc=139 | **不是 GC 退出序**：`lua_pushcclosure(L, fn, 0)` 在 5.4+ 走 `setfvalue` → **0-upvalue 的 AOT proto 在栈上是 LUA_VLCF**（函数指针=proto 代码地址）。垫片把 `lua_topointer` 结果当 `CClosure*` 解引用 → 读到 `.text` 机器码当 `nupvalues`/upvalue；`l2c_find_env` 撞上垃圾名里的 `_ENV` → `setobj` 向只读代码段写入 → SIGSEGV | `l2c_is_lightcf()` 护栏：light 的 AOT proto 一律走原生回退（原生对 light 有自己的确定语义，且不写内存） |

### 19.1 ① isvararg：宏与运行时脱钩（上游缺陷，非本 fork 引入）

`isvararg(p)` 只有一个定义（`lobject.h:589`），三个使用点全在 `ldebug.c`：
`:300`（`collectvalidlines` 判首条 `OP_VARARGPREP`）、`:343`（`ar->isvararg`）、
`:952`（`luaG_tracecall` 首指令判定）。而 `Proto.flag` 在生产路径上**无任何写点**：
`luaK_vapar2local` 的 `needvatab()` 在 Lua 5.4/5.5 语义下已无调用者（`'...'` 走
`OP_VARARG`，不再生成 vararg table），`luaF_newproto` / `lundump` 都不碰 `flag`。
`$WORK/bvmpx/pristine/lua`（上游 5.5.1 原样）复现同一形态 → 结论：上游遗留缺陷，
本 fork 继承。

**改法（两条，缺一不可）**：
1. `lfunc.c` `luaF_newproto`：`f->flag = 0;`（防御 `luaF_protosize` 的 `PF_FIXED` 读，
   并让任何新写点有确定基线）；
2. `lobject.h`：`#define isvararg(p) ((p)->is_vararg)`——与 `ldo.c rethook`、
   `lcode.c luaK_finish`、`ldump.c`/`lundump.c` 的判据同源。只做 1 不做 2 会得到
   「恒 false」的确定性错误（实测：vararg 函数被判成非 vararg）。

**验证（宿主 x86_64，解释器）**：

| 项 | 改前（基线树） | 改后 |
|---|---|---|
| `iva_probe.lua` 连跑 6 次 | `false/false/false` → `true/true/false` **翻转**（同二进制同文件） | `true/false/true` ×6 **逐次一致**（vararg / plain / main chunk） |
| `getinfo_probe.lua` 与 `/usr/bin/lua5.4` 逐行对照（isvararg + activelines 共 20 行） | 9 行不符（`plain_*`、`inner_*`、`noup_*`、`LV|lvl` 全被报 true） | **SAME（0 行差异）** |
| `debug_audit.lua` / `loc_probe` / `upv_probe` / `sf_step1` 其余输出 | — | 逐字节不变（仅地址字段不同） |

真机（DEVICE_A）`lua_arm` 同探针：`IVA|stability|true/false/true` ×6 一致。

### 19.2 ② 垫片 v2：getlocal / setlocal 对 AOT 帧拒绝

契约（`poc/src/aot_compat.h`，`--debug-shim` 安装期替换，关闭态不安装）：

| 目标 | `debug.getlocal` | `debug.setlocal` |
|---|---|---|
| AOT 栈帧（`l2c_frame_is_aot` 命中：取该层 `lua_getinfo("f")` 的函数，命中 proto 表） | 返回 nil（`nvar>=0`） | **返回 nil 且不写任何内存**（先 `luaL_checkany` 与原生同序，再 pushfail） |
| AOT 闭包（函数形式） | 返回 nil（无局部变量表） | — |
| 解释器 Lua 帧 / 普通 C 帧 / 越界 level / 非法参数 | 转交安装前保存的原生实现（**同线程 level 形式补 `level+1`**，补偿垫片自身那一帧） | 同 |

**关键坑（v2 首版即踩）**：转交原生时若不做 `level+1`，原生看到的是垫片自己的帧 →
解释器帧被误判成 `(C temporary)`、`setlocal` 静默失效（实测 `X4|interp_getlocal|nil|nil`）。
补 bump 后恢复原生语义（`X4|interp_getlocal|v|30`、`X5|interp_setlocal|v|true`）。

**验证（`loc_probe2.lua`，宿主 x86_64 AOT 产物，`--tail-tramp`）**：

| 口径 | X1 aot_getlocal | X2 aot_setlocal | X4 interp_getlocal | X5 interp_setlocal |
|---|---|---|---|---|
| AOT 关闭态（既有行为，缺陷现场） | `(C temporary)|7` | `(C temporary)|9`（**寄存器被改写**） | `v|30` | `v|true` |
| AOT 垫片开 | `nil|nil` | `nil|7`（**loc 保持 7**） | `v|30` | `v|true` |

真机同产物同结果（`lpon.txt` / `lon2.txt`：`L2|nil|7`、`X2|nil|7`）。

`debug.traceback` 帧名本轮**未动，且实测无改善**：`debug_audit.lua` 的
`A|traceback_has_C` 在垫片关闭态与开启态**均为 true**、行数均为 2 —— AOT 帧仍然
渲染成 `[C]`。按立项约定「先测，无改善再说」→ 不追加改动，登记为遗留（§19.7-4）。

### 19.3 ③ rc=139：light C function 被当 CClosure 解引用

**定位过程（二分，确定性复现 8/8）**：

| 组合 | 结果 |
|---|---|
| 只 `setlocal`（AOT 帧） | rc=0 |
| 只 `setfenv(aot_fn, _G)`（无 upvalue 的闭包） | rc=0（`false`，错误被 pcall 吃下） |
| `setlocal`（AOT 帧）**后**接 `setfenv(aot_fn, _G)` | **rc=139，8/8 确定性**（`bisect_b.lua` 最小复现） |
| `debug_audit.lua`（getlocal/setlocal + upvaluejoin + hook + traceback + setfenv） | rc=139 → 修后 rc=0 |

**根因（gdb 取证）**：崩溃帧 `l2c_setfenv`，`cl = (CClosure*)lua_topointer(L,1)`
= `0x55..6aa55 <proto1>`——**代码段地址**；`cl->nupvalues` 读出 236（机器码字节）；
`l2c_find_env` 在越界名池里撞上某条 `"_ENV"` 指针 → `setobj(&cl->upvalue[k], …)`
向只读代码段写 → SIGSEGV。为什么「组合」才炸：垃圾字节取决于相邻只读数据布局
（`probe_local` 自带 `_ENV` upvalue 时名池里恰有 `_ENV` 可撞），所以单跑 setfenv
不炸、组合必炸——**不是** upvaluejoin 的 cell 交换，也**不是** GC 退出期释放顺序。

**机制**：`lapi.c` `lua_pushcclosure(L, fn, 0)` → `setfvalue` → **LUA_VLCF（light）**。
生成侧 `e_CLOSURE` 一律 `lua_pushcclosure(L, protoN, nup)`，于是**所有 0-upvalue 的
AOT proto 在 Lua 栈上都不是 GC 对象**。`lua_tocfunction` 对 light 返回 `f` 本身，
`l2c_proto_id` 因此照样命中 → 旧垫片无条件把它当 `CClosure`。影响面：`getupvalue`/
`setupvalue`/`upvalueid`/`upvaluejoin`/`getfenv`/`setfenv` 六处，全部同源。

**修法**：`l2c_is_lightcf(L, idx)`（`lua_topointer(idx) == (void*)lua_tocfunction(idx)`
即 light；真 CClosure 时 topointer 是堆地址、tocfunction 是 `cl->f`，两者必不等）。
六处 AOT 分支前置 `!l2c_is_lightcf(...)` → light 走原生回退：
`getupvalue/setupvalue` 返回 nil、`upvalueid` nil、`upvaluejoin` 报
`upvaluejoin requires AOT functions`、`setfenv` 报
`cannot change environment of a C function`、`getfenv` 返回全局表。**零内存写入**。

**修后**：`bisect_b` / `debug_audit` / `loc_probe` / `min_sf` 在关闭态与垫片开两口径
全部 `rc=0`（宿主 + 真机 `bb_off/bb_on/audit_off/audit_on` 均 `RC=0`）；
`debug_audit` 的 `A|setfenv_ok|false` 两态一致（确定性错误，不再是崩溃）。

### 19.4 三负载语义（宿主 + 真机 DEVICE_A）

`edge.lua` / `boundary_poc.lua` / `min_ctx.lua`（`--tail-tramp`），归一化口径：指针地址、
`elapsed:`、`HOTLOOP` 计时字段、`results:` 行。

| 负载 | 宿主：解释器 = AOT(off) = AOT(on) | 真机：解释器 = AOT(off) = AOT(on) | 宿主 = 真机 |
|---|---|---|---|
| `edge.lua` | SAME | SAME（EDGE 615，`coldmix=2592` / `coldmix2=72666`） | SAME |
| `boundary_poc.lua` | SAME | SAME（`VARARG_MULTI=3:1:2`、`INT_FLOAT` 行同） | SAME |
| `min_ctx.lua` | SAME | SAME（`MANYUP=55`） | SAME |

硬锚点全部保持：`EDGE 615`、`MANYUP=55`、`HOST_vs_DEV=SAME`。

### 19.5 关闭态与逐字节

- **产物文本**：`lua2c` 关闭 `--debug-shim` 生成的两份负载（`min_sf.lua`、
  `bisect_b.lua --tail-tramp`）在「改动前工作树 vs 改动后」之间，`app.c`、
  `app_tu_0.c`、`app_protos.h` **逐字节 SAME**（② 的安装只在 `l2c_compat_install_ex`
  分支，关闭态不发射）。
- **二进制**：因 ③ 的 light-CF 护栏位于 `aot_compat.h`（无条件编译进产物），关闭态
  二进制**有意发生变化**——语义由「rc=139」变为「确定性错误 `setfenv` 失败」，
  这是本轮唯一的一处二进制差异，属修复本身，记录在案。
- `lua2c`（生产）**未触碰**；`poc/src` 是唯一改动源（§14.4 纪律）。`mvp/src`
  不是构建源，未同步。

### 19.6 变更清单

| 文件 | 改动 |
|---|---|
| `jni/lua/lfunc.c`（双树） | `luaF_newproto` 增加 `f->flag = 0;` + 注释（缺陷来历） |
| `jni/lua/lobject.h`（双树） | `isvararg(p)` 宏改读 `(p)->is_vararg` |
| `poc/src/aot_compat.h` | `l2c_is_lightcf` 护栏（6 处 AOT 分支前置）；`l2c_frame_is_aot`、`l2c_dbg_getlocal`/`l2c_dbg_setlocal`、`l2c_local_delegate`（含 level bump）与安装点；`--debug-shim` 门控 |
| `poc/build-linux/libmoonlua.a`、`poc/build-arm64-v8a/libmoonlua.a` | 用补丁 fork 重建（22:04） |
| `docs/lunarcrust.md` | 本节 |

**验证脚本（仓库内，可复跑）**：`.scratch_three_fixes/`——
`setup.sh`（宿主工程拷贝构建）、`aot_run.sh`（生成 + 链接 + 运行）、
`dev_pack.sh`（三负载 ×2 态 + 探针 ×2 态 + `lua_arm` 的 arm64 包）、
`test2_ext.sh`（② 断言矩阵）、`test3_reg.sh`（③ 回归）、`diff_base_fix.sh`（① 对照）、
`byte_diff.sh`（关闭态逐字节）、探针 `iva_probe.lua` / `loc_probe2.lua` /
`bisect_b.lua` / `bisect_c.lua` / `bisect_d.lua` / `min_sf.lua`。

### 19.7 已知缺口 / 边界（登记）

1. 转交原生时错误消息里的函数名退化为 `'?'`（例：`bad argument #1 to '?' (level out of
   range)`）——原生实现以「未注册的 C 函数」身份运行，`luaL_*` 拿不到 `debug.getlocal`
   这个注册名。消息**正文与参数序号**逐字节一致，属 §15.7-2 同类缺口。
2. AOT 帧负索引（vararg 形式 `getlocal(1,-1)`）不在 v2 拒绝清单：原生对 C 帧本就返回
   nil，不写内存；保持原样。
3. `debug.setlocal` 对**解释器帧**写入不设防（原生语义，用户自负责）。
4. 本轮未做：`traceback` 帧名（实测两态均 `[C]`，无改善，见 §19.2）、`mvp/src` 同步、
   `lua2c` promote。

## 18. 私有 VM 轮子调研与方案修正（2026-12-08）

**调研方法**：web_search/web_fetch 均不可用（fetch failed），改用 PowerShell `Invoke-RestMethod` 直连 GitHub API（未认证限 10 次/分钟，实测所有 star/许可证/push 时间为实时拉取）。

**关键事实校验（实时读取 `lua/lua` master `lopcodes.h`）**：Lua 5.5.1 = **85 opcode**（5.4 = 83），新增 `OP_GETVARG`、`OP_ERRNNIL`（`global`/`lambda` 关键字的产物），尾段（`VARARGPREP`/`EXTRAARG`）重排 → 任何硬编码 opcode 编号的 5.4 工具直接错位。

**最大发现（改变工期，附修正）**：ESCAPE 兜底**不需要自研剩余约 50 条冷门 opcode**——但这些冷 opcode 应由**产物内已有的官方 VM**（fork `libmoonlua.a` 的 `luaV_execute`）执行，而非 vendored 第二份官方 `lvm.c`。

**架构澄清（两套解释器是必然，非 vendored 所致）**：AOT 产物本就不是纯原生码——它一直依赖官方 VM：① bvmp 冷 proto 解码后是标准字节码，必须走 `luaV_execute`；② 元方法经 `luaD_call` 进 VM；③ 协程/yield 走 `luaV_finishOp`；④ 动态加载源码。所以产物内的执行引擎是「原生 C 码 + 官方 VM」两层的既有结构；私有 VM 是**新增的第三层**（热子集执行器），ESCAPE 直接回**现有**官方 VM 入口。

**否决 vendored 方案的理由**：vendored 第二份官方 `lvm.c` 会带来① 体积 +80~120KB（重复代码）；② 两套官方 VM 语义须永久同步（fork 更新改两处）；③ 零收益（现有入口已在）。工期压缩来源（省 5-8 人日）依然成立——因为不用自研 50 条冷 opcode 的私有语义——但**不增体积、不引入双维护**。

**真实新增成本（修正后的评估重点）**：① 私有 VM 本体（~35 热 opcode + dispatch 循环，约 15-20KB）；② **ESCAPE 状态同步协议**（热区↔官方 VM 的 `L->top`/`ci`/upvalue 链表/`tbc` 一致性，无轮子覆盖，是真实工作量）；③ **引擎切换开销**（每次 ESCAPE 进出私有帧↔官方帧；若冷 opcode 在热 proto 内频繁出现，切换成本可能吃掉收益——**必须实测**）。风险重心从"体积"移到"切换开销 + 状态同步正确性"。

**Top 借鉴（精确到文件）**：
1. `Jeong-Min-Cho/unluac`（MIT）：`Op.java` 枚举即 5.5 opcode 表（含 `OpV.LUA55` 版本标签）、`OpcodeMap.java`（5.4=83 / 5.5=85 双表）、`parse/*`（5.5 header/string/upvalue/named varargs 二进制布局）→ 抽取成 `opcodes.json` + chunk reader，省 3-4 人日。
2. `PlutoLang/Pluto`（MIT）：`src/lopcodes.h` 是「5.5 完整枚举 + 尾部追加自有 opcode」的活样本（`OP_EXTRAARG` 后接 `OP_IN`），`lopcodes.cpp` 的 `luaP_opmodes[]` 可抄 → 解决「加自定义 opcode 会不会撞 `luaV_execute` switch」的未证问题。
3. dispatch 模板：`jnz/q3vm`（GPL-2.0，**只读结构**，单文件 computed goto dispatch + systemCall 边界）、`maximecb/uvm`（Apache-2.0，**可抄**，寄存器 VM 循环 + 指令预取）。

**不可用（许可证）**：GPL-2.0/GPL-3.0/AGPL-3.0 禁入闭源产品——q3vm、LjTools、NoVmp、Coldzer0/LuaDecompiler（AGPL）只能读设计；NONE/无许可证 = 默认保留所有权利——metaworm/luac-parser-rs（且不含 5.5）、XFuscator、LuaObfuscator、ByteVeil、petersid2022 仅阅读参考。`lua/lua` 仓库元数据显示 NONE 但本体是 MIT——**以 tag 内 README/LICENSE 原文为准并归档**，不看 GitHub 元数据。

**5.4/5.5 不可移植点**：① opcode 编号全废（83→85 + 尾段重排）；② chunk 格式变更（header/string/upvalue/named varargs）；③ 新语法产物 `OP_ERRNNIL`/`OP_GETVARG` 只做 5.4 语义 = 语义 bug；④ `MMBIN/MMBINI/MMBINK`/`SHRI` 是 5.4/5.5 共用（`OpV.LUA5455`）；⑤ 5.5 GC 有改动，ESCAPE 后端必须用 5.5 官方 GC，不得混 5.4 `lgc.c`；⑥ 5.5 生态新，**不存在「5.5 版 opeth/LuaAssemblyTools」**，升级工作自己做。

**工期修正**：裸做 16–22.5 人日 → 借轮子后 **9–11 人日**（压缩 40–45%），其中「vendored 官方 `lvm.c` 作 ESCAPE 后端」是最大压缩来源。

**仍必须自研**：① 85 条 opcode 的**执行语义**精确表（unluac 只给操作数格式与反编译语义，不给 `top` 传播/`OP_MMBIN` 后置/`OP_TBC` 顺序/`RETURN B==0` 的 top 语义）；② 热子集选取（需 profile 计数器或 CFG 静态估算）；③ **ESCAPE 状态同步协议**（热区↔官方 VM 的 `L->top`/`ci`/upvalue 链表/`tbc` 一致性，无轮子覆盖）；④ 性能调优。

### 18.10 切换频率度量：热子集+ESCAPE 可行性裁决（2026-12-08，静态度量）

**方法**：`$WORK/luac551`（5.5.1 口径）`-l -p` 遍历仓库 116 个真实 .lua（568 proto、14893 条指令；3 个非 Lua 文本跳过）。静态指令流（无运行时 profile），均权近似；`MMBIN*` 按独立 opcode 计。脚本：`.scratch_escape/analyze.py`、`cost.py`、`grid.py`（只读分析，未动生产代码）。

**全局 opcode 频率（top 35）**：CALL 15.11%、GETTABUP 11.23%、MOVE 9.41%、LOADK 9.39%、LOADI 6.61%、GETFIELD 5.88%、CLOSURE 3.03%、JMP 2.90%、GETUPVAL 2.64%、RETURN0 2.55%、RETURN 2.30%、CONCAT 1.91%、MMBINI 1.81%、ADDI 1.73%、NEWTABLE 1.69%、EXTRAARG 1.69%、SETFIELD 1.62%、RETURN1 1.56%、MMBIN 1.46%、LEN 1.27%、SETTABLE 1.11%、ADD 1.11%、VARARGPREP 0.95%、TEST 0.77%、EQK 0.74%、MMBINK 0.73%、LOADTRUE 0.70%、FORPREP 0.68%、FORLOOP 0.68%、LFALSESKIP 0.58%、SETLIST 0.46%、TAILCALL 0.43%、CLOSE 0.42%、EQI 0.41%、SELF 0.32%。**top35=95.85%、top45=98.17%、top55=99.40%、top60=99.73%、top70=99.98%**（全 73 种出现过的 opcode）。

**切换频率（冷段数=ESCAPE 次数，纯 ESCAPE 设计）**：

| 热子集 | 冷指令占比 | ESCAPE 次数 | 次/1000 指令 | 条/次 |
|---|---|---|---|---|
| top35 | 4.15% | 550 | 36.9 | 27.1 |
| top45 | 1.83% | 264 | 17.7 | 56.4 |
| top55 | 0.60% | 90 | 6.0 | 165.5 |
| top60 | 0.27% | 40 | 2.7 | 372.3 |
| top70 | 0.02% | 3 | 0.2 | 4964 |

冷段形态：K=35 时 **89.5% 冷段长度=1**、10.5% 为 2-3、无 ≥4；K=45 时 97.3% 长度=1。ESCAPE 主要触发源（K=35）：MODK/SETUPVAL/VARARG/LOADNIL/GETTABLE/GETI/MULK/TFORPREP/TFORCALL/TFORLOOP/SUB/IDIVK/TBC/LOADFALSE/LOADF——全部是低频散点 opcode，**不存在「连续冷指令段」，ESCAPE 切的是单条指令**。greedy 逐条扩充热集（top35 起步）每加 1 条 opcode 仅降切换率 ~8%（次序 MODK→SETUPVAL→VARARG→GETI→LOADNIL→GETTABLE→MULK→TFORPREP→SUB→TBC…），无陡峭拐点；top50→55→60 段才显著收敛（6.0→2.7→0.2 次/1000）。

**边缘写法最坏情况**：`edge.lua` 单 proto（70 指令，全是冷散点）**414 次/1000**（每 2.4 条切一次）；`mprobe.lua` 238、`.scratch/bench_cold.lua` 221、`jt_test.lua` 190、`coro.lua` 188。文件级最坏（K=35）：idiv.lua 87、planD_escape.lua 79、intdiv.lua 78、edge.lua 66、edge_control.lua 62 次/1000。

**开销模型**（静态估算，非实测）：`Rc = p/S + e·C/(1000·T_o) + (1-p)`，p=私有 VM 覆盖指令占比，S=私有 VM 提速 1.1~1.7×，e=切换次/1000，C=单次切换成本，T_o=官方 VM 单指令 ~4ns（估）。T_o、C 均为估计值（C=帧切换+状态同步：spill/恢复寄存器+top+ci，C 端几十 ns 量级），落地前须 micro-bench 校准。结论对 C 在 20~100ns 区间**定性不变**：

- **纯 ESCAPE（单条冷指令也切）**：C=50ns 时 top35 全覆盖 → 0.81×（负收益）；top45 → 1.01×（白做）；top55 → 1.18×；top60 → 1.25×。盈亏平衡线：e ≤ (1/S_eff−1/S)·1000·T_o/C，C=50ns/S=1.3 时 e≤14.7 次/1000 → **top45 刚好压线，top35 超线 2.5 倍**。
- **慢路径混合（冷段长度=1 的单条冷指令在私有 VM 内内联执行，不切引擎；只对 ≥2 长度冷段 ESCAPE）**：K=35 → ESCAPE 降到 3.9 次/1000，C=50ns 下 1.13×；K=45 → 0.47 次/1000，1.24×。代价：私有 VM 要多实现 ~20 条「慢路径单条版」冷 opcode（工作量增加，但免去高频切换）。
- **自适应降级（per-proto 切换率 > 阈值 θ 的 proto 整体走官方 VM）**：K=45/θ=10 → 只覆盖 57% 指令、e=0.4，1.14×；θ=20 → 覆盖 79%、1.15×。(K,θ) 网格（C=50ns）显示 θ 过小白白弃掉覆盖，θ=20~30 与 K=55 接近打平。

**裁决（数据依据）**：

1. **纯「top35 热子集+ESCAPE」不可行**：36.9 次/1000，C=50ns 估算下 0.81×——比官方 VM 还慢，9-11 人日白花。
2. **纯 ESCAPE 需热子集 ≥55 条**才稳（e=6.0，1.18×@C=50ns；top60=1.25×），热集从 35 扩到 55 条 = 私有 VM 本体工作量 +~60%，工期 +3~4 人日。
3. **推荐形态：慢路径混合 + 自适应双保险**——热集 top45~55 + 单条冷指令内联慢路径（e≤0.5 次/1000，C 在 20~100ns 区间均为 1.2×+）+ per-proto 阈值 θ=20~30 兜底 edge 类 proto（防最坏 414 次/1000 的极端帧）。ESCAPE 协议仍要做，但切换频率进入「每 2000+ 条一次」量级，协议复杂度风险可控。
4. **profile 依赖警示**：以上为静态均权；热 proto 的 runtime 权重可能更集中（CALL/GETTABUP 占比更高），真实 e 会更低——即静态结果是**上界近似**，方向性结论稳。落地前用 profile 计数器复测一次（对应本节「热子集选取需 profile 计数器」项）。

> **S 列方向更正（2026-12-08 补注）**：本节模型里的 `S`（私有 VM 提速）取 1.1~1.7 是**方向误读**——§17.5 的 `1.07~1.14x` 是私有 VM 的**耗时比**（更慢），实际 `S = 0.877~0.935`。以 §18.11 的重算表为准；本节的定性结论（切换频率形态、冷段分布、θ 区间）不受影响。

### 18.11 ESCAPE 切换成本实测校准（2026-12-08，host 实测）

**目的**：18.10 的 `Rc` 模型里有两个**估算**量——单次切换成本 `C`（假设 20~100ns，最坏 300~800ns）与官方 VM 单指令 `T_o`（假设 4ns）。整个「热子集+ESCAPE」方案是否成立押在 `C` 上。本轮用**真二进制**把两个量测出来并重算模型，不用估算代替测量。

**目录/复现**：`$WORK/escswitch/`（`escbench.c` + `run.sh` + `aggregate.py`；只读使用 `$WORK/lua`，未改 `$WORK/proto/`、`$FORK/*`、生产树）。一条命令：`./run.sh`（build → `luac551 -l` 槽位核对 → 3 轮 × 21 次重复 → `results.txt` + 模型矩阵）。

**口径（硬）**：Lua **5.5.1** fork 源码树 `$WORK/lua`（与 `$WORK/fork551`、`$WORK/lua551` 同源，`run.sh` 打印 `lua551 -v`/`luac551 -v` 自证）；`gcc -O2`（与 `$WORK/proto/Makefile` 同 flags，未用 -O3）；host x86-64 WSL2；官方 VM 数字跑**明文字节码**（`escbench` 自证 `custom_flag=0 bvmp_ks=NULL bvmp_ent=NULL bvmp_omask=0`，排除 bvmp 解码混入）；`CLOCK_MONOTONIC`，3 轮独立进程 × 每项 21 次，取跨轮中位数，同时报 min/median/max。

**测法要点（差分，不靠手数槽位）**

- **M1**：4 个真实负载（`while` 循环），`luac551 -l` 逐条核对 slots/迭代与 dispatch/迭代，总时间 ÷ (迭代 × slots)；另给两个增量参照：`GETTABUP` 缓存命中（`wc-wa` 差分）、`Lua→Lua` 调用（`wd2-wd1` 差分）。
- **M2**：私有帧 = 一排裸 `TValue`（无 `CallInfo`）；切出 = 实参搬官方栈 + `L->top` 落位 + `luaD_precall` 建 CI + `ci->callstatus = CIST_FRESH` + `luaV_execute(L, ci)`（与 fork `ccall` 同形），回程 `restorestack` 取结果并复位 `L->top`。被调体长 1~4 条 MOVE+RETURN1，用斜率扣掉「逃出去跑的那几条」，截距 = 纯切换成本。M2a 同流程走 `lua_pcall`；M2b+spill8 再加 8 槽状态同步（16 次 TValue 拷贝）作 sync 代理。
- **M3**：照抄原型形状的私有解释器（`TValue` 槽数组 + 自写 switch），同一条冷 opcode `GETI` 两变体（switch 内联 `luaH_getint` vs `noinline` 慢路径函数），外加「纯调用开销」微基准。`objdump` 已验证 `noinline` 真 emit 了 `call`，不是被内联掉的假测。
- **M4**：私有码 8 热 + L 冷，对照「一次 ESCAPE 跑 L 条 GETI」，L=0..8 扫，比墙钟。

#### 18.11.1 四个实测数字（ns，跨 3 轮中位数）

| 量 | 场景 | 值 | 跨轮 min–max | 备注 |
|---|---|---|---|---|
| **T_o** | `while` + ADD/ADDI（纯算术） | **1.098 ns/dispatch** | 1.097–1.130 | 每迭代 7 槽 / 4 分派，ns/slot=0.655 |
| **T_o** | `while` + GETTABUP 缓存命中 | 1.726 ns/dispatch | 1.663–1.768 | |
| **T_o** | `while` + GETFIELD + 1×CALL | **1.788 ns/dispatch** | 1.776–1.830 | ns/slot=1.301；**模型取这一档** |
| **T_o** | `while` + GETFIELD + 2×CALL | 1.926 ns/dispatch | 1.881–1.953 | |
| 参照 | GETTABUP 缓存命中增量 | 4.113 ns/次 | 3.925–4.452 | 含 1 条槽 |
| 参照 | Lua→Lua 调用增量 | 6.541 ns/次 | 6.487–7.176 | MOVE,MOVE,CALL + 被调 RETURN1（4 槽） |
| **M2a** | `lua_pcall` 往返（含 1 条被调体） | **18.025 ns** | 17.575–18.057 | 纯切换 **C = 17.427 ns** |
| **M2b** | `luaD_precall`+`luaV_execute` 往返 | **6.815 ns** | 6.626–6.912 | 纯切换 **C = 5.785 ns**（min 5.622 / max 5.920） |
| **M2b+** | 同上 + 8 槽 sync | 8.869 ns | 8.656–8.875 | 纯切换 7.899 ns；sync 增量 2.030 ns |
| 差 | M2a − M2b | 11.113 ns | 10.950–11.242 | `lua_pcall` 的 C 帧 + setjmp 代价 |
| **C_inline** | inline vs `noinline` 慢路径函数（同语义） | **−1.710 ns** | −1.738…−1.304 | 负值 = 函数版更快（代码布局效应）；**纯调用开销上界 0.226 ns** |
| **C_inline** | 私有 VM 内一条冷 GETI 的边际成本（M4 斜率） | **1.630 ns/条** | 1.600–1.670 | 含 `luaH_getint` 语义本身 |
| **交叉点** | 内联 N 次 vs 切一次引擎 | **≈ 20 条** | 18.4–34.2 | 切引擎 = 1.360 ns/条 + **固定 5.420 ns** |

读法：

1. **C_down ≈ 一次普通 Lua 调用**（5.79 ns vs 参照调用 6.54 ns）。M2b 的「建 CI + 传参 + 进/出官方解释器 + 回程」合计约 3.2 条官方指令的时间（C/T_o = 3.24）。
2. **M2a 比 M2b 贵 3 倍**（17.4 vs 5.8 ns）——贵在 `lua_pcall` 的 C 帧/setjmp，不在 `CallInfo`。生产实现若用 `lua_pcall` 做 ESCAPE，切换成本会从「3 条指令」涨到「10 条指令」。
3. **C_inline ≈ 0**：多包一层 noinline 函数在 10 条指令的循环里**测不出开销**（−1.7ns 是布局效应，纯调用微基准上界 0.23ns）。慢路径内联的钱花在「冷指令语义本身」（1.63 ns/条），不是花在调用层。
4. **交叉点 ≈20 条**（噪声敏感，18–34）：冷段 ≥20 条才轮到切引擎更便宜；而 18.10 实测冷段分布是 **89.5% 长度=1、无 ≥4**，所以「内联优先」在当前语料上是**无条件最优**，不存在需要策略阈值的边界。

#### 18.11.2 与 18.10 假设的对照（本轮最关键的修正）

| 量 | 18.10 假设 | 本轮实测 | 倍数 |
|---|---|---|---|
| `C`（单次切换） | 20~100 ns（最坏 300~800） | **5.79 ns**（`precall` 实现）/ 17.4 ns（`lua_pcall`） | 比假设下限还低 **3.5×**；比最坏假设低 **50~140×** |
| `T_o`（官方 VM 单指令） | ~4 ns | **1.79 ns/dispatch**（1.30 ns/static slot） | 低 2.2× |
| 切换成本折成指令数 `C/T_o` | 5~25 条（最坏 75~200） | **3.24 条** | 低 1.5~8× |

即：**「ESCAPE 切换成本可能吃掉收益」这个风险被证伪**——真实切换只值 3 条指令的时间，比 18.10 的乐观假设还便宜。

#### 18.11.3 重算成本模型

公式沿用 18.10：`Rc = p/S + e·C/(1000·T_o) + (1-p)`，`e` 取 18.10 静态表（top35/45/55/60 = 36.9/17.7/6.0/2.7 次/1000），`p` 取覆盖率（0.9585/0.9817/0.9940/0.9973）。实测代入 `T_o=1.788`、`C=5.785`（precall）。表内数字是**倍率**（`1/Rc`，>1.00 才是收益）；★ = S 有实测支撑（17.5：S=1.07~1.14），其余 S 是假设。

**S 的方向修正（先读这段）**：§18.10 的 `S` 列与本节的初稿都把 §17.5 的 `1.07~1.14x` 当成「私有 VM 提速 1.07~1.14 倍」，**方向反了**。§17.5 原始表是 `official 65.66 ms / privateVM 72.24 ms`，`比值(min)=1.10x` 指**私有 VM 的耗时是官方的 1.10 倍**（慢 10%）；§17.5 结论行写的是「私有 VM ≈ 1.07~1.14x 官方**耗时**」，并预估补全元方法/GC/CALL 帧后落到 `1.3~1.6x` 耗时。因此真正的提速系数是 `S = 1/R_priv`，实测 **S = 0.877~0.935**，全语义预估 **S = 0.63~0.77**。**至今没有任何一次测量支持 S > 1。**

以下按 `R_priv`（私有/官方耗时比，>1 = 更慢）重算：`Rc = p·R_priv + e·C/(1000·T_o) + (1-p)`，`T_o=1.788`、`C=5.785`（precall）。表中为 `1/Rc`：**>1.00 才是收益，<1.00 就是净变慢**。

**形态 A：纯 ESCAPE（每条冷指令都切引擎，C=5.785）**

| 热集 | p | e/1000 | R=1.07 | R=1.10 | R=1.14 | (R=1.3 预估) | (R=1.6 预估) |
|---|---|---|---|---|---|---|---|
| top35 | 0.9585 | 36.9 | 0.843x | 0.823x | 0.798x | 0.711x | 0.590x |
| top45 | 0.9817 | 17.7 | 0.888x | 0.865x | 0.837x | 0.740x | 0.607x |
| top55 | 0.9940 | 6.0 | 0.918x | 0.894x | 0.863x | 0.759x | 0.619x |
| top60 | 0.9973 | 2.7 | 0.927x | 0.902x | 0.871x | 0.765x | 0.622x |

**形态 A′：同上但 ESCAPE 用 `lua_pcall`（C=17.427）**

| 热集 | R=1.07 | R=1.10 | R=1.14 |
|---|---|---|---|
| top35 | 0.701x | 0.687x | 0.669x |
| top45 | 0.807x | 0.787x | 0.760x |
| top55 | 0.885x | 0.864x | 0.836x |
| top60 | 0.908x | 0.888x | 0.860x |

**形态 B：慢路径混合（长度=1 冷段内联不切引擎，仅 ≥2 段 ESCAPE；e_seg=3.9/0.47/0/0）**

| 热集 | e_seg | R=1.07 | R=1.10 | R=1.14 | (R=1.3 预估) | (R=1.6 预估) |
|---|---|---|---|---|---|---|
| top35 | 3.9 | 0.926x | 0.902x | 0.872x | 0.769x | 0.630x |
| top45 | 0.47 | 0.934x | 0.909x | 0.878x | 0.772x | 0.629x |
| top55 | 0 | 0.935x | 0.910x | 0.878x | 0.770x | 0.626x |
| top60 | 0 | 0.935x | 0.910x | 0.878x | 0.770x | 0.626x |

**读法**：形态 B 把 ESCAPE 项压到 ≈0（`0.910x` 与 `1/1.10 = 0.909x` 几乎相同、`0.935x` 与 `1/1.07` 相同），说明**切换成本已彻底不是瓶颈，剩下的慢幅全部由 `R_priv` 决定**。即 `1/Rc → 1/R_priv`，天花板就是私有 VM 相对官方 VM 的耗时比。

**打平线（Rc<1 的条件）**：`R_priv < 1 − [e·C/(1000·T_o) + (1−p)] / p`

| 形态/热集 | 允许的最大 `R_priv` | 换成提速要求 |
|---|---|---|
| B / top45 | **0.980** | 私有 VM 需比官方**快 2%** |
| B / top35 | 0.824 | 快 17.6% |
| A / top45 | 0.941 | 快 5.9% |
| A / top35 | 0.832 | 快 16.8% |

即：**即便是最省的 B/top45 形态，也必须让私有 VM 反超官方 VM 2% 才能做到「不拖慢」**；而现有实测是慢 7~14%。

#### 18.11.4 裁决（实测口径，不打折）

1. **C 不是问题。** 实测 5.79 ns（`precall` 直管）/ 17.4 ns（`lua_pcall`），折 3.2 条指令；18.10 担心的 20~800 ns 场景不存在。ESCAPE 协议本身的工程量与正确性风险仍在，但**性能上不再是门槛**。
2. **`R_priv` 才是门槛，而且现状是负的。** 实测私有 VM 慢 7~14%（`0.823~0.927x`，取决于热集与形态），补全元方法/GC/CALL 帧后预估慢 30~60%（`0.59~0.77x`）。**纯 ESCAPE 与慢路径混合在现有 S 下都是净变慢**，扩大热集只能把 `0.82x` 抬到 `0.93x`，抬不过 1.00。
3. **慢路径混合仍有价值，但价值换了位置**：它把 ESCAPE 项从 `0.83x` 抬到 `0.90x`（约 +7 个百分点），代价是私有 VM 多实现 ~20 条冷 opcode 慢路径版。在「必须做这一层」的前提下它值得做；但它救不了 `R_priv`。
4. **per-proto θ 阈值**：纯 ESCAPE 用 **θ=28**（落 25~30）；慢路径混合下 e_seg 趋 0，θ 可放宽到 **100+**（只降级 `edge.lua` 那类 414 次/1000 的病态帧）。
5. **决策旋钮 = 私有 VM 能否快过官方 VM。** 官方 Lua 5.5.1 的 VM 已经用了 computed-goto 分发 + 融合 opcode（`ADDI/GETI/EQI/MMBINI…`），要反超它不是调参能解决的，得靠**私有 ISA 的独有优势：per-proto 超指令融合**（把 `GETTABUP+GETTABUP+CALL`、`MOVE+ADD+MMBIN` 这类高频序列编成一条私有指令——官方 VM 因为要保持通用字节码格式做不到）。这条路的上限**没有测过**，是唯一可能把 `R_priv` 拉到 ≤0.98 的手段。
6. **一句话裁决**：
   - 以「提速」为目标 → **明确不投**。任何形态在现有实测下都是净变慢，且天花板被 `R_priv` 锁死，与 ESCAPE 实现质量无关。
   - 以「混淆第三层」为目标 → **先花 1~2 人日做 S 探针**（超指令融合 + computed-goto 分发，只在原型上加，不碰生产），证明能否把 `R_priv` 打到 **≤0.98**。过线则 13~15 人日可投（形态 B/top45~55，θ=28~100）；不过线则这一层是用 7%~60% 的性能换「摩擦级」收益（既有裁决 已定性：dispatch 循环对能下断点的攻击者就是一张 opcode→语义对照表），**不值得**，应把预算回到 bvmp 的控制流/常量强化。
   - S 探针未出数据前，**不投 13~15 人日**。

**真机复测要求（登记）**：本节全部为 host x86-64 WSL2 数字。arm64 真机必须用同一 `run.sh` 复测后替换本表；`C/T_o` 比值预计同量级（同为「一次 C 函数调用 + 建 CI」），但绝对值与分支预测/缓存表现会不同。另：`open upvalue`/`tbc`/`stack growth` 在 ESCAPE 点的同步成本**未测**（原型私有帧无 upvalue 链），生产实现若需 `luaF_close`，须按同法补一条 M2c。

## P0 随机化三包（A 导出面收敛 / B 种子密钥通路 / C 字面量残渣，2026-12-08）

三包独立开关，**关闭态产物与基线逐字节一致**（硬基线，见各包验证）。

### B 种子密钥通路（P0-2 / P1-11 / P1-12）
- 新工具 `poc/src/seedemit.c`：`seedemit <16hex> <out.h>` 由
  `l2c_subseed(master, factor)` 派生并落生成头 `l2c_seed_gen.h`：
  `fork.protect`→32 位 key、`fork.int`→LUAC_INT、`fork.num`→LUAC_NUM
  （尾数/8192，IEEE 精确）、`fork.calls`→LUAI_MAXCCALLS(区间重校为 [6000,8000]，依据见下方「真机验证」V2-4 决议)、
  `fork.tag`→一致性短指纹。
- fork 侧：`lundump.h`/`ldump.c`/`lundump.c`/`llimits.h` 在
  `-DL2C_SEED_HDR` 下吃生成头（`#undef` 掉 CMake 传入的历史 key）；
  关闭态不 include，宏与历史值一致。
- 工具侧：`poc` `-DL2C_SEED_INC` → `moonlua`/`lua2c_core` 同头；
  `lua2c --version` 增 `seed_tag/seed_key/seed_int/seed_num/maxccalls`。
- 构建接线：`lunarcrust-build.sh`（repo + /opt 部署副本）在 `LC_SEED` 非空时
  生成头、调 `seed_consistency.sh` 断言两端一致（不等 exit 3）、把
  `-DL2C_SEED_HDR -I… -DL2C_LIT_SEED` 注入 P1/P2 CFLAGS 与 cmake
  `-DL2C_SEED_INC`；`-DLUAI_MAXCCALLS=60000` 写死改为头派生。
- 兼容修正：fork 关闭态标准头**写两遍**（历史遗留），种子态改单头
  （本头唯一、异头必拒）。关闭态字节不受影响（同参 pre/post 树 dump
  BYTE-SAME）。
- 证据：三负载 dump(A头)→load(A头) 与 5.5.1 基线一致；B 头加载 A 头 dump
  被拒 `integer format mismatch`；关闭态 dump 与改前 fork BYTE-SAME。

### C 字面量残渣（P0-3 / P0-5 / P0-7 / P0-8；P0-4 / P0-6 待接）
- `--rand-lit`（codegen）：`lua2c_init_state` 的 registry 键
  `lua2c_state_inited` → `l2c_subseed("state.inited")` 16 字母派生；
  `--pkg-name` 明文 → `l2c_subseed("pkg.name")` 单字节 XOR + 运行期还原
  （`_pkh` 静态密文，strings 不再出现包名）。
- `inline_rt.h` 宏层（`-DL2C_LIT_SEED` + 生成头）：`L2C_GUARD_HIT` /
  `vmp: oom` / `=vmp` / `[BADSTK] slot=%d tt=%d` / canary `0x4C43555A`
  全部改为可覆盖宏，默认值 = 历史原文（关闭态 token 流不变）。
- 证据：`--rand-lit` 产物中旧键/包名命中 0、`_pkh` 存在；预处理级
  关闭态 1 次命中 / 种子态 0 次命中，派生词形（`xoDlNRFHpeMl bits=…`、
  `=qWpsCBpE`、`[zokgASwrY] slot=…`、canary `0x2f67e718`）出现。
- 未接：P0-4 upvalue 名（`L2C_UPNAMES`，需 debug 垫片门控）、
  P0-6 tracefs `EVBASE`/`enable` 并入 `L2C_GS_LIST`（要同时改 codegen 池
  与 `_Static_assert` 计数，append-only 且需新增 `L2C_GS_EXT` 门控）。

### 验证与残留
- `go build ./...` + `go test ./internal/...` 全绿。
- 真机（DEVICE_A）已在设备恢复后补跑，结果见下节
  **「真机验证（V1/V2/V3，2026-12-08）」**（V1/V2/V3 逐项判定 + MAXCCALLS
  安全深度实测）；`$DEVICE_DIR` 44 个历史基准仍未动，新增产物全部在
  `$DEVICE_DIR/p0dev`。

## 18.12 私有 VM 提速上限探针（S 探针，2026-12-08，host 实测）

**目的**：§18.11.4-5 把「私有 VM 第三层」的唯一剩余未知量定成 `R_priv`（私有/官方耗时比），并指出
唯一可能反超官方的手段是**per-proto 超指令融合** + **computed-goto 分发**，但上限从未测过。
本轮把这两条在原型形状上**真做出来实测**，给 `R_priv` 的现实下界，并据此裁决投不投。

**目录/复现**：`$WORK/sprobe/`（`src/` 探针源码 + `tools/` 生成器与统计脚本 + `workloads/` 8 个负载 +
`run.sh` + `results.txt` + `table.md` + `README.md`）。一条命令复现全部数字：`./run.sh`（约 5 分钟）。
原型 `$WORK/proto/`、生产树一律**只读**（`run.sh` 打印原型 md5 自证）。

**口径（硬）**：Lua **5.5.1**（`$WORK/luac551 -v`/`lua551 -v` 自证）；`gcc -O2`，与
`proto/Makefile` 同 flags，**未用 -O3**，未加 `-fno-gcse`/`-fno-crossjumping`；官方 VM 与 4 个私有变体
**在同一个二进制、同一组 flags** 下编译（E2/E3 差异不含编译器因素）；`CLOCK_MONOTONIC`，
每项 **21 次**、**3 个独立进程**、同进程内**交替**（抗频率漂移），报 min/med/max 与**跨轮中位数**；
每个负载在每个引擎上**逐字节比对结果**（字符串额外比长度）；计时统一 `setarch -R`（关 ASLR，
原因见 18.12.6-A）。

**五个引擎**：`official(fork551)` / `priv-switch/plain` / `priv-cg/plain`（E2）/ `priv-switch/fuse`（E3）/
`priv-cg/fuse`（E4 = E2+E3）。`R_priv = 私有耗时 / 官方耗时`。

### 18.12.1 E1：基线复现——**能复现，但 §17.5 的口径少算了三处检查**

`base/` = `$WORK/proto` 原样；`base_min/` = 仅去掉热循环里三处**每指令级**开销，其余一字不改：

| 变体 | 私有 min（3 轮） | 官方 min（3 轮） | `R_priv`(min) |
|---|---|---|---|
| `base`（原样） | 93.5 / 95.2 / 93.9 ms | 63.2 / 62.3 / 63.3 ms | **1.48 / 1.53 / 1.48** |
| `base_min`（去三处检查） | 66.1 / 66.8 / 66.0 ms | 63.6 / 65.7 / 64.6 ms | **1.04 / 1.02 / 1.02** |

三处检查（`pvm_vm.c` 主循环）：① `pc < 0 || pc >= pp->ncode`；② `if (cap > 0 && ++fetched > cap)`
（**每指令一次读-改-写**）；③ `if (stats != NULL) { stats->fetched++; ... }`。合计 **+41% 耗时**。

所以 §17.5 的 `1.07~1.14` 能复现（本轮 **1.02~1.04**，略好），但**前提是这三条不在热路径上**；
`pvm_vm.c` 在 §17.5 之后被 §17.9 的元方法扩容改过（mtime 22:09 > 最后一次基线 bench 19:09），
今天直接跑原样二进制是 1.45~1.50。两个排除性实验（`base17`/`base18`，见 README §4）证明
**不是**元方法扩容的锅、也**不是**槽置换间接寻址的锅（`perm[r]=r` 与置换版 86.0 vs 86.2 ms，无差异）。

> 附带结论（对生产形态有用）：**寄存器/常量槽置换这两项混淆几乎免费**，别再把它算进性能预算。

### 18.12.2 E2：computed goto——**官方本来就是 computed goto，这项只能追平**

**关键事实（先读这条）**：官方 fork551 **已经**在用 computed goto。
`lvm.c:40-44` 在 `__GNUC__` 下把 `LUA_USE_JUMPTABLE` 定义成 1，`lvm.c:1230` 处 `#include "ljumptab.h"`，
那里 `#define vmdispatch(x) goto *disptab[x];`。实测自证：`gcc -E lvm.c | grep -c 'goto \*'` = **80**
（每个 opcode 一个标签地址）；`-DLUA_USE_JUMPTABLE=0` 时 = 0。
**因此 E2 最乐观也只能追平，不可能反超官方**——这与 §18.10/18.11 的定性一致，现在是硬证据。

但原型用的是**朴素 switch**，这在 E2 之前让私有 VM 白吃了一大截：把 `switch` 换成 computed goto
（case 体**逐字相同**——两版共用同一份 `pvm_body_base.h`/`pvm_body_ext.h`，只换分发机制），
全部 8 个负载一致变快：

| 负载 | base(switch) → cg | 变化 |
|---|---|---|
| w0（纯算术） | 1.168 → **1.044** | −12% |
| wb（分支） | 1.119 → **0.932** | −19% |
| wmod（MMBIN-heavy） | 1.273 → **0.997** | −28% |
| wtab2（表+GETTABUP） | 1.329 → **1.135** | −19% |
| wcall（全局调用） | 1.262 → **1.158** | −10% |
| wself（方法调用） | 1.333 → **1.224** | −11% |
| wtab（表字段） | 1.228 → 1.244 | 持平（布局噪声） |
| wstr（拼接） | 1.839 → 1.858 | 持平（瓶颈在 CONCAT 语义，不在分发） |
| **算术/分支三类均值** | **1.187 → 0.991** | **−20%** |
| **表/调用四类均值** | **1.288 → 1.190** | **−9.8%** |

**这一条修正了 §17.5 的定性**：`1.07~1.14` 是「switch 版私有 VM vs computed-goto 版官方 VM」，
比较本身不公平。换成同分发机制后，**纯算术路径是 0.93~1.04（打平甚至略快）**，
差距全部落在表/调用/拼接的**语义实现质量**上，不在分发。

### 18.12.3 E3：超指令融合——命中率 18.70%，但墙钟只换回 2~4%

**需求面（真实语料 n-gram）**：`$WORK/luac551 -l -p` 扫 语料目录下全部 `.lua`
（119 个文件，可编译 116，**568 个 proto，14893 条官方指令 / 14299 条私有指令**）。
统计在**私有视图**（按 §17.3 丢弃 MMBIN*）上做，因为那才是被融合的指令流；边界规则与转译器逐条对齐
（不跨跳转目标 / proto 首条 / `LFALSESKIP` 的落点不算 / `EXTRAARG` 不作候选）。

**top 30 2-gram（priv 视图，窗口 12596）**

| sequence | count | share | | sequence | count | share |
|---|---|---|---|---|---|---|
| GETTABUP+GETFIELD | 632 | 5.02% | | CALL+MOVE | 315 | 2.50% |
| MOVE+CALL | 532 | 4.22% | | CALL+CALL | 290 | 2.30% |
| MOVE+LOADK | 493 | 3.91% | | GETTABUP+MOVE | 279 | 2.21% |
| CALL+GETTABUP | 448 | 3.56% | | GETFIELD+MOVE | 249 | 1.98% |
| LOADI+LOADI | 420 | 3.33% | | LOADK+MOVE | 246 | 1.95% |
| LOADK+CALL | 412 | 3.27% | | CONCAT+CALL | 201 | 1.60% |
| GETTABUP+LOADK | 368 | 2.92% | | CALL+CONCAT | 199 | 1.58% |
| LOADK+GETTABUP | 336 | 2.67% | | RETURN1+RETURN0 | 195 | 1.55% |
| LOADI+CALL | 180 | 1.43% | | GETFIELD+CALL | 172 | 1.37% |
| GETTABUP+GETTABUP | 156 | 1.24% | | LEN+ADDI | 143 | 1.14% |
| MOVE+LOADI | 120 | 0.95% | | CLOSURE+CALL | 118 | 0.94% |
| TEST+JMP | 114 | 0.91% | | EQK+JMP | 110 | 0.87% |
| GETFIELD+GETFIELD | 104 | 0.83% | | CALL+LOADK | 99 | 0.79% |
| CALL+RETURN | 95 | 0.75% | | LOADI+FORPREP | 94 | 0.75% |
| SETFIELD+SETFIELD | 87 | 0.69% | | LOADK+LOADK | 87 | 0.69% |

**top 30 3-gram（priv 视图，窗口 11283）**

| sequence | count | share | | sequence | count | share |
|---|---|---|---|---|---|---|
| GETTABUP+GETFIELD+MOVE | 245 | 2.17% | | GETTABUP+LOADK+GETTABUP | 131 | 1.16% |
| LOADI+LOADI+LOADI | 239 | 2.12% | | MOVE+LOADK+MOVE | 125 | 1.11% |
| CALL+MOVE+LOADK | 232 | 2.06% | | GETTABUP+LOADK+CALL | 124 | 1.10% |
| GETTABUP+MOVE+CALL | 217 | 1.92% | | LOADK+GETTABUP+MOVE | 115 | 1.02% |
| CALL+GETTABUP+LOADK | 209 | 1.85% | | LOADK+GETTABUP+GETFIELD | 110 | 0.97% |
| CALL+CONCAT+CALL | 147 | 1.30% | | MOVE+LOADK+GETTABUP | 107 | 0.95% |
| CALL+GETTABUP+GETFIELD | 146 | 1.29% | | GETFIELD+MOVE+CALL | 105 | 0.93% |
| MOVE+LOADK+CALL | 137 | 1.21% | | GETTABUP+GETTABUP+GETFIELD | 104 | 0.92% |
| GETTABUP+GETFIELD+CALL | 102 | 0.90% | | CONCAT+CALL+GETTABUP | 98 | 0.87% |
| MOVE+CALL+CALL | 97 | 0.86% | | GETFIELD+MOVE+LOADK | 87 | 0.77% |
| GETTABUP+GETFIELD+LOADK | 81 | 0.72% | | LOADK+MOVE+LOADK | 77 | 0.68% |
| LOADK+MOVE+CALL | 72 | 0.64% | | CALL+CALL+GETTABUP | 72 | 0.64% |
| LOADK+CALL+MOVE | 72 | 0.64% | | CALL+LOADK+GETTABUP | 69 | 0.61% |
| MOVE+CALL+MOVE | 68 | 0.60% | | GETTABUP+LOADK+MOVE | 67 | 0.59% |
| MOVE+CALL+CONCAT | 67 | 0.59% | | MOVE+CALL+GETTABUP | 67 | 0.59% |

（raw 视图同表见 `results.txt` §3a；语料的 opcode 分布与 §18.10 完全一致：CALL 15.11%、
GETTABUP 11.23%、MOVE 9.41%、LOADK 9.39%、LOADI 6.61%、GETFIELD 5.88%。）

**实现方式（关键设计）**：融合指令**不使用自己的字段**，而是把紧随的 1~2 个原始指令字读出来依次执行，
pc 推过它们。于是转译器 pass3 是**纯 opcode 字节改写**（不改编码、不改跳转目标），语义纪律容易论证：
依次执行、寄存器副作用一条不少、pc 语义逐位一致、被吞字反汇编可见（`sprobe dump`）。

**最终融合集（12 条，默认启用）与静态命中率**

| 融合 | hits | 省 dispatch | 占比 |
|---|---|---|---|
| MOVE+CALL | 519 | 519 | 3.63% |
| GETTABUP+GETFIELD | 436 | 436 | 3.05% |
| GETTABUP+LOADK | 366 | 366 | 2.56% |
| MOVE+LOADK | 229 | 229 | 1.60% |
| CALL+MOVE | 160 | 160 | 1.12% |
| LOADK+CALL | 152 | 152 | 1.06% |
| GETTABUP+GETTABUP | 147 | 147 | 1.03% |
| MOVE+LOADK+CALL | 137 | 274 | 1.92% |
| CALL+CALL | 115 | 115 | 0.80% |
| GETTABUP+GETFIELD+CALL | 93 | 186 | 1.30% |
| GETFIELD+CALL | 79 | 79 | 0.55% |
| ADDI+JMP | 11 | 11 | 0.08% |
| **合计** | — | **2674** | **18.70%** |

即：**语料里 18.70% 的 dispatch 可以被消灭**（融合指令占发射流 21.0%），
每条融合指令省 1 次（三合一的省 2 次）。

**动态命中率**（`sprobe_stat`，instrumented 版）：w0 省 25% dispatch、wtab 25%、**wtab2 50%**、
wb 23.5%、wcall/wself/wmod 同量级。

**但墙钟只换回 2~4%。实测三条硬结论**：

1. **wtab2（环内 `GETTABUP+GETFIELD`，语料 top1 序列）动态 dispatch 砍掉 50%，
   墙钟只从 1.135 变 1.114（−2%）**。这条最说明问题：**在本私有 VM 里 dispatch 只占单指令成本的
   极小一头**（约 4%），省 dispatch 换不回时间；成本在每条指令的语义实现上
   （TValue 16B 拷贝进出 4KB 私有帧、`pp->perm[]` 与 `pp->kmap[]` 两次依赖加载、表/调用慢路径）。
2. **`CMP+JMP` 族融合是净损失，默认关闭**。本 ISA 的条件跳转语义是「`cond != k` → `pc++` 跳过 JMP 字」，
   所以 JMP 在热路径上**本来就不被 fetch**——CMP 与 JMP 已经是 1 次 dispatch。
   融合它 = 省 0 次 dispatch + 多一次 w2 读取与校验。实测（w0，3 轮）：**1.050/1.023/1.014 → 1.779/1.764/1.747**，
   净损失 **~75%**。这条反直觉但硬（`-DPVM_FUSE_CMPJMP` 可复现）。
3. 单条 `ADDI+JMP` 融合在 w0 上收益 ≈ 0（1.044 → 1.035，噪声内）；在 wtab 上却给出 1.244→1.048，
   **两者只差一次 dispatch 却差 16 个百分点 → 该差异是代码布局噪声，不是融合收益**
   （见 18.12.6-A）。所以 E3 的逐负载数字只能当上界看，整体取"每融合一条 ≈ 0.5~2%"。

### 18.12.4 主表（跨 3 轮中位数；括号 = 跨轮 min–max）

| 负载 | 官方 | 私有base(switch) | 私有+E2(cg) | 私有+E3(fuse) | 私有+E2+E3 |
|---|---|---|---|---|---|
| w0 纯算术 | 63.2 ms / 1.000 | 73.8 / 1.168<br><sub>73.4–74.0</sub> | 65.5 / **1.044**<br><sub>65.5–66.0</sub> | 67.3 / 1.072 | 64.9 / **1.035**<br><sub>64.9–65.4</sub> |
| wb 分支 | 22.7 / 1.000 | 25.3 / 1.119 | 21.1 / **0.932**<br><sub>21.0–21.4</sub> | 22.5 / 0.991 | 20.0 / **0.881**<br><sub>19.9–20.1</sub> |
| wtab 表字段 | 26.6 / 1.000 | 32.6 / 1.228 | 33.3 / 1.244 | 28.9 / 1.087 | 28.0 / **1.048**<br><sub>27.1–28.1</sub> |
| wtab2 环内 GETTABUP+GETFIELD | 36.8 / 1.000 | 49.6 / 1.329 | 42.5 / 1.135 | 43.0 / 1.149 | 41.5 / **1.114**<br><sub>39.5–43.0</sub> |
| wcall 全局调用 | 37.8 / 1.000 | 48.0 / 1.262 | 44.3 / 1.158 | 44.7 / 1.171 | 44.2 / **1.163**<br><sub>44.0–44.7</sub> |
| wself 方法调用 | 38.2 / 1.000 | 51.0 / 1.333 | 46.7 / 1.224 | 46.9 / 1.228 | 45.9 / **1.202**<br><sub>45.7–46.3</sub> |
| wmod MMBIN-heavy | 19.7 / 1.000 | 25.0 / 1.273 | 19.6 / **0.997** | 20.4 / 1.036 | 18.8 / **0.964**<br><sub>18.7–19.0</sub> |
| wstr 拼接 | 12.1 / 1.000 | 22.2 / 1.839 | 22.5 / 1.858 | 22.4 / 1.853 | 22.1 / **1.834** |
| **算术/分支均值** | — | 1.187 | **0.991** | 1.033 | **0.960** |
| **表/调用均值** | — | 1.288 | 1.190 | 1.159 | **1.132** |
| **8 负载均值** | — | 1.319 | 1.199 | 1.198 | **1.155** |

### 18.12.5 E4：组合与上限（现实可达的 `R_priv` 下界）

- **单负载最好**：`0.881`（wb，算术+分支）。
- **最有利类别均值**（算术/分支三类）：**0.960**。
- **按语料指令分布加权**（CALL 15.7% + GETTABUP 11.7% + MOVE/LOADK/GETFIELD…，即"表/调用"为主）：
  **1.132**；8 负载等权 **1.155**。
- **现实可达下界取 1.03~1.16，中心值 ≈ 1.13。**

而且这是**乐观侧**的下界：CALL 目前一律 ESCAPE 到官方（被调体跑官方 VM），
CLOSURE / 写表 / for 循环 / GC 屏障 / 私有 CALL 帧**全部没实现**（仓库真实 `.lua` 因为这些，
只能做静态命中率，跑不起来）。§17.5 预估补全后落 1.3~1.6，方向与本轮一致。

**再往上要什么（粗估收益 + 工作量，均为本探针口径外推）**

| 手段 | 粗估收益 | 工作量 |
|---|---|---|
| 类型特化快路径：整数/浮点直存帧槽，免 TValue 16B 拷贝；热槽常驻寄存器 | +8~15%（算术）/ +3~6%（表调用） | 12~20 人日 |
| CONCAT（及表慢路径）语义对齐官方：去掉逐操作数 `__concat` 前置扫描与搬栈 | wstr 1.83 → ~1.05（+70%） | 2~3 人日 |
| 常量槽去 `kmap` 间接 + 指令流顺序预取 | +1~3% | 1~2 人日 |
| 融合加深（4~5 条一融）+ **profile 驱动**选型（代替静态 n-gram） | 18.7% 基础上再 +3~6% dispatch，按本轮换算 ≈ **+1~2% 墙钟** | 5~8 人日 |
| 私有 CALL 帧（现在是 ESCAPE，属最乐观假设） | **负收益 −5~15%**（§17.5 的 1.3~1.6 主要就是这块） | 5~7 人日 |
| 寄存器/常量槽置换（混淆项） | **实测 0**（86.0 vs 86.2 ms） | 0 |

把全部正收益项加满（≈ +13~24%，乐观叠乘 ≈ **1.13 → 0.91~1.00**）需要 **20~33 人日**，
且**尚未支付**补全语义的代价（CLOSURE/写表/for/GC 屏障/私有 CALL 帧，按 §17.6 是 13~15 人日、
按 §17.5 会把比值推到 1.3~1.6）。**做完这些才可能碰到 0.98，且大概率摸不到。**

### 18.12.6 噪声与两个必须知道的现象

**A. 地址布局二分态（±2×，只在私有融合路径上）**：同一二进制、同一指令流，30 个独立进程里
27 个 w0 `cg/fuse` 落在 64–66 ms，**3 个落在 124–125 ms（≈1.9×）**；官方引擎无此现象。
关 ASLR（`setarch -R`）固定到快态。含义有两条：① 本报告所有计时都关 ASLR 且取跨轮中位数；
② **这本身是工程风险**——融合后的沿序解释器热循环对代码地址极敏感，生产形态不做节区固定/对齐
就会随机出现 ~2× 慢实例，而 `R_priv` 已经是 1.13。

**B. 构建间布局噪声 ±6~11%**：同源码同 flags，三次构建的私有 VM 在 w0 上是 86 / 91 / 96 ms。
所以 `1.07` 与 `1.10` 这种量级的差别单机单次不可分辨；判定必须看 ≥3 轮中位数 + 跨类均值。

### 18.12.7 判定（实测口径，不打折）

判定门槛（§18.11.3 已算好）：`R_priv ≤ 0.980` 才算「不拖慢」；`≤ 0.92` 才进 10% 混合红线。

| 门槛 | 本轮实测 | 结论 |
|---|---|---|
| `R_priv ≤ 0.980`（不拖慢） | 现实下界 **1.03~1.16，中心 1.13** | **没过** |
| `R_priv ≤ 0.92`（混合红线） | 同上，差 20%+ | **远没过** |
| 最好单负载 | 0.881（纯算术+分支） | 个别负载过，整体不过 |

**卡在哪（二分）**：**不是 dispatch 追不平，是语义开销压不住。**
- dispatch 这一侧已经追平甚至占优：E2 之后算术类 `0.991`，比官方快；
  `wtab2` 动态 dispatch 砍 50% 只换回 2% 墙钟，说明 dispatch 权重仅约 4%。
- 语义这一侧全线落后：表（1.13~1.24）、方法调用（1.20~1.22）、拼接（1.83）。
  根因是每条私有指令都要把 TValue 搬进/搬出 4KB 私有帧、经 `perm[]`/`kmap[]` 两次依赖加载，
  而官方 VM 的寄存器就是 `L` 栈上的 `StkPtr` 直址。

**裁决：明确不投。**
- 以「提速」为目标：任何形态都是净变慢（混合代码 +13~16%），且天花板被语义实现质量锁死，
  与融合/ESCAPE 做得怎么样无关。
- 以「混淆第三层」为目标：要付的代价是 **+13~16%（混合代码）**，最坏（字符串/拼接密集）+83%；
  若坚持补全语义做成生产形态，按 §17.5 口径是 **+30~60%**。这不是"摩擦级"代价，
  而 13~15 人日买到的仍然是一张「能下断点就能读的 opcode→语义对照表」（既有裁决 已定性）。
- **本轮唯一可回收的资产**（与第三层不绑定，建议单独评估，各 0~3 人日）：
  ① 官方本来就是 computed goto（别再指望分发反超）；② 槽置换混淆近零成本（可放心保留/加强）；
  ③ `CMP+JMP` 这类"看起来该融合"的序列在本 ISA 里本来免费，融合反而是 −75% 的坑，值得写进设计红线；
  ④ 私有解释器热循环存在 ±2× 地址布局二分态，任何后续微基准都必须关 ASLR 报告。

**预算建议**：把原计划的 13~15 人日**退回 bvmp 的控制流/常量强化**（既有裁决 的结论不变）。

### 18.12.8 本轮未覆盖 / 已知限制（登记）

1. **CALL 一律 ESCAPE 到官方**（被调体跑官方 VM）→ call-heavy 的 `R_priv` 偏乐观；私有 CALL 帧未实现。
2. 无 CLOSURE/upvalue 捕获、无写表（NEWTABLE/SETFIELD/SETTABUP）、无 for 循环（FORPREP/FORLOOP）、
   无 GC 屏障 → **仓库真实 `.lua` 只能做静态命中率，不能动态跑**（动态只用 8 个按 n-gram 形状手写的负载）。
   覆盖度的硬数字（`tools/coverage.py`）：私有 VM 覆盖语料 **80.03%** 的指令，
   **91%（108/119）的 `.lua` 文件至少含 1 条未覆盖 opcode**；未覆盖 top：
   CLOSURE 3.16%、GETUPVAL 2.75%、NEWTABLE 1.76%、EXTRAARG 1.76%、SETFIELD 1.69%、LEN 1.32%、
   SETTABLE 1.16%、EQK 0.77%、FORPREP/FORLOOP 各 0.71%——与 §17.6 的 13~15 人日清单一致。
3. 静态均权、无 profile：真实程序权重更偏 CALL/GETTABUP，即更接近"表/调用"那一列（1.13）。
4. `wstr` 1.83 是原型 `CONCAT` 自带缺陷（逐操作数查 `__concat` 的前置循环 + 搬栈），非融合问题，未修。
5. host x86-64 WSL2 单机；arm64 真机需用同一 `run.sh` 复测替换本表。
6. 融合指令的错误行号取首条私有 pc（`pc-1`），未做 `debug.getinfo` 级逐指令验证（融合不跨基本块，差 ≤1 行）。
7. `SETTABLE/GETI/FOR*` 等未纳入融合候选：不是不能融，而是探针 VM 尚未实现其语义（见第 2 条）。

---

## P0 残项（P0-4 UPNAMES / P0-6 GS 池 EXT，2026-12-08）

承 `## P0 随机化三包` 的 C 节「未接」两条，本轮补完。两包各自**独立开关、默认关闭**；
关闭态与改动前**逐字节相同**（硬基线，证据见每节）。**fork 零改动**（`jni/lua`
全树 sha256 前后不变：`a7def6ef…e3fb06`；`luac_fork551` 同参数 dump 4 载荷 `cmp` 全 0）。

### P0-4 upvalue 调试名残渣（`--rand-upnames`）

- **问题**：`Proto.upvalues[i].name` 保留源码变量名（`self`/`MODULE`/`cfg`/`ctx`/`opts`…），
  经 AOT 的 `L2C_UPNAMES` 名池与 `luaU_dump(strip=0)` 的 blob 落进二进制字符串表 ——
  `strings` 直出「这个闭包捕获了什么」。
- **做法**：名字改写为 per-master KDF 派生词形：`l2c_subseed(obf_seed,"lit.upname")` 再混入
  `(proto id, 槽位) → obf_mix`，输出 5~9 字节辅/元音交替小写标识符（`turoxix`/`cotikum`/
  `pecakaju`…）。**数量与顺序不变**，只换名字字节；undump 侧 `sizeupvalues` 只跟数量走，
  与名字字节无关，装载语义零影响。
- **两条落地点**（同源派生，同 proto 同槽必同名）：
  1. AOT：`L2C_UPNAMES[]` 发射循环按 `ctx->rand_upnames` 换词形；
  2. dump：`dump_proto_bytes` 在 `luaU_dump` 前后做子树换名/还原
     （`l2c_upname_dump_swap`，新 TString 挂 Lua 栈保活、还原后弹栈；`strip=1`
     即 `--dump-strip` 时不介入 —— 本来就不写名字）。
- **保留项**：`_ENV` 与空名**恒不换**。`_ENV` 是 `l2c_find_env` 的语义锚（`setfenv`/
  `getfenv` 靠名字定位环境槽），也是通用无信息名；换掉会把 `setfenv` 链路弄坏。
- **门控（构建期硬失败）**：`--rand-upnames` + `--debug-shim` → **exit 5**，stderr 打印原因
  （`debug.getinfo/getupvalue` 会把派生假名当真实名返回，业务按名依赖会静默出错）。
  单跑 `--debug-shim` 不受影响（rc=0，`L2C_SRC_POOL` 照发）。
- **关闭态字节不变量**：
  - 生成产物：4 载荷 × 7 组参数（`A0` 裸、`A1 --obf-const --rand-lit`、
    `A2 --guard-hook --guard-emulator --guard-div`、`A2s …--gs-shuffle`、
    `A3/A4 vmp+dump`、`A5 guard+vmp`）共 **52 个 .c/.h/.lmap，逐文件 md5 相同**（diff=0）；
  - 编译产物：同一编译命令（各自 src 树）编出的 runner **二进制 md5 相同**
    （`edge_A0`/`edge_A2`/`edge_A2s` 三对）；
  - `strings` 输出逐行相同（5878 / 5935 / 5927 行）。
- **开态残渣**（edge+upnames 双载荷，种子 `0123456789abcdef`）：
  - `L2C_UPNAMES` 池 29 条：`_ENV` 13 条原样，其余 15 条全为派生词形；
    真实名（`self cfg state cache handler base out n i handled tail …`）池内命中 **13 → 0**；
  - 编译后二进制 `strings`：`cache`/`handler`/`handled` 命中 **1 → 0**，
    派生词形 `turoxix`/`cotikum`/`wadenela`/`pecakaju` 各命中 1；
  - vmp dump blob（`--vmp-cold 3,5,7`，strip=0）：blob 长度随 `--rand-upnames`
    变化（`P5_VMP` 218→231、`P7_VMP` 101→108、`P3_VMP` 不变 = 其子树无具名
    upvalue），差值与子树内 upvalue 名长差逐 proto 对齐（`P7`: `n`→`wadenela` = +7；
    `P5` 子树 6+4+3 = +13）；`--dump-strip`（strip=1）时两侧长度完全相同（154/170/71）
    —— 名字本就不落盘的路径零干预。dump 明文被两层壳盖住（VMP `P%d_VMP_KEY` XOR +
    fork `protect_byte` 串保护），名字字节不可直接 grep，故用长度账 + 关闭态
    blob 逐字节相同来证「只改了名字」；
  - A→A 语义：同一 runner 跑基线/开态，输出逐字节相同（去 `elapsed:` 计时行）。
- **残留（登记）**：①载荷自身的字符串常量（`"MODULE=nil"`/`"tail"`/`"up"`）与
  `codegen.c` 的全局变量类型表（`"self"` 等，属另一功能）仍在 strings 里，**不属**
  upvalue 名残渣；②`debug.getupvalue` 名（AOT cell 垫片恒装）在开态返回派生名，
  业务按名依赖需自行确认（这正是门控只拦 `--debug-shim` 的由来）；③dump 路径的
  **局部变量名（locvars）** 未处理（只换了 upvalue 名），登记待接。

### P0-6 tracefs 字面量并入 guard 串池（`--gs-ext`）

- **问题**：`guard_div`/anti_hook 的 tracefs 探针使能检查里还有三段明文常量没进池：
  `EVBASE[2]` = `/sys/kernel/tracing/events/`、`/sys/kernel/debug/tracing/events/`，
  以及拼在尾部的 `"enable"` —— `strings` 一搜就知道在探 tracefs。
- **做法**：`inline_rt.h` 新增 `L2C_GS_LIST_EXT`（**排在 `L2C_GS_LIST_GD` 之后的池尾**，
  严格 append-only：`L2C_GS_ALL = LIST → GD → EXT`，任何开关组合下**既有 enum 序号不变**）；
  3 条新条目 `L2C_GS_EVBASE_A` / `L2C_GS_EVBASE_B` / `L2C_GS_ENABLE`。
  两处使用点（历史实现 `l2c_scan_hook` 与 `guard_div` 变体 `l2c_hook_stage_tracefs`）
  改为 `l2c_gs(...)` 取池，`#else` 分支保留原 `static const char *EVBASE[2]` 与
  `"enable"` 字面量（关闭态预处理 token 流逐字节一致）。开态用**局部**
  `const char *const EVBASE[2]`（不是 `static`）：`--gs-shuffle` 的 `l2c_gs` 是 8 槽
  轮转缓冲，`static` 初始化只跑一次会把轮转槽指针钉死。
- **生成端**：`codegen.c` 新增 `l2c_gs_src_ext[]` 尾段 + 三段映射宏 `L2C_GSSRC(i)`；
  池长 `n = nbase(67) + ngd(6) + next(3)`，`_Static_assert(L2C_GS_COUNT == n)` 随 n 自动追平
  （编译通过即证）；`--gs-ext` 时在 `emit_includes2` 里对 driver **与每个 TU** 发射
  `#define L2C_GS_EXT 1`（与 `L2C_GUARD_DIV` 同款时序/同款多 CU 一致性）。
- **无 guard pass 也发池**：`--gs-ext` 单独开时 `emit_guard_pool` 照跑 —— 否则
  `L2C_GS_EXT` 下 EVBASE 引用 `l2c_gs` 只有声明没有定义（链接失败）。已实测
  `--gs-ext` 裸开可编可跑。
- **顺手修掉一个既有 bug**：`--gs-shuffle --guard-div` 同开时 `l2c_gs_len[]` 发射用的是
  `l2c_gs_src[i]`（base 数组）→ `i` 越界读，**pristine 工具直接段错误（rc=139）**。
  现改用三段宏 `L2C_GSSRC(i)`；该组合本轮起可用（`--gs-shuffle --guard-div --gs-ext`
  三开实测 rc=0、可编可跑）。该组合历史上不产出任何产物，**无既有字节可保**。
- **关闭态字节不变量**：池内容/条数/编码公式不变 → 上述 52 个产物 md5 全等、编译产物
  md5 全等、`strings` 逐行全等（同 P0-4 证据）。
- **开态残渣**：编译后二进制 `strings` 中 `enable` / `tracing` / `tracing/events`
  命中 **1 → 0**（`gs-shuffle`/`guard-div`/`--rand-upnames` 组合同时开也为 0）。
- **池解码校验**（`decode_pool2.py`：从生成产物抽池字节 + `l2c_gs_off/len` 表，
  用 `BASE[0]` 自校正 `(encv, key)` 后逐 id 解码）：
  - `gd+ext`、`shuffle+ext`、`shuffle+gd+ext`、`ext` 无 guard、`gd` 无 ext 五种配置
    **`full-table decode == 源表` 全 YES**（既有 73 条序号语义不变）；
  - EXT 尾段解出 `['/sys/kernel/tracing/events/', '/sys/kernel/debug/tracing/events/',
    'enable']`，与源表逐字节相同；
  - 自校正出的 key 与生成端注释里的 `key=0x93` 一致，`encv` 随 `--guard-div` 变体
    （0/1）自动校准 —— 编码变体没被破解，解出来的串是原文。
- **语义**：`A2`（关）/`A2 --gs-ext`/`A2s --gs-ext`/`both`（+`--rand-upnames`）四组
  runner 输出逐字节相同（去计时行）。

### 本轮验证口径

- 关闭态硬基线：52 个生成产物 md5 全等；3 对编译产物 md5 全等；`strings` 逐行全等。
- 开态：名池残渣 13→0（P0-4）、池尾 3 条 tracefs 明文 1→0（P0-6）；
  两包 A→A 运行输出与基线逐字节一致。
- 门控：`--debug-shim --rand-upnames` → exit 5（贴因），`--debug-shim` 单开 rc=0。
- `go build ./...` 绿；`go clean -testcache && go test ./internal/...` 全绿。
- 工具树：工具树同步到 `lua2c/src`，`diff -rq` 空；
  改动文件各留 `.bak_p0res_20261208`（`$WORK/p0res/bak/` 与 `lua2c/src.bak_p0res_20261208/`）。

### 未覆盖 / 已知限制

1. **真机未验**：`adb devices` 无设备，`$DEVICE_DIR` 44 个历史基准未动；
   设备恢复后需补：开态产物真机 A→A、`strings`、guard 命中路径（tracefs 使能检查）实跑。
2. **P0-4 与 debug 垫片不可共存**（设计约束，非缺陷）：二者同开构建期 exit 5。
3. **dump 路径 locvars 名未覆盖**：`--keep-dump-debug`/`strip=0` 的局部变量名仍是明文。
4. AOT 侧 `debug.getupvalue` 仍返回（派生后的）名字，`debug.getlocal` 名不受影响
   （AOT 不发射局部变量名表）。
5. `L2C_GS_EXT` 目前只收 tracefs 三条；其余 guard 明文常量已在既有多包里，
   新增同类常量需继续 append-only 并在 `codegen.c` 尾段与 `inline_rt.h` 同时加条目。

## P1-A（P1-9 K-index 置换 / P1-13 错误消息白名单，2026-12-08）

承 `## P0 随机化三包` 之后的 P1 残项。两项都**独立开关、默认关闭**；关闭态与改动前
**逐字节相同**（36 个生成产物 + 4 个 luac dump 全 `cmp`=0，证据见每节）。构建口径：
`poc/CMakeLists.txt` + `-DLUA_SRC=jni/lua`，
`lua2c --version` 自证 `protect_flags=0x03 / protect_key=0x89abcdef`（不变）。

### P1-9 kidx：kstream 索引置换（`--bvmp=…,kidx`）

- **问题**：kstream 密钥流按 per-proto 预计算表 `Proto.bvmp_ks` 存放，取用按指令序号
  线性索引 —— 「表第 i 项 = 第 i 条指令的密钥」本身就是可对齐的指纹：逆出一张表就能
  按 pc 直接铺开。
- **做法**（三点落地）：
  1. `fork_bvmp.h` 新增 `L2C_FS_KPRM(salt, n, m)`：per-proto pc 域置换（Fisher-Yates，
     流源 `salt ^ 0xB7E151628AED2A6BULL*(i+1)`；**域分离常数独立于 PERM/AXA/JKEY/JSK/KCST**，
     同 salt 必得不同流 —— 否则索引置换与 opcode 置换相关）。dump/load 两端同一函数。
  2. 存储端（`lundump.c`）：kidx 位在时 `ks_stored[m[pc]] = AXA(salt,pc) ^ omask`，
     即**存储槽 m[pc] 持有第 pc 条指令的密钥**；关闭态走原线性循环（逐字节不变）。
  3. 取用端：`L2C_FS_DECODE`（yield 恢复/ldebug 慢路径）与 `bvmp_ent` 构建（ent 低 32 =
     `ks_stored[kperm[ei]]`）都走反查；`Proto` 新增 `bvmp_kperm`（sizecode×4B，**不进 dump**），
     `lfunc.c` 初始化/释放补齐。
- **门控**：`custom_version` **bit6**（bit0..5 已占，bit6..7 原「保留」）——
  `L2C_BVMP_V_KIDX`，同时进 `KNOWN`/`IMPL`；未知位仍走 `unsupported bvmp version` 拒绝路径。
  构建期硬失败：`--bvmp=isa,kidx`（缺 kstream）→ **exit 1**（kidx 作用于 kstream 表索引，
  不静默产生「有置换位无表」的坏组合）。salt 在 kidx 构建时再掺
  `l2c_subseed(seed,"vmp.kidx")`（沿用 seedkdf 体系；kidx 关闭时不掺，关闭态零影响）。
- **验证**：
  - 关闭态 BYTE_SAME：12 组参数（3 载荷 × 裸/`obf-const+rand-lit`/bvmp 五特性/guard 组）
    × 3 文件 = **36 个产物 `cmp`=0**；`luac` fork 树 dump 4 载荷 `cmp`=0。
  - 存储序确实被打乱（`-DL2C_KIDX_DIAG` 验证构建，非默认构建）：
    关态 `perm=off linear_hold=7/7`（线性）；开态 `perm=on linear_hold=1/7`，
    且 `pc→m` 映射（0→5,1→1,2→4,3→2,4→6,5→3）每条 `ks[m]==raw` 全 OK。
  - 开态语义：`boundary_poc`/`min_ctx` 与关态 bvmp 产物输出**逐字节一致**（boundary 仅
    `DBGINFO` 表地址与计时行归一化差异）；`edge` 在 host gcc 的 bvmp-AOT 链路上
    **关态同样 `rc=3`**（`edge.lua:76 attempt to perform arithmetic on a function value`，
    与 kidx 无关的既有缺陷），开态错误串与关态完全相同 → 语义一致。
  - 异版本拒载：用改前 fork 树编的 lib（`IMPL` 无 KIDX 位）加载 kidx 产物 →
    `rc=3`、`unsupported bvmp version (103)`（103=0x67=0x40|0x27，`0x67 & ~0x27`=0x40）；
    同旧 lib 加载关态 bvmp 产物 `rc=0`（前向兼容）。
  - **ent 自证断言（防半改）**：kidx 开时，载入端用闭式 `AXA(salt,pc)^omask`（**不经 ks
    存储表**）重建每条指令的解码视角，与 ent 表逐条比对（低 32 密钥 + 高 32 逆映射 opcode），
    不一致 → `bvmp kidx ent self-check failed (pc)`（新消息槽 `L2C_FS_MSG_KIDX`，forkscrub
    MsgSlot 尾部追加，既有 4 槽编号不变）→ 载入失败。**负向实测**：把 ent 构建的反查
    `kperm[ei]` 临时改为直取 `ei`（半改）→ 加载即 `rc=3` 命中 `self-check failed (0)`；
    恢复后同产物 `rc=0`、输出与基线逐字节一致。
- **ent 层收口（第二轮，2026-12-08）**：ent 构建改为**经 ks 存储表反查**
  （`ks_stored[m[pc]]`，即「构建时把置换喂进去」；`lundump.c` ent 构建处），并新增载入期
  自证断言（见下「ent 自证」）。同时须如实记一个**解码语义固定点**：fetch 直接索引
  `ent[(pc-1)-code]` 并以低 32 位 XOR，故 `ent[pc]` 低 32 **必然等于** `AXA(salt,pc)^omask`
  ——「ent 行序 ↔ pc」在 fetch 零改动下不可消除；kidx 消除的是 **ks 存储表 ↔ pc** 的对齐。
  实测对照（同一 kidx 产物，断言构建侧内测）：
  | 序列 | 关态（无 kidx） | 开态（kidx） | 性质 |
  |---|---|---|---|
  | ks_stored 行序 vs pc | 线性（`linear_hold` 7/7） | 置换（1/7） | kidx 消除项 |
  | ent 低 32 vs 闭式 `AXA(salt,pc)^omask` | 相等（0 差异） | 相等（0 差异） | 解码恒等式，必然 |
  | ent 行序 vs pc | 1:1 | 1:1 | fetch 直接索引，必然 |
  若要连 ent 行序也去相关：fetch 索引改 `kperm[pc]`（每指令 +1 次 L1 查表），属可选后续项。
- **残项（登记）**：① `bvmp_ks` 与 `bvmp_kperm` 两表都在运行内存，salt（`custom_data`）
  落在 dump 里可读、算法公开 → 能拿到盐的一方仍可全量重建（kidx 提高的是「表的线性对齐」
  成本，不是密码学强度）；② kperm 表 +4B/槽（相对 ent 8B/槽 +50%）。

### P1-13 错误消息白名单子集（`L2C_EMSG_*` 槽位）

- **问题**：fork 的 `attempt to …` / `bad argument …` / `stack overflow` 都是 Lua 官方原文，
  等于免费提供「这是 Lua 5.x」+ 精确版本定位。
- **做法**：新增 `l2c_emsg.h`（fork 树，**可覆盖宏 + `#ifndef` 默认值 = 历史原文**），
  沿用 `L2C_SEED_HDR` 种子态门控：关闭态宏展开回原文（预处理 token 流不变）；
  种子态（`-DL2C_SEED_HDR -I<seedemit 产物目录>`）由 `l2c_seed_gen.h` 覆盖成派生词形。
  `seedemit.c` 新增 `"err.msg"` 因子派生（每段实词 → 6~9 纯字母词，**格式槽 %s/%d
  的个数/类型/顺序原样保留**，printf 契约不变）。
- **白名单（11 条主消息 + 6 条 op 串）**：
  `attempt to %s a %s value%s`、`number%s has no integer representation`、
  `attempt to compare two %s values`、`attempt to compare %s with %s`、
  `attempt to divide by zero`、`attempt to perform 'n%%0'`、
  `attempt to yield across a C-call boundary`、`attempt to yield from outside a coroutine`、
  `attempt to load a %s chunk (mode is '%s')`、`bad argument #%d (%s)`（无栈帧分支）、
  `bad %s #%d to '%s' (%s)`（**有栈帧主路径**，实测最高频的 bad argument 形态）；
  op 串 `perform arithmetic on` / `perform bitwise operation on` / `index` / `call` /
  `concatenate` / `get length of`（它们是 typeerror 格式串的 %s 实参，不换则拼出的整行仍可读）。
- **保留（不换）**：`stack overflow` / `C stack overflow`（MAXCCALLS 实测判据依赖）、
  `not enough memory`、`bad 'for' %s (…)`、`calling '%s' on bad self (%s)` 及其余低频串
  （业务侧对错误串的依赖判断保留最大面）。
- **验证**：
  - 关闭态 BYTE_SAME：36 产物 + 4 dump 同 P1-9（`#ifndef` 兜底 + 消息串不出现在产物侧）。
  - 开态语义：三负载 `edge`/`min_ctx` 关态 vs 种子态解释器输出**逐字节相同**；
    `boundary_poc` 归一化（表地址/计时行）后相同。
  - 错误用例（各跑一次、`rc=1` 不崩）：`nil+1`、`()`、`nil.x`、`"a"..`、`<1`、`#5`、
    `string.rep()`（bad argument 主路径）→ 种子态消息为派生形（如
    `… <word> <op> a <type> value …` 整行换形；`bad %s #%d to '%s' (%s)` 换形后 `#1`、
    `'rep'` 等实参槽原样填回、括号结构保留），关态为原文。
  - 对象级全字节扫描（`.rodata` 经 `readelf -x` 取原始字节，非 `strings`）：
    白名单 14 个完整格式串在关态解释器 `.rodata` 各命中 1 → 种子态 **命中 0**；
    全二进制字节扫描同结论。
  - 对象级扫描的**解释**：种子态仍存在 3 处 `attempt to ` 与 1 处 `no integer representation`
    —— 分别是 `liolib.c`（closed file）、`lparser.c`（assign to const）、`lstrlib.c`
    （gsub 用法）与 `lauxlib.c:451` 的 extramsg 实参，均属**白名单外保留项**，设计如此。
- **残项（登记）**：① 保留串仍可被逆向者搜到（`attempt to use a closed file` 等）——
  全换会破坏业务侧错误串依赖且工作量更大，本批按「高频白名单」口径只换 11+6；
  ② 本包只覆盖 **fork（libmoonlua）侧**；AOT 产物侧错误串（`inline_rt.h` 的 `L2C_LIT_*`）
  属另一包（P0-C 已接）；③ 种子态 fork 构建依赖 `-DL2C_SEED_INC` 注入，未注入时
  P1-13 不生效（与 P0-B 同口径）。

### 本轮验证口径与残留

- 关闭态硬基线：36 个生成产物 md5/cmp 全等；4 个 `luac` dump 全 `cmp`=0；双树待改文件
  10 个 sha256 全等（`lobject.h` `fork_bvmp.h` `l2c_emsg.h` `lundump.c` `lvm.c` `lfunc.c`
  `ldebug.c` `ltm.c` `lauxlib.c`；`ldo.c` 仅余既有 cstack 段差异）。
- 开态：kidx 置换有诊断证据（linear_hold 7/7 → 1/7）；两包均有开态语义 SAME 与拒载/错误用例证据。
- **双树同步（第二轮收口）**：`ldo.c`/`lstate.c`/`lstate.h` 以 **/opt 侧（含 12-07
  `l2c_cstack_low`）为基准**拷入 HOST_APP 树，三文件 `cmp` 全部为空；HOST_APP 侧三原件
  备份于 `$WORK/bak/host-app_pre_sync/`。全树 `diff -rq`（除 `.bak_*`）现仅剩
  `CMakeLists.txt` 的 `LUA_PROTECT_KEY` 差异——该文件在本批进行中（17:43）被**并行代理**
  改动（`0x89ABCDEF` → `0x06ecb975`），本批未触碰、未同步，留待其 owner 收口。
- 未做：真机（DEVICE_A 在线但本批 host 验证收口；`$DEVICE_DIR` 历史基准未动）；
  `--vmp-cold` 冷名单在 host bvmp 链路的既有缺陷（`edge.lua` line76）记在 P1-9 验证段。
- Go 侧未改：`go build ./...` rc=0、`go test ./internal/...` 全绿（platform 模块）。
- 备份：改动文件均留 `.bak_p1a_20261208`（fork 两树 + 工具两树）；`$WORK/bak/` 存整树快照。

## P1-B（P1-14 布局 / P1-15 锚点子集 / P1-16 阈值，2026-12-08）

承 P1-A 之后的**布局/阈值类**随机化三包。三项都**独立开关、默认关**；关闭态与改动前
**逐字节相同**（证据见各节）。构建仍走 `poc/CMakeLists.txt` + `lunarcrust-build.sh`；
`lua2c` 主程序**零语义改动**（只给 `seedemit` 加了一个四参“单因素头”模式）。

### 开关与派生（唯一真源 LC_SEED）

| env（默认 0=关） | 子种子 factor | 作用面 | 关闭态 |
|---|---|---|---|
| `LC_LINK_ORDER=1` | `link.order` | lld 乱序文件（38 函数）→ `libluajava.so` 的 `.text` 布局 | 不生成/不传，链接与历史一致 |
| `LC_ANCHOR_SUBSET=1` | `anchor.subset` | 20 候选池选 6~10 锚点（数量随种子） | 固定历史 10 锚点 |
| `LC_GUARD_THRESH=1` | `guard.thresh(.name)` | 7 个 guard/integrity 数值阈值 | 历史字面量 |

子种子 = `SHA256(LE64(LC_SEED) ‖ factor)[0..8]` 小端（与 `l2c_subseed` 同算法，构建脚本内
`l2b_subseed` 内联实现）。三者都要 `LC_SEED`；缺失 `exit 2`（不静默）。

### P1-14 链接器布局随机化

- **做法**：`§3c` 由 `link.order` 子种子做 Fisher-Yates，产出 38 个函数（10 既有锚点 +
  10 扩面候选 + `react_*`/`hook_stage_*`/`emu_ck_*` 等守卫函数）的乱序文件
  `$WORK/…/link_order_<seed>.txt`；`jni/CMakeLists.txt` **只给 `luajava` 目标**加
  `-Wl,--symbol-ordering-file=<file>` 与 `-Wl,--no-fatal-warnings`。
  为什么只给这一个目标：乱序文件里的符号只在 `luajava` 的 TU 集合定义，其余模块
  （cjson/aes/…共 20 个）链接时会被 NDK 默认 `-Wl,--fatal-warnings` 把
  `no such symbol` warning 升级成 **error** —— 实测直接 20 个模块链失败，故用
  target 级 `link_options`，不是全局 `CMAKE_SHARED_LINKER_FLAGS`。
- **两遍哈希一致性（本包核心约束）**：乱序文件在**两遍编译之前**生成并固定；p1 完成时
  落 `link_order_p1.sha`；p2 链接前断言两遍 sha 相同，不同即 `exit 1`。实测日志：
  `P1-14 两遍顺序文件 sha 一致: 4cc90bcb…8ed99d`（lo / loA 各一次）；p1/p2 布局相同
  才保证锚点 `LEN`（相邻符号间距）在两遍间不变。
- **证据**（seed s0=`0011223344556677` / sA=`0123456789abcdef`，arm64 `arm64-v8a`）：
  - 关闭态：改前脚本（`.bak`）vs 现脚本、**同 workdir 同参数** → `.so` 逐字节相同
    （983153 B，sha `661bb6f9…`）；4 组生成产物（A0/A2/A2s/A3）16 个文件 `cmp` 全 0。
  - 同种子可复现：同 workdir 两次 lo 构建 `.so` sha 相同（`d59c0ec0…`）；跨 workdir 仅
    `.note.gnu.build-id` 20 B 不同（`cmp -l` 恰 20 行，既有口径）。
  - 异种子布局变化（p1 `.so` 锚点地址，`llvm-nm -n`）：
    关闭/基线 `0x3e14c / 0x42e78 / 0x473dc / 0x474ac / 0x4764c`
    → s0 `0x2f3f4 / 0x2f594 / 0x31be4 / 0x33974 / 0x35534`
    → sA `0x331a8 / 0x33278 / 0x33418 / 0x348b8 / 0x365e4`
    （**相对顺序与偏移都变**，非均匀平移 —— 证明是重排不是整体挪位）
  - integrity 自检：开态日志 `integrity 自检通过：p2 序言哈希与注入值一致` +
    `扩面自检通过：p2 10 段与注入值一致`，说明乱序未破坏两遍哈希前提。
- **残留**：①只覆盖最终产物 `libluajava.so`，其余模块 `.so` 保持原序（收益低、与
  fatal-warnings 冲突）；②锚点 `LEN`=相邻符号间距，乱序后窗口含相邻函数尾部字节，
  但两遍同布局 ⇒ 自检恒成立；③lld 的 ordering 按符号名匹配（对 static/内部化符号
  实测生效，与全局符号一致）。

### P1-15 锚点子集随机化

- **做法**：候选池 20 = 既有 10 + 10（`l2c_react_on_hit/tick/kill/degrade_consts`、
  `l2c_hook_stage_{tracefs,libc,anon}`、`l2c_emu_ck_{arch,kernel,qemu}`）。
  `anchor.subset` 子种子 → 数量 `6 + (sub>>0 & 7)%%5`（6~10）→ Fisher-Yates 取前 N，
  **p1/p2 共用一份**。`inline_rt.h` 扩面表本就是逐锚点 `#ifdef L2C_ANCHOR_<fn>_HI`
  条件编译（本轮无需改结构），只把候选池与选型接到构建脚本。
- **透明化（关键）**：日志显式打印 `P1-15 锚点命中: 选中 N / 实际 M（未命中: …）`。
  未命中 = 该函数在该 pass 组合下被 `--gc-sections` 折叠（`react_*` 在 r0、
  `hook_stage_*`/`emu_ck_*` 在非 guard_div 构建），**不是静默降级**——选中项没有符号时
  既不会注入 define 也不会进运行期表，两遍自检对称。
- **证据**（s0/sA）：s0 选中 6（`l2c_slurp l2c_react_kill l2c_hook_stage_anon
  l2c_emu_ck_kernel l2c_guard_init l2c_scan_emulator`）实际 3；sA 选中 9（含
  `l2c_react_on_hit / l2c_hook_stage_libc / l2c_hook_stage_tracefs /
  l2c_react_degrade_consts / l2c_integrity_check / l2c_emu_ck_qemu …`）实际 3。
  两套集合、条数、`.so` 体积（982152 vs 976825 B）均不同；两次
  `integrity 扩面自检通过：p2 3 段与注入值一致`。
- **关闭态**：`L2C_ANCHORS` 仍是历史固定 10（`.bak` byte-same 证据同 P1-14）。
- **残留**：候选池含 pass 相关函数，非守卫构建下“选中数≠校验段数”（日志可见）；
  若要“选中即覆盖”，需按 pass 组合裁剪候选池（登记，未做）。

### P1-16 阈值随机化

盘点 `inline_rt.h` guard/reaction/integrity 数值常量后，只随机化**缓冲/时限类** 7 个；
**判据语义常量一律不动**。

| 宏 | 历史值 | 区间 | 区间依据（为什么不误杀） |
|---|---|---|---|
| `L2C_TH_DBG_CHUNK` | 512 | [400,768] | B 变体 `chunk[≤768]+carry[24]` 全在栈布局预算内；分块大小不影响接缝扫描正确性 |
| `L2C_TH_FRIDA_CAP_KB` | 1024 | [640,1280] | maps 读缓冲（heap）；只影响超大进程 maps 的尾部截断 |
| `L2C_TH_HOOK_EVBUF` | 8192 | [6144,10240] | tracefs 事件文件读缓冲（栈帧 `eb[]`）；截断只丢尾部行 |
| `L2C_TH_HOOK_ELFHDR_KB` | 16 | [12,24] | libc ELF 头读入（`elfh[]`）；恒 ≥ ELFMIN 有效下界 |
| `L2C_TH_HOOK_ELFMIN` | 4096 | [3072,6144] | ELF 头有效下限，恒 < ELFHDR 分配；libc.so ≥700KB，pread 实际恒满读 |
| `L2C_TH_REACT_BASE_MS` | 100 | [60,150] | r2 deadline 基值；kill 只在**已确认命中**后排队，纯时延 |
| `L2C_TH_REACT_SPAN_MS` | 1200 | [900,1500] | r2 deadline 抖动域；同上 |

**不动**（附理由）：frida 端口 27042/27043 与 maps 特征串（语义字面量）、storage <8GB
（模拟器判据）、`KERNEL_RANGES`（AOSP GKI 口径）、libc 序言比对 32B（aarch64 指令窗）、
**匿名 rx 256KB 下界**——实测把它随机到 362KB 时 `L2C_SELFANON`（256KB 夹具）立即漏检，
而 <256KB 又会新增对 V8/WebView anon rx 的误杀，故回退为常量（本包已实测并回退）。

- **派生/注入**：`guard.thresh` → 每阈值再派生 `guard.thresh.<name>` → 区间取值，
  构建脚本生成 `inline_rt_thresholds.h`，以 `-DL2C_THRESH_INC -I<dir>` 注入
  IR TU / p1 / p2 **三站点**；`inline_rt.h` 在 P1-16 块首 `#include`（`#ifdef
  L2C_THRESH_INC` 门控）。关闭态不定义、不 include ⇒ token 流与历史一致。
- **证据**：
  - 派生表（日志原样）：s0 `DBG_CHUNK=606 FRIDA_CAP_KB=979 HOOK_EVBUF=6163
    HOOK_ELFHDR_KB=13 HOOK_ELFMIN=5369 REACT_BASE_MS=114 REACT_SPAN_MS=1285`；
    sA `423 / 1089 / 8064 / 12 / 4935 / 136 / 1088`。
  - 预处理证据（三 TU 一致）：`CAP = (size_t)979`×2、`eb[6163]`、`+ 114ULL +`、
    `% 1285ULL`、千字节判据 `256 * 1024`（回退后的常量）。
  - 对象级字节扫描（**不是 strings**）：`th.so` 命中 `606 ×2`、`979 ×1`、
    `5369 ×5`、`114 ×6`；`thA.so` 命中 `423 ×5`、`8064 ×5`、`13×1024` 全部命中；
    关闭态 `pg_off.so` 命中历史值（`512×353`、`1024×99`、`8192×103`、`4096×127`）。
    `HOOK_EVBUF / HOOK_ELFHDR_KB / REACT_SPAN_MS` 以 `movz/movk` 立即数编码，
    LE 字节扫描天然不命中 → 以派生表 + 预处理证据替代（口径登记，非缺陷）。
  - 语义 SAME：edge + boundary_poc + min_ctx 三负载宿主 runner 输出
    `pg_off == th == all`（逐字节，sha `4683493f…`）。
  - 守卫仍生效（阈值开态，宿主自伤夹具）：`L2C_SELFTRACE=1 → bits=0x1`、
    `L2C_SELFFRIDA_PORT=1 → bits=0x2`、`L2C_SELFANON=1 → bits=0x20`，与关闭态判定一致。
- **残留**：只随机化缓冲/时限；判据集与命中语义不变；ELFHDR/EVBUF 高值仅影响超大输入
  的截断边界（有界）。

### 顺手修（构建链既有缺陷，非 P1-B 功能）

1. `lunarcrust-build.sh` 种子块在 `LC_LUA2C_WORK` 未设时引用**尚未定义**的 `$BUILD`
   （`set -u` 直接崩，实测 `line 124: BUILD: unbound variable`）→ 改
   `${AOT_WORKDIR:?}/build`（等值）。
2. 部署副本 `$FORK/lunarcrust-build.sh` **缺** `has_pass guard_div →
   --guard-div` 接线 —— P1-A 的 F-GD 在部署树从未生效；本轮补齐（repo/docker 与 /opt
   同步）。
3. `lua2c/lua2c` 为 12-06 旧构件（`--version` 无 seed 字段），与本工具树不同源 →
   用 `poc/build-linux` 重建部署（`--version` 现含 `seed_*`）。
   **注意**：`LC_SEED` 构建要求 lua2c 与该 seed 的生成头**成对**（P0-B 的
   `seed_consistency` 断言），pinned 部署需配套 seed home（本轮验证用
   `$WORK/home_{s0,sA}`；生产 pin 值未改）。

### 本轮验证口径与残留

- 关闭态硬基线：4 组生成产物 16 文件 `cmp`=0；`.bak` 脚本 vs 新脚本同参同 workdir
  `.so` 逐字节相同（sha `661bb6f9…`）。
- 开态：布局三套地址 / 锚点两套集合 / 阈值两套派生表；`integrity` 双自检 + 三负载
  语义 SAME + guard 正检三项全过。
- 双树：`poc/src` 四文件（`inline_rt.h`/`seedemit.c`，另 `main.c`/`codegen.c` 仅同步
  无改动）与 `lua2c/src` `cmp` 全 0；`jni/CMakeLists.txt`、`jni/lua/CMakeLists.txt`
  双树 `cmp` 全 0；`lunarcrust-build.sh`（repo/docker ↔ /opt）`cmp` 全 0。
- **CMakeLists protect key 状态：已恢复** `0x89ABCDEF`（双树一致、`diff` 空）。验证期
  曾按 seed home 临时改写、每次构建后立即还原，最终态为生产值。
- 备份：改动文件各留 `.bak_p1b_20261208`（fork 双树 + 工具双树 + 构建脚本，共 12 份）。
- Go 侧未动（platform 无 Go 改动，未跑 `go build/test`）。
- 真机未跑（DEVICE_A 在线但本批主机验证收口）：真机复验清单 = 开态 `.so` A→A 语义 +
  guard 命中路径 + `strings` 残渣。

### 未做/边界

1. **P1-14 只覆盖 `libluajava.so`**：其余 20 个模块级 `.so` 布局不变。
2. **P1-15 命中率依赖 pass 组合**：候选池里 pass 相关函数在非守卫构建被 gc 折叠
   （日志显式列出）；按 pass 裁剪池未做。
3. **P1-16 立即数编码**：`EVBUF/ELFHDR/SPAN` 的 LE 字节扫描不命中，已用派生表 +
   预处理证据替代。
4. `seedemit` 的四参“单因素头”模式目前只服务 P1-14/16；P0 两参模式输出逐字节不变
   （`.bak` 对照构建证明）。
### P1-B 收尾裁决（reviewer，2026-12-08）

reviewer 复核确认关闭态/protect key/阈值字节扫描/fork 双树全 SAME 后，两项裁决并已执行：

**决策 1 — P1-14 不扩到 20 个模块 `.so`，此项关闭。** 依据：`add_library(lua STATIC)` +
`target_link_libraries(luajava … lua)` ⇒ 整个 Lua 核心（lvm / inline_rt / 守卫 / 锚点）
都在 `libluajava.so` —— AOT 产物真正下发的那一个；其余 20 个模块 `.so` 是开发期插件，
不在产物路径上，布局随机化对威胁模型零收益。登记 backlog 前置条件（per-target 乱序文件
+ `--no-fatal-warnings` 作用域收窄），不占预算。

**决策 2 — P1-15 改"p1 之后按现存符号选"（v2，已实装全绿）。** 否掉两个方案：
①按 pass 组合裁剪池 ⇒ 锚点段数成为 pass 配置指纹（攻击者数段数即反推 pass 组合）；
②给候选加 `__attribute__((used,retain))` ⇒ `retain` 会把引用的字符串字面量留在
`.rodata`，等于把 C3 刚收口的 guard 明文在未开对应 pass 的构建里复活 —— 绝不能走。

**v2 实装（要点）**：
- 编译前只保留候选池（20）；p1 编完 → `llvm-nm` 取 `P = 候选 ∩ 符号表`（保序）；
  `anchor.subset` 子种子在 P 上 Fisher-Yates 取 `N = min(6+(sub&7)%5, |P|)`；
  选型落 `$WORK/anchors_selected.txt`（p1/p2 同一份，决定性）。
- 注入方式改为**两遍对全部现存候选注入真值 HI/LO/LEN**（表行数两遍一致 → `.text`
  逐字节相同），随机化由 **`-DL2C_ANCHOR_SEL_MASK`**（64 位位图，bit i = 校验第 i 行，
  行序 = 候选池固定序）在运行期收口——两遍差异只剩 `.rodata`（掩码 + 哈希值）。
- `inline_rt.h` 三处配套改动：①ext_check 校验循环按掩码位跳过（掩码走 `const volatile`
  读出，反常量折叠——直接常量会让 p1 全 1 被折叠、代码形状两遍漂移，实测导致序言
  自检失败）；②`guard_init` 的 integrity bit3 门控改为**无条件调用**（bit 条件在掩码
  两遍不同时会触发编译器同址重排，实测使窗口字节跨遍漂移）；③清零动作外联为
  `l2c_guard_clear()`（noinline；内联写 `_l2c_traced`/`l2c_emu_reason` 产生对 .bss
  的 adrp+add 直接引用，槽位随两遍全局合并漂移 ±0x40）。关闭态宏未定义 → 掩码默认
  全 1 = 全行校验 = 历史行为（关闭态 byte-same 复验通过）。
- 构建脚本修一处自检配对缺陷：p1 注入用全候选、p2 `AF2` 重算仍用选中集 → 段数永不等
  （`0a1,3` 型 diff）；改为同池重算。
- 语义 SAME 复验：三负载宿主 runner 输出与关闭态逐字节一致（sha `4683493f…`）。

**v2 验证矩阵（全绿）**：

| 组合 | s0 | sA |
|---|---|---|
| 最小（emulator+hook+integrity） | 选中 9/现存 10，掩码 `0x03bf`，扩面自检 10 段过 | 选中 7/10，掩码 `0x037a`，自检过 |
| 全开（+debug/frida/guard_div/obf/cff/keyed/noreg） | 选中 9/现存 16，掩码 `0x3c386`，自检 16 段过 | 选中 7/16，掩码 `0x3032a`，自检过 |
| 关闭态（SUBSET=0） | `.bak` vs 现脚本 byte-same（同 workdir 两次 sha `0c22ee8d…`） | — |
| selection 决定性 | 同 seed 两次构建选型文件 `cmp`=0 | — |
| N==M | 4/4 组全部 `选中 N == 实际 M`（硬断言 `exit 1` 兜底，本轮未触发） | |

**P1-14 两遍 sha 断言不动**：乱序文件仍在编译前固定（38 个固定名单，缺失符号由
`--no-fatal-warnings` 兜底）——reviewer 明确不许为 P1-15 拆这个前提。

**备份迁移（reviewer 要求）**：fork 双树内 `.bak_p1*` 全部移出至 `$WORK/bak/p1b_fork/`
（11 份：`ldo.c/lvm.c/lobject.h/fork_bvmp.h` 等 P1-A 9 份 + P1-B 2 份；HOST_APP 侧
同名者改 `*.host-app.bak_*` 区分）。fork 树内 `find -name "*.bak_p1*"` 现 = 0，
`diff -rq` 基线不再被人肉排除污染；双树 CMakeLists 同步复验仍空。

**seed_consistency 口径**：保持 exit-3 fail-loud（P0-B 防呆），未改断言口径。

## P2-B（dispatch 指纹串随机化，2026-12-08）

**目标**：封死最大硬化产物里仍裸露的 3 条运行期 `.rodata` 明文串（IDA strings → xref
分钟级定位 bvmp/vmp dispatch 与载入校验）。做法沿用 **P0-6 gs-ext 串池范式**：
per-build 编码存放 + 运行期按需解码，池 `const volatile` + volatile 指针访问（直接
常量会被 LLVM 常量折叠回 `.rodata.cst16`，本项目已踩过，见 C3 收口）。

### B-1 三条串与基线真值（实测自对象字节，非文档抄录）

| # | 串 | 基线（关闭态 `.o` 实测） | 使用/抛错点 |
|---|---|---|---|
| 1 | vmp 缓存键格式 | `l2c_vmp_%p`（12B 键名 + `%p` 转换槽，共 15B） | `inline_rt.h`：`l2c_vmp_dispatch`（2 处 sprintf） |
| 2 | bvmp 缓存键格式 | `bvm_%016llx`（12B 键名 + `%016llx` 转换槽，共 20B） | `inline_rt.h`：`l2c_bvmp_dispatch`（sprintf） |
| 3 | upvalue 数不符消息 | `vmp: upvalue count mismatch` | `inline_rt.h`：`l2c_vmp_rebind`（`lua_pushliteral` + `lua_error`） |

**踩坑登记（重要，实测）**：1/2 两条格式串**带 printf 转换槽**（`%p` / `%016llx`），
缓存键因此是 per-proto（按 blob 指针唯一）。首版实现把整个格式串换成随机词、丢掉转换槽，
导致同一构建内所有 vmp/bvmp proto 共用一个 registry 键 → 缓存串味 → `edge` 语料实测
报 `vmp: upvalue count mismatch`（误报）。收口做法：开态 = **per-build 随机键名前缀 +
原样保留的转换槽**（生成端从基线格式串里截 `%` 之后的尾巴拼接），语义与基线完全一致；
开态两条池串实测长度 = 15 / 20，与「12+`_`+2 / 12+`_`+7」吻合。

### B-2 实现

- **生成端**（`codegen.c`）：新增 `emit_l2c_vstr()`，`--scrub-vmp-str` 开态写
  `<out_dir>/l2c_vstr.h`；`emit_includes2` 在 `inline_rt.h` 之前 `#include "l2c_vstr.h"`
  （app.c 与每个 TU 同发射 → 各 CU 持 static 副本，未引用者被编译器丢弃）。
  - 池：`static const volatile unsigned char l2c_vstr_pool[]`，字节
    `enc[j] = s[j] ^ key ^ (j*31)`，NUL 显式落池。
  - 解码：`l2c_vstr(id)` → 8 槽轮转静态缓冲 `static char l2c_vstr_dec[8][80]`，
    经 `const volatile unsigned char *src` 读池；**不留明文 arena**。
  - 宏覆盖：`L2C_VSTR_KVMP` / `L2C_VSTR_KBVMP` / `L2C_VSTR_UPMIS(_PUSH)`。
  - 第三串取「**稳定前缀 + per-build 后缀**」：`vmp: upvalue count mismatch [xxxxxxxx]`
    （语义仍能定位「upvalue 数不匹配」，整串字面 grep 死）。
- **inline_rt.h**：仅新增本 pass 的槽位段（`#ifndef L2C_VSTR_*`，默认 = 原文）+ 4 处
  调用点换成宏（2×sprintf KVMP、1×sprintf KBVMP、1×`L2C_VSTR_UPMIS_PUSH`）。关闭态
  预处理 token 流与改前一致 → 产物逐字节不变（实测见 B-4）。未触碰
  `ext_check` / `L2C_ANCHOR_SEL_MASK` 段。
- **密钥派生**：`key = ((l2c_subseed(obf_seed,"lit.vmpstr") ^ 0x4C4954564D50) | 1) & 0xff`；
  键名词形再派生 `lit.vmpstr` 子域，upvalue 消息后缀派生子域 `lit.vmpstr.tag`；
  与既有 `lit.*` 域同源。
- **客户端开关**：`--scrub-vmp-str`（`main.c`：解析 + help + 纳入「需要种子」判定 +
  `codegen_init` 之前 `codegen_set_scrub_vmp_str()`，开关存 codegen.c 文件级静态态，
  `codegen.h` 未改）；`--version` 行尾追加能力标记 `vmp_str=scrub-capable`，
  `protect_flags=0x03 protect_key=0x89abcdef` 原样保留。
- **fork 侧（`jni/lua/l2c_emsg.h`）**：新增 `L2C_EMSG_UPCNT` 槽位（`#ifndef` 默认 = 原文；
  `L2C_SEED_HDR` 且生成头给出 `L2C_SEED_EMSG_UPCNT` 时覆盖）。
  **实测更正**：该消息唯一抛错点在 **AOT 侧** `inline_rt.h` `l2c_vmp_rebind`；fork 树
  （`jni/lua` 与 HOST_APP 树）grep 无 `upvalue count mismatch`，也无
  upvalue 计数校验（`lundump.c` 只有通用 `"%s size mismatch"`）→ **`lundump.c` /
  `lvm.c` 未改**（无抛错点可改）；槽位留给 fork 侧后续补同款校验时复用。

### B-3 解码点为何在冷路径

- `l2c_vstr` 只在两处调用：dispatch **入口建 registry 缓存键**（此处本就每次一次
  `sprintf` + registry 查表，per proto 调用，非 per 指令）与**载入期报错**。
  VM fetch / 热循环（`lvm.c` 解释器、bvmp 每指令解码）内**零新增**。
- 实测成本（`probe` / `probe_vmp`，每次入口调用 1 次 dispatch，2 万次 × 5 轮交错）：
  关闭态与开态均 `0.0004 ms/次`，无可测量差异。

### B-4 验证证据

1. **关闭态 byte-same**（最高不变量）：
   - 生成物：`probe` / `probe_vmp` / `edge` / `boundary_poc` / `min_ctx` 五语料，
     改前（`lua2c/lua2c.bak_p2b_20261208`）vs 改后同 workdir 同参数 `diff -r`
     → **仅** SHA256 清单文件本身不同；`app.c`、`app.c.lmap`、`app.c.syms`、
     `app_protos.h`、`app_tu_0.c`、`l2c_scrubnames.h` 全部字节相同
     （证据 `$WORK/diff_*.txt`）。
   - 对象/链接物：`$WORK/obj/base_*`（改前产物编译）vs `new_*`（改后产物编译）的
     `app.o` / `app_tu_0.o` / `.so` **全部 `cmp`=0**（15 项）。
2. **对象级全字节扫描**（python 直读字节 + `llvm-objdump -s` 节重建双路；含「任意
   16B 窗口」法，覆盖向量化/16B 对齐切分两类形态）：
   - 关闭态对照（证明方法有效）：`base_probe_app_tu_0.o` = `KBVMP whole=1, UPMIS
     whole=1, win16=13`；`base_probe_vmp_app_tu_0.o` = `KVMP whole=1, UPMIS whole=1,
     win16=13`；`.so` 同（`base_probe.so` / `base_probe_vmp.so`）。
   - 开态：五语料 × (`app.o`, `app_tu_0.o`, `.so`) = 15 个产物，三串 **whole=0 /
     win16=0**（`$WORK/obj/open_*`）。
   - objdump 双路：`base_*.o` 在 `.rodata.str1.1` 命中；`open_*.o` 全 0。
3. **反折叠**：开态 10 个 `.o` 的三串「任意 16B 窗口」命中 **全 0**；`.rodata.cst16`
   无明文整段向量（对照：关闭态 `.o` 存在 win16=12/13 的向量化形态）。
4. **功能等价**（max 硬化 + 本 pass 开态 vs 关闭态，host x86-64，同一 `libmoonlua.a`）：
   五语料各跑「入口闭包连调 2 次」（第 1 次走 dispatch 末命中 → 建键 + loadbuffer，
   第 2 次走 registry 命中路径）：`probe`、`probe_vmp`、`edge`、`min_ctx` **stdout
   逐字节相同**；`boundary_poc` 含耗时打印，按 e2 口径归一化（地址/耗时）后相同。
5. **负向用例（真实触发）**：把「3 upvalue」payload 的 proto1 blob 塞进「2 upvalue」
   payload 产物（闭包 nup=2 < dump 侧 3）→ `l2c_vmp_rebind` 守卫真实命中：
   - 关闭态：`vmp: upvalue count mismatch`（逐字节原文）；
   - 开态：`vmp: upvalue count mismatch [3aa81d10]`（稳定前缀 + per-build 后缀）。
6. **per-build 随机化**：同种子两次生成 `l2c_vstr.h` 相同（确定性）；不同种子
   key `0xa7` vs `0x59`、池字节不同（`$WORK/perbuild/`）。

### B-5 残留与前提

- **跨构建互不兼容是设计前提**：缓存键格式串在同一构建内被生产者与消费者共用 → 自洽；
  不同构建键名不同 → **registry 缓存不跨构建复用**（dump/load 本就要求同构建配套，
  这是它的自然延伸）。
- **可读性策略**：第三串保留稳定前缀 + per-build 后缀；若将来要求前缀也消失，需同时
  给出「结构化错误码 + 外部文案表」，否则用户侧无法定位。
- fork 侧槽位 `L2C_EMSG_UPCNT` 当前是**未接线槽**：fork 侧还没有 upvalue 计数校验点。
- 本 pass **尚未接进构建管线**（构建脚本、
  `$FORK/lunarcrust-build.sh`、注册表均未由本批次
  改动，属另一批次接线）；`--version` 的 `vmp_str=scrub-capable` 供该批次做能力核验。
- 双树同步：`lua2c/src` 单树一致性 `cmp`=0；
  `jni/lua` ↔ HOST_APP `jni/lua` 全文件 `cmp`=0。
- 实验目录 `$WORK/`（`base/` 改前产物、`new/` 改后关闭态、`open/` 开态、`obj/` 对象
  与 `.so`、`run/` 功能与负向用例、`perbuild/` 种子对照）；脚本在
  `$REPO/.scratch_p2b/`（`scan_vstr.py`、`scan_objdump.py`、
  `run_equiv.sh`、`neg_case3.sh`、`bench.sh` 等）。

### B-6 reviewer 复核与三项裁决（2026-12-08 22:01 后）

reviewer 独立重跑扫描确认：关闭态探针命中（`base_probe.so` KVMP×2/KBVMP×1/UPMIS×1 ——
方法有效、非假阴性），开态全部 `.o` 三串 0 命中；`protect_flags=0x03
protect_key=0x89abcdef` 未动；双树 `cmp`=0。**裁决**：
1. **fork 侧不补 upvalue 同款校验，`L2C_EMSG_UPCNT` 保持"已注册未接线"终态**。理由：
   唯一真实抛错点在 AOT 产物内 `l2c_vmp_rebind`，其本质是 dump blob 与 AOT 闭包
   "C 侧期望 upvalue 数"的**交叉**校验；fork 纯运行时自加载、blob 自洽，没有交叉验证
   的对应物，补了只是恒真的自我校验。不得为"对齐"造校验点。
2. `--scrub-vmp-str` 接 build.sh/pass.go 归 P2-A 批次；能力核验吃 `--version` 的
   `vmp_str=scrub-capable` 标记。
3. `inline_rt.h` 4 处调用点最小 token 替换**接受**（append-only 是文档纪律，不是代码
   纪律；关闭态 `.o`/`.so` 15 项 `cmp`=0 已证零回归）。

**方法论沉淀**：格式化串随机化**必须保留全部 printf 转换指示符**（`%p`/`%016llx`），
只能随机键名前缀——首版丢槽导致同构建内所有 proto 共用一个 registry 键、缓存串味误报
`upvalue count mismatch`。这类坑的通用判据：随机化一个格式串前，先列出它的全部消费点。
