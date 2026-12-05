package com.vcpu.subsystem

import android.util.Log

/**
 * JNI surface of libnative-core-virtualizer.so. The boot call itself is declared on
 * [AdvancedVirtualCpuService]; everything else lives here.
 */
object NativeCore {
    private const val TAG = "NativeCore"
    private const val LIBRARY = "native-core-virtualizer"

    /** True once the shared library is loaded into this process. Loading is attempted once. */
    val isLoaded: Boolean by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
        try {
            System.loadLibrary(LIBRARY)
            true
        } catch (t: Throwable) {
            Log.e(TAG, "cannot load the native library", t)
            false
        }
    }

    @JvmStatic
    external fun nativeShutdownVirtualSubsystem()

    @JvmStatic
    external fun nativeSnapshotStats(): LongArray?

    /** Creates a sealed in-memory file holding [data] and returns its descriptor, or -1. */
    @JvmStatic
    external fun nativeCreateMemFd(name: String, data: ByteArray): Int

    fun snapshot(): NativeStats? {
        if (!isLoaded) return null
        return try {
            NativeStats.fromArray(nativeSnapshotStats())
        } catch (t: Throwable) {
            Log.e(TAG, "stats snapshot failed", t)
            null
        }
    }

    fun shutdown() {
        if (!isLoaded) return
        try {
            nativeShutdownVirtualSubsystem()
        } catch (t: Throwable) {
            Log.e(TAG, "native shutdown failed", t)
        }
    }
}

/** Decoded result of nativeSnapshotStats(); the index layout is documented in the C++ source. */
data class NativeStats(
    val hostCores: Int,
    val virtualCores: Int,
    val threadsRunning: Int,
    val affinityApplied: Int,
    val affinityRefused: Int,
    val schedDeadline: Int,
    val schedFifo: Int,
    val schedRoundRobin: Int,
    val schedNice: Int,
    val schedDefault: Int,
    val ticks: Long,
    val l1LatencyNs: Double,
    val l2LatencyNs: Double,
    val l3LatencyNs: Double,
    val coherencyTransfers: Long,
    val coherencyTimeouts: Long,
    val warmBytes: Long,
    val busyMs: Long,
) {
    companion object {
        const val FIELD_COUNT = 18

        fun fromArray(values: LongArray?): NativeStats? {
            if (values == null || values.size < FIELD_COUNT) return null
            return NativeStats(
                hostCores = values[0].toInt(),
                virtualCores = values[1].toInt(),
                threadsRunning = values[2].toInt(),
                affinityApplied = values[3].toInt(),
                affinityRefused = values[4].toInt(),
                schedDeadline = values[5].toInt(),
                schedFifo = values[6].toInt(),
                schedRoundRobin = values[7].toInt(),
                schedNice = values[8].toInt(),
                schedDefault = values[9].toInt(),
                ticks = values[10],
                l1LatencyNs = values[11] / 1000.0,
                l2LatencyNs = values[12] / 1000.0,
                l3LatencyNs = values[13] / 1000.0,
                coherencyTransfers = values[14],
                coherencyTimeouts = values[15],
                warmBytes = values[16],
                busyMs = values[17] / 1_000_000L,
            )
        }
    }
}
