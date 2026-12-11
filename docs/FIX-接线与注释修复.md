# 接线与注释修复（2026-12-11）

这一轮没有加新功能，只修"**代码在、但接线错了 / 没接上 / 注释还在说旧话**"的地方。
起因是全仓扫了一遍"功能做出来但没启用、或只做了一半"的位置，共 13 处；
下面按"一用就挂 → 假接线 → 没启用 → 注释与文档"分组，每条都给根因与验证方式。

---

## 一、一用就挂（逻辑错或必然失败）

### 1.1 修补页点"分析"或"修补"会永久卡死

**位置**：`app/.../data/PatchRepository.kt`

**根因**：`run()` 内部已经 `serial { lock.withLock { … } }`，而
`probe()` / `inject()` / `injectKeepTrailing()` / `analyzeJson()` 又各自包了一层
`serial { run(...) }`。kotlinx 的 `Mutex` **不可重入**，第二次 `withLock` 直接
永久挂起，页面的 `busy` 再也不变回 false。

**改法**：新增 `runRaw()`（不取锁，假定调用方已持有），四处内部调用改用它；
串行边界只保留最外层。同时在类注释与 `serial()` 的 KDoc 里把"不可重入"写成红线。

**验证**：`probe`/`inject` 只经过一次 `withLock`；`analyze()` 依赖的 `run("analyze"…)`
仍然走 `serial`（单层）。

### 1.2 `boss policy del` 是空操作（安全语义错误）

**位置**：`src/policy_cli.c`

**根因**：旧实现 `fopen(path,"a")` 追加一行 `# removed: uid 10001`。
而 `policy_load` 在分词前把 `#` 之后整段丢掉 —— 那行是注释，原规则**原封不动
继续生效**。用户以为撤销了授权，实际仍然放行。

**改法**：改成按行重写（临时文件 + `rename`）：

- `del`：删掉匹配 `kind id` 的整行；**没有任何匹配时返回 1 且不碰原文件**
  （旧实现无论如何返回 0，脚本无法感知"没删到"）。
- `add`：同 `kind+id` 的首条**原位替换**，多余的重复项删除；没有则追加。
  这样重复 add 不会让文件无限膨胀，`policy_decide` 的"同类型后写覆盖"语义也不变。
- 注释、空行、用户自己的排版全部原样搬过去（这也正是**不**用
  "policy_load → 整体重写"的原因：那会把注释全洗掉）。
- 分词规则与 `rust/src/policy.rs` 的 `is_delim` / `Tokens` 严格对齐，
  否则会出现"CLI 认为不是规则行、引擎认为是"的分叉。

**踩到的坑（值得记）**：第一版 `classify_rule()` 用最后一个 token 的长度去截
第二个 token，于是 `del uid 1000` 把 `uid 10001` 删了、`del uid 10001` 删不掉。
长度必须在取完第二个 token 时**当场存下来**。已修。

**验证**：`make test` 后手工跑了 8 组：新增 / 重复 add 改值 / 精确 del /
del 不存在 / del 注释里出现的值 / 空文件 add / 无换行结尾 add / 只读文件。

### 1.3 首页"init 接管"恒为未生效（误报）

**位置**：`BossRepository.status()` + `bossinit.c` 的 `cmd_probe`

**根因**：旧判据是 `/proc/1/exe` 的 readlink 里有没有 `boss`。但
`cmd_stage2` 在完成早期注入后**必然** `execv(/init.real)` 把执行权交还备份的
原厂 init（不交还就是顶替 init，风险更大）。所以稳定态下 pid 1 一直是原厂 init，
这条判据**恒为 false** —— 首页永远挂一条红色"接管未生效"。

**改法**：

- C 侧 `cmd_probe` 增加两个字段：
  - `HIJACK_ACTIVE`：1 = `/system/bin/init`（或切根前的 `/system/system/bin/init`）
    上有挂载；2 = `/init` 里的第二阶段路径被 hexpatch 成 `/data/bossinit`；0 = 没有。
  - `PID1_EXE`：pid 1 当前跑的是哪个文件，排障旁证（`/init.real` = BOSS 来过）。
- App 侧改解析这两个字段；`BossStatus` 增加 `hijackNeeded`，
  老布局（legacy_root）显示"无需接管"而**不再误报告警**。

**验证**：`./build/boss init probe` 在容器里输出
`LAYOUT:legacy_root / HIJACK_NEEDED:0 / HIJACK_ACTIVE:0 / PID1_EXE:…`，
App 侧对应显示"无需接管（老布局）"。

### 1.4 `boss sh` 需要的 busybox 没有任何人提供

**位置**：`src/sh.c`、`boss_install()`、README 与三份 docs

