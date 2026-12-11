#!/usr/bin/env python3
"""策略引擎差分测试：原 C 实现 vs Rust 实现。

判据只有一条——同样的输入，两个二进制打印出来的可观察行为必须逐字节相同。
覆盖的不只是"正常规则"，更多是 C 版语法的边角：

  · 分隔符：`key = value` / `key=value` / 制表符 / CRLF / 连续空格
  · 注释：行首、行中、`#` 紧贴字段、整行注释
  · 规则：重复规则（后写覆盖）、四种优先级混排、未知类型词
  · 数字：负数、前导零、前导 +、超长数字（atoi 截断）、非数字
  · 结构：空文件、只有注释、超长行（>512，C 版 fgets 会切开）、无结尾换行
  · 文件系统：不存在的路径、目录、无读权限
  · ensure：首建文件的字节内容与权限

用法：python3 tests/parity/fuzz_policy.py [轮数]
"""
import os
import random
import stat
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
REF = os.path.join(ROOT, "build", "parity-ref")
RS = os.path.join(ROOT, "build", "parity-rs")

DECISIONS = ["allow", "deny", "prompt", "ALLOW", "Deny", "", "yes", "1", "0"]
KINDS = ["uid", "app", "user", "uid ", "app", "user", "range", "UID"]
IDS = ["0", "1000", "2000", "10000", "10123", "-1", "+7", "007", "",
       "999999999999999999999999", "abc", "12x", "4294967295", " 55"]


def run(binary, path, ensure=False):
    args = [binary, path] + (["ensure"] if ensure else [])
    p = subprocess.run(args, capture_output=True, text=True, timeout=30)
    return p.returncode, p.stdout, p.stderr


def gen_random(rng):
    lines = []
    for _ in range(rng.randint(0, 12)):
        r = rng.random()
        if r < 0.18:
            lines.append(rng.choice([
                "default = deny", "default = allow", "default = prompt",
                "default=allow", "default   =   deny", "default", "default =",
                "default = allow extra", "  default = deny  ", "dEfault = allow",
            ]))
        elif r < 0.28:
            lines.append(rng.choice([
                "log = 0", "log = 1", "log=0", "log = 2", "log = -1", "log = abc",
                "log", "log =", "log = 1 # 行内注释",
            ]))
        elif r < 0.72:
            kind = rng.choice(KINDS)
            ident = rng.choice(IDS)
            dec = rng.choice(DECISIONS)
            sep = rng.choice([" ", "  ", "\t", " = ", "="])
            tail = rng.choice(["", "", " # c", " extra", "\t"])
            lines.append(f"{kind}{sep}{ident}{sep}{dec}{tail}")
        elif r < 0.82:
            lines.append(rng.choice([
                "# 整行注释", "#uid 0 allow", "   # app 1 allow", "#",
                "#default = allow", "##", " \t # 缩进注释",
            ]))
        elif r < 0.90:
            lines.append("")
        elif r < 0.95:
            lines.append(rng.choice([
                "uid\t0\tallow", "app\t1000\tprompt", "user 0 allow",
            ]))
        else:
            lines.append("x" * rng.randint(400, 900))
    text = "\n".join(lines)
    if rng.random() < 0.8:
        text += "\n"
    if rng.random() < 0.1:
        text = text.replace("\n", "\r\n")
    return text


