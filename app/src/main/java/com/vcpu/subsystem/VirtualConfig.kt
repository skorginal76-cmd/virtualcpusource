package com.vcpu.subsystem

import java.util.Collections
import java.util.Locale
import java.util.concurrent.atomic.AtomicReference

/** Raised when a topology, cache or property string cannot be tokenized safely. */
class ConfigParseException(message: String) : IllegalArgumentException(message)

/** One asymmetric core cluster. Immutable. */
data class ClusterSpec(
    val index: Int,
    val type: String,
    val count: Int,
    val freqKhz: Long,
    val firstCpu: Int,
    val lastCpu: Int,
    val policy: String,
) {
    val isRealtime: Boolean
        get() = policy == "SCHED_DEADLINE" || policy == "SCHED_FIFO" || policy == "SCHED_RR"
}

/** Core layout: the architecture string plus the clusters ordered by index. Immutable. */
data class TopologySpec(
    val arch: String,
    val clusters: List<ClusterSpec>,
) {
    val totalCores: Int = clusters.sumOf { it.count }

    fun clusterOf(cpu: Int): ClusterSpec? = clusters.firstOrNull { cpu in it.firstCpu..it.lastCpu }
}

/** Cache sizes in bytes plus the NPU and GPU descriptors. Immutable. */
data class CacheSpec(
    val l1dBytes: Long,
    val l1iBytes: Long,
    val l2BytesByCluster: Map<Int, Long>,
    val l3Bytes: Long,
    val npuFlops: Double,
    val virtualGpu: String,
)

/** Everything the subsystem needs, parsed once and never mutated afterwards. */
data class VirtualConfig(
    val topology: TopologySpec,
    val cache: CacheSpec,
    val properties: Map<String, String>,
    val rawTopology: String,
    val rawCache: String,
)

/**
 * System property overlay served to code that reads properties through this object.
 * The real system properties (getprop) are not touched: an unprivileged app cannot change them.
 */
object VirtualSystemProperties {
    val DEFAULTS: Map<String, String> = Collections.unmodifiableMap(
        linkedMapOf(
            "ro.soc.model" to "SM8850",
            "ro.hardware" to "qcom",
            "ro.product.cpu.abilist" to "arm64-v8a,arm64-v9a",
            "ro.boot.hardware" to "qcom",
        ),
    )

    /** The overlay value while a config is installed, otherwise [fallback]. */
    fun get(key: String, fallback: String? = null): String? =
        VirtualConfigRegistry.current?.properties?.get(key) ?: fallback
}

/** Lock-free holder of the active configuration. Readers always see a complete, immutable snapshot. */
object VirtualConfigRegistry {
    private val slot = AtomicReference<VirtualConfig?>(null)

    val current: VirtualConfig?
        get() = slot.get()

    /** Installs [config] only if nothing is installed yet. */
    fun install(config: VirtualConfig): Boolean = slot.compareAndSet(null, config)

    /** Atomically swaps in [config] and returns the previous one. */
    fun replace(config: VirtualConfig): VirtualConfig? = slot.getAndSet(config)

    fun clear() {
        slot.set(null)
    }
}

/**
 * Regex based tokenizer for the topology and cache strings.
 *
 * Topology:  SYS_ARCH=...;CLUSTERS=n;C0_TYPE=name:COUNT=..:FREQ=..:AFFINITY=a-b:POLICY=..;C1_TYPE=...
 * Cache:     L1d=..:L1i=..:L2_C0=..:L2_C1=..:L3_SLC=..;NPU_FLOPS=..;VIRTUAL_GPU=..
 *
 * Parsing is strict: unknown keys, duplicate clusters, gaps in the CPU numbering and mismatches between
 * COUNT and AFFINITY are rejected with a [ConfigParseException] instead of being guessed at.
 */
object VirtualConfigParser {

    private const val MAX_LENGTH = 4096

