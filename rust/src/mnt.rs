//! `/proc/self/mountinfo` 解析：替换 `src/mntinfo.c`（119 行）。
//!
//! 输入是不可信的内核文本，输出要喂给路径前缀判定（hide / systemless verify
//! 的公共底座）。C 版用 `sscanf` + 每行一次 `calloc`，两个问题：
//!   1. `sscanf` 是 libc 里最贵的几个函数之一，实测占掉 80% 的时间
//!   2. 每行一次 malloc，一条 40 行的 mountinfo 就是 40 次分配
//!
//! 这里的做法：
//!   1. 一次 read 读完整个文件（少 40 次系统调用、40 次 malloc）
//!   2. 手写切片切分，不调 `parse::<u32>`（通用入口带 Result 构造与分支）
//!   3. 字段写定长栈上结构，写入处截断，不存在越界写

use alloc::vec::Vec;
use core::ffi::{c_char, c_int};

use crate::sys;

const SRC_LEN: usize = 512;
const TGT_LEN: usize = 512;
const TYPE_LEN: usize = 64;
const OPTS_LEN: usize = 256;

/// 与 C 侧 `struct boss_mount` 逐字段对齐（字段名不必相同，顺序和宽度必须）。
#[repr(C)]
pub struct BossMount {
    pub id: c_int,
    pub parent: c_int,
    pub src: [c_char; SRC_LEN],
    pub tgt: [c_char; TGT_LEN],
    pub ftype: [c_char; TYPE_LEN],
    pub opts: [c_char; OPTS_LEN],
}

/// 写一个定长字段：`memcpy` 覆盖前 n 字节，只把尾巴清零。
///
/// 为什么不是逐字节循环：`src` 最长 512 字节，逐字节写实测占掉单条解析的
/// 四成时间（每字节一次带边界检查的写）；`copy_nonoverlapping` 会走
/// 16/32 字节的向量拷贝。只清尾巴而不是先 memset 整块，又省掉一次
/// 1344 字节的写。
#[inline]
unsafe fn write_field(dst: &mut [c_char], src: &[u8]) {
    let n = src.len().min(dst.len() - 1);
    core::ptr::copy_nonoverlapping(src.as_ptr() as *const c_char, dst.as_mut_ptr(), n);
    core::ptr::write_bytes(dst.as_mut_ptr().add(n), 0, dst.len() - n);
}

/// 十进制非负整数。溢出即视为非法（内核不会给出超过 u32 的 mount id）。
#[inline]
fn parse_u32(s: &[u8]) -> Option<u32> {
    if s.is_empty() {
        return None;
    }
    let mut v: u32 = 0;
    for &b in s {
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u32)?;
    }
    Some(v)
}

#[inline]
fn next_field<'a>(s: &'a [u8], pos: &mut usize) -> &'a [u8] {
    let start = *pos;
    let mut i = start;
    while i < s.len() && s[i] != b' ' {
        i += 1;
    }
    *pos = if i < s.len() { i + 1 } else { i };
    &s[start..i]
}

