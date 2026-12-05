// Host JVM checks for VirtualConfigParser, VirtualConfigRegistry and VfsCpuInterceptor.
// Run after compiling the app classes (kotlinc -jvm-target 1.8 ... -d classes):
//   kotlinc -no-stdlib -no-reflect -cp classes:kotlin-stdlib.jar:android.jar -d out ParserVfsHarness.kt
//   java -cp out:classes:kotlin-stdlib.jar:android.jar HarnessKt
import com.vcpu.subsystem.*
import java.io.FileNotFoundException

var failures = 0
fun check(name: String, ok: Boolean) { println((if (ok) "PASS " else "FAIL ") + name); if (!ok) failures++ }
inline fun <reified T : Throwable> throws(name: String, block: () -> Unit) {
    val ok = try { block(); false } catch (t: Throwable) { t is T }
    check(name, ok)
}

fun main() {
    val topo = "SYS_ARCH=ARM64-V9.4-A;CLUSTERS=2;C0_TYPE=Oryon-Ultra-v3:COUNT=2:FREQ=4550000:AFFINITY=0-1:POLICY=SCHED_DEADLINE;C1_TYPE=Oryon-Phoenix-v3:COUNT=6:FREQ=3800000:AFFINITY=2-7:POLICY=SCHED_NORMAL"
    val cache = "L1d=128KB:L1i=128KB:L2_C0=16MB:L2_C1=12MB:L3_SLC=32MB;NPU_FLOPS=45TFLOPS;VIRTUAL_GPU=Adreno-850"
    val cfg = VirtualConfigParser.parse(topo, cache)
    check("8 cores / 2 clusters", cfg.topology.totalCores == 8 && cfg.topology.clusters.size == 2)
    check("cluster0 ultra rt", cfg.topology.clusters[0].isRealtime && cfg.topology.clusters[0].freqKhz == 4550000L && cfg.topology.clusters[0].lastCpu == 1)
    check("cluster1 phoenix normal", !cfg.topology.clusters[1].isRealtime && cfg.topology.clusters[1].count == 6)
    check("cache sizes", cfg.cache.l1dBytes == 131072L && cfg.cache.l2BytesByCluster[0] == (16L shl 20) && cfg.cache.l2BytesByCluster[1] == (12L shl 20) && cfg.cache.l3Bytes == (32L shl 20))
    check("npu 45 TFLOPS + gpu", cfg.cache.npuFlops == 45e12 && cfg.cache.virtualGpu == "Adreno-850")
    check("props overlay", cfg.properties["ro.soc.model"] == "SM8850" && cfg.properties["ro.product.cpu.abilist"] == "arm64-v8a,arm64-v9a")

    // registry inactive: falls through to the real file
    check("inactive: not virtual", !VfsCpuInterceptor.isVirtualPath("/proc/cpuinfo") && VfsCpuInterceptor.render("/proc/cpuinfo") == null)
    check("inactive: real read works", VfsCpuInterceptor.readText("/proc/version").isNotEmpty())

    check("install once", VirtualConfigRegistry.install(cfg) && !VirtualConfigRegistry.install(cfg))
    val info = VfsCpuInterceptor.readText("/proc/cpuinfo")
    check("cpuinfo 8 processors", info.lines().count { it.startsWith("processor") } == 8)
    check("cpuinfo hardware line", info.contains("Hardware\t: Qualcomm Technologies, Inc SM8850"))
    check("cpuinfo parts differ per cluster", info.contains("CPU part\t: 0x001") && info.contains("CPU part\t: 0x002"))
    check("present = 0-7", VfsCpuInterceptor.readText("/sys/devices/system/cpu/present") == "0-7\n")
    check("online/possible", VfsCpuInterceptor.readText("/sys/devices/system/cpu/online") == "0-7\n" && VfsCpuInterceptor.readText("/sys/devices/system/cpu/possible") == "0-7\n")
    check("cpu0 max freq", VfsCpuInterceptor.readText("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq") == "4550000\n")
    check("cpu7 max freq", VfsCpuInterceptor.readText("/sys/devices/system/cpu/cpu7/cpufreq/scaling_max_freq") == "3800000\n")
    val cur = VfsCpuInterceptor.readText("/sys/devices/system/cpu/cpu3/cpufreq/scaling_cur_freq").trim().toLong()
    check("cur freq within 55..100%", cur in (3800000L * 55 / 100)..3800000L)
    check("governor", VfsCpuInterceptor.readText("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor") == "walt\n")
    check("path normalisation", VfsCpuInterceptor.readText("/proc/../proc//cpuinfo") == info)
    check("readLines", VfsCpuInterceptor.readLines("/sys/devices/system/cpu/present") == listOf("0-7"))
    throws<FileNotFoundException>("cpu8 does not exist") { VfsCpuInterceptor.readText("/sys/devices/system/cpu/cpu8/cpufreq/scaling_max_freq") }
    check("non-virtual path untouched", VfsCpuInterceptor.readText("/proc/version") == java.io.File("/proc/version").readText())
    check("other cpu files untouched", !VfsCpuInterceptor.isVirtualPath("/sys/devices/system/cpu/cpu0/online"))
    check("system props via overlay", VirtualSystemProperties.get("ro.soc.model") == "SM8850" && VirtualSystemProperties.get("ro.nope", "x") == "x")
    VirtualConfigRegistry.clear()
    check("cleared: real again", VirtualSystemProperties.get("ro.soc.model") == null && !VfsCpuInterceptor.isVirtualPath("/proc/cpuinfo"))

    val c0 = "C0_TYPE=A:COUNT=2:FREQ=1000:AFFINITY=0-1:POLICY=SCHED_NORMAL"
    fun bad(t: String, c: String = cache) { VirtualConfigParser.parse(t, c) }
    throws<ConfigParseException>("reject: empty") { bad("") }
    throws<ConfigParseException>("reject: unknown key") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=1;$c0;FOO=1") }
    throws<ConfigParseException>("reject: cluster count mismatch") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=2;$c0") }
    throws<ConfigParseException>("reject: COUNT vs AFFINITY") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=1;C0_TYPE=A:COUNT=3:FREQ=1000:AFFINITY=0-1:POLICY=SCHED_NORMAL") }
    throws<ConfigParseException>("reject: bad policy") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=1;C0_TYPE=A:COUNT=2:FREQ=1000:AFFINITY=0-1:POLICY=SCHED_MAGIC") }
    throws<ConfigParseException>("reject: gap in cpu numbering") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=2;$c0;C1_TYPE=B:COUNT=1:FREQ=1000:AFFINITY=3-3:POLICY=SCHED_NORMAL") }
    throws<ConfigParseException>("reject: bad arch") { bad("SYS_ARCH=X86;CLUSTERS=1;$c0") }
    throws<ConfigParseException>("reject: duplicate cluster") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=2;$c0;$c0") }
    throws<ConfigParseException>("reject: missing L2") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=1;$c0", "L1d=1KB:L1i=1KB:L3_SLC=1MB;NPU_FLOPS=1GFLOPS;VIRTUAL_GPU=x") }
    throws<ConfigParseException>("reject: bad size unit") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=1;$c0", "L1d=1XB:L1i=1KB:L2_C0=1MB:L3_SLC=1MB;NPU_FLOPS=1GFLOPS;VIRTUAL_GPU=x") }
    throws<ConfigParseException>("reject: L2 for unknown cluster") { bad("SYS_ARCH=ARM64-V9-A;CLUSTERS=1;$c0", "L1d=1KB:L1i=1KB:L2_C0=1MB:L2_C5=1MB:L3_SLC=1MB;NPU_FLOPS=1GFLOPS;VIRTUAL_GPU=x") }
    println(if (failures == 0) "ALL KOTLIN HOST TESTS PASSED" else "$failures FAILURE(S)")
    if (failures != 0) System.exit(1)
}
