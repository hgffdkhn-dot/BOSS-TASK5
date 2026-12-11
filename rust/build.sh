#!/usr/bin/env bash
# 构建 Rust 核心（libboss_core.a）。
#
#   bash rust/build.sh            主机（Linux，逻辑验证 / 冒烟测试用）
#   bash rust/build.sh android <ndk-clang> [target]   交叉编译（默认 aarch64）
#
# 交叉编译前置：
#   rustup target add aarch64-linux-android
# Android 上没有 Rust 的 target 时，这一步会明确失败并给出一行修复命令，
# 而不是留下一个"上次主机编的 .a 被错链进手机二进制"的静默错误。
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
mode="${1:-host}"

if [ "$mode" = "host" ]; then
    cargo build --release --manifest-path "$here/Cargo.toml"
    echo "产物: $here/target/release/libboss_core.a"
    exit 0
fi

if [ "$mode" != "android" ]; then
    echo "用法: $0 [android <ndk-clang>]" >&2
    exit 2
fi

ndk_cc="${2:-}"
if [ -z "$ndk_cc" ]; then
    echo "缺少 NDK clang 路径（make 目标会把 ANDROID_CC 传进来）" >&2
    exit 2
fi

target="${3:-aarch64-linux-android}"
if ! rustc --print target-list | grep -qx "$target"; then
    echo "未知 target: $target" >&2
    exit 1
fi
if ! rustup target list --installed 2>/dev/null | grep -qx "$target"; then
    echo "未安装 Rust 标准库: $target" >&2
    echo "  修复: rustup target add $target" >&2
    exit 1
fi

# 链接器必须显式指定：cargo 不会自己猜到 NDK 里的 aarch64 clang
RUSTFLAGS="-C linker=$ndk_cc -C link-arg=-static-libgcc" \
    cargo build --release --target "$target" --manifest-path "$here/Cargo.toml"

echo "产物: $here/target/$target/release/libboss_core.a"