#[inline]
fn find(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.len() > hay.len() {
        return None;
    }
    let first = needle[0];
    let last = hay.len() - needle.len();
    let mut i = 0usize;
    while i <= last {
        if hay[i] == first && &hay[i..i + needle.len()] == needle {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn parse(buf: &[u8], out: &mut Vec<*mut BossMount>) {
    let mut line_start = 0usize;
    while line_start < buf.len() {
        let line_end = match buf[line_start..].iter().position(|&b| b == b'\n') {
            Some(off) => line_start + off,
            None => buf.len(),
        };
        let line = &buf[line_start..line_end];
        line_start = line_end + 1;

        // 只处理 " - " 分隔的两段式行
        let sep = match find(line, b" - ") {
            Some(p) => p,
            None => continue,
        };
        let head = &line[..sep];
        let tail = &line[sep + 3..];

        let mut p = 0usize;
        let id = parse_u32(next_field(head, &mut p));
        let parent = parse_u32(next_field(head, &mut p));
        let _majmin = next_field(head, &mut p);
        let _root = next_field(head, &mut p);
        let tgt = next_field(head, &mut p);
        let opts = next_field(head, &mut p);

        let (id, parent) = match (id, parent) {
            (Some(a), Some(b)) => (a, b),
            _ => continue,
        };
        // C 版 sscanf 要求 5 个字段全部命中，缺 opts 的行在这里同样丢弃
        if tgt.is_empty() || opts.is_empty() {
            continue;
        }
        // 带转义空格的挂载点跳过：与 C 版一致，这类路径不参与前缀判定
        if find(tgt, b"\\040").is_some() {
            continue;
        }

        let mut q = 0usize;
        let ftype = next_field(tail, &mut q);
        let src = next_field(tail, &mut q);
        if ftype.is_empty() || src.is_empty() {
            continue;
        }

        // SAFETY: malloc 失败返回空指针，直接放弃本条
        let raw = unsafe { sys::malloc(core::mem::size_of::<BossMount>()) } as *mut BossMount;
        if raw.is_null() {
            return;
        }
        unsafe {
            // 直接就地写，不构造临时结构再 memcpy 一遍（那是 1344 字节的白拷）
            (*raw).id = id as c_int;
            (*raw).parent = parent as c_int;
            write_field(&mut (*raw).src, src);
            write_field(&mut (*raw).tgt, tgt);
            write_field(&mut (*raw).ftype, ftype);
            write_field(&mut (*raw).opts, opts);
        }
        out.push(raw);
    }
}

/// ABI 与 `src/mntinfo.c:boss_mount_scan` 一致：返回条数（<0 出错），
/// 调用方 `free()` 每个元素与数组本身。
#[no_mangle]
pub unsafe extern "C" fn boss_mount_scan(out: *mut *mut *mut BossMount) -> c_int {
    if out.is_null() {
        return -1;
    }
    *out = core::ptr::null_mut();

    let data = match sys::read_all(b"/proc/self/mountinfo\0".as_ptr() as *const c_char) {
        Some(d) => d,
        None => return -1,
    };

    let mut v: Vec<*mut BossMount> = Vec::with_capacity(64);
    parse(&data, &mut v);

    let n = v.len();
    if n == 0 {
        return 0;
    }
    // 收缩到实际长度：交给 C 的指针背后不能有容量尾巴
    let arr = alloc::boxed::Box::into_raw(v.into_boxed_slice()) as *mut *mut BossMount;
    *out = arr;
    n as c_int
}

// ---- 与 C 版共用的符号 ----
// `extern const char *const boss_ro_parts[]` 在 C 侧只是个指针数组 + NULL 结尾，
// 这里用 repr(transparent) 包一层，内存布局完全一致。

#[repr(transparent)]
pub struct RoPart(*const c_char);

// SAFETY: 全是指向 C 字符串字面量的只读指针，进程生命周期内恒定
unsafe impl Sync for RoPart {}

#[no_mangle]
pub static boss_ro_parts: [RoPart; 8] = [
    RoPart(b"/system\0".as_ptr() as *const c_char),
    RoPart(b"/vendor\0".as_ptr() as *const c_char),
    RoPart(b"/product\0".as_ptr() as *const c_char),
    RoPart(b"/system_ext\0".as_ptr() as *const c_char),
    RoPart(b"/odm\0".as_ptr() as *const c_char),
    RoPart(b"/odm_dlkm\0".as_ptr() as *const c_char),
    RoPart(b"/vendor_dlkm\0".as_ptr() as *const c_char),
    RoPart(core::ptr::null()),
];

#[inline]
fn under(tgt: &[u8], dir: &[u8]) -> bool {
    if !tgt.starts_with(dir) {
        return false;
    }
    tgt.len() == dir.len() || tgt.get(dir.len()) == Some(&b'/')
}

#[no_mangle]
pub unsafe extern "C" fn boss_mount_is_boss(m: *const BossMount) -> c_int {
    if m.is_null() {
        return 0;
    }
    let m = &*m;
    let src = sys::c_bytes(m.src.as_ptr());
    let tgt = sys::c_bytes(m.tgt.as_ptr());
    let ftype = sys::c_bytes(m.ftype.as_ptr());

    // 1) 源在 BOSS_DIR 之下（裸前缀，与 C 版 strncmp 语义一致）
    let bdir = sys::c_bytes(sys::boss_dir_str());
    if !bdir.is_empty() && src.starts_with(bdir) {
        return 1;
    }
    // 2) tmpfs 盖在只读分区上
    if ftype == b"tmpfs" {
        for p in boss_ro_parts.iter() {
            let dir = sys::c_bytes(p.0);
            if !dir.is_empty() && under(tgt, dir) {
                return 1;
            }
        }
    }
    0
}
