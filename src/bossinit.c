#define _GNU_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "boss.h"
#include "applet.h"

/* ------------------------------------------------------------------
 * bossinit：init 阶段的助手（v0.1 骨架 + v0.2 的落点）
 *
 * 为什么需要它：Android 10+ 的两段式 init（2SI）会在第一阶段结束时
 * SwitchRoot——把 / 下的挂载递归移动到 /system 并 chroot 进去，
 * ramdisk 从此消失。也就是说：
 *   · 放在 ramdisk 里的 rc / 二进制，在第二阶段 init 看来不存在；
 *   · 第二阶段 init 只解析 /system/etc/init/hw/init.rc（AOSP LoadBootScripts），
 *     除非用 androidboot.init_rc 整体改写。
 * 因此"su 能不能日用"，取决于能不能在切根前后重新拿到执行权。
 *
 * v0.1：提供 install / start / post-fs-data，覆盖 ramdisk 不被丢弃的布局
 *       （非 2SI、vendor_boot 布局，以及已经由 BOSS App 触发的场景）。
 * v0.2：stage2 + hijack-prep 完成 SwitchRoot 劫持（见 docs 中的方案说明），
 *       做到 /system 零落盘修改。
 * ------------------------------------------------------------------ */

/* 定义在文件下方（早期阶段唯一可用的日志出口）；这里先用一下。 */
static void kmsg_log(const char *fmt, ...);

static int copy_self_to(const char *dst)
{
    char self[256] = { 0 };
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n < 0) return -1;

    int in = open(self, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    if (out < 0) { close(in); return -1; }

    char buf[65536];
    ssize_t r;
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        if (boss_write_full(out, buf, (size_t)r) < 0) { close(in); close(out); return -1; }
    }
    close(in);
    close(out);
    chmod(dst, 0755);
    return 0;
}

/* hexpatch 的目标路径：必须与 "/system/bin/init" 等长（16 字节，含结尾 NUL），
 * 否则原地替换会覆盖后面的字节——改出一个坏掉的 init 比不改成更糟。
 * "/data/bossinit" 是 14 个字符，剩下两字节补 NUL，正好对齐。 */
#define BOSS_HEXPATCH_PATH "/data/bossinit"
#define INIT_PATH_ORIG     "/system/bin/init"

/* 原地改写 /init 里第二阶段 init 的路径。
 * 这是 Magisk 在**离线 patch boot 镜像**时用的手段；运行时做通常失败
 * （/init 正在执行 → open(O_RDWR) 直接 ETXTBSY）。留着它只为了覆盖那些
 * rootfs 确实可写的老设备，失败是常态，不构成错误。 */
