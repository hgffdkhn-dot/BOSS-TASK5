//! 策略引擎：替换 `src/policy.c` 的 `policy_load / policy_free / policy_decide /
//! policy_ensure_file`（CLI 的 `boss_policy_main` 留在 C 侧，见 `src/policy_cli.c`）。
//!
//! 为什么这个文件值得重写（不是因为它慢，是因为它的失败模式）：
//!
//!   C 版 `policy_load` 边读边 `realloc` 倍增规则表。realloc 失败时它 `break`
//!   出循环、返回 0——也就是**报告加载成功，实际只装了一半规则**。策略引擎
//!   "少装几条"的后果是默认 deny 兜住（安全方向），但写回文件时
//!   （`boss policy set`）会把内存里这半张表当成全量落盘，**用户的规则被静默
//!   删除**。这条路径在低内存设备上真的会走到。
//!
//!   Rust 版把"解析"与"落地"分开：先解析进 Vec（失败就是失败，表是完整的），
//!   再按实际条数一次 malloc 拷出。没有"半张表"这个中间态，也没有增长策略
//!   需要处理。
//!
//! 第二个收益在解析本身：C 用 `strtok`（就地改缓冲区、非线程安全、每次调用
//! 扫一遍分隔符表）+ `atoi`。这里用单次遍历的切片分词 + 手写十进制，
//! 整个文件一次 read 进来，不经过 stdio 的行缓冲。

use alloc::vec::Vec;
use core::ffi::{c_char, c_int};

use crate::sys;

pub const DECISION_DENY: c_int = 0;
pub const DECISION_ALLOW: c_int = 1;
pub const DECISION_PROMPT: c_int = 2;

/// 与 C 侧 `struct boss_rule` 对齐
#[repr(C)]
pub struct BossRule {
    pub rtype: c_int, // 0=uid 精确 1=app(appId,跨用户) 2=user(userId)
    pub id: c_int,
    pub decision: c_int,
}

/// 与 C 侧 `struct boss_policy` 对齐（4+4+8+4，尾部填充到 24）
#[repr(C)]
pub struct BossPolicy {
    pub log_enabled: c_int,
    pub default_decision: c_int,
    pub rules: *mut BossRule,
    pub nrules: c_int,
}

/// 首次创建 policy.conf 时写入的内容，必须与 C 版逐字节一致
/// （`boss policy show` 与文档都按这个模板描述格式）。
const DEFAULT_POLICY: &[u8] = "# BOSS policy v1\n\
# default: deny | allow\n\
default = deny\n\
# log: 0 | 1（日用场景建议 0）\n\
log = 1\n\
# 规则示例（按注释按需打开）：\n\
# uid 0 allow          root / userdebug 的 adb\n\
# uid 2000 allow       adb shell\n\
# app 1000 allow       所有用户下的 system 应用\n\
uid 0 allow\n\
uid 2000 allow\n"
    .as_bytes();

#[inline]
fn parse_decision(s: &[u8]) -> c_int {
    if s == b"allow" {
        DECISION_ALLOW
    } else if s == b"prompt" {
        DECISION_PROMPT
    } else {
        DECISION_DENY
    }
}

/// `atoi` 的等价语义：可选符号 + 若干数字，遇到非数字停；无数字为 0。
/// 溢出按 i64 饱和后再截成 i32（glibc 的 strtol 同样饱和到 LONG_MAX，
/// `atoi` 再把 long 截成 int，两边结果一致）。
#[inline]
fn parse_int(s: &[u8]) -> c_int {
    let mut i = 0usize;
    let mut neg = false;
    if let Some(&c) = s.first() {
        if c == b'-' {
            neg = true;
            i = 1;
        } else if c == b'+' {
            i = 1;
        }
    }
    let mut v: i64 = 0;
    while i < s.len() && s[i].is_ascii_digit() {
        v = v.saturating_mul(10).saturating_add((s[i] - b'0') as i64);
        i += 1;
    }
    if neg {
        v = -v;
    }
    v as c_int
}

#[inline]
fn is_delim(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'=' | b'\r' | b'\n')
}

/// 等价于 `strtok(line, " \t=\r\n")`：跳前导分隔符、连续分隔符当一个、
/// 空串不产出。
struct Tokens<'a> {
    s: &'a [u8],
    pos: usize,
}

impl<'a> Iterator for Tokens<'a> {
    type Item = &'a [u8];
    #[inline]
    fn next(&mut self) -> Option<&'a [u8]> {
        while self.pos < self.s.len() && is_delim(self.s[self.pos]) {
            self.pos += 1;
        }
        if self.pos >= self.s.len() {
            return None;
        }
        let start = self.pos;
        while self.pos < self.s.len() && !is_delim(self.s[self.pos]) {
            self.pos += 1;
        }
        Some(&self.s[start..self.pos])
    }
}

