/* 差分测试驱动器：同一份输入喂给"原 C 引擎"和"Rust 引擎"，
 * 把可观察行为全部打印出来（装载结果、规则表、判定矩阵、落盘内容）。
 *
 * 为什么要它：策略引擎的失败不会崩，会"判成另一个答案"。换实现时唯一
 * 可信的验收方式是把两边放在同一批输入上逐字节比结果，而不是读代码。 */
#define _GNU_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "boss.h"

static const char *dname(int d)
{
    if (d == BOSS_DECISION_ALLOW) return "allow";
    if (d == BOSS_DECISION_PROMPT) return "prompt";
    return "deny";
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    const char *path = argv[1];
    int do_ensure = (argc > 2 && !strcmp(argv[2], "ensure"));

    if (do_ensure) {
        int r = policy_ensure_file(path);
        printf("ensure=%d\n", r);
    }

    struct boss_policy p;
    int r = policy_load(&p, path);
    printf("load=%d default=%s log=%d n=%d\n", r, dname(p.default_decision),
           p.log_enabled, p.nrules);
    for (int i = 0; i < p.nrules; i++)
        printf("rule=%d %d %d\n", p.rules[i].type, p.rules[i].id, p.rules[i].decision);

    /* 判定矩阵：覆盖 uid 精确 / app 跨用户 / user 整用户 / 落空 / uid 边界。
     * 4294967295 = (uid_t)-1，用来验"负数 id 转 uid_t"的强转语义。 */
    uid_t fixed[] = { 0, 1, 1000, 2000, 10000, 10123, 100000, 101000, 200000,
                      900000, 999999, 4294967295u };
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        printf("d=%u:%s\n", (unsigned)fixed[i], dname(policy_decide(&p, fixed[i])));

    /* 再加一条扫过的，防止只测了"写死的几个点" */
    for (unsigned u = 0; u < 300000u; u += 1237)
        printf("s=%u:%s\n", u, dname(policy_decide(&p, (uid_t)u)));
    for (int user = 0; user < 3; user++)
        for (unsigned app = 0; app < 20000u; app += 997)
            printf("a=%u:%s\n", user * 100000u + app,
                   dname(policy_decide(&p, (uid_t)(user * 100000u + app))));

    policy_free(&p);
    return 0;
}
