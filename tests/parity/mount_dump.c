/* 挂载表解析的差分驱动器：把 scan 结果按字段打印，两边逐字节比。
 * 覆盖 is_boss 的三种判定（BOSS 源 / tmpfs 覆盖 / 普通挂载）。 */
#define _GNU_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "boss.h"

int main(void)
{
    struct boss_mount **v = NULL;
    int n = boss_mount_scan(&v);
    printf("n=%d\n", n);
    if (n < 0) return 1;
    for (int i = 0; i < n; i++) {
        printf("[%d] id=%d parent=%d type=%s boss=%d\n  src=%s\n  tgt=%s\n  opts=%s\n",
               i, v[i]->id, v[i]->parent, v[i]->type, boss_mount_is_boss(v[i]),
               v[i]->src, v[i]->tgt, v[i]->opts);
    }
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
    /* 只读分区名单也要一致（顺序影响 verify 的输出顺序） */
    printf("ro_parts:");
    for (int i = 0; boss_ro_parts[i]; i++) printf(" %s", boss_ro_parts[i]);
    printf("\n");
    return 0;
}