static int hexpatch_init(void)
{
    int fd = open("/init", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;

    off_t sz = lseek(fd, 0, SEEK_END);
    if (sz <= 0 || sz > (64 * 1024 * 1024)) { close(fd); return -1; }
    lseek(fd, 0, SEEK_SET);

    char *buf = malloc((size_t)sz);
    if (!buf) { close(fd); return -1; }
    ssize_t r = read(fd, buf, (size_t)sz);
    if (r != (ssize_t)sz) { free(buf); close(fd); return -1; }

    size_t orig_len = strlen(INIT_PATH_ORIG);
    char *hit = memmem(buf, (size_t)sz, INIT_PATH_ORIG, orig_len);
    if (!hit) { free(buf); close(fd); return -1; }

    size_t new_len = strlen(BOSS_HEXPATCH_PATH);
    if (new_len > orig_len) { free(buf); close(fd); return -1; }   /* 编译期就该对上 */
    memcpy(hit, BOSS_HEXPATCH_PATH, new_len);
    memset(hit + new_len, 0, orig_len - new_len);

    lseek(fd, 0, SEEK_SET);
    int rc = boss_write_full(fd, buf, (size_t)sz) < 0 ? -1 : 0;
    free(buf);
    close(fd);
    return rc;
}

/* 把 applet 表摊成 symlink（/data/adb/boss/bin/<name> -> boss）。
 *
 * 为什么放进 boss_install 而不是只留给 `boss applet install`：
 *   README 与 payload 的 rc 都按 `/data/adb/boss/bin/su` 这种路径调用，
 *   而 boss_install 是"把 BOSS 落到持久分区"的唯一定义。之前它只拷二进制、
 *   不建 symlink，等于文档描述的结构要用户再手动跑一条命令才成立——
 *   漏跑的症状是 `su` 找不到、脚本里 `boss xxx` 却能跑，很难往这里想。
 *
 * 幂等：已经指向同一个目标的就不动（避免每次开机都 unlink+symlink，
 * 那会在极短窗口里让 `which su` 查不到，开机脚本恰好撞上就失败）。 */
static void install_applets(void)
{
    for (int i = 0; ; i++) {
        const struct boss_applet *a = boss_applet_find_by_index(i);
        if (!a) break;

        char link[256];
        snprintf(link, sizeof(link), "%s/%s", BOSS_BIN_DIR, a->name);

        char cur[256];
        ssize_t n = readlink(link, cur, sizeof(cur) - 1);
        if (n > 0) {
            cur[n] = '\0';
            if (!strcmp(cur, BOSS_BIN_PATH)) continue;
        }
        unlink(link);
        if (symlink(BOSS_BIN_PATH, link) != 0 && errno != EEXIST)
            kmsg_log("boss: applet symlink %s 失败: %s\n", link, strerror(errno));
    }
}

/* 把 BOSS 落到持久分区：ramdisk 会消失，/data 不会。
 * 幂等，boot 流程与 init 流程都会调它。 */
int boss_install(void)
{
    if (boss_mkdirs(BOSS_DIR, 0700) < 0) return -1;
    chmod(BOSS_DIR, 0700);
    policy_ensure_file(BOSS_POLICY_PATH);
    if (access(BOSS_BIN_PATH, X_OK) != 0 && copy_self_to(BOSS_BIN_PATH) < 0) return -1;
    if (boss_mkdirs(BOSS_BIN_DIR, 0755) == 0) install_applets();
    return 0;
}

static int daemon_alive(void)
{
    int fd = boss_connect();
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int start_daemon(void)
{
    const char *bin = access(BOSS_BIN_PATH, X_OK) == 0 ? BOSS_BIN_PATH : NULL;
    if (!bin) return -1;

    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        execl(bin, bin, "daemon", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 20; i++) {
        usleep(50 * 1000);
        if (daemon_alive()) return 0;
    }
    return daemon_alive() ? 0 : -1;
}

static int cmd_start(void)
{
    if (boss_install() < 0) return 1;
    if (daemon_alive()) return 0;
    return start_daemon() < 0 ? 1 : 0;
}

/* ------------------------------------------------------------------
 * 早期阶段怎么留日志
 * ------------------------------------------------------------------
 * init 在 selinux_setup 之前就把 stdio 指向了 /dev/null，printf/fprintf
 * 在这个阶段**一个字节都看不到**。/dev/kmsg 是唯一还能写的地方，
 * 真机上 `dmesg | grep boss` 就是这条链路唯一的线索。
 * 开机排障时"没有任何输出"比"报错"难查得多，所以这里必须留。 */
static void kmsg_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t w = write(fd, buf, strlen(buf));
    (void)w;   /* 写不进去就算了，别拿日志失败去影响开机 */
    close(fd);
}

/* 早期注入的总开关（读 kernel cmdline）。
 *
 * 为什么用 cmdline 而不是环境变量：selinux_setup 阶段我们对进程的
 * 环境没有控制权（init 传下来的环境几乎是空的），env 在这里不可靠。
 * /proc/cmdline 是 veritpath 的 cmdline_append 能写的，且早期一定可读。
 *
 * 这条退路的价值：早期注入一旦在某机型上导致开不了机，不用重新刷包
 * 就能退回原厂路径（加 boss_selinux=0 即可），否则每次试错都要进
 * recovery 刷回原厂镜像——自救路径的成本直接影响能不能迭代下去。 */
static int cmdline_says_off(const char *key)
{
    char buf[4096] = { 0 };
    int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;

    for (char *p = buf; *p;) {
        while (*p == ' ' || *p == '\t') p++;
        char *tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
        if (*p) *p++ = '\0';
        if (!strcmp(tok, key)) return 1;
    }
    return 0;
}

/* 真实 init 的位置。
 * BOSS_INIT_REAL 只给离机验证用（tools/stage2_test.sh）：真机上 init
 * 传下来的环境是空的，这个变量不可能被意外带上，等于 inert。
 * 有了它，这条"上机就是砖、沙盒又验不到"的链路才有一个可回归的测试。 */
static const char *real_init_path(void)
{
    const char *ov = getenv("BOSS_INIT_REAL");
    if (ov && access(ov, X_OK) == 0) return ov;
    if (access("/init.real", X_OK) == 0) return "/init.real";
    if (access("/system/bin/init.real", X_OK) == 0) return "/system/bin/init.real";
    return NULL;
}

/* init 会传给"第二阶段 init"的阶段参数 */
static int is_stage_arg(const char *s)
{
    return !strcmp(s, "selinux_setup") || !strcmp(s, "second_stage") ||
           !strcmp(s, "subcontext");
}

/* 早期注入：在 init 加载策略之前把 BOSS 的规则打进去。
 *
 * 用 **fork + waitpid**，不用 execl 也不直接调用：
 *   · execl 会替换整个进程——一旦成功就再也回不到下面"exec 真实 init"
 *     那一步，表现是开机挂死。交接文档里的示例代码正是这么写的，
 *     照抄就是砖。
 *   · 直接在本进程调用则注入一旦崩溃就没有补救机会。
 *   · fork 之后子进程崩了也只是子进程没了，父进程照常把执行权还给 init。
 * 开机路径上"任何一步失败都必须还能继续开机"，这是本项目的一贯取舍。 */
static int early_sepol_inject(void)
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        char *sv[] = { (char *)"selinux", (char *)"setup", NULL };
        _exit(boss_selinux_main(2, sv));
    }

    int st = 0;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) ;
    if (!WIFEXITED(st)) return -1;

    int rc = WEXITSTATUS(st);
    /* 0 全应用 / 3 部分应用都算成功：策略已经进内核了，
     * 少几条规则只会让某个功能没权限，不该让它拖住开机。 */
    return (rc == 0 || rc == 3) ? 0 : -1;
}