**根因**：文档三处写"busybox 由 App 释放到 /data/adb/boss/bin"，但仓库里没有这个
二进制、App 侧也没有释放逻辑（`grep -r busybox app/` 零结果）。无 Magisk 的设备上
`boss sh` 永远走退化分支，而报错只说"应放在 …"，不说"没人会替你放"。

**改法**：

- 文档全部改成事实：**仓库与 App 都不附带 busybox**，需自行放置或复用 Magisk 的。
- `find_busybox()` 支持 `BOSS_BUSYBOX=/path/to/busybox` 覆盖（排障时不必改 PATH 或覆盖文件）。
- 找不到时的提示补上 `boss applet install-busybox` 这条正路。

---

## 二、假接线（UI 声称做了，实际没做）

### 2.1 模块页"刷新"只弹一句 toast

`ModuleScreen.kt` 的按钮执行 `vm.toast("plan 结果见下"); plan = null`，
而 `plan` 是页面局部变量、全文再无渲染；`BossViewModel` 没有 `modulePlan()`。

现在：`BossViewModel.loadModulePlan()` → `BossRepository.modulePlan()` →
`boss module plan`，结果进 StateFlow，UI 用等宽字体渲染（可滚动，最多 260dp），
并显示行数。`modulePlan()` 的返回类型从 `String` 改成 `BossIpc.Result`，
因为退出码也要给人看。

> 附带修掉一个 Kotlin 陷阱：空态文案原本写成 `plan?.let{…} ?: run{…}`。
> `let` 的返回值是 lambda 最后一句（`Text(...)`，Unit，非 null），所以 `?:` 右边
> **永远不会执行** —— 空态提示一辈子看不到。已改成 `if/else`。

### 2.2 隐藏页"生成 props.conf 模板"谎报成功

按钮原来直接弹 toast "模板已写入 props.conf"，`BossCli.hidePropsTemplate()`
定义了但零调用。现在真的走 `boss hide props --save-template`，
成功/失败由退出码决定，提示里带实际路径。

### 2.3 `boss_install()` 不建 applet symlink

README 与文档都把 `/data/adb/boss/bin/` 描述成"applet symlink 都在这里"，
但 install 只拷二进制 + 建 policy.conf，symlink 要靠用户手动跑
`boss applet install`。漏跑的症状是 `su` 找不到、而 `boss xxx` 却能跑。

现在 `boss_install()` 里调用 `install_applets()`：遍历 applet 表建 symlink，
**已指向同一目标就跳过**（避免每次开机 unlink+symlink 出现"短暂查不到"的窗口）。

**验证**：`./build/boss init install` 后 `bin/` 下 17 个 symlink 全部指向
`/data/adb/boss/boss`；再跑一次数量不变（幂等）。

---

## 三、做了但没启用

### 3.1 六套验收脚本从未进 CI

`tools/selinux_test.sh`（24）、`sepol_backend_test.sh`（25）、
`stage2_test.sh`、`hijack_test.sh`、`contract_test.sh`（18）、
`run_ipc_test.sh`、`manager_flow_test.sh` 以及 `tests/parity/run.sh`
（策略 325 组 + 挂载表）**没有任何 workflow 调用**，只能手工跑。

`ci.yml` 新增 `suites` job 全部挂上。同时修掉两个"让它看起来是绿的"的坑：

- `ci.yml` 的 strict job 直接 `cc src/*.c`，**没链 Rust 静态库** →
  undefined reference。现在先 `cargo build --release` 再链接。
- `contract_test.sh` / `run_ipc_test.sh` / `manager_flow_test.sh` 里写死了
  已删除的 `policy.c`、`mntinfo.c`，编译失败后 `|| echo "SKIP"` —— 
  contract_test 因此**"绿"了很久**。现在改成 `policy_cli.c` + 链 `RUSTLIB`，
  编译失败直接 FAIL 并打印错误。

### 3.2 release 无签名配置

`app/build.gradle.kts` 的 `release` 块没有 `signingConfigs`，产物只能用 debug key
签（不能分发）或 unsigned（装不上）。

现在读仓库根的 `keystore.properties`（模板 `keystore.properties.example`，
已 `.gitignore`）：有就签，没有就产出 `app-release-unsigned.apk` ——
**文件名本身写着未签名**，比悄悄用 debug key 签一个看起来正常的包安全。

### 3.3 `policy/boss_file_contexts` 零消费者且会误导

文件头写着"manifest 的 context 必须改成 boss_exec"，但：

1. `payload/manifest.json` 用的是 `rootfs`；
2. `boss.rule` 里 `allow untrusted_app boss_exec file execute` 是**注释掉的**；
3. `boss selinux label` 的默认上下文硬编码为 `boss_file`，不读这个文件。

照着它改任何一处都会坏（最典型：shell 调不动 boss）。现在在文件头写明
"当前不参与任何自动流程"，并列出"要启用得同时改哪三处"。

### 3.4 测试之间的互相污染

