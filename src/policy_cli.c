#define _GNU_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "boss.h"

/* ------------------------------------------------------------------
 * `boss policy` 的命令行外壳。
 *
 * 策略的解析、判定、落盘（policy_load / policy_decide / policy_free /
 * policy_ensure_file）已经整体搬到 rust/src/policy.rs，本文件只剩
 * "把 argv 翻译成调用 + 把结果打印成人能读的格式"，以及 add/del 的**文本
 * 编辑**（引擎只管读，不管改）。
 *
 * 拆开的理由：CLI 是格式化代码，改的是文案；引擎是安全边界，改的是判定。
 * 两者混在一个文件里，每次改 usage 都要重新审视一遍 malloc 配对。
 * ------------------------------------------------------------------ */

static const char *decision_name(int d)
{
    switch (d) {
    case BOSS_DECISION_ALLOW:  return "allow";
    case BOSS_DECISION_PROMPT: return "prompt";
    default:                   return "deny";
    }
}

/* kind 字符串 → struct boss_rule.type。非法名字返回 -1。
 * 这三个值与 rust/src/policy.rs 的 rtype、policy_decide 的匹配分支一一对应，
 * 改动任何一边都要同步，否则规则会"写进去但永远匹配不上"。 */
static int kind_type(const char *kind)
{
    if (!strcmp(kind, "uid"))  return 0;
    if (!strcmp(kind, "app"))  return 1;
    if (!strcmp(kind, "user")) return 2;
    return -1;
}

static const char *type_kind(int t)
{
    return t == 0 ? "uid" : (t == 1 ? "app" : "user");
}

/* ---------------- policy.conf 的文本编辑 ----------------
 *
 * 为什么不能像以前那样 append 一行了事：
 *   `policy_load` 只认 `kind id decision` 三元组，`#` 之后整段丢弃。
 *   旧实现的 del 写的是 `# removed: uid 10001` —— 那是一个**注释**，
 *   加载时被丢掉，原规则原封不动留在文件里继续生效。
 *   用户以为撤销了授权，实际仍然放行。这是安全语义错误，不是体验问题。
 *
 * 为什么不是"读了结构体再整体重写"：
 *   `policy_load` 会丢掉注释、默认值位置、用户手工排的格式。
 *   add 一次就把整个文件洗成机器生成的样子，用户改过的东西全没了。
 *   所以这里按**行**处理：只动命中的那几行，其余原样搬过去。
 */

/* 与 rust/src/policy.rs 的 is_delim 必须是同一组字符：
 * 分词规则一旦两边不一致，"CLI 认为这不是规则行"与"引擎认为它是"
 * 就会分叉，症状是删了不生效或者删错行。 */
static int is_delim(char c)
{
    return c == ' ' || c == '\t' || c == '=' || c == '\r' || c == '\n';
}

/* 取下一个 token 的起点，失败返回 -1。语义与 Rust 的 Tokens 迭代器一致：
 * 跳前导分隔符、连续分隔符当一个、空串不产出。 */
static int next_tok(const char *s, size_t n, size_t *pos, size_t *tlen)
{
    size_t i = *pos;
    while (i < n && is_delim(s[i])) i++;
    if (i >= n) return -1;
    size_t st = i;
    while (i < n && !is_delim(s[i])) i++;
    *pos = i;
    *tlen = i - st;
    return (int)st;
}

/* 这一行是不是规则行？是则输出 type 与解析后的 id。
 *
 * id 用 atoi 解析，与 policy_load 的 parse_int 保持同一套语义
 * （`uid 0007` 与 `uid 7` 是同一条规则，del 必须能删掉前者）。
 */
static int classify_rule(const char *s, size_t n, int *type, int *id)
{
    size_t eff = n;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '#') { eff = i; break; }
    }

    size_t pos = 0, tl = 0;
    int a = next_tok(s, eff, &pos, &tl);
    if (a < 0) return 0;
    size_t a_len = tl;

    int t;
    if (a_len == 3 && !memcmp(s + a, "uid", 3))       t = 0;
    else if (a_len == 3 && !memcmp(s + a, "app", 3))  t = 1;
    else if (a_len == 4 && !memcmp(s + a, "user", 4)) t = 2;
    else return 0;

    int b = next_tok(s, eff, &pos, &tl);
    if (b < 0) return 0;
    /* ⚠️ 必须当场把长度存下来。再取一个 token 之后 tl 就变成 token3 的了，
     *    用它去截 token2 会读出"前缀数字"——`del uid 1000` 于是能删掉
     *    `uid 10001`，`del uid 10001` 反而删不掉。这类错位在正常规模下
     *    只表现为"删不掉"，一旦 id 有前缀关系就变成**删错行**。 */
    size_t b_len = tl;

    int c = next_tok(s, eff, &pos, &tl);
    if (c < 0) return 0;                    /* 只有两段：不是完整规则 */

    char num[32];
    size_t cl = b_len < sizeof(num) - 1 ? b_len : sizeof(num) - 1;
    memcpy(num, s + b, cl);
    num[cl] = '\0';

    *type = t;
    *id = atoi(num);
    return 1;
}