/* 2SI 设备上"谁来跑 post-fs-data 编排"。
 *
 * 问题：veritpath 把 init.boss.rc import 进 **ramdisk** 的 /init.rc，
 * 而 2SI 设备第一阶段结束就 SwitchRoot + chroot，ramdisk 连同那份 rc 一起
 * 消失 —— 第二阶段 init 根本没见过我们的 `on post-fs-data`，于是模块挂载、
 * systemless 清单、脚本在主流机型上一次都不会执行。
 * 这就是"代码写完了但从不生效"的另一半原因（另一半是 hijack-prep 没做）。
 *
 * 解法：被当成第二阶段 init 调起时 fork 一个等待者，等 /data 就绪后自己
 * 触发一次 `boss boot post-fs-data`。不改 /system，不需要 init 认识我们。
 *
 * 取舍：它是**轮询触发**，比 init 原生的 post-fs-data trigger 晚几十毫秒到
 * 几秒（取决于 /data 解密耗时）。对绝大多数模块无影响；对"必须在 init
 * 挂载 /data 那一瞬间生效"的极少数模块，请改走 service.d，别赌这个时序。
 */
static void spawn_boot_waiter(void)
{
    /* 离机验证时不派发等待者。BOSS_INIT_REAL 是 tools/stage2_test.sh 的
     * 测试开关（真机上 init 传下来的环境是空的，它不可能被意外带上）。
     * 不拦这一下的后果：每次跑测试都会在后台留下一个最长 60 秒的轮询进程，
     * 而且它一旦判定 /data 就绪就会真跑一整套 `boss boot post-fs-data`
     * ——在 CI runner 上等于把模块挂载和脚本都执行了一遍。 */
    if (getenv("BOSS_INIT_REAL")) return;

    /* /dev 是 tmpfs：标记随重启消失，天然不会跨开机误判 */
    if (access("/dev/.boss_boot", F_OK) == 0) return;
    int fd = open("/dev/.boss_boot", O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);

    pid_t p = fork();
    if (p != 0) return;                 /* 父进程随后要把执行权还给真实 init */
    setsid();                           /* 独立会话：不被父进程那边的信号波及 */

    /* 判断 /data 就绪的标准就是"落盘能不能成功"——它正是 boot 的第一步。
     * 用这个而不是读某个属性：属性区在这个阶段未必可用。 */
    for (int i = 0; i < 120; i++) {     /* 最多等 60s */
        if (boss_install() == 0) break;
        usleep(500 * 1000);
    }

    const char *bin = access(BOSS_BIN_PATH, X_OK) == 0 ? BOSS_BIN_PATH : NULL;
    if (!bin) _exit(127);
    char *a[] = { (char *)bin, (char *)"boot", (char *)"post-fs-data", NULL };
    execv(bin, a);
    _exit(127);
}

/* v0.2：二阶段劫持入口。
 * 被 SwitchRoot 绑到 /system/bin/init 上后，内核/init 会把我们当 init
 * 执行起来，argv[1] 是阶段参数（selinux_setup / second_stage）。
 *
 * 两种调用约定都要认：
 *   /system/bin/init selinux_setup      阶段参数在 argv[1]（真机 2SI 的写法）
 *   boss init stage2 second_stage       阶段参数在 argv[2]（手动/脚本调用）
 * 以前固定从 argv[2] 开始转发，真机那种写法下阶段参数会被**整个丢掉**——
 * 真实 init 收不到 second_stage 就会重跑 FirstStageMain，直接死循环。
 */
