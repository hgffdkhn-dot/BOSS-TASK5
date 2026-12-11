#!/bin/bash
# 测试公共收尾：卸掉测试目录下的挂载。
#
# 为什么要这个东西：
#   `boss module mount` 会在 BOSS_DIR/tmp/mirror 下建 overlay 挂载。测试把
#   BOSS_DIR 指到 /tmp/boss-test 时，这些挂载就落在 /tmp 里。脚本退出时不卸，
#   下一个脚本的 `rm -rf /tmp/boss-test` 立刻 EBUSY —— 症状是"单独跑都绿，
#   连着跑就有一两个莫名其妙失败"，而失败信息（"无法清理测试目录"）指向的是
#   下一个脚本，不是真正留下的那个。CI 里所有套件在同一个 job 里顺序跑，
#   不清理就必然踩。
#
# 只卸**指定目录下**的挂载，不碰系统挂载：参数是测试用的 BOSS_DIR。

boss_cleanup_mounts() {
    local d="${1:-/tmp/boss-test}"
    [ -d "$d" ] || return 0

    # 由深到浅：父挂载先卸会让子挂载变成"不可见但仍在"，
    # 之后再 rm -rf 依然 EBUSY，而且 findmnt 也查不到——最难受的一种残留。
    while read -r mnt; do
        [ -n "$mnt" ] && umount -l "$mnt" 2>/dev/null
    done < <(
        awk -v p="$d" 'index($5, p) == 1 { print length($5) " " $5 }' /proc/self/mountinfo 2>/dev/null \
            | sort -rn | cut -d' ' -f2-
    )
    return 0
}

# 没有 umount 的环境（几乎不存在）：退化成空操作，别把脚本带崩。
if ! command -v umount >/dev/null 2>&1; then
    boss_cleanup_mounts() { :; }
fi

# ------------------------------------------------------------------
# 停掉所有 BOSS daemon（含测试夹具）。
# ------------------------------------------------------------------
# 为什么必须做：daemon 用的是**抽象** unix socket，名字固定为 "@bossd"
# （src/boss.h 的 BOSS_SOCK_NAME），与 BOSS_DIR 无关。也就是说全机只能有
# 一个 daemon：上一个测试脚本没杀干净，下一个脚本的客户端会连到**别人的**
# BOSS_DIR——策略是别人的、日志写去别人的目录，症状是"单独跑全绿、连着跑
# 就有一半失败"，而失败信息指向的是当前脚本。
#
# 不用 `pkill -f`：会匹配到命令行里恰好带这些字的 shell（包括测试脚本自己）。
# 按 /proc/<pid>/comm 前缀匹配，零误杀；comm 最多 15 字符，所以用前缀。
boss_stop_daemons() {
    local p c pid
    for p in /proc/[0-9]*; do
        pid="${p#/proc/}"
        c=$(cat "$p/comm" 2>/dev/null) || continue
        case "$c" in
            boss|boss-*) kill "$pid" 2>/dev/null ;;
        esac
    done
    # 给它一点时间释放 socket；抽象 socket 在进程退出时立即消失，但
    # 正在处理的请求可能还要收尾。
    local i
    for i in 1 2 3 4 5 6 7 8 9 10; do
        local alive=0
        for p in /proc/[0-9]*; do
            c=$(cat "$p/comm" 2>/dev/null) || continue
            case "$c" in boss|boss-*) alive=1; break ;; esac
        done
        [ "$alive" -eq 0 ] && break
        sleep 0.1
    done
    return 0
}