/* 把整个文件读进内存。返回 malloc 的缓冲（调用方 free），失败返回 NULL。
 * 上限 1MiB：策略文件正常不到 10KB，超过这个数说明拿错文件了。 */
static char *slurp(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "re");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0 || sz > (1 << 20)) { fclose(fp); return NULL; }
    rewind(fp);

    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

/* 重写 policy.conf：del=1 删除匹配行；del=0 用 decision 覆盖（没有则追加）。
 *
 * 返回 0 成功；1 出错；2 要删的规则不存在（调用方据此报错）。
 *
 * 写临时文件再 rename：中途失败不会留下半个策略文件。策略文件读坏比读旧更糟
 * ——读坏是 deny 或放行全错，读旧只是少了一条改动。
 */
static int policy_rewrite(const char *path, int del, int type, int id, const char *decision)
{
    /* 目录不存在时先建：真机上 boss_install 已经建过，但 `make test` 与
     * 手工指定的 BOSS_DIR 不会有，缺这一行会得到"写入失败: No such file"。 */
    boss_mkdirs(BOSS_DIR, 0700);
    policy_ensure_file(path);

    size_t len = 0;
    char *buf = slurp(path, &len);
    if (!buf) return 1;

    char tmp[4096];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        free(buf);
        return 1;
    }

    FILE *out = fopen(tmp, "we");
    if (!out) { free(buf); return 1; }
    chmod(tmp, 0600);

    int removed = 0, replaced = 0;
    size_t at = 0;
    while (at < len) {
        size_t end = at;
        while (end < len && buf[end] != '\n') end++;
        size_t line_len = end - at;                 /* 不含 '\n' */
        int has_nl = (end < len);

        int t = 0, rid = 0;
        int is_rule = classify_rule(buf + at, line_len, &t, &rid);

        if (is_rule && t == type && rid == id) {
            if (del) {
                removed++;
                /* 跳过这一行（连同换行符） */
                at = end + (has_nl ? 1 : 0);
                continue;
            }
            if (!replaced) {
                /* 第一条命中的原位替换，保持文件里规则的位置不漂移 */
                fprintf(out, "%s %d %s\n", type_kind(type), id, decision);
                replaced = 1;
                at = end + (has_nl ? 1 : 0);
                continue;
            }
            removed++;                              /* 多余的重复项直接去掉 */
            at = end + (has_nl ? 1 : 0);
            continue;
        }

        /* 其余行原样搬运（注释、空行、用户自己的排版都保住） */
        fwrite(buf + at, 1, line_len, out);
        if (has_nl) fputc('\n', out);
        at = end + (has_nl ? 1 : 0);
    }

    if (del && removed == 0) {
        fclose(out);
        unlink(tmp);
        free(buf);
        return 2;                                   /* 没有这条规则，原文件不动 */
    }

    if (!del && !replaced) {
        /* 追加前先确认上一行有换行，否则会和新规则粘成一行 */
        if (len > 0 && buf[len - 1] != '\n') fputc('\n', out);
        fprintf(out, "%s %d %s\n", type_kind(type), id, decision);
    }

    free(buf);

    if (fclose(out) != 0) { unlink(tmp); return 1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return 1; }
    chmod(path, 0600);
    return 0;
}