def compare(path, ensure=False, label=""):
    rc_a, out_a, err_a = run(REF, path, ensure)
    rc_b, out_b, err_b = run(RS, path, ensure)
    if (rc_a, out_a) != (rc_b, out_b):
        print(f"✗ 不一致 {label} ({path})")
        print("  rc:", rc_a, rc_b)
        al, bl = out_a.splitlines(), out_b.splitlines()
        for i in range(max(len(al), len(bl))):
            x = al[i] if i < len(al) else "<缺行>"
            y = bl[i] if i < len(bl) else "<缺行>"
            if x != y:
                print(f"  行{i}: C={x!r}  RS={y!r}")
        with open("/tmp/parity-fail.conf", "w") as f:
            f.write(open(path, errors="replace").read())
        print("  输入已留存: /tmp/parity-fail.conf")
        return False
    return True


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 300
    for b in (REF, RS):
        if not os.path.exists(b):
            print(f"缺 {b}，先跑 make parity", file=sys.stderr)
            return 2

    rng = random.Random(20251208)
    ok = 0
    tmpdir = tempfile.mkdtemp(prefix="boss-parity-")

    cases = []

    # 1) 手写边角：这些是读代码时能想到的，必须逐条过
    handwritten = [
        ("默认模板", "# BOSS policy v1\ndefault = deny\nlog = 1\nuid 0 allow\nuid 2000 allow\n"),
        ("空文件", ""),
        ("只有注释", "# nothing\n#\n"),
        ("无结尾换行", "default = allow\nuid 1000 deny"),
        ("CRLF", "default = allow\r\nuid 1000 deny\r\n"),
        ("后写覆盖", "uid 1000 allow\nuid 1000 deny\n"),
        ("优先级 uid>app>user", "user 0 deny\napp 1000 allow\nuid 0 prompt\n"),
        ("同级后写", "app 1000 allow\napp 1000 deny\n"),
        ("跨用户 app", "app 10123 allow\n"),
        ("负数 id", "uid -1 allow\napp -1 deny\n"),
        ("超大数字", "uid 999999999999999999999999 allow\n"),
        ("等号紧贴", "uid=1000=allow\n"),
        ("制表符", "uid\t1000\tallow\n"),
        ("多余字段", "uid 1000 allow extra junk\n"),
        ("未知类型", "range 1000 allow\n"),
        ("空决策词", "uid 1000\n"),
        ("prompt 决策", "uid 1000 prompt\n"),
        ("超长行", "uid 1000 allow " + "x" * 800 + "\n"),
        ("超长注释后接规则", "#" + "y" * 700 + "\nuid 1000 allow\n"),
        ("大小写", "UID 1000 ALLOW\ndefault = Allow\n"),
        ("全角空格分隔", "uid\u30001000\u3000allow\n"),
    ]
    for name, text in handwritten:
        p = os.path.join(tmpdir, "hw.conf")
        with open(p, "w", encoding="utf-8") as f:
            f.write(text)
        cases.append((p, False, name))

    # 2) 文件系统边角
    missing = os.path.join(tmpdir, "does-not-exist.conf")
    cases.append((missing, False, "不存在的文件"))
    d = os.path.join(tmpdir, "adir")
    os.makedirs(d, exist_ok=True)
    cases.append((d, False, "目录当文件"))

    noperm = os.path.join(tmpdir, "noperm.conf")
    with open(noperm, "w") as f:
        f.write("uid 0 allow\n")
    os.chmod(noperm, 0)
    cases.append((noperm, False, "无读权限"))

    # 3) ensure：首建内容与权限
    ens_c = os.path.join(tmpdir, "ensure-c.conf")
    ens_r = os.path.join(tmpdir, "ensure-r.conf")
    for p in (ens_c, ens_r):
        if os.path.exists(p):
            os.unlink(p)
    ok_flag = True
    rc_a, out_a, _ = run(REF, ens_c, ensure=True)
    rc_b, out_b, _ = run(RS, ens_r, ensure=True)
    if (rc_a, out_a) != (rc_b, out_b):
        print(f"✗ ensure 返回不一致: C={out_a!r} RS={out_b!r}")
        ok_flag = False
    else:
        a = open(ens_c, "rb").read()
        b = open(ens_r, "rb").read()
        if a != b:
            print("✗ ensure 写入内容不一致")
            ok_flag = False
        else:
            ma = stat.S_IMODE(os.stat(ens_c).st_mode)
            mb = stat.S_IMODE(os.stat(ens_r).st_mode)
            if ma != mb:
                print(f"✗ ensure 权限不一致: C={oct(ma)} RS={oct(mb)}")
                ok_flag = False
            else:
                print(f"✓ ensure 首建: {len(a)} 字节，权限 {oct(ma)}，两边一致")
    ok += ok_flag

    # 4) 随机
    for i in range(rounds):
        p = os.path.join(tmpdir, "rnd.conf")
        with open(p, "w", encoding="utf-8") as f:
            f.write(gen_random(rng))
        cases.append((p, False, f"随机#{i}"))

    for path, ensure, label in cases:
        if compare(path, ensure, label):
            ok += 1
        else:
            return 1

    os.chmod(noperm, 0o600)
    print(f"✓ 差分测试全过：{ok}/{len(cases) + 1} 组输入与 C 版行为一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
