package com.boss.manager.ui.screens

import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.boss.manager.data.ModuleInfo
import com.boss.manager.ui.BossViewModel
import com.boss.manager.ui.KV
import com.boss.manager.ui.SectionCard

@Composable
fun ModuleScreen(vm: BossViewModel) {
    val modules by vm.modules.collectAsStateWithLifecycle()
    val plan by vm.modulePlan.collectAsStateWithLifecycle()
    val busy by vm.busy.collectAsStateWithLifecycle()

    Column(Modifier.fillMaxSize().padding(vertical = 8.dp)) {
        SectionCard("已安装模块（${modules.size}）") {
            if (modules.isEmpty()) {
                Text("（无模块）", style = MaterialTheme.typography.bodyMedium)
            } else {
                modules.forEach { ModuleRow(it) }
            }
        }

        SectionCard("挂载计划（plan 是 dry run，不改动系统）") {
            Row(verticalAlignment = Alignment.CenterVertically) {
                TextButton(onClick = { vm.loadModulePlan() }, enabled = !busy) {
                    Text(if (busy) "读取中…" else "刷新")
                }
                if (plan != null) {
                    Text("共 ${plan!!.lineSequence().count { it.isNotBlank() }} 行",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant)
                }
            }
            /* ⚠️ 不要写 `plan?.let { ... } ?: run { ... }`：
             *    let 的返回值是 lambda 最后一句（这里是 Text(...)，类型 Unit），
             *    非 null，所以 `?:` 右边永远不会执行——空态文案一辈子看不到。
             *    这类"看起来有兜底、实际没兜底"的写法比直接不写更难发现。 */
            val p = plan
            if (p != null) {
                Spacer(Modifier.height(4.dp))
                Text(
                    p,
                    style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(max = 260.dp)
                        .verticalScroll(rememberScrollState())
                        .horizontalScroll(rememberScrollState()),
                )
                Spacer(Modifier.height(6.dp))
                Text(
                    "plan 只列出「哪些文件会盖到哪个路径」。真要挂上去是 `boss module mount`，" +
                        "需要 root，且会改变运行时挂载树。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant)
            } else {
                Text(
                    "模块目录做了隐蔽重定向，路径不再暴露在常规 ls 里。点「刷新」看这次会挂什么。",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
        }

        SectionCard("说明") {
            Text(
                "BOSS 只做 Magic Mount：把模块的 system/ 递归合并进真实 /system，" +
                "分区本身一个字节都不改。这也是首页那条自检能成立的根据。",
                style = MaterialTheme.typography.bodyMedium)
        }
    }
}

@Composable
private fun ModuleRow(m: ModuleInfo) {
    Column(Modifier.fillMaxWidth().padding(vertical = 6.dp)) {
        Text(m.name.ifBlank { m.id }, style = MaterialTheme.typography.bodyLarge)
        Spacer(Modifier.height(2.dp))
        KV("id", m.id)
        KV("版本", m.version.ifBlank { "-" })
        KV("挂载", when {
            !m.enabled -> "已禁用"
            m.scriptOnly -> "仅脚本"
            else -> "是"
        }, warn = !m.enabled)
        if (m.author.isNotBlank()) KV("作者", m.author)
        if (m.description.isNotBlank()) KV("说明", m.description)
    }
    HorizontalDivider(Modifier.padding(top = 6.dp))
}
