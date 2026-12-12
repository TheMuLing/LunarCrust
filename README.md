# LunarCrust

**Lua 5.5.1 源码保护链**——把 Lua 源码转成 AOT C，再对生成的字节码与运行期做多层加固。

> 本仓不是"一个 AOT 插件"。AOT 转译只是第一层：它的作用是结构转换与性能，**不承担源码保护**。真正的保护在转译之后——常量与字符串、控制流、私有指令编码（bvmp）、每构建随机化（种子 KDF）、运行期自校验（guard）。这几层互相独立、可单独开关，组合成一条链。

## 分层

| 层 | 手段 | 目标 | 运行时开销 |
|---|---|---|---|
| L1 转译 | Lua → C（`lua2c`） | 结构转换、JIT 无关的执行路径 | 基线 |
| L2 常量 | `--obf-const`（常量/字符串改运行期算术树）、`--keyed-const`、`--rand-lit` | 二进制里无明文常量 | 低（表达式求值一次） |
| L3 控制流 | `--flatten-selective` / `--flatten-hybrid`（冷 proto 状态机 / 热 proto 块洗牌）、`--block-shuffle` | 破坏"opcode 序列 = 源码结构"的对应 | 中（只作用于冷路径） |
| L4 指令虚拟化 | `bvmp`：per-proto 指令集置换 + 私有取指（详情见 `docs/lunarcrust.md` §13） | 静态字节不可反汇编为官方字节码 | 高（解释器固有成本，冷主导可见） |
| L5 随机化 | 主种子 → 每因素独立 KDF 子种子（`l2c_subseed`）：符号名、寄存器槽、链接布局、锚点子集、阈值、串池… | 同一份源码每次构建产物不同，签名与偏移不可复用 | ≈0 |
| L6 运行期 | guard 位图（debug/frida/hook/emulator/完整性）、`--reaction r0|r1|r2` | 运行期自检与分级反制 | 低（一次初始化） |

设计原则：**产物离线自洽**。guard 逻辑、字节码、解密常量、签名摘要全部在构建期烧进 `.so`，运行期不依赖任何服务器；服务端下线不影响已交付产物。

## 仓内构成

```
lua2c/          编译器（C → 生成 AOT C 源）
  src/          codegen / emit / inline_rt / seedemit / seedkdf / scan / runner
  CMakeLists.txt
jni/lua/        Lua 5.5.1 fork：bvmp 载入与取指（lundump.c / lvm.c / lobject.h …）
jni/luajava/    宿主桥（JNI），含 AOT 载入扩展点
docs/           规格与实测记录（唯一基线文档）
```

## 构建

`lua2c` 必须用**同一个 CMake 工程**构建，保护参数要与目标运行时一致——手工 `gcc` 拼出来的二进制会退回默认保护位，导致产物在运行端多解/少解一次编码而静默损坏。

```bash
cmake -S lua2c -B build -DLUA_SRC=$(pwd)/jni/lua
cmake --build build -j
./build/lua2c --version     # 必须与 jni/lua/CMakeLists.txt 的 LUA_PROTECT_* 一致
```

运行时侧（`jni/lua`）按 Android NDK 常规方式构建为静态库，链接进宿主 `.so`。

## 用法

```bash
# 基本转译
lua2c app.lua mod.lua -o app.c --root .

# 常用加固组合
lua2c app.lua -o app.c \
  --obf-const --obf-depth 3 \
  --flatten-selective --block-shuffle \
  --bvmp=isa,kstream,omask,dtab,kidx,kconst \
  --guard-integrity --guard-hook --guard-emulator --reaction r1 \
  --scrub-vmp-str --gs-ext --rand-upnames --emit-multiform
```

`lua2c` 无参数运行会打印完整 flag 清单与各档 preset。

## 不在本仓

宿主平台（构建调度、控制台、计价、缓存）、联网模块、设备侧防篡改交付件、以及内部实验脚本与基准夹具。本仓只含**保护链本身**：编译器 + 运行时 fork + 宿主桥。

## License

Apache-2.0，见 `LICENSE`。
