package com.vcpu.subsystem

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.util.Log

/**
 * Restarts the subsystem after a reboot, but only when the user had left it running. BOOT_COMPLETED is
 * exempt from the background foreground-service start restrictions, and the specialUse type is not on
 * Android 15's list of types that may not start from a boot receiver.
 */
class BootReceiver : BroadcastReceiver() {

    override fun onReceive(context: Context, intent: Intent?) {
        if (intent?.action != Intent.ACTION_BOOT_COMPLETED) return
        if (!AdvancedVirtualCpuService.isAutostartEnabled(context)) return
        try {
            context.startForegroundService(
                Intent(context, AdvancedVirtualCpuService::class.java)
                    .setAction(AdvancedVirtualCpuService.ACTION_START),
            )
        } catch (t: Throwable) {
            Log.e(TAG, "cannot restart the subsystem after boot", t)
        }
    }

    private companion object {
        const val TAG = "BootReceiver"
    }
}
