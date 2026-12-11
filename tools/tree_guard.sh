#!/bin/bash
# 源码树卫生检查：找出"已经不该在树里、但还躺在树里"的文件。
#
# 为什么需要它：
#   这份仓库是接力做出来的，交接方式是**整包覆盖**而不是 git merge。
#   覆盖不会删除旧文件——src/policy.c 明明已经被 rust/src/policy.rs 取代、
#   也从 Makefile 的 SRCS 里拿掉了，但只要旧工作区里还有这个文件，
#   它就会跟着上传，然后：
#     · cc src/*.c        → policy.c 与 policy_cli.c 都定义 boss_policy_main
#                           → "multiple definition"，strict / compat / android 三个 job 同因红
#     · git status 里一堆"已删除但没提交"的文件，下一次交接继续带着
#   这类问题本地永远复现不了（本地树是干净的），所以只能在 CI 上兜。
#
# 判定标准：**src/*.c 里所有不在 Makefile SRCS 中的文件**。
# 不写死文件名——将来再删任何一个 .c，这条规则自动覆盖。
#
# 用法：
#   bash tools/tree_guard.sh          # 发现残留：警告 + 在 CI 上自动移走
#   STRICT=1 bash tools/tree_guard.sh # 发现残留：直接失败（清理时用）
set -u
cd "$(dirname "$0")/.."

RC=0
SRCS=$(make -s print-srcs)

echo "== 源码树卫生 =="
echo "  构建清单：$(echo $SRCS | wc -w) 个文件"

EXTRA=""
for f in src/*.c; do
    [ -f "$f" ] || continue
    case " $SRCS " in
        *" $f "*) ;;
        *) EXTRA="$EXTRA $f" ;;
    esac
done

if [ -n "$EXTRA" ]; then
    echo
    echo "  ⚠️ 这些文件在 src/ 里但不在构建清单中："
    for f in $EXTRA; do
        echo "       $f   （$(wc -l < "$f") 行）"
    done
    echo
    echo "  它们不会被 make 编进去，但会被任何 cc src/*.c 编进去。"
    echo "  如果其中还有同名符号（典型：已删除的 src/policy.c 里的 boss_policy_main），"
    echo "  结果就是 multiple definition —— 而本地干净树永远复现不出来。"
    echo
    echo "  确认是旧版残留后请删掉："
    echo "      git rm -f$EXTRA"
    echo "  （没进 git 的话直接 rm -f 即可。）"
    echo
    if [ "${CI:-}" = "true" ]; then
        # CI 上直接移走：这个 job 的目的是验代码，不是替仓库做清理决策。
        # 移到 /tmp 而不是删除，日志里还能找回来。
        mkdir -p /tmp/boss-stale-src
        for f in $EXTRA; do mv -f "$f" /tmp/boss-stale-src/ 2>/dev/null || true; done
        echo "  → CI 环境：已移到 /tmp/boss-stale-src/ 后继续（不代表问题已修复）"
    elif [ "${STRICT:-0}" = "1" ]; then
        RC=1
    fi
fi

# build/ 既是产物目录又是 build-ndk.sh 的家，很容易被整目录误提交。
tracked=$(git ls-files build 2>/dev/null | grep -v '^build/build-ndk\.sh$' || true)
if [ -n "$tracked" ]; then
    echo "  ⚠️ build/ 下有被 git 跟踪的产物："
    echo "$tracked" | sed 's/^/       /'
    echo "     它们会让 CI 跑到上一次提交的旧二进制。清理：git rm -r --cached build"
    [ "${STRICT:-0}" = "1" ] && RC=1
fi

if [ "$RC" -eq 0 ]; then echo "  OK"; fi
exit "$RC"
