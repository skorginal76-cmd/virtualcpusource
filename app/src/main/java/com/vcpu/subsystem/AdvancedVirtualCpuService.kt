package com.vcpu.subsystem

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.drawable.Icon
import android.os.Build
import android.os.IBinder
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Persistent foreground service (type specialUse) that owns the virtual CPU runtime.
 *
 * Start-up: promote to foreground, tokenize the configuration strings into the immutable
 * [VirtualConfigRegistry], then hand the raw strings to the native core with one non-blocking
 * registration call. The call returns as soon as the worker pool is spawned.
 */
class AdvancedVirtualCpuService : Service() {

    private val booted = AtomicBoolean(false)

    /** The single registration call across the JNI boundary. */
    private external fun nativeBootVirtualSubsystem(topoConfig: String, cacheConfig: String): Boolean

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        try {
            createChannel()
        } catch (t: Throwable) {
            Log.e(TAG, "notification channel failed", t)
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            setAutostart(this, false)
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
            return START_NOT_STICKY
        }

        val promoted = try {
            promoteToForeground("Starting virtual CPU subsystem")
            true
        } catch (t: Throwable) {
            Log.e(TAG, "startForeground was rejected", t)
            false
        }
        if (!promoted) {
            stopSelf()
            return START_NOT_STICKY
        }

        isRunning = true
        bootOnce(intent)
        return START_STICKY
    }

    override fun onDestroy() {
        NativeCore.shutdown()
        VirtualConfigRegistry.clear()
        booted.set(false)
        isRunning = false
        lastBootResult = "stopped"
        super.onDestroy()
    }

    private fun bootOnce(intent: Intent?) {
        if (!booted.compareAndSet(false, true)) return

        val topology = intent?.getStringExtra(EXTRA_TOPOLOGY) ?: DEFAULT_TOPOLOGY
        val cache = intent?.getStringExtra(EXTRA_CACHE) ?: DEFAULT_CACHE

        val config = try {
            VirtualConfigParser.parse(topology, cache, VirtualSystemProperties.DEFAULTS)
        } catch (e: ConfigParseException) {
            Log.e(TAG, "configuration rejected: ${e.message}")
            lastBootResult = "configuration rejected: ${e.message}"
            booted.set(false)
            updateNotification("Configuration rejected")
            return
        }
        VirtualConfigRegistry.replace(config)

        val nativeOnline = try {
            NativeCore.isLoaded && nativeBootVirtualSubsystem(config.rawTopology, config.rawCache)
        } catch (t: Throwable) {
            Log.e(TAG, "native boot failed", t)
            false
        }

        lastBootResult = if (nativeOnline) "native core online" else "native core unavailable, Kotlin VFS only"
        updateNotification(
            "${config.topology.totalCores} virtual cores, " +
                if (nativeOnline) "native core online" else "native core unavailable",
        )
    }

    private fun createChannel() {
        val manager = getSystemService(NotificationManager::class.java) ?: return
        val channel = NotificationChannel(CHANNEL_ID, "Virtual CPU runtime", NotificationManager.IMPORTANCE_LOW)
        channel.description = "Shown while the virtual CPU subsystem is running"
        channel.setShowBadge(false)
        manager.createNotificationChannel(channel)
    }

    private fun promoteToForeground(text: String) {
        val notification = buildNotification(text)
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
    }

    private fun updateNotification(text: String) {
        try {
            getSystemService(NotificationManager::class.java)?.notify(NOTIFICATION_ID, buildNotification(text))
        } catch (t: Throwable) {
            Log.w(TAG, "cannot update the notification", t)
        }
    }

    private fun buildNotification(text: String): Notification {
        val flags = PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java), flags)
        val stop = PendingIntent.getService(
            this,
            1,
            Intent(this, AdvancedVirtualCpuService::class.java).setAction(ACTION_STOP),
            flags,
        )
        val stopAction = Notification.Action.Builder(
            Icon.createWithResource(this, android.R.drawable.ic_menu_close_clear_cancel),
            "Stop",
            stop,
        ).build()

        val builder = Notification.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_dialog_info)
            .setContentTitle("Virtual CPU subsystem")
            .setContentText(text)
            .setCategory(Notification.CATEGORY_SERVICE)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setContentIntent(open)
            .addAction(stopAction)
        if (Build.VERSION.SDK_INT >= 31) {
            builder.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE)
        }
        return builder.build()
    }

    companion object {
        const val ACTION_START = "com.vcpu.subsystem.action.START"
        const val ACTION_STOP = "com.vcpu.subsystem.action.STOP"
        const val EXTRA_TOPOLOGY = "com.vcpu.subsystem.extra.TOPOLOGY"
        const val EXTRA_CACHE = "com.vcpu.subsystem.extra.CACHE"

        const val DEFAULT_TOPOLOGY =
            "SYS_ARCH=ARM64-V9.4-A;CLUSTERS=2;" +
                "C0_TYPE=Oryon-Ultra-v3:COUNT=2:FREQ=4550000:AFFINITY=0-1:POLICY=SCHED_DEADLINE;" +
                "C1_TYPE=Oryon-Phoenix-v3:COUNT=6:FREQ=3800000:AFFINITY=2-7:POLICY=SCHED_NORMAL"
        const val DEFAULT_CACHE =
            "L1d=128KB:L1i=128KB:L2_C0=16MB:L2_C1=12MB:L3_SLC=32MB;NPU_FLOPS=45TFLOPS;VIRTUAL_GPU=Adreno-850"

        private const val TAG = "VirtualCpuService"
        private const val CHANNEL_ID = "vcpu_runtime"
        private const val NOTIFICATION_ID = 0x5C0DE
        private const val PREFS = "vcpu_prefs"
        private const val KEY_AUTOSTART = "autostart"

        @Volatile
        var isRunning: Boolean = false
            private set

        @Volatile
        var lastBootResult: String = "idle"
            private set

        fun start(context: Context) {
            setAutostart(context, true)
            context.startForegroundService(
                Intent(context, AdvancedVirtualCpuService::class.java).setAction(ACTION_START),
            )
        }

        fun stop(context: Context) {
            setAutostart(context, false)
            context.stopService(Intent(context, AdvancedVirtualCpuService::class.java))
        }

        /** True when the user left the subsystem running; the boot receiver only restarts it then. */
        fun isAutostartEnabled(context: Context): Boolean =
            context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY_AUTOSTART, false)

        private fun setAutostart(context: Context, enabled: Boolean) {
            context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                .edit()
                .putBoolean(KEY_AUTOSTART, enabled)
                .apply()
        }
    }
}
