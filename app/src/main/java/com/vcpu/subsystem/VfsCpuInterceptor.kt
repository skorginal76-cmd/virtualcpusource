package com.vcpu.subsystem

import android.os.ParcelFileDescriptor
import android.util.Log
import java.io.BufferedReader
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileNotFoundException
import java.io.InputStream
import java.io.InputStreamReader
import java.nio.charset.Charset
import java.nio.charset.StandardCharsets
import java.nio.file.Paths
import java.util.Locale
import kotlin.random.Random

/**
 * In-process virtual file system for the CPU related kernel interfaces.
 *
 * While a [VirtualConfig] is installed in [VirtualConfigRegistry], reads of these paths are answered
 * from generated content instead of the kernel:
 *
 *   /proc/cpuinfo
 *   /sys/devices/system/cpu/{present,possible,online}
 *   /sys/devices/system/cpu/cpuN/cpufreq/{scaling_max_freq,cpuinfo_max_freq,scaling_min_freq,
 *                                          cpuinfo_min_freq,scaling_cur_freq,scaling_governor}
 *
 * Scope: only reads that go through this object are virtual. Other processes, and direct java.io or
 * libc reads in this process, still see the real kernel; an unrooted app cannot change that.
 * With no config installed every call falls through to the real file.
 */
object VfsCpuInterceptor {

    private const val TAG = "VfsCpuInterceptor"
    private const val CPUINFO_PATH = "/proc/cpuinfo"

    private val CPU_MASK_FILE = Regex("""^/sys/devices/system/cpu/(present|possible|online)$""")
    private val CPU_FREQ_FILE = Regex(
        """^/sys/devices/system/cpu/cpu(\d{1,3})/cpufreq/""" +
            """(scaling_max_freq|cpuinfo_max_freq|scaling_min_freq|cpuinfo_min_freq|scaling_cur_freq|scaling_governor)$""",
    )

    private const val BOGOMIPS = "38.40"
    private const val QUALCOMM_IMPLEMENTER = "0x51"
    private const val FEATURES =
        "fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm jscvt fcma lrcpc " +
            "dcpop sha3 sm3 sm4 asimddp sha512 sve asimdfhm dit uscat ilrcpc flagm ssbs sb paca pacg dcpodp " +
            "sve2 sveaes svepmull svebitperm svesha3 svesm4 flagm2 frint svei8mm svebf16 i8mm bf16 dgh bti"

    /** True when [path] is one of the virtualized files and a config is installed. */
    fun isVirtualPath(path: String): Boolean {
        if (VirtualConfigRegistry.current == null) return false
        val normalized = normalize(path) ?: return false
        return matches(normalized)
    }

    /** Generated content for [path], or null when the path is not virtual or no config is installed. */
    fun render(path: String): String? {
        val config = VirtualConfigRegistry.current ?: return null
        val normalized = normalize(path) ?: return null
        return try {
            renderInternal(config, normalized)
        } catch (t: Throwable) {
            Log.e(TAG, "cannot render $normalized", t)
            null
        }
    }

    /** Opens [path]: virtual content for intercepted paths, the real file for everything else. */
    @Throws(FileNotFoundException::class)
    fun open(path: String): InputStream {
        val config = VirtualConfigRegistry.current
        val normalized = normalize(path)
        if (config != null && normalized != null && matches(normalized)) {
            val content = renderInternal(config, normalized)
                ?: throw FileNotFoundException("$path (not part of the virtual topology)")
            return ByteArrayInputStream(content.toByteArray(StandardCharsets.UTF_8))
        }
        return FileInputStream(path)
    }

    @Throws(FileNotFoundException::class)
    fun open(file: File): InputStream = open(file.path)

    @Throws(FileNotFoundException::class)
    fun reader(path: String, charset: Charset = StandardCharsets.UTF_8): BufferedReader =
        BufferedReader(InputStreamReader(open(path), charset))

    @Throws(FileNotFoundException::class)
    fun readText(path: String, charset: Charset = StandardCharsets.UTF_8): String =
        open(path).use { String(it.readBytes(), charset) }

