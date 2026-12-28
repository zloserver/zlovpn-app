package com.zloserver.vpn.protocol.xray

import android.net.TrafficStats
import android.os.Build
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import java.io.DataInputStream
import java.io.IOException
import java.net.ConnectException
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.Socket
import java.net.SocketTimeoutException
import java.util.concurrent.ConcurrentHashMap
import com.zloserver.vpn.protocol.ServerCheckResult
import com.zloserver.vpn.protocol.ServerCheckState
import com.zloserver.vpn.protocol.ServerCheckState.ANSWERED
import com.zloserver.vpn.protocol.ServerCheckState.CHECKING
import com.zloserver.vpn.protocol.ServerCheckState.NO_ANSWER
import com.zloserver.vpn.protocol.ServerCheckState.NO_INTERNET
import com.zloserver.vpn.protocol.ServerCheckState.UNKNOWN
import com.zloserver.vpn.util.Log
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.cancel
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject

private const val TAG = "ServerCheck"

private val TEST_SITES = listOf("www.gstatic.com", "cp.cloudflare.com")
// ya.ru and a DNS server of Cloudflare: one of them is there in any network, with foreign sites blocked too.
// Addresses, because names are resolved through the tunnel
private val DIRECT_SITES = listOf("ya.ru" to "77.88.55.242", "1.1.1.1" to "1.1.1.1")

private const val ATTEMPTS = 3
private const val ANSWER_TIMEOUT = 8000L
private const val ATTEMPT_PAUSE = 3000L
private const val DIRECT_TIMEOUT = 5000
private const val NETWORK_SETTLE_TIME = 2000L
private const val TICK_INTERVAL = 5000L
private const val SILENCE_TIME = 15_000L
// a packet without an answer is not always a problem, so not more often than this
private const val SILENCE_PAUSE = 60_000L
private const val REGULAR_INTERVAL = 300_000L
private const val REGULAR_MIN_TRAFFIC = 5000L
private val REPEAT_DELAYS = listOf(30_000L, 60_000L, 120_000L, 300_000L)

/**
 * Finds out whether the VPN server answers: Xray and tun2socks work just as well with a dead one, and the VPN looks
 * connected. A small request to a test site goes the way of the user's traffic, through the SOCKS port of Xray, and
 * a rule of Xray sends it to the server whatever is excluded from the VPN (XrayRouting::routeServerCheck).
 *
 * Only watches and logs. The server is asked after connecting, after a change of the network, when the apps send but
 * get nothing back, and once in a while when the traffic can't tell. An idle phone is left alone. The requests go one
 * by one: Russian DPI freezes several TLS handshakes in a row to one name.
 *
 * ServerCheck.swift does the same on iOS, keep them alike.
 */