/* ---------------- CLI: boss policy ... ---------------- */
int boss_policy_main(int argc, char **argv)
{
    const char *path = BOSS_POLICY_PATH;
    if (argc < 2) {
        fprintf(stderr,
                "usage: boss policy <cmd>\n"
                "  show\n"
                "  set default <deny|allow>\n"
                "  set log <0|1>\n"
                "  add  <uid|app|user> <id> <allow|deny|prompt>\n"
                "  del  <uid|app|user> <id>\n"
                "  manager [uid]       查询/钉死 BOSS App 的 uid（0 = 清除）\n");
        return 2;
    }

    /* 任务6：manager uid 的查询与钉死。
     * 抢注窗口（刷机后首次开机）是已知残留风险，这条命令是它的手动退路：
     *   boss policy manager          # 看当前 manager uid
     *   boss policy manager 10123    # 钉死
     *   boss policy manager 0        # 清除，等下次抢注 */
    if (!strcmp(argv[1], "manager")) {
        if (argc == 2) {
            uid_t u = 0;
            if (boss_manager_load(&u) == 0) printf("manager : %u\n", (unsigned)u);
            else printf("manager : (未注册)\n");
            return 0;
        }
        unsigned long v = strtoul(argv[2], NULL, 10);
        return boss_manager_set((uid_t)v) == 0 ? 0 : 1;
    }

    if (!strcmp(argv[1], "show")) {
        struct boss_policy p;
        if (policy_load(&p, path) < 0) { fprintf(stderr, "no policy file\n"); return 1; }
        printf("path    : %s\n", path);
        printf("default : %s\n", decision_name(p.default_decision));
        printf("log     : %d\n", p.log_enabled);
        {
            uid_t mu = 0;
            printf("manager : %s\n", boss_manager_load(&mu) == 0 ? "已注册" : "(未注册)");
        }
        for (int i = 0; i < p.nrules; i++) {
            printf("rule    : %s %d %s\n", type_kind(p.rules[i].type),
                   p.rules[i].id, decision_name(p.rules[i].decision));
        }
        policy_free(&p);
        return 0;
    }

    if (!strcmp(argv[1], "set") && argc == 4) {
        struct boss_policy p;
        if (policy_load(&p, path) < 0) { policy_ensure_file(path); policy_load(&p, path); }
        int v = !strcmp(argv[3], "allow") ? BOSS_DECISION_ALLOW : atoi(argv[3]);
        if (!strcmp(argv[2], "default")) p.default_decision = v;
        else if (!strcmp(argv[2], "log")) p.log_enabled = v ? 1 : 0;
        else { fprintf(stderr, "unknown key %s\n", argv[2]); policy_free(&p); return 2; }
        /* 回写：整文件重写，保持人类可读与无外部依赖 */
        FILE *f = fopen(path, "w");
        if (!f) { policy_free(&p); return 1; }
        fprintf(f, "# BOSS policy v1\n# generated by boss policy\n");
        fprintf(f, "default = %s\n", decision_name(p.default_decision));
        fprintf(f, "log = %d\n", p.log_enabled);
        for (int i = 0; i < p.nrules; i++) {
            fprintf(f, "%s %d %s\n", type_kind(p.rules[i].type),
                    p.rules[i].id, decision_name(p.rules[i].decision));
        }
        fclose(f);
        chmod(path, 0600);
        policy_free(&p);
        return 0;
    }

    if ((!strcmp(argv[1], "add") && argc == 5) || (!strcmp(argv[1], "del") && argc == 4)) {
        int add = !strcmp(argv[1], "add");
        int type = kind_type(argv[2]);
        if (type < 0) {
            fprintf(stderr, "未知类型 '%s'（只认 uid / app / user）\n", argv[2]);
            return 2;
        }
        char *endp = NULL;
        long id = strtol(argv[3], &endp, 10);
        if (!endp || *endp != '\0' || id < 0 || id > 0x7fffffffL) {
            fprintf(stderr, "id 必须是十进制非负整数，收到 '%s'\n", argv[3]);
            return 2;
        }

        /* 决策值必须显式合法：引擎的 parse_decision 把不认识的一律当 deny，
         * 打错一个字母（"alow"）就会静默变成拒绝。宁可在这里报错。 */
        if (add && strcmp(argv[4], "allow") && strcmp(argv[4], "deny")
                && strcmp(argv[4], "prompt")) {
            fprintf(stderr, "决策只能是 allow / deny / prompt，收到 '%s'\n", argv[4]);
            return 2;
        }

        int rc = policy_rewrite(path, add ? 0 : 1, type, (int)id,
                                add ? argv[4] : NULL);
        if (rc == 2) {
            fprintf(stderr, "没有这条规则：%s %ld（文件未改动）\n", argv[2], id);
            return 1;
        }
        if (rc != 0) {
            fprintf(stderr, "写入 %s 失败：%s\n", path, strerror(errno));
            return 1;
        }
        return 0;
    }

    fprintf(stderr, "boss policy: unknown command\n");
    return 2;
}
