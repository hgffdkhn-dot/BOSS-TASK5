# BOSS su — 构建
#   make                 主机构建（Linux），用于逻辑验证与冒烟测试
#   make test            同上，但把运行时目录指向 /tmp/boss-test
#   make android-arm64   交叉编译（需要 NDK，见 build/build-ndk.sh）
#   make clean

CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Wno-unused-parameter
LDLIBS  ?= -ldl
EXTRA_CFLAGS ?=

# 注意：src/mntinfo.c 与 src/policy.c 已由 rust/ 里的 boss-core 整体替换
# （挂载表解析 + 策略引擎，C ABI 不变）。src/policy_cli.c 是 `boss policy`
# 命令行的外壳，仍留在 C 侧——它只做 argv 翻译与格式化，不碰判定逻辑。
SRCS := src/main.c src/util.c src/policy_cli.c src/pty.c \
        src/daemon.c src/client.c src/bossinit.c \
        src/applet.c src/resetprop.c src/scripts.c src/module.c \
        src/sepolicy.c src/sh.c src/boot.c src/selinux.c src/sepol_backend.c \
        src/systemless.c src/hide.c \
        src/manager.c src/prompt.c
.DEFAULT_GOAL := all

# 给 CI 与测试脚本用：把"当前源码清单"打印出来。
#
# 存在的理由不是好看。脚本里写 `cc src/*.c` 会在**源码树里有残留旧文件**时
# 把死代码一起编进来：src/policy.c 与 src/policy_cli.c 都定义 boss_policy_main，
# 结果是 "multiple definition" —— 而这份残留只有从旧工作区覆盖式上传时才会出现，
# 本地永远复现不了。CI 上就这么红过一次（strict / compat / android 三个 job 同因）。
#
# SRCS 本来就是"要编哪些文件"的唯一事实来源，让脚本问它，而不是自己猜。
print-srcs:
	@echo $(SRCS)

OUT  := build/boss