internal class ServerCheck(
    private val serverId: String,
    private val socksPort: Int,
    xrayConfig: JSONObject,
    private val protect: (Int) -> Boolean,
    private val result: MutableStateFlow<ServerCheckResult>
) {
    private val server = serverId.ifEmpty { "the server" }
    private val entry: InetSocketAddress?
    // nothing goes around the VPN, so whatever is received has come from the server
    private val isTrafficFromServer: Boolean

    // everything but the waiting for sockets happens on one thread at a time
    @OptIn(ExperimentalCoroutinesApi::class)
    private val scope = CoroutineScope(
        SupervisorJob() + Dispatchers.IO.limitedParallelism(1) + CoroutineExceptionHandler { _, e ->
            // the VPN works without the check, so its errors must not take the process down
            Log.e(TAG, "Server check has failed: ${e.javaClass.name}")
        }
    )
    private val sockets: MutableSet<Socket> = ConcurrentHashMap.newKeySet()

    private var roundJob: Job? = null
    private var isRunning = false
    private var repeats = 0
    private var deadSince: Long? = null

    private val counters = TunnelCounters()
    private var trafficSinceAnswer = 0L
    private var dataReceivedAt = 0L
    private var silentSince: Long? = null
    private var silentTicks = 0
    private var silenceCheckedAt: Long? = null
    private var lastAnswerAt = 0L
    private var lastRoundAt = 0L

    private var isStopped = false

    private var state: ServerCheckState = UNKNOWN
        set(value) {
            field = value
            synchronized(this) {
                if (!isStopped) result.value = ServerCheckResult(serverId, value)
            }
        }

    init {
        val outbounds = xrayConfig.optJSONArray("outbounds")
        entry = outbounds?.optJSONObject(0)?.let(::entryOf)
        isTrafficFromServer = (0 until (outbounds?.length() ?: 0)).none {
            outbounds?.optJSONObject(it)?.optString("protocol") == "freedom"
        }
    }

    fun start() {
        scope.launch {
            begin("connected", ATTEMPTS)
            while (true) {
                delay(TICK_INTERVAL)
                tick()
            }
        }
    }

    /** Xray was started again in another network */
    fun networkChanged() {
        scope.launch { begin("the network has changed", ATTEMPTS, NETWORK_SETTLE_TIME) }
    }

    fun stop() {
        synchronized(this) {
            isStopped = true
            result.value = ServerCheckResult()
        }
        scope.cancel()
        closeSockets()
    }

    // When to check

    private fun countTraffic() {
        val change = counters.change() ?: return
        trafficSinceAnswer += change.sentData + change.receivedData

        if (change.receivedData > 0) {
            dataReceivedAt = now()
            silentSince = null
            silentTicks = 0
            if (isTrafficFromServer) {
                lastAnswerAt = dataReceivedAt
                trafficSinceAnswer = 0
            }
        } else if (change.sentData > 0) {
            silentSince = silentSince ?: now()
            silentTicks++
        }
    }

    private fun tick() {
        countTraffic()
        if (isRunning) return
        val now = now()

        // without an answer the checks are repeated on their own
        if (state != ANSWERED) {
            if ((isTrafficFromServer || state == NO_INTERNET) && dataReceivedAt > lastRoundAt &&
                now - lastRoundAt >= TICK_INTERVAL
            ) {
                begin("the apps receive data", repeatAttempts)
            }
            return
        }
        if (roundJob?.isActive == true) return

        val silence = silentSince?.let { now - it } ?: 0
        if (silentTicks > 1 && silence >= SILENCE_TIME &&
            silenceCheckedAt?.let { now - it >= SILENCE_PAUSE } != false
        ) {
            silenceCheckedAt = now
            begin("nothing received for ${silence / 1000} s", ATTEMPTS)
        } else if (now - lastAnswerAt >= REGULAR_INTERVAL &&
            (trafficSinceAnswer >= REGULAR_MIN_TRAFFIC || !counters.isSupported)
        ) {
            begin("regular check", ATTEMPTS)
        }
    }

    // One more failure adds nothing to "doesn't answer", but is too little to say it for the first time
    private val repeatAttempts: Int
        get() = if (state == NO_ANSWER) 1 else ATTEMPTS

    // One round

    private fun begin(reason: String, attempts: Int, startDelay: Long = 0) {
        roundJob?.cancel()
        closeSockets()
        isRunning = false
        roundJob = scope.launch {
            delay(startDelay)
            isRunning = true
            if (state == UNKNOWN) state = CHECKING
            var nextReason = reason
            var nextAttempts = attempts
            while (!ask(nextAttempts, nextReason)) {
                isRunning = false
                delay(REPEAT_DELAYS[repeats.coerceAtMost(REPEAT_DELAYS.lastIndex)])
                repeats++
                isRunning = true
                nextReason = "repeated"
                nextAttempts = repeatAttempts
            }
            isRunning = false
        }
    }

    /** @return whether the server has answered */
    private suspend fun ask(attempts: Int, reason: String): Boolean {
        var attempt = 1
        while (true) {
            val site = TEST_SITES[(attempt - 1) % TEST_SITES.size]
            val startedAt = now()
            val clock = SleepClock()
            val failure = request(site)

            if (failure == null) {
                val again = deadSince?.let { ", was silent for ${(now() - it) / 1000} s" } ?: ""
                Log.i(TAG, "Server check: $server answered in ${now() - startedAt} ms, attempt $attempt$again ($reason)")
                markAnswered()
                return true
            }
            if (clock.hasSlept) {
                waitAfterSleep()
                attempt = 1
                continue
            }
            Log.i(TAG, "Server check: no answer from $server, attempt $attempt of $attempts, $site: $failure ($reason)")
            countTraffic()
            if (isTrafficFromServer && dataReceivedAt > startedAt) {
                Log.i(TAG, "Server check: the test sites don't open, but $server works: " +
                    "the apps have received data ($reason)")
                markAnswered()
                return true
            }
            if (attempt < attempts) {
                attempt++
                delay(ATTEMPT_PAUSE)
                continue
            }
            if (checkInternet(reason)) return false
            waitAfterSleep()
            attempt = 1
        }
    }

    private suspend fun waitAfterSleep() {
        Log.i(TAG, "Server check: the phone was asleep, $server will be asked again")
        delay(ATTEMPT_PAUSE)
    }

    private fun markAnswered() {
        deadSince = null
        repeats = 0
        trafficSinceAnswer = 0
        lastAnswerAt = now()
        end(ANSWERED)
    }

    /**
     * The server is not to blame when nothing answers around the VPN either
     * @return false if the phone has slept, and nothing is known
     */
    private suspend fun checkInternet(reason: String): Boolean {
        val clock = SleepClock()
        val sites = DIRECT_SITES.map { (name, address) -> name to InetSocketAddress(address, 443) } +
            listOfNotNull(entry?.let { "the entry of the server" to it })

        val results = coroutineScope {
            sites.map { (name, address) ->
                async {
                    val startedAt = now()
                    val failure = connectDirectly(address)
                    (failure == null) to "$name: ${failure ?: "${now() - startedAt} ms"}"
                }
            }.awaitAll()
        }

        val isInternetWorking = results.any { it.first }
        if (!isInternetWorking && clock.hasSlept) return false
        val details = results.joinToString { it.second }
        deadSince = deadSince ?: now()
        if (isInternetWorking) {
            Log.w(TAG, "Server check: $server DOESN'T ANSWER, the internet works. Around the VPN: $details ($reason)")
            end(NO_ANSWER)
        } else {
            Log.w(TAG, "Server check: no internet, nothing is known about $server. Around the VPN: $details ($reason)")
            end(NO_INTERNET)
        }
        return true
    }

    private fun end(state: ServerCheckState) {
        lastRoundAt = now()
        silentSince = null
        silentTicks = 0
        this.state = state
    }

    // Connections. All of them return null or what has gone wrong

    /** A request to a site through the SOCKS port of Xray. Any HTTP answer will do */
    private suspend fun request(site: String): String? = withSocket { socket ->
        val deadline = now() + ANSWER_TIMEOUT
        socket.connect(InetSocketAddress(InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1)), socksPort), DIRECT_TIMEOUT)
        val output = socket.getOutputStream()
        val input = DataInputStream(socket.getInputStream())

        fun receive(count: Int): ByteArray {
            val answer = ByteArray(count)
            for (i in answer.indices) {
                val timeLeft = deadline - now()
                if (timeLeft <= 0) throw SocketTimeoutException()
                socket.soTimeout = timeLeft.toInt()
                answer[i] = input.readByte()
            }
            return answer
        }

        // SOCKS5 without authentication
        output.write(byteArrayOf(5, 1, 0))
        if (!receive(2).contentEquals(byteArrayOf(5, 0))) return@withSocket "Xray has refused the connection"
        // a name, not an address: it is resolved behind the server
        output.write(byteArrayOf(5, 1, 0, 3, site.length.toByte()) + site.toByteArray() + byteArrayOf(0, 80))
        val answer = receive(4)
        if (answer[1] != 0.toByte()) return@withSocket "Xray has failed to connect, code ${answer[1]}"
        receive((if (answer[3] == 4.toByte()) 16 else 4) + 2)
        output.write("HEAD /generate_204 HTTP/1.1\r\nHost: $site\r\nConnection: close\r\n\r\n".toByteArray())
        if (receive(5).contentEquals("HTTP/".toByteArray())) null else "not an HTTP answer"
    }

    private suspend fun connectDirectly(address: InetSocketAddress): String? = withSocket { socket ->
        socket.bind(null) // creates the descriptor
        if (!ParcelFileDescriptor.fromSocket(socket).use { protect(it.fd) }) return@withSocket "not let around the VPN"
        try {
            socket.connect(address, DIRECT_TIMEOUT)
        } catch (e: ConnectException) {
            // the network has brought the answer
            if (e.message?.contains("ECONNREFUSED") != true) throw e
        }
        null
    }

    private suspend fun withSocket(block: (Socket) -> String?): String? = withContext(Dispatchers.IO) {
        val socket = Socket()
        sockets += socket
        try {
            // cancelled before the socket has got into the set
            ensureActive()
            block(socket)
        } catch (e: SocketTimeoutException) {
            "no answer in time"
        } catch (e: IOException) {
            // the message may contain the address of the server
            ERRNO.find(e.message ?: "")?.value ?: e.javaClass.simpleName
        } finally {
            sockets -= socket
            socket.close()
        }
    }

    // blocking calls of a cancelled round end only this way
    private fun closeSockets() = sockets.forEach {
        try {
            it.close()
        } catch (_: IOException) {
        }
    }

    private companion object {
        val ERRNO = Regex("E[A-Z]{4,}")

        // doesn't go on while the phone sleeps, like the timers
        fun now(): Long = SystemClock.uptimeMillis()

        /** Where Xray connects to, if a TCP connection there says something */
        fun entryOf(outbound: JSONObject): InetSocketAddress? {
            val network = outbound.optJSONObject("streamSettings")?.optString("network")
            if (network in listOf("kcp", "mkcp", "quic", "hysteria")) return null
            val settings = outbound.optJSONObject("settings") ?: return null
            val place = settings.optJSONArray("vnext")?.optJSONObject(0)
                ?: settings.optJSONArray("servers")?.optJSONObject(0)
                ?: settings
            val address = place.optString("address")
            val port = place.optInt("port")
            // only an address: a name would be resolved through the tunnel
            if (!address.matches(Regex("""\d+\.\d+\.\d+\.\d+""")) || port !in 1..65535) return null
            return InetSocketAddress(address, port)
        }
    }
}

