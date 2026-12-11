# CI 四个红叉：根因与修复

> 对应 issue #27「修复所有问题」的第二次运行结果。
> 四个 job 红，看起来是四件事，实际是两件半。

## 一、先看证据

`strict` 的日志里这一行是关键，其余三个 job 都是它的变体：

```
/usr/bin/ld: /tmp/ccs2iKm8.o: in function `boss_policy_main':
policy_cli.c:(.text+0x610): multiple definition of `boss_policy_main';
/tmp/ccpRa3gv.o:policy.c:(.text+0x4a0): first defined here
```

`policy.c` —— 这个文件在上一版就删掉了，策略引擎已经整体搬进 `rust/src/policy.rs`，
`Makefile` 的 `SRCS` 里也没有它。但**仓库里还有**。

原因是交接方式：整包覆盖上传不会删除旧文件。覆盖之后 `src/policy.c` 与
`src/policy_cli.c` 并存，两边都定义 `boss_policy_main`。

于是：

| job | 现象 | 链路 |
|---|---|---|
| `strict` | multiple definition | `cc src/*.c` 把两个都编了 |
| `compat` | 「老客户端构建失败」 | v1 client 用 `src/*.c` 编译，`2>/dev/null` 把错误吞了 |
| `Android (NDK)` | 4 个 ABI 全灭 | `SRCS="$(ls src/*.c)"` 同因；日志写进 `build/ndk/*.log` 没打印 |
| `suites` → stage2 | 6 项全 FAIL | 与残留无关，是非 root 下的两个独立问题（见第三节） |

所以不是"代码坏了"，是"树里多了一个早就该消失的文件"，而所有构建入口都用通配符。

## 二、修法：让构建不再猜

### 1. 源码清单只有一个来源

`Makefile` 新增：

```make
print-srcs:
	@echo $(SRCS)
```

所有需要"编 C 源码"的地方改成 `SRCS=$(make -s print-srcs)`：

- `.github/workflows/ci.yml`（strict 的 6 个 `-std`、无宏编译、clang 复核、失败诊断）
- `.github/workflows/release.yml`（aarch64 Linux 产物）
- `tools/compat_test.sh`（v1 老客户端）
- `tools/run_ipc_test.sh`（fallback 重编）
- `build/build-ndk.sh`（4 个 ABI）

`SRCS` 本来就必须随源码增删而改；通配符只是省了这一步，代价是把"不该在树里的文件"
也编进来。现在多写一行 `make`，换掉一整类只在 CI 才复现的故障。

### 2. 加一道树卫生检查

`tools/tree_guard.sh`：判定标准是「`src/*.c` 里所有不在 `SRCS` 中的文件」，
不写死文件名——将来再删任何一个 `.c`，规则自动覆盖。

```
⚠️ 这些文件在 src/ 里但不在构建清单中：
     src/policy.c   （237 行）
     src/mntinfo.c  （119 行）
确认是旧版残留后请删掉：
    git rm -f src/policy.c src/mntinfo.c
```

CI 环境（`CI=true`）下会自动把它们移到 `/tmp/boss-stale-src/` 再继续，
避免"一个早就该删的文件"把整个 PR 卡死；本地跑只警告不动手。

同时检查 `build/` 下有没有被 git 跟踪的产物——那会让 CI 跑到上一次提交的旧二进制，
症状是"改的代码不生效"，比编译错误难查得多。

### 3. 不再吞编译错误

`compat_test.sh` 原来：

```bash
cc ... src/*.c "$RUSTLIB" -ldl 2>/dev/null || { echo "老客户端构建失败"; exit 1; }
```

编不过只剩一句"构建失败"，真正原因（重复定义？缺符号？）被丢进 `/dev/null`。
现在 stderr 直接进日志，只在成功时闭嘴。

## 三、stage2：不是残留，是非 root

`suites` 里 stage2 的 6 项全 FAIL，日志长这样：

```
[FAIL] 转发了 ''（期望 second_stage）
tools/stage2_test.sh: line 75: /sepolicy: Permission denied
[FAIL] 找不到真实 init 时返回 1（期望 127）
```

两个独立原因：

**① `boss init` 在非 root 下拒绝执行。** 这是对的——真机上 init 永远是 root。
但脚本要验的是"阶段参数有没有被转发"，和权限毫无关系。CI runner 是普通用户，
于是整段被这条检查挡住。加了一个显式旁路：