static int cmd_stage2(int argc, char **argv)
{
    /* 阶段参数的起点：argv[1] 是 stage2 本身时从 2 开始，否则就是 1 */
    int start = 1;
    if (argc >= 2 && (!strcmp(argv[1], "stage2") || !strcmp(argv[1], "--stage2")))
        start = 2;

    int is_setup = 0, any_stage = 0;
    for (int i = start; i < argc; i++) {
        if (!strcmp(argv[i], "selinux_setup")) is_setup = 1;
        if (is_stage_arg(argv[i])) any_stage = 1;
    }

    int injected = 0;
    if (is_setup) {
        /* 只有 selinux_setup 这一趟才做早期注入，也只有这一趟不能做别的：
         * 此时 /data 还没解密挂载，boss_install() 往 /data/adb 建目录
         * 要么失败、要么落在还没解密的挂载点上留下垃圾。落盘和拉 daemon
         * 留给随后那一趟 second_stage。 */
        if (cmdline_says_off("boss_selinux=0")) {
            kmsg_log("boss: 早期注入已被 boss_selinux=0 关闭，走原厂路径\n");
        } else {
            injected = (early_sepol_inject() == 0);
            kmsg_log("boss: 早期注入 %s\n", injected ? "成功" : "失败（退回原厂路径）");
        }
    } else {
        boss_install();
        start_daemon();
        /* 2SI 上没有 init 帮我们触发 post-fs-data，自己安排一个等待者 */
        spawn_boot_waiter();
    }

    const char *real = real_init_path();
    if (!real) {
        /* 真实 init 找不到了：这是致命情况，别硬 exec 自己造成死循环 */
        fprintf(stderr, "bossinit: real init not found\n");
        kmsg_log("boss: 找不到真实 init，放弃（绝不 exec 自己）\n");
        return 127;
    }

    char *nargv[8];
    int n = 0;
    nargv[n++] = (char *)real;

    if (is_setup) {
        /* 这一行是整个任务4 的落点：
         *   · 注入成功 → 传 second_stage。策略已经由我们写进内核了，
         *     再让真实 init 跑 selinux_setup，它会拿原始策略再加载一次，
         *     把补丁整个盖掉（症状是"注入明明成功、BOSS 仍在 init 域"）。
         *   · 注入失败 → 传 selinux_setup，让真实 init 走原厂流程。
         *     这样最坏情况只是 BOSS 没有早期规则，开机本身不受影响，
         *     规则会进 pending 等 /data 挂载后由运行时注入兜底。 */
        nargv[n++] = injected ? (char *)"second_stage" : (char *)"selinux_setup";
        kmsg_log("boss: exec %s %s\n", real, nargv[n - 1]);
    } else {
        for (int i = start; i < argc && n < 7; i++) nargv[n++] = argv[i];
        /* 一个阶段参数都没传就 exec 真实 init，它会跑 FirstStageMain——
         * 又是一轮开机循环。既然是当 stage2 调用的，就按 second_stage 兜底。 */
        if (!any_stage) {
            nargv[n++] = (char *)"second_stage";
            kmsg_log("boss: 没有阶段参数，按 second_stage 兜底\n");
        }
    }
    nargv[n] = NULL;

    execv(real, nargv);
    return 127;
}

/* v0.2：为 SwitchRoot 劫持做现场布置。
 *
 * 原理（与 Magisk 同源）：init 的 SwitchRoot 会把 / 下的**挂载**递归移动到
 * /system 再 chroot；我们提前把 /storage/self/primary 指向
 * /system/system/bin/init，再把 bossinit bind 到 /sdcard 上，切根后它就落到
 * /system/bin/init，从而接管第二阶段——全程不写 /system 一个字节。
 *
 * 这一节原来只铺了符号链接，缺两次 mount，等于"布置了现场但没埋雷"。
 * 任务5 补上，因为它是任务5 能不能被执行的前提：
 *   没有 hijack → 没人把我们当第二阶段 init 调起 → cmd_stage2 不跑
 *   → 任务5 的 systemless 编排一次都不会执行。
 * 症状是"代码写完、单测全绿、真机无效果"，排查方向极易跑偏到挂载逻辑本身。
 */

/* ------------------------------------------------------------------
 * 向下兼容：运行时布局探测
 * ------------------------------------------------------------------
 * 三种布局，对策完全不同。判错方向有两种后果，都不好：
 *   · 在 2SI 设备上不劫持 → ramdisk 切根后消失，BOSS 一次都不会被叫起来
 *     （症状：代码全对、真机无效果）。
 *   · 在**非 SAR 老设备**上劫持 → 那些机器根本不会去 exec /system/bin/init，
 *     劫持无效，反而把 boss 二进制 bind 到 /sdcard 上遮住真正的内部存储——
 *     老设备上 /sdcard 常常是真实目录，这一下用户的文件就"没了"。
 *
 * 所以先探测再动手，并给一条 cmdline 覆盖（boss_hijack=0/1）：
 * 真机上判定错了不用重刷镜像就能纠正，和 boss_selinux=0 是同一条自救思路。
 *
 * 判定只用"运行时看得见"的事实：
 *   · /first_stage_ramdisk 存在         → 2SI（Android 10+ 的 ramdisk 形态）
 *   · /system/bin/init 可执行           → 有二阶段 init 可劫持
 *     （early-init 时 /system 可能还没挂载，此时这条不可知，所以只作补充证据）
 *   · /init 里含有 "/system/bin/init"   → 这个 init 会去 exec 第二阶段
 */
