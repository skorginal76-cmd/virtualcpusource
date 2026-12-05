package com.vcpu.subsystem

import android.app.Activity
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.ViewGroup
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.io.FileInputStream
import java.util.Locale

/** Diagnostic screen: start or stop the subsystem and compare virtual and real reads of the same files. */
class MainActivity : Activity() {

    private lateinit var toggle: Button
    private lateinit var report: TextView
    private val ui = Handler(Looper.getMainLooper())
    private val ticker = object : Runnable {
        override fun run() {
            refresh()
            ui.postDelayed(this, REFRESH_MS)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val padding = dp(16)
        val title = TextView(this).apply {
            text = "Virtual CPU subsystem"
            textSize = 20f
            typeface = Typeface.DEFAULT_BOLD
        }
        toggle = Button(this).apply { setOnClickListener { onToggle() } }
        report = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            textSize = 11f
            setTextIsSelectable(true)
        }
        val scroll = ScrollView(this).apply { addView(report) }

        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(padding, padding, padding, padding)
            addView(title)
            addView(toggle)
            addView(scroll, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f))
        }
        // Targeting API 35 draws edge to edge; fitsSystemWindows keeps the content clear of the system bars.
        val frame = LinearLayout(this).apply {
            fitsSystemWindows = true
            addView(
                column,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT),
            )
        }
        setContentView(frame)
        askForNotificationPermission()
    }

    override fun onResume() {
        super.onResume()
        ui.post(ticker)
    }

    override fun onPause() {
        ui.removeCallbacks(ticker)
        super.onPause()
    }

    private fun onToggle() {
        if (AdvancedVirtualCpuService.isRunning) {
            AdvancedVirtualCpuService.stop(this)
        } else {
            AdvancedVirtualCpuService.start(this)
        }
        ui.postDelayed({ refresh() }, 400L)
    }

    private fun askForNotificationPermission() {
        if (Build.VERSION.SDK_INT < 33) return
        if (checkSelfPermission(NOTIFICATION_PERMISSION) != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(NOTIFICATION_PERMISSION), 1001)
        }
    }

    private fun refresh() {
        toggle.text = if (AdvancedVirtualCpuService.isRunning) "Stop subsystem" else "Start subsystem"
        report.text = try {
            describe()
        } catch (t: Throwable) {
            "Cannot build the report: ${t.javaClass.simpleName}: ${t.message}"
        }
    }

    private fun describe(): String {
        val out = StringBuilder(2048)
        val config = VirtualConfigRegistry.current

        out.append("Subsystem\n")
        out.append("  service         ").append(if (AdvancedVirtualCpuService.isRunning) "running" else "stopped").append('\n')
        out.append("  last boot       ").append(AdvancedVirtualCpuService.lastBootResult).append('\n')
        out.append("  native library  ").append(if (NativeCore.isLoaded) "loaded" else "not loaded").append("\n\n")

        if (config == null) {
            out.append("No virtual profile is active.\n")
            out.append("Start the subsystem to load it. Until then VfsCpuInterceptor serves the real files.\n\n")
        } else {
            appendProfile(out, config)
        }
        appendReaders(out, config)
        appendNative(out)
        return out.toString()
    }

    private fun appendProfile(out: StringBuilder, config: VirtualConfig) {
        out.append("Virtual profile\n")
        out.append("  SoC model       ").append(config.properties["ro.soc.model"] ?: "unknown").append('\n')
        out.append("  architecture    ").append(config.topology.arch).append('\n')
        for (cluster in config.topology.clusters) {
            out.append(
                String.format(
                    Locale.US,
                    "  C%d  %-18s x%d  %d MHz  cpu%d-%d  %s\n",
                    cluster.index, cluster.type, cluster.count, cluster.freqKhz / 1000,
                    cluster.firstCpu, cluster.lastCpu, cluster.policy,
                ),
            )
        }
        val cache = config.cache
        out.append("  L1d / L1i       ").append(formatBytes(cache.l1dBytes)).append(" / ")
            .append(formatBytes(cache.l1iBytes)).append('\n')
        out.append("  L2 per cluster  ")
            .append(cache.l2BytesByCluster.entries.joinToString(", ") { "C${it.key} ${formatBytes(it.value)}" })
            .append('\n')
        out.append("  L3 (SLC)        ").append(formatBytes(cache.l3Bytes)).append('\n')
        out.append(String.format(Locale.US, "  NPU             %.1f TFLOPS\n", cache.npuFlops / 1e12))
        out.append("  GPU             ").append(cache.virtualGpu).append('\n')
        out.append("  property overlay\n")
        for ((key, value) in config.properties) {
            out.append("    ").append(key).append(" = ").append(value).append('\n')
        }
        out.append('\n')
    }

    private fun appendReaders(out: StringBuilder, config: VirtualConfig?) {
        out.append("Same file, two readers\n")
        val viaVfs = try {
            VfsCpuInterceptor.readText("/proc/cpuinfo")
        } catch (t: Throwable) {
            ""
        }
        val viaPlain = readPlain("/proc/cpuinfo")
        out.append("  /proc/cpuinfo via VfsCpuInterceptor: ").append(summarize(viaVfs)).append('\n')
        out.append("  /proc/cpuinfo via FileInputStream:   ").append(summarize(viaPlain)).append('\n')

        if (config != null) {
            for (cpu in 0 until config.topology.totalCores) {
                val path = "/sys/devices/system/cpu/cpu$cpu/cpufreq/scaling_max_freq"
                val virtual = try {
                    VfsCpuInterceptor.readText(path).trim()
                } catch (t: Throwable) {
                    "?"
                }
                val real = readPlain(path).trim().ifEmpty { "unreadable" }
                out.append("  cpu").append(cpu).append(" scaling_max_freq  virtual ").append(virtual)
                    .append("  real ").append(real).append('\n')
            }
        }
        out.append("\nOther apps always see the real values. Only reads routed through VfsCpuInterceptor are virtual.\n\n")
    }

    private fun appendNative(out: StringBuilder) {
        out.append("Native runtime\n")
        val stats = NativeCore.snapshot()
        if (stats == null) {
            out.append("  not running\n")
            return
        }
        out.append(
            String.format(
                Locale.US, "  host cores %d, virtual cores %d, workers running %d\n",
                stats.hostCores, stats.virtualCores, stats.threadsRunning,
            ),
        )
        out.append(
            String.format(
                Locale.US, "  affinity applied %d, refused %d\n",
                stats.affinityApplied, stats.affinityRefused,
            ),
        )
        out.append(
            String.format(
                Locale.US, "  scheduling classes  deadline %d, fifo %d, rr %d, nice %d, default %d\n",
                stats.schedDeadline, stats.schedFifo, stats.schedRoundRobin, stats.schedNice, stats.schedDefault,
            ),
        )
        out.append(String.format(Locale.US, "  ticks %d, busy %d ms\n", stats.ticks, stats.busyMs))
        out.append(
            String.format(
                Locale.US, "  probe latency  L1 %.1f ns, L2 %.1f ns, L3 %.1f ns\n",
                stats.l1LatencyNs, stats.l2LatencyNs, stats.l3LatencyNs,
            ),
        )
        out.append(
            String.format(
                Locale.US, "  coherency  transfers %d, timeouts %d\n",
                stats.coherencyTransfers, stats.coherencyTimeouts,
            ),
        )
        out.append("  warm memory ").append(formatBytes(stats.warmBytes)).append('\n')
        if (stats.schedDeadline + stats.schedFifo + stats.schedRoundRobin == 0) {
            out.append("\nThe OS refused real-time scheduling, which is normal for an unprivileged app.\n")
            out.append("Workers fall back to nice -20 or the default class.\n")
        }
    }

    private fun readPlain(path: String): String = try {
        FileInputStream(path).use { String(it.readBytes(), Charsets.UTF_8) }
    } catch (t: Throwable) {
        ""
    }

    private fun summarize(text: String): String {
        if (text.isEmpty()) return "unreadable"
        val processors = text.lineSequence().count { it.startsWith("processor") }
        val hardware = text.lineSequence().firstOrNull { it.startsWith("Hardware") }
            ?.substringAfter(':')?.trim()
        return if (hardware.isNullOrEmpty()) "$processors processors" else "$processors processors, $hardware"
    }

    private fun formatBytes(bytes: Long): String = when {
        bytes >= (1L shl 20) && bytes % (1L shl 20) == 0L -> "${bytes shr 20} MB"
        bytes >= (1L shl 10) && bytes % (1L shl 10) == 0L -> "${bytes shr 10} KB"
        else -> "$bytes B"
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    private companion object {
        const val REFRESH_MS = 1000L
        const val NOTIFICATION_PERMISSION = "android.permission.POST_NOTIFICATIONS"
    }
}