```c
/* 只对 init 生效，名字里带 TEST；真机 init 环境是干净的 */
BOSS_TEST_NONROOT_INIT=1
```

**② 假策略源写在 `/sepolicy`。** runner 非 root，`echo fake > /sepolicy` 直接
Permission denied，后面"pending 有没有落盘"全部连锁失败。改成：

```bash
export BOSS_SEPOLICY_SRC=$WORK/sepolicy     # find_policy() 认这个变量
```

`src/selinux.c` 的 `find_policy()` 加了三行读它。真机上没人设这个变量，
行为一字不变。

现在 root 与非 root 都是 `PASS=6 FAIL=0 SKIP=2`（2 项是"需要真机 /sys/fs/selinux/load"，
本来就验不到）。

## 四、NDK：还有第二个真因

即使解决了 `policy.c` 残留，Android job 仍然会红——这一点在本地用 NDK r27c
真跑了一遍才发现：

```
ld.lld: error: undefined symbol: rust_eh_personality
>>> referenced by compiler_builtins... (DW.ref.rust_eh_personality)
>>> in archive rust/target/aarch64-linux-android/release/libboss_core.a
```

两个问题叠在一起：

1. **`build-ndk.sh` 从来没编过 Rust 交叉库。** `rust/build.sh android` 一直存在，
   但没人调用；链接命令里也没有 `libboss_core.a`。所以就算源码干净，也是
   `undefined reference to boss_policy_load`。
2. **`panic = "abort"` 消不掉 `rust_eh_personality` 的引用。** 动态链接时它由
   bionic 的 libunwind 提供，所以 `-fPIE -pie` 能过、`-static-pie` 过不了。
   ramdisk 里必须是静态的，于是四个 ABI 全部落到最后一个动态候选——
   产出的二进制在设备上没有动态链接器可用，开机即失败。

修法：

- `build-ndk.sh` 每个 ABI 先 `rust/build.sh android <cc> <target>`，再链接
  `rust/target/<target>/release/libboss_core.a`；
- `rust/src/lib.rs` 补一个空实现（我们不做 unwinding，它只用于满足链接器）：

```rust
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}
```

- 失败时打印 `build/ndk/<abi>.log` 的尾部。以前只留一句
  "所有候选都没产出 ET_DYN"，真实原因（重复定义 / 缺符号）全在日志里，
  等于让人从头猜。

### 顺带：体积

静态链接会把整份 bionic 拉进来，arm64 是 **2.6MB**。ramdisk 是硬约束，
所以加了 `-ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-s -Wl,--icf=all`：

| ABI | 优化前 | 优化后 |
|---|---|---|
| arm64 | 2,608,200 | **436,392** |
| arm | 2,045,576 | **293,604** |
| x86_64 | 2,368,232 | **435,112** |
| x86 | 2,232,796 | **449,092** |

四个产物都是无 `PT_INTERP`、无 `DT_NEEDED`、`.dynsym` 只剩空条目的真静态 PIE，
`PT_TLS` 对齐与 16KB 页对齐都过 `elf_fix.py --check`。

## 五、验证

| 项目 | 结果 |
|---|---|
| 4 个 ABI（NDK r27c，`STRICT=1`） | 全部 `-static-pie` 一次通过 |
| strict（7 个 `-std`，树里**故意留着** policy.c / mntinfo.c） | 通过 |
| compat（同样留着残留文件） | 28/28 |
| stage2（root） | 6/6 + 2 SKIP |
| stage2（非 root，模拟 runner） | 6/6 + 2 SKIP |
| 全套 11 个脚本（root） | 全绿 |
| 全套 11 个脚本（非 root，干净属主） | 全绿 |
| parity | 策略 325/325、挂载 59 条一致 |

## 六、你需要做的一件事

CI 绿了不代表仓库干净。那份 `src/policy.c` 还在你的工作区里，下次交接还会被带走。
在仓库根目录跑一次：

```bash
git rm -f src/policy.c src/mntinfo.c
git commit -m "删掉已由 rust/ 取代的旧实现"
```

不确定还有没有别的残留，跑 `bash tools/tree_guard.sh` 会列出来。