    private val SEGMENT = Regex("""^([A-Za-z][A-Za-z0-9_]*)=([^:;=]*)((?::[A-Za-z][A-Za-z0-9_]*=[^:;=]*)*)$""")
    private val ATTRIBUTE = Regex(""":([A-Za-z][A-Za-z0-9_]*)=([^:;=]*)""")
    private val CLUSTER_KEY = Regex("""^C(\d{1,2})_TYPE$""")
    private val CPU_RANGE = Regex("""^(\d{1,3})(?:-(\d{1,3}))?$""")
    private val ARCH = Regex("""^ARM64-V\d+(?:\.\d+)?-A$""")
    private val SIZE = Regex("""^(\d{1,9})(B|KB|MB|GB)$""", RegexOption.IGNORE_CASE)
    private val FLOPS = Regex("""^(\d{1,9}(?:\.\d{1,6})?)([KMGTP]?)FLOPS$""", RegexOption.IGNORE_CASE)
    private val L2_KEY = Regex("""^L2_C(\d{1,2})$""")

    private val POLICIES = setOf(
        "SCHED_NORMAL", "SCHED_BATCH", "SCHED_IDLE", "SCHED_FIFO", "SCHED_RR", "SCHED_DEADLINE",
    )
    private val CLUSTER_ATTRIBUTES = setOf("COUNT", "FREQ", "AFFINITY", "POLICY")

    fun parse(
        topology: String,
        cache: String,
        properties: Map<String, String> = VirtualSystemProperties.DEFAULTS,
    ): VirtualConfig {
        val topologySpec = parseTopology(topology)
        val cacheSpec = parseCache(cache, topologySpec.clusters.size)
        return VirtualConfig(
            topology = topologySpec,
            cache = cacheSpec,
            properties = Collections.unmodifiableMap(LinkedHashMap(properties)),
            rawTopology = topology.trim(),
            rawCache = cache.trim(),
        )
    }

    fun parseTopology(raw: String): TopologySpec {
        requireLength(raw, "topology")
        var arch: String? = null
        var declared: Int? = null
        val clusters = LinkedHashMap<Int, ClusterSpec>()

        for (token in raw.split(';').map { it.trim() }.filter { it.isNotEmpty() }) {
            val match = SEGMENT.matchEntire(token)
                ?: throw ConfigParseException("malformed topology token: '$token'")
            val key = match.groupValues[1]
            val value = match.groupValues[2]
            val attributes = ATTRIBUTE.findAll(match.groupValues[3])
                .associate { it.groupValues[1] to it.groupValues[2] }
            val clusterKey = CLUSTER_KEY.matchEntire(key)

            when {
                key == "SYS_ARCH" -> {
                    if (!ARCH.matches(value)) throw ConfigParseException("invalid SYS_ARCH: '$value'")
                    arch = value
                }
                key == "CLUSTERS" -> {
                    declared = value.toIntOrNull()?.takeIf { it in 1..32 }
                        ?: throw ConfigParseException("invalid CLUSTERS: '$value'")
                }
                clusterKey != null -> {
                    val index = clusterKey.groupValues[1].toInt()
                    if (clusters.containsKey(index)) throw ConfigParseException("duplicate cluster C$index")
                    clusters[index] = parseCluster(index, value, attributes)
                }
                else -> throw ConfigParseException("unsupported topology key: '$key'")
            }
        }

        val resolvedArch = arch ?: throw ConfigParseException("SYS_ARCH missing")
        val resolvedCount = declared ?: throw ConfigParseException("CLUSTERS missing")
        if (clusters.size != resolvedCount) {
            throw ConfigParseException("CLUSTERS=$resolvedCount but ${clusters.size} clusters are defined")
        }

        val ordered = (0 until resolvedCount).map { index ->
            clusters[index]
                ?: throw ConfigParseException("cluster C$index is missing (indexes must be contiguous from C0)")
        }
        var nextCpu = 0
        for (cluster in ordered) {
            if (cluster.firstCpu != nextCpu) {
                throw ConfigParseException("cluster C${cluster.index} AFFINITY must start at cpu$nextCpu")
            }
            nextCpu = cluster.lastCpu + 1
        }
        return TopologySpec(resolvedArch, Collections.unmodifiableList(ArrayList(ordered)))
    }