`boss module mount` 会在 `BOSS_DIR/tmp/mirror` 建 overlay；测试把 BOSS_DIR 指到
`/tmp/boss-test` 时这些挂载落在 /tmp 里，脚本退出不卸，下一个脚本
`rm -rf` 就 EBUSY。同时 daemon 用的是**抽象** socket（名字固定 `@bossd`，全机一个），
上一个脚本没杀干净，下一个脚本会连到**别人的** BOSS_DIR。

症状统一是"单独跑都绿，连着跑就有一两个失败"，且失败信息指向错的脚本。
新增 `tools/_cleanup.sh`：`boss_cleanup_mounts`（按 mountinfo 由深到浅 `umount -l`）
+ `boss_stop_daemons`（按 `/proc/*/comm` 前缀匹配，零误杀）。四个会起 daemon /
建挂载的脚本都接上了 `trap … EXIT`。

**验证**：11 个脚本串行连跑三轮，全绿，且跑完 `/proc/self/mountinfo` 无残留。

---

## 四、注释与文档（本轮的重点之一）

仓库是接力做的，很多注释描述的是"当时的状态"，代码改完后没跟着改，
读的人会按错误的前提去排查。本轮统一处理：

| 位置 | 过时的说法 | 现在 |
|---|---|---|
| 全仓 11 处（README、5 份 docs、App 一条文案） | "`ls -l /proc/1/exe` 指向 boss = 劫持成功" | 改成 `boss init probe` 看 `HIJACK_ACTIVE`；并解释为什么 exe 判据恒为 false，`/init.real` 才是旁证 |
| `PatchRepository` 大段注释 | "上游 Java 绑定拼装 bug，三个辅助方法全不能用" | 上游 0.2.0 已修；改成"历史 + 现在为什么仍自拼 argv"（keep-trailing 等 flag 上游没暴露、单点构造、子命令必须在 argv[0] 是契约） |
| `src/bossinit.c` ×2、`src/boss.h`、`src/manager.c`、`docs` ×2 | 指向 `src/mntinfo.c` / `src/policy.c` | 这两个文件已删，实现搬进 `rust/src/{mnt,policy}.rs` |
| `.github/workflows/task5.yml` | mntinfo-guard 只扫 `src/*.c`，数到 0 就报"第二份实现" | 跨 `src/*.c` 与 `rust/src/*.rs` 一起扫；`boss_mount_scan` 定义数改查 Rust |
| `README` 状态表 | "v0.2（2SI init 接管）待做"、"255 条规则" | v0.2 已交付（待真机验）、267 条规则 |
| `docs/TASK4` 能力表 | 文件标签 "❌ → ✅" | 标明只有 `boss selinux label` 可用，file_contexts 未接入 |
| `BossCli` | 一堆方法看起来都在用 | 文件头列出 11 个**没有 UI 入口**的方法，避免误以为界面已提供 |

明确**保留**的留白（诚实声明，不算缺陷）：`daemon.c` 的 `arg_blob` 留给 v2、
`hide.c` 的 zygisk 式进程隔离、`pty.c` 的多实例 pts。

---

## 五、卫生

- 删除仓库根两个 0 字节垃圾文件 `Compilation`、`Task`（重定向误创建）。
- `applet.c` 的 `cmd_init` 两个分支完全相同，合并成一行。
- 删除零调用者的 `PatchViewModel.refreshOutputs()`、`BossRepository.systemless()`
  （`patch()` 成功后会自己刷新产出；`systemless` 状态已由 `status()` 或 `verify()` 负责）。
- `.gitignore` 增加 `keystore.properties` / `*.jks` / `*.keystore`。

---

## 六、验证结果

主机（Ubuntu 22.04，root 与普通用户都跑过）：

| 套件 | 结果 |
|---|---|
| smoke（端到端） | 28 / 28 |
| compat（向下兼容，含 v1 客户端） | 28 / 28 |
| component（任务3 组件） | 36 / 36（1 SKIP） |
| hide | 17 / 17（1 SKIP） |
| systemless | 17 / 17 |
| selinux | 24 / 24 |
| hijack | 16 / 16（2 SKIP） |
| stage2 | 6 / 6（2 SKIP） |
| contract（CLI 契约） | 18 / 18 |
| run_ipc（两种身份各 10 项） | 20 / 20 |
| manager_flow（manager + 弹窗） | 全部通过 |
| sepol_backend（内置 libsepol） | 25 / 25 |
| parity（Rust vs C 冻结实现） | 策略 325 / 325，挂载 59 条一致 |

串行连跑三轮无互相污染；`make` / `make test` / `make static` / `make sepol` 零警告。

**没有验的**：App 侧的 Kotlin 改动没有编译器可用（沙盒无 Android SDK），
只做了结构与引用检查；`init` 接管的真机行为、AVB 签名仍属"只能上机"的部分。