enum boss_layout { LAYOUT_UNKNOWN = 0, LAYOUT_LEGACY_ROOT, LAYOUT_TWO_STAGE };

static int file_contains(const char *path, const char *needle)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[65536];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return memmem(buf, (size_t)n, needle, strlen(needle)) != NULL;
}

static enum boss_layout detect_layout(void)
{
    /* 显式覆盖优先。两条路各有用途：
     *   BOSS_LAYOUT=2si|legacy_root  —— 离机测试用（和 BOSS_INIT_REAL 同一套路）。
     *     真机上 init 传下来的环境是空的，这个变量不可能被意外带上，等于 inert。
     *   cmdline 的 boss_hijack=0/1   —— 真机自救用。判定错了不用重刷镜像，
     *     加一个 token 就能现场改方向（与 boss_selinux=0 同一条思路）。 */
    const char *ov = getenv("BOSS_LAYOUT");
    if (ov) {
        if (!strcmp(ov, "2si") || !strcmp(ov, "twostage")) return LAYOUT_TWO_STAGE;
        if (!strcmp(ov, "legacy_root") || !strcmp(ov, "legacy")) return LAYOUT_LEGACY_ROOT;
    }
    if (cmdline_says_off("boss_hijack=1")) return LAYOUT_TWO_STAGE;
    if (cmdline_says_off("boss_hijack=0")) return LAYOUT_LEGACY_ROOT;

    if (access("/first_stage_ramdisk", F_OK) == 0)        return LAYOUT_TWO_STAGE;
    if (access("/system/bin/init", X_OK) == 0)            return LAYOUT_TWO_STAGE;
    if (file_contains("/init", "/system/bin/init"))       return LAYOUT_TWO_STAGE;

    /* 没有任何 2SI 迹象：按老布局处理（ramdisk 就是 /，rc 全程有效） */
    return LAYOUT_LEGACY_ROOT;
}

/* ---- 劫持落点候选 ----
 * 切根后要落到 /system/bin/init，对应的旧根路径首选 /system/system/bin/init
 * （SAR 布局：system 分区里再套一层 system/，切根后正好映射过去）；
 * 另一种布局退到 /system/bin/init。两个都试，挂载后用 boss_mount_scan()
 * 验收——注意**不在这里自己解析挂载表**：解析只有 rust/src/mnt.rs 一份实现（C 侧 src/mntinfo.c 已并入那里），
 * 再写一份判定标准迟早会漂移（task5.yml 的 mntinfo-guard 就是守这条的）。 */
static const char *const hijack_targets[] = {
    "/system/system/bin/init",
    "/system/bin/init",
    NULL
};

/* 测试开关（与 BOSS_INIT_REAL / BOSS_LAYOUT 同一套路）：真机上 init 传下来的
 * 环境是空的，不可能被意外带上。有了它，"挂载成功"这条路径才能在沙盒里回归。 */
static const char *hijack_override(void)
{
    const char *ov = getenv("BOSS_HIJACK_TARGET");
    return (ov && *ov) ? ov : NULL;
}

/* 目标能不能挂：1=可用（real 写回真实路径） 0=不存在（时机未到） -1=不是普通文件
 *
 * ⚠️ real 必须是 **PATH_MAX** 大小。glibc 的 realpath 在开了 _FORTIFY 时
 * 会检查目的缓冲区：给 512 字节就直接 `*** buffer overflow detected ***` 然后
 * abort()（本机实测复现）。这个 abort 若发生在第一阶段 init 里就是开机直接挂，
 * 所以这里统一按 PATH_MAX 开辟，别图省事写小。 */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
static int target_probe(const char *p, char *real, size_t realsz)
{
    struct stat st;
    if (stat(p, &st) != 0) return 0;
    if (!S_ISREG(st.st_mode)) return -1;
    if (realsz < PATH_MAX) return -1;              /* 调用方给小了：宁可不用 */
    if (!realpath(p, real)) boss_copy(real, realsz, p);
    return 1;
}

/* 验收：目标路径上是不是真有一条挂载。
 * 这一条是整个修复的核心 —— mount() 返回 0 说明不了挂对了地方。
 * 挂载表走 boss_mount_scan()，与全项目共用一份解析。 */
static int mount_at_is(const char *tgt)
{
    struct boss_mount **ms = NULL;
    int n = boss_mount_scan(&ms);
    int found = 0;
    for (int i = 0; i < n; i++) {
        if (ms[i] && !strcmp(ms[i]->tgt, tgt)) { found = 1; break; }
    }
    for (int i = 0; i < n; i++) free(ms[i]);
    free(ms);
    return found;
}