# ---- Rust 核心（rust/boss-core） ----
# 产物 libboss_core.a 用 C 侧原有的函数名导出：policy_load / policy_free /
# policy_decide / policy_ensure_file / boss_mount_scan / boss_mount_is_boss /
# boss_ro_parts。C 代码一行不用改，头文件里的声明与结构体布局照旧。
#
# 刻意**不**把 BOSS_DIR 编进 Rust：它通过 util.c 的 boss_dir_str() 取运行时值。
# 否则 `make test` 会链到按 /data/adb/boss 编译的库，而测试二进制指向
# /tmp/boss-test —— 症状是 hide 一条挂载都认不出来，且只有跑起来才发现
# （同类坑见下面 test 目标的注释）。
RUST_DIR   ?= rust
RUST_CARGO ?= cargo
RUST_LIB   := $(RUST_DIR)/target/release/libboss_core.a
RUST_SRCS  := $(wildcard $(RUST_DIR)/src/*.rs) $(RUST_DIR)/Cargo.toml
# Android 目标用 NDK 编出来的同一份库（见 rust/build.sh）
RUST_LIB_ANDROID ?= $(RUST_DIR)/target/aarch64-linux-android/release/libboss_core.a

$(RUST_LIB): $(RUST_SRCS)
	$(RUST_CARGO) build --release --manifest-path $(RUST_DIR)/Cargo.toml
STATIC_OUT := build/boss-static
# 内置 libsepol 用独立产物名：它是**另一个**二进制（多带一份 libsepol）。
# 与 build/boss 共用一个名字的话，跑着"上一个目标留下的产物"而不自知
# （接力须知 4.6），症状只在日志路径、引擎类型这类地方诡异地对不上。
SEPOL_OUT  := build/boss-sepol

all: $(OUT)

$(OUT): $(SRCS) src/boss.h $(RUST_LIB)
	@mkdir -p build
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $(SRCS) $(RUST_LIB) $(LDLIBS)

# 主机侧冒烟测试用：把 /data/adb/boss 换成临时目录。
#
# ⚠️ 必须**无条件重新链接**，不能写成 `test: $(OUT)` 那种带依赖的形式。
# make 看不出 target-specific 的 EXTRA_CFLAGS 变了：只要 build/boss 存在且比源码新，
# 它就一句"已是最新"跳过——于是你跑着上一次 `make` 留下的、BOSS_DIR 指向
# /data/adb/boss 的二进制，症状是日志和 pending 写去了奇怪的路径，极难联想。
# 代价只是每次多一次链接，换来"产物一定对得上当前目标"。
#
# 产物名保持 build/boss：CI 的 payload job 与 components.yml 都按这个名字取件，
# 改名的代价是 CI 直接红。
test: EXTRA_CFLAGS += -DBOSS_DIR='"/tmp/boss-test"'
test: $(RUST_LIB)
	@mkdir -p build
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $(OUT) $(SRCS) $(RUST_LIB) $(LDLIBS)

# 全静态：静态二进制里 dlopen 不可用，关掉它，SELinux 改走 /proc/self/attr/exec。
# 用独立产物名——和 build/boss 混用会让人跑着"另一个 BOSS_DIR 的二进制"而不自知。
static: EXTRA_CFLAGS += -DBOSS_NO_DLOPEN
static: LDLIBS =
static: CC += -static-pie
static: $(STATIC_OUT)

$(STATIC_OUT): $(SRCS) src/boss.h $(RUST_LIB)
	@mkdir -p build
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $@ $(SRCS) $(RUST_LIB) $(LDLIBS)

# 交叉编译：显式传入 clang 即可
#   make android-arm64 ANDROID_CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
ANDROID_CC ?=
android-arm64: rust-android
	@test -n "$(ANDROID_CC)" || (echo "用法: make android-arm64 ANDROID_CC=<ndk-clang>"; exit 1)
	@mkdir -p build/out
	$(ANDROID_CC) -O2 -std=c11 -Wall -Wextra -static -fPIE -pie \
	    -DBOSS_DIR='"/data/adb/boss"' -o build/out/boss $(SRCS) \
	    $(RUST_LIB_ANDROID) -ldl -lm
	@echo "产物: build/out/boss"

# 交叉编译 + 内置 libsepol：真机上真正想要的就是这一份。
# 没有内置后端时，早期注入（selinux_setup）只能靠"设备上恰好有 magiskpolicy"，
# 而那个阶段 /data 还没挂载，等于没有——所以带 sepol 的产物才是路径 A 的本体。
#
# ⚠️ 体积：内置 libsepol 会让二进制变大（主机侧实测 +224KB）。
#    ramdisk 体积是硬约束（接力须知 8.3），上真机前务必确认 boot/init_boot
#    分区放得下；放不下就退回不带 sepol 的产物，功能不残，只是路径 A 不可靠。
android-sepol: rust-android
	@test -n "$(ANDROID_CC)" || (echo "用法: make android-sepol ANDROID_CC=<ndk-clang>"; exit 1)
	@test -d $(SEPOL_DIR)/src || { echo "先跑: bash tools/vendor-sepol.sh"; exit 1; }
	@mkdir -p build/out
	$(ANDROID_CC) -O2 -Wall -Wextra -static-pie \
	    $(SEPOL_CFLAGS) -DBOSS_DIR='"/data/adb/boss"' \
	    -o build/out/boss-sepol $(SRCS) $(SEPOL_SRCS) $(RUST_LIB_ANDROID) -lm
	@echo "产物: build/out/boss-sepol"
	@echo "别忘了过一遍 elf_fix.py + --check（接力须知 4.5 的两个加载门槛）"

# 任务4：把 policy/boss.rule 编进二进制（src/boss_rules.h）。
# 早期注入时 /data 还没挂载，读不到磁盘上的规则文件，所以策略内容必须内嵌。
# 改了 policy/boss.rule 就要跑这个；CI 的 strict job 会校验产物与源一致。
rules:
	python3 tools/gen_rules_h.py

# 任务4 的引擎链第一级：内置 libsepol。
# 前置：bash tools/vendor-sepol.sh（把 libsepol 拉到 external/libsepol）。
#
# 不加这个目标也能正常构建——此时 src/sepol_backend.c 是个返回 -1 的桩，
# 引擎自动落到外部引擎（magiskpolicy / sepolicy-inject / supolicy）。
# 只有需要"不依赖外部引擎"的早期注入时才需要它。
SEPOL_DIR  := external/libsepol
SEPOL_SRCS := $(wildcard $(SEPOL_DIR)/src/*.c)

# libsepol 是 AOSP 第三方源码，警告水平跟我们的代码不是一个量级，
# 单独降噪，别让它淹没 BOSS 自身的警告。
# -I.../src 不能省：libsepol 的 private.h 用尖括号 #include <dso.h>，
# 尖括号不会回退到当前文件目录，少了这一项就是满屏 "dso.h: No such file"。
# -std=gnu11 也不能省：libsepol 内部用了 typeof 这个 GNU 扩展，
# 在严格 -std=c11 下它不会被识别，最后变成 "undefined reference to `typeof'"。
SEPOL_CFLAGS := -I$(SEPOL_DIR)/include -I$(SEPOL_DIR)/src -DBOSS_HAVE_SEPOL \
                -std=gnu11 \
                -Wno-sign-compare -Wno-unused-function -Wno-unused-variable \
                -Wno-strict-prototypes -Wno-pointer-sign -Wno-maybe-uninitialized

# 同 `make test`：无条件重新链接，避免 build/boss-sepol 已存在时
# make 一句"已是最新"把上一份产物留给你。
sepol: EXTRA_CFLAGS += $(SEPOL_CFLAGS)
sepol: SRCS += $(SEPOL_SRCS)
sepol: LDLIBS =
sepol: $(RUST_LIB)
	@test -d $(SEPOL_DIR)/src || { echo "先跑: bash tools/vendor-sepol.sh"; exit 1; }
	@mkdir -p build
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $(SEPOL_OUT) $(SRCS) $(RUST_LIB) $(LDLIBS)
	@echo "产物: $(SEPOL_OUT)（已内置 libsepol 后端，engine 显示为 libsepol）"

# 差分验收：同一批输入下 Rust 引擎与冻结的 C 参考实现必须逐字节相同
parity: $(RUST_LIB)
	bash tests/parity/run.sh

# 只编 Rust 核心（改了 rust/src/*.rs 又不想全量链接时用）
rust: $(RUST_LIB)
	@echo "产物: $(RUST_LIB)"

# Android 目标交叉编译 Rust 核心。前置：rustup target add aarch64-linux-android
# 且 ANDROID_CC 指向 NDK clang（rust/build.sh 会从它推出 linker）。
rust-android:
	@test -n "$(ANDROID_CC)" || (echo "用法: make rust-android ANDROID_CC=<ndk-clang>"; exit 1)
	bash $(RUST_DIR)/build.sh android "$(ANDROID_CC)"

# 测试专用小工具：绕开 applet 层的 needs_root 闸门，直接调 boss_init_main。
#
# 为什么需要：`init` 标了 needs_root=1（真机上由 rc 以 root 调起，非 root 时
# 明确报错是正确语义），但这条闸门挡在 fn 之前，导致 GitHub runner（非 root）
# 上一个 init 不变量都验不到——本地 root 全绿、CI 全红（接力须知坑 7）。
# init 里真正需要特权的只有 mount，参数转发 / 变砖保护 / dry run 都不需要，
# 所以让测试从 applet 层绕过去，而不是去改产品的 root 语义。
#
# BOSS_DIR 与 `make test` 一致：这些用例会写 /tmp/boss-test。
# 同样无条件重新链接（见 test 目标的注释）。
initkit: EXTRA_CFLAGS += -DBOSS_DIR='"/tmp/boss-test"'
initkit: $(RUST_LIB)
	@mkdir -p build
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o build/initkit tests/initkit.c \
	    $(filter-out src/main.c,$(SRCS)) $(RUST_LIB) $(LDLIBS)
	@echo "产物: build/initkit（测试用，不进主构建）"

# 测试专用小工具：造一个能被 policydb_read 读回的最小 kernel policy。
# 沙盒/CI 上没有真机的 precompiled_sepolicy，也没有 checkpolicy 能现编一个，
# 所以内置后端要端到端地验，只能自己搭。不进主构建。
sepolkit:
	@test -d $(SEPOL_DIR)/src || { echo "先跑: bash tools/vendor-sepol.sh"; exit 1; }
	@mkdir -p build
	$(CC) -std=gnu11 -O1 -w -I$(SEPOL_DIR)/include -I$(SEPOL_DIR)/src \
	    -o build/sepolkit tests/sepolkit.c $(SEPOL_SRCS)

# 只验 libsepol 后端本身能不能编过（CI 上最快的一道闸）
sepol-check: EXTRA_CFLAGS += $(SEPOL_CFLAGS)
sepol-check: SRCS += $(SEPOL_SRCS)
sepol-check: $(RUST_LIB)
	@test -d $(SEPOL_DIR)/src || { echo "先跑: bash tools/vendor-sepol.sh"; exit 1; }
	@mkdir -p build
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -o $(SEPOL_OUT) $(SRCS) $(RUST_LIB) $(LDLIBS)

clean:
	rm -rf build/boss build/boss-static build/boss-sepol build/sepolkit build/initkit build/out

.PHONY: all test android-arm64 android-sepol rules rust rust-android parity sepol sepol-check sepolkit initkit clean