    private fun parseCluster(index: Int, type: String, attributes: Map<String, String>): ClusterSpec {
        if (type.isEmpty()) throw ConfigParseException("cluster C$index has no type name")

        fun need(name: String): String =
            attributes[name] ?: throw ConfigParseException("cluster C$index is missing $name")

        val unknown = attributes.keys - CLUSTER_ATTRIBUTES
        if (unknown.isNotEmpty()) throw ConfigParseException("cluster C$index has unknown attributes $unknown")

        val count = need("COUNT").toIntOrNull()?.takeIf { it in 1..256 }
            ?: throw ConfigParseException("cluster C$index has an invalid COUNT")
        val freqKhz = need("FREQ").toLongOrNull()?.takeIf { it in 1..20_000_000L }
            ?: throw ConfigParseException("cluster C$index has an invalid FREQ")
        val range = CPU_RANGE.matchEntire(need("AFFINITY"))
            ?: throw ConfigParseException("cluster C$index has an invalid AFFINITY")
        val first = range.groupValues[1].toInt()
        val last = range.groupValues[2].ifEmpty { range.groupValues[1] }.toInt()
        if (last < first || last - first + 1 != count) {
            throw ConfigParseException("cluster C$index AFFINITY does not match COUNT")
        }
        val policy = need("POLICY").uppercase(Locale.ROOT)
        if (policy !in POLICIES) throw ConfigParseException("cluster C$index has an unknown POLICY '$policy'")

        return ClusterSpec(index, type, count, freqKhz, first, last, policy)
    }

    fun parseCache(raw: String, clusterCount: Int): CacheSpec {
        requireLength(raw, "cache")
        var l1d: Long? = null
        var l1i: Long? = null
        var l3: Long? = null
        var npu: Double? = null
        var gpu: String? = null
        val l2 = LinkedHashMap<Int, Long>()

        for (pair in raw.split(';', ':').map { it.trim() }.filter { it.isNotEmpty() }) {
            val eq = pair.indexOf('=')
            if (eq <= 0 || eq == pair.length - 1) throw ConfigParseException("malformed cache token: '$pair'")
            val key = pair.substring(0, eq)
            val value = pair.substring(eq + 1)
            val l2Key = L2_KEY.matchEntire(key)

            when {
                key == "L1d" -> l1d = parseSize(value)
                key == "L1i" -> l1i = parseSize(value)
                key == "L3_SLC" -> l3 = parseSize(value)
                key == "NPU_FLOPS" -> npu = parseFlops(value)
                key == "VIRTUAL_GPU" -> gpu = value
                l2Key != null -> {
                    val cluster = l2Key.groupValues[1].toInt()
                    if (cluster >= clusterCount) throw ConfigParseException("L2_C$cluster refers to an unknown cluster")
                    l2[cluster] = parseSize(value)
                }
                else -> throw ConfigParseException("unsupported cache key: '$key'")
            }
        }

        for (cluster in 0 until clusterCount) {
            if (!l2.containsKey(cluster)) throw ConfigParseException("L2_C$cluster missing")
        }
        return CacheSpec(
            l1dBytes = l1d ?: throw ConfigParseException("L1d missing"),
            l1iBytes = l1i ?: throw ConfigParseException("L1i missing"),
            l2BytesByCluster = Collections.unmodifiableMap(LinkedHashMap(l2)),
            l3Bytes = l3 ?: throw ConfigParseException("L3_SLC missing"),
            npuFlops = npu ?: throw ConfigParseException("NPU_FLOPS missing"),
            virtualGpu = gpu ?: throw ConfigParseException("VIRTUAL_GPU missing"),
        )
    }

    private fun parseSize(value: String): Long {
        val match = SIZE.matchEntire(value) ?: throw ConfigParseException("invalid size: '$value'")
        val shift = when (match.groupValues[2].uppercase(Locale.ROOT)) {
            "B" -> 0
            "KB" -> 10
            "MB" -> 20
            else -> 30
        }
        val bytes = match.groupValues[1].toLong() shl shift
        if (bytes <= 0L || bytes > (1L shl 33)) throw ConfigParseException("size out of range: '$value'")
        return bytes
    }

    private fun parseFlops(value: String): Double {
        val match = FLOPS.matchEntire(value) ?: throw ConfigParseException("invalid FLOPS value: '$value'")
        val multiplier = when (match.groupValues[2].uppercase(Locale.ROOT)) {
            "K" -> 1e3
            "M" -> 1e6
            "G" -> 1e9
            "T" -> 1e12
            "P" -> 1e15
            else -> 1.0
        }
        return match.groupValues[1].toDouble() * multiplier
    }

    private fun requireLength(raw: String, what: String) {
        if (raw.isBlank() || raw.length > MAX_LENGTH) {
            throw ConfigParseException("$what string is empty or longer than $MAX_LENGTH characters")
        }
    }
}