/* 接管状态：0=没有 1=bind mount 生效 2=hexpatch 生效
 *
 * 为什么不能像原来那样看 `/proc/1/exe` 的 readlink 里有没有 "boss"：
 *   cmd_stage2 做完早期注入与落盘后，会 `execv(real_init)` 把执行权还给
 *   原厂 init（这是**必须**的——我们要的是"被调起一次"，不是"顶替 init"）。
 *   所以稳定态下 pid 1 永远是原厂 init，readlink 恒为 /system/bin/init，
 *   无论劫持成功还是失败都一样。用它当判据，结果是**恒报未生效**。
 *
 * 真正的证据是"我们留下的东西还在不在"：
 *   · bind 方式：/system/bin/init 上会多出一条挂载（原厂不会往这儿挂东西）；
 *   · hexpatch 方式：/init 里的第二阶段路径被改成了 /data/bossinit。
 *
 * 切根时 SwitchRoot 会把 /system/system/bin/init 那条挂载移动到
 * /system/bin/init，所以两个候选都查——谁在就是谁。
 */
static int hijack_state(void)
{
    if (mount_at_is("/system/bin/init"))          return 1;
    if (mount_at_is("/system/system/bin/init"))   return 1;

    /* hexpatch 只在①不成立时才判：bind 成功时 /init 本身就是 boss，
     * 而 boss 二进制常量里正带着 "/data/bossinit"，直接查会误判成 hexpatch。 */
    if (access(BOSS_HEXPATCH_PATH, F_OK) == 0 &&
        file_contains("/init", BOSS_HEXPATCH_PATH)) return 2;

    return 0;
}

/* boss init probe：把判定结果打出来。
 * 真机第一件事应该是跑它——先确认自己在哪种布局上，再谈改代码。 */
static int cmd_probe(void)
{
    enum boss_layout l = detect_layout();
    printf("LAYOUT:%s\n", l == LAYOUT_TWO_STAGE ? "2si" :
                          (l == LAYOUT_LEGACY_ROOT ? "legacy_root" : "unknown"));
    printf("FIRST_STAGE_RAMDISK:%d\n", access("/first_stage_ramdisk", F_OK) == 0);
    printf("SYSTEM_BIN_INIT:%d\n", access("/system/bin/init", X_OK) == 0);
    printf("INIT_REFS_SECOND_STAGE:%d\n", file_contains("/init", "/system/bin/init"));
    printf("HIJACK_NEEDED:%d\n", l == LAYOUT_TWO_STAGE);
    /* App 首页那行"init 接管"读的就是它；0/1/2 的语义见 hijack_state() */
    printf("HIJACK_ACTIVE:%d\n", hijack_state());
    /* pid 1 现在跑的是哪个文件。排障时的旁证：
     *   /init.real 或 /system/bin/init.real → BOSS 被调起过（它才会去 exec 备份）。
     *   /system/bin/init                    → 没被调起。
     * 注意**不能**用"是不是 boss"来判——正常情况下它本来就不是。 */
    {
        char exe[256] = { 0 };
        ssize_t r = readlink("/proc/1/exe", exe, sizeof(exe) - 1);
        printf("PID1_EXE:%s\n", r > 0 ? exe : "(unreadable)");
    }
    printf("RAMDISK_RC_EFFECTIVE:%d\n", l == LAYOUT_LEGACY_ROOT);
    printf("REAL_INIT:%s\n", real_init_path() ? real_init_path() : "(none)");
    return 0;
}

