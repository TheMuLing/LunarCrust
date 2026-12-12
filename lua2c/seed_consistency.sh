#!/bin/bash
# P0-2/P1-11/P1-12 两端一致性断言（构建期调用）
#   用法: seed_consistency.sh <16hex-seed> <lua2c> [outdir]
#   行为: seedemit 生成头 → 解析头内派生值 → 与 `lua2c --version`
#         的 seed_* 字段逐项比对；任一不等 exit 3（两端异头 = dump/load
#         头校验必失败，宁可构建期炸）。
set -uo pipefail
SEED="${1:?用法: seed_consistency.sh <16hex> <lua2c> [outdir]}"
L2C="${2:?缺 lua2c 路径}"
OUT="${3:-$(dirname "$L2C")/seed}"
HERE="$(cd "$(dirname "$0")" && pwd)"
TAG=bak_seedgen
mkdir -p "$OUT"
if [ ! -x "$HERE/build-linux/seedemit" ] && [ ! -x "$HERE/build-seed0/seedemit" ]; then
  echo "seed_consistency: 缺 seedemit（先 cmake --build poc）" >&2
  exit 2
fi
EMIT="$HERE/build-seed0/seedemit"; [ -x "$HERE/build-linux/seedemit" ] && EMIT="$HERE/build-linux/seedemit"
"$EMIT" "$SEED" "$OUT/l2c_seed_gen.h" || exit 2

hdr() { sed -n "s/^#define $1[[:space:]]*//p" "$OUT/l2c_seed_gen.h" | head -1 | sed 's/u$//'; }
exp_key=$(hdr L2C_SEED_PROTECT_KEY)
exp_tag=$(hdr L2C_SEED_TAG)
exp_mcc=$(hdr L2C_SEED_MAXCCALLS)
exp_int=$(hdr L2C_SEED_LUAC_INT)

ver=$("$L2C" --version 2>/dev/null) || { echo "seed_consistency: lua2c --version 失败" >&2; exit 3; }
got_tag=$(printf '%s' "$ver" | sed -n 's/.*seed_tag=\(0x[0-9a-fA-F]*\).*/\1/p')
got_key=$(printf '%s' "$ver" | sed -n 's/.*seed_key=\(0x[0-9a-fA-F]*\).*/\1/p')
got_mcc=$(printf '%s' "$ver" | sed -n 's/.*maxccalls=\([0-9]*\).*/\1/p')
got_int=$(printf '%s' "$ver" | sed -n 's/.*seed_int=\(0x[0-9a-fA-F]*\).*/\1/p')

norm() { printf '%s' "$1" | tr 'A-FX' 'a-fx' | sed 's/u$//'; }
echo "seed_consistency: 头 tag=$(norm "$exp_tag") key=$(norm "$exp_key") int=$(norm "$exp_int") mcc=$exp_mcc"
echo "seed_consistency: lua2c tag=$got_tag key=$got_key int=$got_int mcc=$got_mcc"
fail=0
[ "$(norm "$exp_tag")" = "$(norm "$got_tag")" ] || { echo "  MISMATCH seed_tag"; fail=1; }
[ "$(norm "$exp_key")" = "$(norm "$got_key")" ] || { echo "  MISMATCH seed_key（dump/load 密钥不一致）"; fail=1; }
[ "$(norm "$exp_int")" = "$(norm "$got_int")" ] || { echo "  MISMATCH seed_int（LUAC_INT 不一致）"; fail=1; }
[ "$exp_mcc" = "$got_mcc" ] || { echo "  MISMATCH maxccalls"; fail=1; }
if [ $fail -ne 0 ]; then
  echo "FATAL: 两端种子常量不一致 —— 运行期 dump/load 头校验必失败。exit 3"
  exit 3
fi
echo "seed_consistency: OK（两端同头）"
