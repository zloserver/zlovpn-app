package com.zloserver.vpn.protocol.xray

import android.content.Context
import android.net.VpnService.Builder
import java.io.File
import java.io.IOException
import java.net.Inet6Address
import java.net.InetAddress
import go.Seq
import com.zloserver.vpn.protocol.BadConfigException
import com.zloserver.vpn.protocol.Protocol
import com.zloserver.vpn.protocol.ProtocolState.CONNECTED
import com.zloserver.vpn.protocol.ProtocolState.DISCONNECTED
import com.zloserver.vpn.protocol.ProtocolState.RECONNECTING
import com.zloserver.vpn.protocol.ServerCheckResult
import com.zloserver.vpn.protocol.Statistics
import com.zloserver.vpn.protocol.VpnStartException
import org.amnezia.vpn.protocol.xray.libXray.DialerController
import org.amnezia.vpn.protocol.xray.libXray.LibXray
import org.amnezia.vpn.protocol.xray.libXray.Logger
import org.amnezia.vpn.protocol.xray.libXray.Tun2SocksConfig
import com.zloserver.vpn.util.Log
import com.zloserver.vpn.util.net.InetNetwork
import com.zloserver.vpn.util.net.ip
import com.zloserver.vpn.util.net.parseInetAddress
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import org.json.JSONObject

private const val TAG = "Xray"
private const val LIBXRAY_TAG = "libXray"
private const val RESTART_RETRY_DELAY = 3000L

class Xray : Protocol() {

    private var isRunning: Boolean = false
    private var runningConfig: String = ""
    override val statistics: Statistics = Statistics.EMPTY_STATISTICS
    override val serverCheck = MutableStateFlow(ServerCheckResult())
    private var serverChecker: ServerCheck? = null

    override fun internalInit() {
        Seq.setContext(context)
        if (!isInitialized) {
            LibXray.initLogger(object : Logger {
                override fun warning(s: String) = Log.w(LIBXRAY_TAG, s)

                override fun error(s: String) = Log.e(LIBXRAY_TAG, s)

                override fun write(msg: ByteArray): Long {
                    Log.w(LIBXRAY_TAG, String(msg))
                    return msg.size.toLong()
                }
            }).isNotNullOrBlank { err ->
                Log.w(TAG, "Failed to initialize logger: $err")
            }
        }
    }

    override suspend fun startVpn(config: JSONObject, vpnBuilder: Builder, protect: (Int) -> Boolean) {
        if (isRunning) {
            Log.w(TAG, "XRay already running")
            return
        }

        val xrayJsonConfig = config.optJSONObject("xray_config_data")
            ?: config.optJSONObject("ssxray_config_data")
            ?: throw BadConfigException("config_data not found")
        val hostName = config.getString("hostName")
        val remoteAddress = parseInetAddress(hostName)
        val xrayConfig = parseConfig(config, xrayJsonConfig, remoteAddress)

        (xrayJsonConfig.optJSONObject("log") ?: JSONObject().also { xrayJsonConfig.put("log", it) })
            .put("loglevel", "warning")
            .put("access", "none") // disable access log

        replaceOutboundAddress(xrayJsonConfig, hostName, remoteAddress.ip)

        start(xrayConfig, xrayJsonConfig.toString(), vpnBuilder, protect)
        state.value = CONNECTED
        isRunning = true

        serverChecker?.stop()
        serverChecker = ServerCheck(
            config.optString("serverId"), xrayConfig.socksPort, xrayJsonConfig, protect, serverCheck
        ).also { it.start() }
    }

    private fun parseConfig(config: JSONObject, xrayJsonConfig: JSONObject, remoteAddress: InetAddress): XrayConfig {
        return XrayConfig.build {
            addAddress(XrayConfig.DEFAULT_IPV4_ADDRESS)

            config.optString("dns1").let {
                if (it.isNotBlank()) addDnsServer(parseInetAddress(it))
            }

            config.optString("dns2").let {
                if (it.isNotBlank()) addDnsServer(parseInetAddress(it))
            }

            addRoute(InetNetwork("0.0.0.0", 0))
            addRoute(InetNetwork("2000::0", 3))
            excludeRoute(InetNetwork(remoteAddress, if (remoteAddress is Inet6Address) 128 else 32))

            config.optString("mtu").let {
                if (it.isNotBlank()) setMtu(it.toInt())
            }

            val socksConfig = xrayJsonConfig.getJSONArray("inbounds")[0] as JSONObject
            socksConfig.getInt("port").let { setSocksPort(it) }

            configSplitTunneling(config)
            configAppSplitTunneling(config)
        }
    }