static int cmd_hijack_prep(int argc, char **argv)
{
    /* --dry：只打印将做什么，不真 mount。
     * 两个用处：① 离机测试（沙盒里 mount 既无 SwitchRoot 可观察，也容易把
     * 测试机搞脏）；② 真机排障——先 dry 一遍看它打算挂到哪，再决定放不放手。 */
    int dry = 0;
    for (int i = 0; i < argc; i++) if (!strcmp(argv[i], "--dry")) dry = 1;
    int mounted = 0;
    int notready_all = 0;   /* 时机未到：不算失败，也不该去走 hexpatch */

    /* ---- 向下兼容：非 2SI 设备直接跳过 ----
     * 老布局（ramdisk 就是 /）上 ramdisk 里的 rc 全程有效，根本不需要劫持；
     * 而劫持在这里只会带来副作用（把 bossinit 挂到某个路径上）。
     * 所以判定为 legacy_root 时明确跳过，并留下 kmsg 说明原因。 */
    if (detect_layout() != LAYOUT_TWO_STAGE) {
        printf("hijack-prep: 非 2SI 布局，跳过（ramdisk 里的 rc 全程有效，无需劫持）\n");
        kmsg_log("boss: hijack-prep 跳过：非 2SI 布局，ramdisk rc 有效\n");
        return 0;
    }

    /* 不铺任何 symlink：/storage/self/primary 与 /sdcard 都是 init 在
     * post-fs 前后**自己要建**的路径。我们提前占住，init 那句 symlink 就会
     * 因 EEXIST 失败——用户的内部存储直接没了。这比劫持失败糟得多。 */

    /* 自身路径：真机上就是 ramdisk 里的 /boss（veritpath 放进去的那一份） */
    char self[256] = { 0 };
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) boss_copy(self, sizeof(self), "/boss");
    else self[n] = '\0';

    /* ---- ① 备份真实 init（必须在切根之前做） ----
     *
     * 两件事都要做，缺一不可：
     *   a) 硬链接/复制：保住 inode 上的 security.selinux（init_exec 标签）。
     *      任务4 的 6.3 点名过：跳过原厂 selinux_setup 后，init 第二阶段的域
     *      靠 exec 一个带 init_exec 标签的文件完成，标签丢了域就错了。
     *   b) bind mount：ramdisk 里的**文件**在 chroot 后消失，而**挂载**会被
     *      SwitchRoot 移动到 /system 下。所以只做硬链接等于没做——切根后
     *      /init.real 依然不存在，cmd_stage2 走到 execv 前就返回 127。
     */
    if (dry) {
        printf("hijack-prep: would link /init -> /init.real（备份真实 init，切根前必须做完）\n");
    } else if (access("/init.real", F_OK) != 0 && access("/init", F_OK) == 0) {
        if (link("/init", "/init.real") != 0) {
            /* 跨设备或不支持硬链接：退而复制内容（xattr 会丢，阶段 ② 的
             * bind mount 仍保住 inode，所以标签问题由它兜住） */
            int in = open("/init", O_RDONLY | O_CLOEXEC);
            int out = open("/init.real", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
            if (in >= 0 && out >= 0) {
                char buf[65536];
                ssize_t r;
                while ((r = read(in, buf, sizeof(buf))) > 0)
                    if (boss_write_full(out, buf, (size_t)r) < 0) break;
            }
            if (in >= 0) close(in);
            if (out >= 0) close(out);
            chmod("/init.real", 0755);
        }
    }
    if (access("/init.real", F_OK) == 0 && access("/init", F_OK) == 0) {
        if (dry) printf("hijack-prep: would bind /init -> /init.real\n");
        else (void)mount("/init", "/init.real", NULL, MS_BIND, NULL);
    }

    /* ---- ② 主路径：bind 到"切根后会成为 /system/bin/init"的那个路径 ----
     * 直接调 mount(2)：第一阶段没有 toolbox，fork /system/bin/mount 必然 127。
     *
     * ⚠️ 上一版在这里栽了个很隐蔽的坑（外部开发者指出，已复现确认）：
     *   · /sdcard 是 init 在 post-fs 前后才建的 symlink，early-init 时不存在；
     *   · 代码用 open(O_CREAT) 把它造出来 → 一个**普通文件**；
     *   · mount(self, "/sdcard") 挂到普通文件上是**合法**的，返回 0；
     *   · 于是 mounted=1：退路 1（/storage/self/primary，那条才是对的）和
     *     退路 ③（hexpatch）都被跳过，还不打失败日志 —— 劫持静默失效。
     *   更糟的是：/sdcard 一旦是个普通文件，init 稍后那句
     *   `symlink /storage/self/primary /sdcard` 会 EEXIST 失败，
     *   用户的内部存储直接没了。
     *
     * 修法三条：
     *   1) 不再碰 /sdcard，也不再铺 /storage/self/primary（同样是 init 的地盘）。
     *   2) 挂载点必须是**已经存在的普通文件**。/system 在第一阶段早期还没挂载，
     *      那时挂必然 ENOENT —— 这不算失败，是"时机未到"，留给后续 trigger 重试。
     *   3) 挂载后**验收**：用 boss_mount_scan()（rust/src/mnt.rs 那一份解析）
     *      确认目标路径上真多了一条挂载。
     *      mount() 返回 0 只说明"挂上了"，不说明"挂对了地方"。
     */
    {
        const char *cands[4];
        int nc = 0;
        if (hijack_override()) cands[nc++] = hijack_override();
        for (int i = 0; hijack_targets[i] && nc < 4; i++)
            cands[nc++] = hijack_targets[i];

        /* dry run：把打算挂哪说清楚（不检查是否存在，因为 dry 的意义就是
         * "看一眼计划"，此时 /system 往往还没挂） */
        if (dry) {
            printf("hijack-prep: would bind %s -> %s\n", self, cands[0]);
            printf("hijack-prep: （dry run：不做任何 mount）\n");
            return 0;
        }

        int tried = 0, notready = 0;
        for (int i = 0; i < nc; i++) {
            char real[PATH_MAX];
            int r = target_probe(cands[i], real, sizeof(real));
            if (r == 0) {
                notready = 1;
                kmsg_log("boss: 劫持目标 %s 尚不存在（/system 还没挂载）\n", cands[i]);
                continue;
            }
            if (r < 0) {
                kmsg_log("boss: 劫持目标 %s 不是普通文件，跳过\n", cands[i]);
                continue;
            }
            tried = 1;

            /* 幂等：已经挂上了就别再挂一次 */
            if (mount_at_is(real)) {
                mounted = 1;
                printf("hijack-prep: %s 已在挂载状态（幂等跳过）\n", real);
                kmsg_log("boss: 劫持目标 %s 已在挂载状态（幂等跳过）\n", real);
                break;
            }
            if (mount(self, real, NULL, MS_BIND, NULL) == 0 && mount_at_is(real)) {
                mounted = 1;
                printf("hijack-prep: 已挂载并验收 %s\n", real);
                kmsg_log("boss: hijack-prep bind %s -> %s 成功（已验收）\n", self, real);
                break;
            }
            /* 这里必须记失败：mount 返回 0 但没验收通过，也是失败 */
            printf("hijack-prep: 挂载失败或未生效: %s (%s)\n", real, strerror(errno));
            kmsg_log("boss: hijack-prep bind %s 失败或未生效: %s\n", real, strerror(errno));
        }

        if (notready) {
            printf("hijack-prep: 目标尚未就绪（/system 还没挂载），本轮不动作\n");
            kmsg_log("boss: hijack-prep 时机未到，等后续 trigger 重试\n");
        }
        if (!tried && notready) notready_all = 1;
    }

    /* ---- ③ 退化路径：rootfs 可写时 hexpatch /init ----
     * 把 init 里 "/system/bin/init" 原地替换成 "/data/bossinit"（等长 16 字节）。
     *
     * 两个前提缺一不可，否则宁可不做：
     *   · /data 必须已挂载可写，否则目标文件不存在 —— init 去 exec 一个
     *     不存在的文件就是变砖，这比"劫持失败"糟得多。
     *   · /init 通常正在执行，open(O_RDWR) 会 ETXTBSY，绝大多数机器上这里
     *     注定失败。它本来就是 Magisk 在**离线 patch boot 镜像**时用的手段，
     *     运行时基本做不到——留着是为了覆盖那些确实可写的老内核。
     */
    if (!mounted && !dry && !notready_all) {
        if (copy_self_to(BOSS_HEXPATCH_PATH) == 0 && hexpatch_init() == 0) {
            mounted = 1;
            kmsg_log("boss: hijack-prep hexpatch /init -> %s 成功\n", BOSS_HEXPATCH_PATH);
        }
    }

    if (!mounted && !notready_all)
        kmsg_log("boss: hijack-prep 全部路径都失败（2SI 设备上 BOSS 不会被调起）\n");

    /* 绝不因为布置失败而让开机停在这里：hijack-prep 失败的原厂行为
     * 就是"正常开机、没有 BOSS"，这是可接受的最坏情况。 */
    return 0;
}