/** Notices that the phone has slept: timeouts and connections of that time mean nothing */
private class SleepClock {
    private val awake = SystemClock.uptimeMillis()
    private val total = SystemClock.elapsedRealtime()

    val hasSlept: Boolean
        get() = SystemClock.elapsedRealtime() - total > SystemClock.uptimeMillis() - awake + 1000
}

/** Traffic of the apps, on the VPN interface: `sent` by them into the tunnel, `received` from it */
private class TunnelCounters {

    class Change(val sentData: Long, val receivedData: Long)

    // Android 11 and older don't count traffic by interfaces
    private val iface: String? =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                NetworkInterface.getByInetAddress(XrayConfig.DEFAULT_IPV4_ADDRESS.address)?.name
            } catch (_: IOException) {
                null
            } ?: "tun0"
        } else null

    private var last = read()

    val isSupported: Boolean
        get() = last != null

    /** Since the previous call, null if there are no counters */
    fun change(): Change? {
        val before = last
        val now = read()
        last = now
        if (before == null || now == null) return null
        return Change(data(now[0] - before[0], now[1] - before[1]), data(now[2] - before[2], now[3] - before[3]))
    }

    private fun read(): LongArray? {
        if (iface == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return null
        val counters = longArrayOf(
            TrafficStats.getTxPackets(iface), TrafficStats.getTxBytes(iface),
            TrafficStats.getRxPackets(iface), TrafficStats.getRxBytes(iface)
        )
        return counters.takeIf { values -> values.none { it == TrafficStats.UNSUPPORTED.toLong() } }
    }

    private companion object {
        // tun2socks opens and acknowledges the connections of the apps itself, so packets come back from a dead server
        // too. No bare TCP header is longer than this, and what is over it is data
        const val MAX_HEADER_SIZE = 60

        fun data(packets: Long, bytes: Long): Long = maxOf(0, bytes - packets * MAX_HEADER_SIZE)
    }
}