    @Throws(FileNotFoundException::class)
    fun readLines(path: String): List<String> = reader(path).use { it.readLines() }

    /**
     * Native bridge: the virtual content as a sealed in-memory file descriptor, for callers that need
     * a real fd. Null when the path is not virtual or the native library is unavailable.
     */
    fun openFd(path: String): ParcelFileDescriptor? {
        val content = render(path) ?: return null
        if (!NativeCore.isLoaded) return null
        val fd = try {
            NativeCore.nativeCreateMemFd(
                path.substringAfterLast('/'),
                content.toByteArray(StandardCharsets.UTF_8),
            )
        } catch (t: Throwable) {
            Log.e(TAG, "memfd bridge failed", t)
            -1
        }
        return if (fd >= 0) ParcelFileDescriptor.adoptFd(fd) else null
    }

    private fun matches(normalized: String): Boolean =
        normalized == CPUINFO_PATH || CPU_MASK_FILE.matches(normalized) || CPU_FREQ_FILE.matches(normalized)

    private fun normalize(path: String): String? = try {
        if (path.isEmpty() || path.indexOf('\u0000') >= 0) null else Paths.get(path).normalize().toString()
    } catch (e: Exception) {
        null
    }

    private fun renderInternal(config: VirtualConfig, normalized: String): String? {
        if (normalized == CPUINFO_PATH) return renderCpuInfo(config)
        if (CPU_MASK_FILE.matches(normalized)) return renderCpuMask(config)
        val match = CPU_FREQ_FILE.matchEntire(normalized) ?: return null
        return renderCpuFreq(config, match.groupValues[1].toInt(), match.groupValues[2])
    }

    private fun renderCpuInfo(config: VirtualConfig): String {
        val topology = config.topology
        val soc = config.properties["ro.soc.model"] ?: "unknown"
        val out = StringBuilder(512 * topology.totalCores)
        for (cpu in 0 until topology.totalCores) {
            val cluster = topology.clusterOf(cpu) ?: continue
            out.append("processor\t: ").append(cpu).append('\n')
            out.append("BogoMIPS\t: ").append(BOGOMIPS).append('\n')
            out.append("Features\t: ").append(FEATURES).append('\n')
            out.append("CPU implementer\t: ").append(QUALCOMM_IMPLEMENTER).append('\n')
            out.append("CPU architecture: 8\n")
            out.append("CPU variant\t: 0x").append(Integer.toHexString(1 + cluster.index)).append('\n')
            out.append("CPU part\t: 0x").append(String.format(Locale.ROOT, "%03x", 1 + cluster.index)).append('\n')
            out.append("CPU revision\t: 0\n\n")
        }
        out.append("Hardware\t: Qualcomm Technologies, Inc ").append(soc).append('\n')
        return out.toString()
    }

    private fun renderCpuMask(config: VirtualConfig): String {
        val last = config.topology.totalCores - 1
        return if (last <= 0) "0\n" else "0-$last\n"
    }

    private fun renderCpuFreq(config: VirtualConfig, cpu: Int, file: String): String? {
        val cluster = config.topology.clusterOf(cpu) ?: return null
        val maxKhz = cluster.freqKhz
        return when (file) {
            "scaling_max_freq", "cpuinfo_max_freq" -> "$maxKhz\n"
            "scaling_min_freq", "cpuinfo_min_freq" -> "${minFreqKhz(maxKhz)}\n"
            "scaling_cur_freq" -> "${currentFreqKhz(cpu, maxKhz)}\n"
            "scaling_governor" -> "walt\n"
            else -> null
        }
    }

    private fun minFreqKhz(maxKhz: Long): Long = (maxKhz / 12 / 100) * 100

    /** Between 55 and 100 percent of the maximum, re-rolled every quarter second and per CPU. */
    private fun currentFreqKhz(cpu: Int, maxKhz: Long): Long {
        val slice = System.nanoTime() / 250_000_000L
        val percent = Random(slice * 31L + cpu).nextInt(55, 101)
        return (maxKhz * percent / 100 / 100) * 100
    }
}