int boss_init_main(int argc, char **argv)
{
    if (argc < 2) {
        /* 兜底：当我们被当成 /init 启动但没有子命令时，
         * 绝不自己充当 init，直接把执行权还给真实 init，避免变砖。 */
        execv("/init.real", argv);
        return 127;
    }

    const char *cmd = argv[1];
    if (!strcmp(cmd, "install") || !strcmp(cmd, "--install"))
        return boss_install() < 0 ? 1 : 0;
    if (!strcmp(cmd, "start") || !strcmp(cmd, "--start") || !strcmp(cmd, "post-fs-data"))
        return cmd_start();
    if (!strcmp(cmd, "stage2") || !strcmp(cmd, "--stage2") || !strcmp(cmd, "second_stage"))
        return cmd_stage2(argc, argv);
    /* init 的第一阶段最后 exec 的是 `/system/bin/init selinux_setup`。
     * 不接这一条，它会落到下面"未知参数"分支原样转发给真实 init——
     * 于是真实 init 用原始策略完成 selinux_setup，我们的早期注入一次
     * 都不会发生（症状是"代码写完了但从不执行"）。 */
    if (!strcmp(cmd, "selinux_setup"))
        return cmd_stage2(argc, argv);
    if (!strcmp(cmd, "hijack-prep") || !strcmp(cmd, "--hijack-prep"))
        return cmd_hijack_prep(argc - 1, argv + 1);
    /* 向下兼容：上机第一件事就是跑它，先确认自己在哪种布局上 */
    if (!strcmp(cmd, "probe") || !strcmp(cmd, "layout"))
        return cmd_probe();
    if (!strcmp(cmd, "alive"))
        return daemon_alive() ? 0 : 1;

    /* 未知参数：同样交还给真实 init */
    execv("/init.real", argv);
    return 127;
}