#[no_mangle]
pub unsafe extern "C" fn policy_load(p: *mut BossPolicy, path: *const c_char) -> c_int {
    if p.is_null() {
        return -1;
    }
    let p = &mut *p;
    // 与 C 版相同的初值：即使文件打不开，调用方看到的也是一个可用的空策略
    p.log_enabled = 1;
    p.default_decision = DECISION_DENY;
    p.rules = core::ptr::null_mut();
    p.nrules = 0;

    let data = match sys::read_all(path) {
        Some(d) => d,
        None => return -1,
    };

    let mut rules: Vec<BossRule> = Vec::new();
    let mut default_decision = DECISION_DENY;
    let mut log_enabled: c_int = 1;

    for line in data.split(|&b| b == b'\n') {
        // '#' 之后是注释（C 版在分词前先截断）
        let line = match line.iter().position(|&b| b == b'#') {
            Some(i) => &line[..i],
            None => line,
        };
        let mut it = Tokens { s: line, pos: 0 };
        let a = match it.next() {
            Some(t) => t,
            None => continue,
        };
        let b = match it.next() {
            Some(t) => t,
            None => continue,
        };
        let c = it.next();

        if a == b"default" {
            default_decision = parse_decision(b);
        } else if a == b"log" {
            log_enabled = if parse_int(b) != 0 { 1 } else { 0 };
        } else if let Some(c) = c {
            let rtype = if a == b"uid" {
                0
            } else if a == b"app" {
                1
            } else if a == b"user" {
                2
            } else {
                continue;
            };
            rules.push(BossRule {
                rtype,
                id: parse_int(b),
                decision: parse_decision(c),
            });
        }
    }

    p.default_decision = default_decision;
    p.log_enabled = log_enabled;

    let n = rules.len();
    if n > 0 {
        // 直接把解析用的 Vec 交出去：GlobalAlloc 是 malloc 支撑的（见 sys.rs），
        // 收缩后得到的指针就是 malloc 块，C 侧 free() 完全合法。
        // 省掉"再 malloc 一次 + 整表拷一遍"——200 条规则时这是唯一的一次分配。
        let boxed = rules.into_boxed_slice();
        p.rules = alloc::boxed::Box::into_raw(boxed) as *mut BossRule;
        p.nrules = n as c_int;
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn policy_free(p: *mut BossPolicy) {
    if p.is_null() {
        return;
    }
    let p = &mut *p;
    if !p.rules.is_null() {
        sys::free(p.rules as *mut core::ffi::c_void);
    }
    p.rules = core::ptr::null_mut();
    p.nrules = 0;
}

/// 匹配优先级 uid > app > user，同级后写覆盖先写——与 C 版逐字对应：
/// `if (match && r->type <= best_type)`。
#[no_mangle]
pub unsafe extern "C" fn policy_decide(p: *const BossPolicy, uid: u32) -> c_int {
    if p.is_null() {
        return DECISION_DENY;
    }
    let p = &*p;
    if p.nrules <= 0 || p.rules.is_null() {
        return p.default_decision;
    }

    // 两个取模/除法在循环外算一次（C 版靠编译器提，这里显式写出来）
    let app_id = (uid % 100_000) as c_int;
    let user_id = (uid / 100_000) as c_int;

    let mut best: c_int = -1;
    let mut best_type: c_int = 99;
    for i in 0..p.nrules as usize {
        let r = &*p.rules.add(i);
        let m = match r.rtype {
            0 => r.id as u32 == uid,
            1 => r.id == app_id,
            2 => r.id == user_id,
            _ => false,
        };
        if m && r.rtype <= best_type {
            best_type = r.rtype;
            best = r.decision;
        }
    }
    if best < 0 {
        p.default_decision
    } else {
        best
    }
}

#[no_mangle]
pub unsafe extern "C" fn policy_ensure_file(path: *const c_char) -> c_int {
    if path.is_null() {
        return -1;
    }
    // 已存在就直接返回（C 版用 fopen "r" 探测，目录也算存在）
    let fd = sys::open(path, sys::O_RDONLY);
    if fd >= 0 {
        sys::close(fd);
        return 0;
    }

    let fd = sys::open(
        path,
        sys::O_WRONLY | sys::O_CREAT | sys::O_TRUNC,
        0o600u32,
    );
    if fd < 0 {
        return -1;
    }
    let mut off = 0usize;
    while off < DEFAULT_POLICY.len() {
        let n = sys::write(
            fd,
            DEFAULT_POLICY[off..].as_ptr() as *const core::ffi::c_void,
            DEFAULT_POLICY.len() - off,
        );
        if n <= 0 {
            sys::close(fd);
            return -1;
        }
        off += n as usize;
    }
    sys::close(fd);
    sys::chmod(path, 0o600);
    0
}
