#!/bin/bash
# 差分验收：Rust 引擎 vs 冻结的 C 参考实现。
#
# tests/parity/ref/ 下那两份 .c 是迁移前的原版（policy.c / mntinfo.c），
# **不参与产品构建**，只作为"行为基准"存在。换实现时唯一的可信判据是
# 同一批输入下两边输出逐字节相同，而不是读代码判断"应该一样"。
#
# 用法：bash tests/parity/run.sh [随机轮数]
set -u
cd "$(dirname "$0")/../.."

CC=${CC:-cc}
CFLAGS="-O2 -std=c11 -w -DBOSS_DIR=\"/tmp/boss-test\" -I src"
RSLIB=rust/target/release/libboss_core.a
STUB=tests/parity/stubs_ref.c
REF=tests/parity/ref

[ -f "$RSLIB" ] || bash rust/build.sh >/dev/null 2>&1 || { echo "Rust 库构建失败"; exit 1; }
mkdir -p build

build() {  # build <out> <driver> <impl...>
    local out="$1" drv="$2"; shift 2
    $CC $CFLAGS -o "$out" "$drv" "$@" || { echo "构建失败: $out"; exit 1; }
}

build build/parity-ref tests/parity/policy_dump.c "$REF/policy.c" "$STUB"
build build/parity-rs  tests/parity/policy_dump.c "$RSLIB" "$STUB"
build build/mount-ref  tests/parity/mount_dump.c  "$REF/mntinfo.c" "$STUB"
build build/mount-rs   tests/parity/mount_dump.c  "$RSLIB" "$STUB"

echo "== 1. 策略引擎差分（含 ensure 落盘字节与权限）=="
python3 tests/parity/fuzz_policy.py "${1:-300}" || exit 1

echo "== 2. 挂载表解析差分（实时 /proc/self/mountinfo）=="
if diff <(./build/mount-ref) <(./build/mount-rs) >/tmp/mount-parity.diff; then
    echo "  ✓ 一致：$(./build/mount-rs | head -1)，含 is_boss 判定与 ro_parts 顺序"
else
    echo "  ✗ 不一致，差异见 /tmp/mount-parity.diff"
    head -20 /tmp/mount-parity.diff
    exit 1
fi
