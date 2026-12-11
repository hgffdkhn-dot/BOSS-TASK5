/* 只为把原版 policy.c 整体编进来：它的 CLI 部分引用了 manager 接口，
 * 差分测试用不到，给个空实现即可（返回未注册 / 成功）。 */
#define _GNU_SOURCE 1
#include <unistd.h>
#include "boss.h"
int boss_manager_load(uid_t *uid) { (void)uid; return -1; }
int boss_manager_set(uid_t uid) { (void)uid; return 0; }

/* fat LTO 会把整个 crate 合成一个 .o，链接 Rust 库时也会带出
 * boss_mount_is_boss 对 boss_dir_str 的引用，这里一起补上。 */
const char *boss_dir_str(void) { return "/tmp/boss-test"; }

/* mntinfo.c 参考实现依赖 util.c 的 boss_copy；差分测试只关心解析结果，
 * 这里给一个语义等价的最小实现，避免把整个 util.c 拖进来。 */
#include <stdio.h>
void boss_copy(char *dst, size_t n, const char *src)
{
    if (n == 0 || dst == src) return;
    snprintf(dst, n, "%s", src);
}