    private fun start(config: XrayConfig, configJson: String, vpnBuilder: Builder, protect: (Int) -> Boolean) {
        buildVpnInterface(config, vpnBuilder)

        DialerController { protect(it.toInt()) }.also {
            LibXray.registerDialerController(it).isNotNullOrBlank { err ->
                throw VpnStartException("Failed to register dialer controller: $err")
            }
            LibXray.registerListenerController(it).isNotNullOrBlank { err ->
                throw VpnStartException("Failed to register listener controller: $err")
            }
        }

        vpnBuilder.establish().use { tunFd ->
            if (tunFd == null) {
                throw VpnStartException("Create VPN interface: permission not granted or revoked")
            }
            Log.d(TAG, "Run tun2Socks")
            runTun2Socks(config, tunFd.detachFd())

            Log.d(TAG, "Run XRay")
            Log.i(TAG, "xray ${LibXray.xrayVersion()}")
            LibXray.initXray(assetsDir.absolutePath)
            try {
                runXray(configJson, config.maxMemory)
            } catch (e: VpnStartException) {
                LibXray.stopTun2Socks()
                throw e
            }
            runningConfig = configJson
        }
    }

    private val assetsDir: File
        get() = context.getDir("assets", Context.MODE_PRIVATE)

    private fun runXray(configJson: String, maxMemory: Long) {
        val geoDir = File(assetsDir, "geo").absolutePath
        val configPath = File(context.cacheDir, "config.json")
        Log.d(TAG, "xray.location.asset: $geoDir")
        Log.d(TAG, "config: $configPath")
        try {
            configPath.writeText(configJson)
        } catch (e: IOException) {
            throw VpnStartException("Failed to write xray config: ${e.message}")
        }
        LibXray.runXray(geoDir, configPath.absolutePath, maxMemory).isNotNullOrBlank { err ->
            throw VpnStartException("Failed to start xray: $err")
        }
    }

    override fun stopVpn() {
        serverChecker?.stop()
        serverChecker = null

        LibXray.stopXray().isNotNullOrBlank { err ->
            Log.e(TAG, "Failed to stop XRay: $err")
        }
        LibXray.stopTun2Socks().isNotNullOrBlank { err ->
            Log.e(TAG, "Failed to stop tun2Socks: $err")
        }

        isRunning = false
        state.value = DISCONNECTED
    }

    /**
     * Called when the phone has moved to another network. Xray's connections to the server belong to the previous one.
     * Android closes them only if that network is gone, but mobile data usually stays up next to Wi-Fi: the traffic
     * would wait in these connections until they time out. tun2socks connects to the new Xray by itself.
     */
    override suspend fun reconnectVpn(vpnBuilder: Builder) {
        while (!restartXray()) delay(RESTART_RETRY_DELAY)
        serverChecker?.networkChanged()
        // a disconnection may have started in the meantime, it waits for this method and then stops Xray
        state.compareAndSet(RECONNECTING, CONNECTED)
    }

    private fun restartXray(): Boolean {
        Log.i(TAG, "Restart XRay")
        LibXray.stopXray().isNotNullOrBlank { err ->
            Log.e(TAG, "Failed to stop XRay: $err")
        }
        return try {
            // the memory limit is already set, and libXray starts one more endless cleanup loop each time it gets it
            runXray(runningConfig, maxMemory = 0)
            true
        } catch (e: VpnStartException) {
            Log.e(TAG, "Failed to restart XRay: ${e.message}")
            false
        }
    }

    private fun runTun2Socks(config: XrayConfig, fd: Int) {
        val tun2SocksConfig = Tun2SocksConfig().apply {
            mtu = config.mtu.toLong()
            proxy = "socks5://127.0.0.1:${config.socksPort}"
            device = "fd://$fd"
            logLevel = "warning"
        }
        LibXray.startTun2Socks(tun2SocksConfig, fd.toLong()).isNotNullOrBlank { err ->
            throw VpnStartException("Failed to start tun2socks: $err")
        }
    }

    companion object {
        val instance: Xray by lazy { Xray() }
    }
}

private fun replaceOutboundAddress(config: JSONObject, hostName: String, ipAddress: String) {
    if (hostName == ipAddress) return

    val outbounds = config.optJSONArray("outbounds") ?: return
    for (index in 0 until outbounds.length()) {
        val settings = outbounds.optJSONObject(index)?.optJSONObject("settings") ?: continue
        if (settings.optString("address") == hostName) {
            settings.put("address", ipAddress)
        }
        for (key in listOf("vnext", "servers")) {
            val servers = settings.optJSONArray(key) ?: continue
            for (serverIndex in 0 until servers.length()) {
                val server = servers.optJSONObject(serverIndex) ?: continue
                if (server.optString("address") == hostName) {
                    server.put("address", ipAddress)
                }
            }
        }
    }
}

private fun String?.isNotNullOrBlank(block: (String) -> Unit) {
    if (!this.isNullOrBlank()) {
        block(this)
    }
}
