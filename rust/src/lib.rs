//! BOSS 的 Rust 核心：挂载表解析 + 策略引擎。
//!
//! 这两个文件（`src/mntinfo.c` 119 行、`src/policy.c` 237 行）是整个项目里
//! 唯一符合"纯逻辑、无特权、输入不可信"三件事的代码，也是唯一值得换语言的
//! 地方。其余模块（daemon 的 fork/setuid、sepol 的 FFI、systemless 的
//! 外部进程编排）换语言只会把 unsafe 挪个位置。
//!
//! 选 `no_std` 不是因为时髦，是因为 ramdisk 装不下：std 版本链接进来
//! 167KB → 415KB，而 README 8.3 把体积列为硬约束。这里只依赖 core + alloc，
//! 系统调用与分配器自己声明（见 sys.rs），产物增量与 C 版同一量级。
//!
//! 产物是 `libboss_core.a`，用 C 侧原有的函数名导出，C 代码一行不用改——
//! 头文件里 `policy_load/decide/...`、`boss_mount_scan/is_boss`、
//! `boss_ro_parts` 的声明与布局全部保持不变。

#![no_std]

extern crate alloc;

pub mod mnt;
pub mod policy;
mod sys;

/// `panic = "abort"` + no_std：静态库里必须提供一个 panic 处理器。
/// 这里的逻辑不该 panic（没有 unwrap/index 越界路径），真到了这里说明
/// 有 bug，直接停产比带病继续跑安全——策略引擎宁可拒绝也不能放行。
#[panic_handler]
fn panic(_info: &core::panic::PanicInfo) -> ! {
    loop {}
}

/// 静态链接 aarch64 时必须存在的符号。
///
/// `compiler_builtins` 在 aarch64 上会生成一条对 `rust_eh_personality` 的
/// 引用（`DW.ref.rust_eh_personality`，用于异常表重定位）。
/// `panic = "abort"` 并不会让这条引用消失，而**动态**链接时它由 bionic 的
/// libunwind 提供，所以 `-fPIE -pie` 能过、`-static-pie` 过不了：
///
///     ld.lld: error: undefined symbol: rust_eh_personality
///
/// ramdisk 里的二进制必须是静态的（设备上没有动态链接器可用），
/// 所以这里给一个空实现。我们不做 unwinding，这个函数永远不会被调用；
/// 它存在的唯一意义是让链接器闭嘴。
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}
