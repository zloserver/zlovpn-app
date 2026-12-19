package com.zloserver.vpn.protocol.xray

import android.content.Context
import go.Seq
import com.zloserver.vpn.util.Log
import org.amnezia.vpn.protocol.xray.libXray.LibXray

private const val TAG = "LocalXray"

/**
 * Xray inside the app process, for measuring delays to servers. The VPN runs its own one in the service process.
 * The config has local ports only, no tun and no geo data.
 */
object LocalXray {

    fun test(context: Context, configPath: String): Boolean = run(context, "check the config") {
        LibXray.testXray("", configPath)
    }

    fun start(context: Context, configPath: String): Boolean {
        val isStarted = run(context, "start") { LibXray.runXray("", configPath, 0) }
        if (!isStarted) stop()
        return isStarted
    }

    fun stop() {
        val error = LibXray.stopXray()
        if (!error.isNullOrBlank()) Log.w(TAG, "Failed to stop: $error")
    }

    private fun run(context: Context, what: String, block: () -> String?): Boolean {
        Seq.setContext(context)
        val error = block()
        if (error.isNullOrBlank()) return true
        // the text may quote the config, which holds the user's key
        Log.w(TAG, "Failed to $what")
        return false
    }
}
