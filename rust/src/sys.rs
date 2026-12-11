//! 与 libc 的最小绑定 + 一个 malloc 支撑的全局分配器。
//!
//! 为什么不 `use std`：std 会把 fmt、backtrace、std::io、线程本地存储一整套
//! 拖进静态库，实测让最终二进制从 167KB 涨到 415KB。这个项目的 ramdisk 是
//! 硬约束（README 8.3），多 240KB 等于把方案否掉。所以只留 core + alloc，
//! 系统调用自己声明。
//!
//! 为什么分配器直接转 malloc：C 侧用 `free()` 释放我们返回的指针
//! （`boss_mount_scan` 的数组、`policy_load` 的 rules 数组都是）。只要两边
//! 是同一个分配器，所有权就能安全交接。用 Rust 默认的 System 分配器也是
//! malloc，但显式写出来更不容易在换 target 时翻车。

use core::alloc::{GlobalAlloc, Layout};
use core::ffi::{c_char, c_int, c_void};

pub const O_RDONLY: c_int = 0;
pub const O_WRONLY: c_int = 1;
pub const O_CREAT: c_int = 0o100;
pub const O_TRUNC: c_int = 0o1000;

extern "C" {
    pub fn malloc(size: usize) -> *mut c_void;
    pub fn free(p: *mut c_void);
    pub fn open(path: *const c_char, flags: c_int, ...) -> c_int;
    pub fn read(fd: c_int, buf: *mut c_void, n: usize) -> isize;
    pub fn write(fd: c_int, buf: *const c_void, n: usize) -> isize;
    pub fn close(fd: c_int) -> c_int;
    pub fn chmod(path: *const c_char, mode: u32) -> c_int;
    /// 由 src/util.c 提供：BOSS_DIR 的运行时视图（编译期宏在 Rust 侧不可见）
    pub fn boss_dir_str() -> *const c_char;
}

pub struct LibcAlloc;

/// malloc 保证的对齐（glibc / bionic 都是 max_align_t = 16）。
const MALLOC_ALIGN: usize = 16;

// SAFETY: 全部转给 libc 的 malloc/free，两者配对；超对齐走"多要一段 + 头部
// 存原始指针"的标准做法。返回空指针即分配失败，符合 GlobalAlloc 契约。
unsafe impl GlobalAlloc for LibcAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if layout.align() <= MALLOC_ALIGN {
            return malloc(layout.size()) as *mut u8;
        }
        let total = layout.size() + layout.align() + core::mem::size_of::<usize>();
        let raw = malloc(total) as *mut u8;
        if raw.is_null() {
            return raw;
        }
        let addr = raw as usize + core::mem::size_of::<usize>();
        let aligned = (addr + layout.align() - 1) & !(layout.align() - 1);
        *(aligned as *mut usize).sub(1) = raw as usize;
        aligned as *mut u8
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        if layout.align() <= MALLOC_ALIGN {
            free(ptr as *mut c_void);
            return;
        }
        let raw = *(ptr as *mut usize).sub(1) as *mut c_void;
        free(raw);
    }
}

#[global_allocator]
static ALLOC: LibcAlloc = LibcAlloc;

/// 一次读完整文件。失败返回 None（= 打不开），读错误返回已读到的部分
/// （对齐 C 侧 fgets 读失败就当文件结束的行为）。
pub fn read_all(path: *const c_char) -> Option<alloc::vec::Vec<u8>> {
    use alloc::vec::Vec;
    if path.is_null() {
        return None;
    }
    // SAFETY: 调用方保证 path 是 NUL 结尾的 C 字符串
    let fd = unsafe { open(path, O_RDONLY) };
    if fd < 0 {
        return None;
    }

    let mut buf: Vec<u8> = Vec::with_capacity(16 * 1024);
    loop {
        let spare = buf.capacity() - buf.len();
        if spare < 8192 {
            buf.reserve(8192);
        }
        let cap = buf.capacity() - buf.len();
        // SAFETY: 只往未初始化容量里写，read 成功后立刻 set_len
        let n = unsafe {
            let dst = buf.as_mut_ptr().add(buf.len());
            read(fd, dst as *mut c_void, cap)
        };
        if n < 0 {
            break;
        }
        if n == 0 {
            break;
        }
        // SAFETY: 前 n 字节已被内核写入
        unsafe { buf.set_len(buf.len() + n as usize) };
        // 注意：这里**不能**因为"没读满"就提前退出。procfs / sysfs 的 read
        // 会在任意边界短读（mountinfo 实测第一个 read 只给 4KB，文件有 6KB），
        // 提前 break 会让解析只看得到前 32 条挂载——hide 会漏摘、verify 会
        // 误判"干净"。短读是合法行为，唯一的结束条件是 read 返回 0。
    }
    // SAFETY: fd 由上面的 open 得到
    unsafe { close(fd) };
    Some(buf)
}

/// C 字符串 → 字节切片（不含结尾 NUL）
pub unsafe fn c_bytes(p: *const c_char) -> &'static [u8] {
    if p.is_null() {
        return b"";
    }
    let mut n = 0usize;
    while *p.add(n) != 0 {
        n += 1;
    }
    core::slice::from_raw_parts(p as *const u8, n)
}
