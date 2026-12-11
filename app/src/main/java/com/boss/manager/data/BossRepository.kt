package com.boss.manager.data

import com.boss.manager.core.RamdiskProbe

import com.boss.manager.core.BossCli
import com.boss.manager.core.BossIpc
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * UI 与 BOSS 之间唯一的取数口。
 *
 * 所有 IPC 都切到 Dispatchers.IO：抽象套接字的读写是阻塞的，
 * 放在主线程上会直接 ANR——尤其弹窗那条路，daemon 会真的等用户点。
 */
class BossRepository {

    suspend fun isUp(): Boolean = withContext(Dispatchers.IO) { BossCli.ping() }

    suspend fun status(): BossStatus = withContext(Dispatchers.IO) {
        val up = BossCli.ping()
        val ver = BossCli.version().output.trim()

        /* 接管判定：交给 C 侧的 `boss init probe`，原因是**这里本来就判不出来**。
         *
         * 旧实现读 `/proc/1/exe` 的 readlink 看有没有 "boss"。但 cmd_stage2 在完成
         * 早期注入后必然 `execv(真实 init)` 交还执行权（不交还就是顶替 init，反而
         * 更危险），所以稳定态下 pid 1 一直是原厂 init——readlink 恒为
         * /system/bin/init，跟接管成功与否无关。那条判定**恒为 false**，
         * 首页于是永远挂一条"init 接管未生效"的红色警报。
         *
         * 真正的证据是接管留下的痕迹（bind mount / hexpatch），只有 C 侧
         * 拿得到挂载表，所以判定放在 boss init probe 里，这里只解析结果。 */
        val probe = BossCli.initProbe().output
        val hijackState = Regex("HIJACK_ACTIVE:(\\d+)").find(probe)
            ?.groupValues?.get(1)?.toIntOrNull() ?: 0
        val hijackNeeded = Regex("HIJACK_NEEDED:(\\d+)").find(probe)
            ?.groupValues?.get(1)?.toIntOrNull()?.let { it != 0 } ?: true

        val selinux = BossIpc.exec("/system/bin/getenforce",
            flags = BossIpc.Flag.NOLOG, timeoutMs = 5_000).output.trim()
        val modules = Parsers.modules(BossCli.moduleList().output)
        val sl = Parsers.systemlessStatus(BossCli.systemlessStatus().output)
        BossStatus(
            installed = up,
            hijacked = hijackState > 0,
            hijackNeeded = hijackNeeded,
            version = ver.substringAfter("BOSS ").substringBefore(" ").ifEmpty { ver },
            protoVersion = Regex("proto v(\\d+)").find(ver)?.groupValues?.get(1)?.toIntOrNull() ?: 0,
            selinux = selinux.ifEmpty { "unknown" },
            managerUid = Regex("manager : (\\d+)").find(BossCli.policyManager().output)
                ?.groupValues?.get(1)?.toIntOrNull(),
            moduleCount = modules.size,
            bossMounts = sl.bossMounts,
            // ramdisk 探测独立于 BOSS 是否运行：模拟器/虚拟机上 BOSS 没装，
            // 但环境照样可能暴露 ramdisk —— 那正是"先在虚拟机里试"的用户要看的。
            ramdisk = runCatching { RamdiskProbe.find() }.getOrNull(),
        )
    }

    suspend fun verify(saveBaseline: Boolean = false): VerifyReport = withContext(Dispatchers.IO) {
        Parsers.verifyReport(BossCli.systemlessVerify(saveBaseline).output)
    }

    suspend fun exposures(): List<MountExposure> = withContext(Dispatchers.IO) {
        Parsers.mountExposures(BossCli.hideMounts().output)
    }

    suspend fun denyList(): List<String> = withContext(Dispatchers.IO) {
        Parsers.denyList(BossCli.hideDenyList().output)
    }

    suspend fun denyAdd(pkg: String) = withContext(Dispatchers.IO) { BossCli.hideDenyAdd(pkg) }
    suspend fun denyDel(pkg: String) = withContext(Dispatchers.IO) { BossCli.hideDenyDel(pkg) }

    /** 写 props.conf 模板（`boss hide props --save-template`）。 */
    suspend fun hidePropsTemplate(): BossIpc.Result = withContext(Dispatchers.IO) {
        BossCli.hidePropsTemplate()
    }

    suspend fun modules(): List<ModuleInfo> = withContext(Dispatchers.IO) {
        Parsers.modules(BossCli.moduleList().output)
    }

    /** 模块挂载计划（dry run）。返回原始 Result：退出码要给人看，别只留输出。 */
    suspend fun modulePlan(): BossIpc.Result = withContext(Dispatchers.IO) {
        BossCli.modulePlan()
    }

    suspend fun policy(): PolicySnapshot = withContext(Dispatchers.IO) {
        Parsers.policy(BossCli.policyShow().output)
    }

    suspend fun policySetDefault(d: String) = withContext(Dispatchers.IO) { BossCli.policySetDefault(d) }
    suspend fun policySetLog(on: Boolean) = withContext(Dispatchers.IO) { BossCli.policySetLog(on) }

    suspend fun auditLog(): List<AuditEntry> = withContext(Dispatchers.IO) {
        Parsers.audit(BossCli.tailLog().output).asReversed()
    }

    /** 弹窗轮询：App 在前台时每隔几秒问一次有没有待裁决的请求。 */
    suspend fun pendingPrompts(): List<PromptRequest> = withContext(Dispatchers.IO) {
        Parsers.prompts(BossCli.uiPending().output)
    }

    suspend fun answerPrompt(id: String, allow: Boolean) = withContext(Dispatchers.IO) {
        BossCli.uiAnswer(id, allow)
    }

    /** 长期放行：本次放行只管这一次，要记住得写一条真正的策略规则。 */
    suspend fun rememberApp(uid: Int, allow: Boolean) = withContext(Dispatchers.IO) {
        val appId = uid % 100000      // Android：appId = uid % 100000，跨用户同包同 appId
        if (allow) BossCli.policyAdd("app", appId, "allow")
        else BossCli.policyDel("app", appId)
    }
}
