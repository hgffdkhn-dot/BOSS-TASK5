/* 核心函数的原版 / Rust 版对照压测。同一个 .c 编两次，只换链接的实现。 */
#define _GNU_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "boss.h"

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/tmp/bench-policy.conf";
    const int LOAD_N = 20000;
    const int DEC_N = 2000000;
    const int MNT_N = 5000;

    /* --- policy_load + policy_free --- */
    struct boss_policy p;
    for (int i = 0; i < 200; i++) { policy_load(&p, path); policy_free(&p); }
    double t0 = now();
    for (int i = 0; i < LOAD_N; i++) { policy_load(&p, path); policy_free(&p); }
    double t1 = now();
    printf("policy_load+free : %8.3f us/op\n", (t1 - t0) / LOAD_N * 1e6);

    /* --- policy_decide（装载一次，热循环） --- */
    policy_load(&p, path);
    printf("  (规则数 %d)\n", p.nrules);
    uid_t *uids = malloc(sizeof(uid_t) * DEC_N);
    for (int i = 0; i < DEC_N; i++) uids[i] = (uid_t)((i * 2654435761u) % 400000u);
    long acc = 0;
    t0 = now();
    for (int i = 0; i < DEC_N; i++) acc += policy_decide(&p, uids[i]);
    t1 = now();
    printf("policy_decide    : %8.3f ns/op (acc=%ld)\n", (t1 - t0) / DEC_N * 1e9, acc);
    policy_free(&p);
    free(uids);

    /* --- boss_mount_scan + free --- */
    struct boss_mount **v = NULL;
    for (int i = 0; i < 50; i++) {
        int n = boss_mount_scan(&v);
        for (int j = 0; j < n; j++) free(v[j]);
        free(v);
    }
    t0 = now();
    int last = 0;
    for (int i = 0; i < MNT_N; i++) {
        last = boss_mount_scan(&v);
        for (int j = 0; j < last; j++) free(v[j]);
        free(v);
    }
    t1 = now();
    printf("boss_mount_scan  : %8.3f us/op (%d 条)\n", (t1 - t0) / MNT_N * 1e6, last);
    return 0;
}
