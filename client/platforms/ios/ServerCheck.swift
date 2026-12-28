import Foundation
import Network

/// keep synchronized with ServerCheck::State in core/serverCheck.h
enum ServerCheckState: Int {
    case unknown, checking, answered, noAnswer, noInternet
}

/// Counters of the tunnel interface
struct TunnelTraffic {
    var sentPackets = 0
    var sentBytes = 0
    var receivedPackets = 0
    var receivedBytes = 0

    // tun2socks opens and acknowledges the connections of the apps itself, so packets come back from a dead server too.
    // No bare TCP header is longer than this, and what is over it is data
    private static let maxHeaderSize = 60

    var sentData: Int { max(0, sentBytes - sentPackets * Self.maxHeaderSize) }
    var receivedData: Int { max(0, receivedBytes - receivedPackets * Self.maxHeaderSize) }

    static func - (now: TunnelTraffic, before: TunnelTraffic) -> TunnelTraffic {
        // the counters start from zero again together with tun2socks
        guard now.sentPackets >= before.sentPackets, now.receivedPackets >= before.receivedPackets else { return now }
        return TunnelTraffic(sentPackets: now.sentPackets - before.sentPackets,
                             sentBytes: now.sentBytes - before.sentBytes,
                             receivedPackets: now.receivedPackets - before.receivedPackets,
                             receivedBytes: now.receivedBytes - before.receivedBytes)
    }
}

/// Finds out whether the VPN server answers: Xray and tun2socks work just as well with a dead one, and the VPN looks
/// connected. A small request to a test site goes the way of the user's traffic, through the SOCKS port of Xray, and
/// a rule of Xray sends it to the server whatever is excluded from the VPN (XrayRouting::routeServerCheck).
///
/// Only watches and logs. The server is asked after connecting, after a change of the network, when the apps send but
/// get nothing back, and once in a while when the traffic can't tell. An idle phone is left alone. The requests go one
/// by one: Russian DPI freezes several TLS handshakes in a row to one name.
///
/// ServerCheck.kt does the same on Android, keep them alike.
final class ServerCheck {
    private static let testSites = ["www.gstatic.com", "cp.cloudflare.com"]
    // ya.ru and a DNS server of Cloudflare: one of them is there in any network, with foreign sites blocked too.
    // Addresses, because names are resolved through the tunnel
    private static let directSites = [("ya.ru", "77.88.55.242"), ("1.1.1.1", "1.1.1.1")]

    private static let attempts = 3
    private static let answerTimeout: TimeInterval = 8
    private static let attemptPause: TimeInterval = 3
    private static let directTimeout: TimeInterval = 5
    private static let networkSettleTime: TimeInterval = 2
    private static let tickInterval: TimeInterval = 5
    private static let silenceTime: TimeInterval = 15
    // a packet without an answer is not always a problem, so not more often than this
    private static let silencePause: TimeInterval = 60
    private static let regularInterval: TimeInterval = 300
    private static let regularMinTraffic = 5000
    private static let repeatDelays: [TimeInterval] = [30, 60, 120, 300]

    private let serverId: String
    private var server: String { serverId.isEmpty ? "the server" : serverId }
    private let socksPort: UInt16
    private let entry: NWEndpoint?
    // nothing goes around the VPN, so whatever is received has come from the server
    private let isTrafficFromServer: Bool

    private let queue = DispatchQueue(label: "com.zloserver.vpn.server-check")
    private var timer: DispatchSourceTimer?
    private var isStopped = false
    private let networkMonitor = NWPathMonitor()
    // Wi-Fi or cellular, whichever is in use, nil without a network
    private var physicalInterface: NWInterface?

    private var state = ServerCheckState.unknown {
        didSet {
            reportLock.lock()
            defer { reportLock.unlock() }
            reportedState = state
        }
    }
    private let reportLock = NSLock()
    private var reportedState = ServerCheckState.unknown

    // changes with every round, callbacks of the previous ones are ignored
    private var round = 0
    private var isRunning = false
    private var connections = [Connection]()
    private var scheduled: DispatchWorkItem?
    private var repeats = 0
    private var deadSince: TimeInterval?

    private var lastTraffic = TunnelTraffic()
    private var trafficSinceAnswer = 0
    private var dataReceivedAt: TimeInterval = 0
    private var silentSince: TimeInterval?
    private var silentTicks = 0
    private var silenceCheckedAt: TimeInterval?
    private var lastAnswerAt: TimeInterval = 0
    private var lastRoundAt: TimeInterval = 0

    init(serverId: String, socksPort: UInt16, xrayConfig: [String: Any]) {
        self.serverId = serverId
        self.socksPort = socksPort
        let outbounds = xrayConfig["outbounds"] as? [[String: Any]] ?? []
        entry = outbounds.first.flatMap { Self.entry(of: $0) }
        isTrafficFromServer = !outbounds.contains { $0["protocol"] as? String == "freedom" }
    }

    /// For the app
    var report: [String: Any] {
        reportLock.lock()
        defer { reportLock.unlock() }
        return ["server": serverId, "state": reportedState.rawValue]
    }

    func start() {
        queue.async { [self] in
            guard !isStopped, timer == nil else { return }
            lastTraffic = Socks5Tunnel.traffic()
            let timer = DispatchSource.makeTimerSource(queue: queue)
            timer.schedule(deadline: .now() + Self.tickInterval, repeating: Self.tickInterval, leeway: .seconds(1))
            timer.setEventHandler { [weak self] in self?.tick() }
            timer.resume()
            self.timer = timer
            networkMonitor.pathUpdateHandler = { [weak self] path in
                // the tunnel itself is of the type "other"
                self?.physicalInterface = path.status != .satisfied ? nil
                    : path.availableInterfaces.first { $0.type != .other && $0.type != .loopback }
            }
            networkMonitor.start(queue: queue)
            begin(reason: "connected", attempts: Self.attempts)
        }
    }

    /// Xray was started again in another network
    func networkChanged() {
        queue.async { [self] in
            guard !isStopped, timer != nil else { return }
            cancelRound()
            schedule(reason: "the network has changed", attempts: Self.attempts, after: Self.networkSettleTime)
        }
    }

    func stop() {
        queue.async { [self] in
            isStopped = true
            networkMonitor.cancel()
            timer?.cancel()
            timer = nil
            cancelRound()
        }
    }

    // MARK: When to check

    private func countTraffic() {
        let traffic = Socks5Tunnel.traffic()
        let change = traffic - lastTraffic
        lastTraffic = traffic
        trafficSinceAnswer += change.sentData + change.receivedData

        if change.receivedData > 0 {
            dataReceivedAt = Self.uptime
            silentSince = nil
            silentTicks = 0
            if isTrafficFromServer {
                lastAnswerAt = dataReceivedAt
                trafficSinceAnswer = 0
            }
        } else if change.sentData > 0 {
            silentSince = silentSince ?? Self.uptime
            silentTicks += 1
        }
    }

    private func tick() {
        countTraffic()
        let now = Self.uptime
        guard !isRunning else { return }

        // without an answer the checks are repeated on their own
        guard state == .answered else {
            if isTrafficFromServer || state == .noInternet, dataReceivedAt > lastRoundAt,
               now - lastRoundAt >= Self.tickInterval {
                begin(reason: "the apps receive data", attempts: repeatAttempts)
            }
            return
        }
        guard scheduled == nil else { return }

        if let silentSince, silentTicks > 1, now - silentSince >= Self.silenceTime,
           silenceCheckedAt.map({ now - $0 >= Self.silencePause }) ?? true {
            silenceCheckedAt = now
            begin(reason: "nothing received for \(Int(now - silentSince)) s", attempts: Self.attempts)
        } else if now - lastAnswerAt >= Self.regularInterval, trafficSinceAnswer >= Self.regularMinTraffic {
            begin(reason: "regular check", attempts: Self.attempts)
        }
    }

    // One more failure adds nothing to "doesn't answer", but is too little to say it for the first time
    private var repeatAttempts: Int { state == .noAnswer ? 1 : Self.attempts }

    private func schedule(reason: String, attempts: Int, after delay: TimeInterval) {
        scheduled?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, !self.isStopped else { return }
            self.scheduled = nil
            self.begin(reason: reason, attempts: attempts)
        }
        scheduled = work
        queue.asyncAfter(deadline: .now() + delay, execute: work)
    }

    // MARK: One round

    private func begin(reason: String, attempts: Int) {
        cancelRound()
        isRunning = true
        if state == .unknown { state = .checking }
        ask(attempt: 1, of: attempts, reason: reason)
    }

    private func cancelRound() {
        round += 1
        isRunning = false
        scheduled?.cancel()
        scheduled = nil
        connections.forEach { $0.cancel() }
        connections = []
    }

    private func ask(attempt: Int, of attempts: Int, reason: String) {
        let round = self.round
        let site = Self.testSites[(attempt - 1) % Self.testSites.count]
        let startedAt = Self.uptime
        let clock = SleepClock()

        let connection = SiteRequest(site: site, socksPort: socksPort, queue: queue)
        connections = [connection]
        connection.start(timeout: Self.answerTimeout) { [weak self] failure in
            guard let self, !self.isStopped, round == self.round else { return }
            self.connections = []

            guard let failure else {
                self.finish(answeredIn: Int((Self.uptime - startedAt) * 1000), attempt: attempt, reason: reason)
                return
            }
            if clock.hasSlept {
                self.startAgainAfterSleep(reason: reason, attempts: attempts)
                return
            }
            xrayLog(.info, message: "Server check: no answer from \(self.server), attempt \(attempt) of \(attempts), "
                    + "\(site): \(failure) (\(reason))")
            self.countTraffic()
            if self.isTrafficFromServer, self.dataReceivedAt > startedAt {
                xrayLog(.info, message: "Server check: the test sites don't open, but \(self.server) works: "
                        + "the apps have received data (\(reason))")
                self.markAnswered()
                return
            }
            guard attempt < attempts else {
                self.checkInternet(reason: reason, attempts: attempts)
                return
            }
            self.queue.asyncAfter(deadline: .now() + Self.attemptPause) { [weak self] in
                guard let self, !self.isStopped, round == self.round else { return }
                self.ask(attempt: attempt + 1, of: attempts, reason: reason)
            }
        }
    }

    private func startAgainAfterSleep(reason: String, attempts: Int) {
        xrayLog(.info, message: "Server check: the phone was asleep, \(server) will be asked again")
        cancelRound()
        schedule(reason: reason, attempts: attempts, after: Self.attemptPause)
    }

    private func finish(answeredIn milliseconds: Int, attempt: Int, reason: String) {
        let again = deadSince.map { ", was silent for \(Int(Self.uptime - $0)) s" } ?? ""
        xrayLog(.info, message: "Server check: \(server) answered in \(milliseconds) ms, attempt \(attempt)\(again) (\(reason))")
        markAnswered()
    }

    private func markAnswered() {
        deadSince = nil
        repeats = 0
        trafficSinceAnswer = 0
        lastAnswerAt = Self.uptime
        end(with: .answered)
    }

    // The server is not to blame when nothing answers around the VPN either
    private func checkInternet(reason: String, attempts: Int) {
        guard let physicalInterface else {
            conclude(isInternetWorking: false, details: "no network", reason: reason)
            return
        }
        let round = self.round
        let clock = SleepClock()
        var sites = Self.directSites.map { name, address in
            (name, NWEndpoint.hostPort(host: NWEndpoint.Host(address), port: 443))
        }
        if let entry { sites.append(("the entry of the server", entry)) }

        var results = [String](repeating: "", count: sites.count)
        var isInternetWorking = false
        var pending = sites.count
        let requests = sites.map { DirectConnection(to: $0.1, through: physicalInterface, queue: queue) }
        connections = requests
        for (index, request) in requests.enumerated() {
            let startedAt = Self.uptime
            request.start(timeout: Self.directTimeout) { [weak self] failure in
                guard let self, !self.isStopped, round == self.round else { return }
                isInternetWorking = isInternetWorking || failure == nil
                results[index] = "\(sites[index].0): "
                    + (failure ?? "\(Int((Self.uptime - startedAt) * 1000)) ms")
                pending -= 1
                guard pending == 0 else { return }

                self.connections = []
                if !isInternetWorking, clock.hasSlept {
                    self.startAgainAfterSleep(reason: reason, attempts: attempts)
                    return
                }
                self.conclude(isInternetWorking: isInternetWorking, details: results.joined(separator: ", "),
                              reason: reason)
            }
        }
    }

    private func conclude(isInternetWorking: Bool, details: String, reason: String) {
        deadSince = deadSince ?? Self.uptime
        let verdict = isInternetWorking ? "\(server) DOESN'T ANSWER, the internet works"
            : "no internet, nothing is known about \(server)"
        xrayLog(.error, message: "Server check: \(verdict). Around the VPN: \(details) (\(reason))")
        end(with: isInternetWorking ? .noAnswer : .noInternet)
        let delay = Self.repeatDelays[min(repeats, Self.repeatDelays.count - 1)]
        repeats += 1
        schedule(reason: "repeated", attempts: repeatAttempts, after: delay)
    }

    private func end(with state: ServerCheckState) {
        isRunning = false
        lastRoundAt = Self.uptime
        silentSince = nil
        silentTicks = 0
        self.state = state
    }

    // MARK: Helpers

    // doesn't go on while the phone sleeps, like the timers
    private static var uptime: TimeInterval { TimeInterval(DispatchTime.now().uptimeNanoseconds) / 1e9 }

    /// Where Xray connects to, if a TCP connection there says something
    private static func entry(of outbound: [String: Any]) -> NWEndpoint? {
        let network = (outbound["streamSettings"] as? [String: Any])?["network"] as? String
        guard !["kcp", "mkcp", "quic", "hysteria"].contains(network),
              let settings = outbound["settings"] as? [String: Any] else { return nil }
        let place = (settings["vnext"] as? [[String: Any]])?.first ?? (settings["servers"] as? [[String: Any]])?.first ?? settings
        guard let address = place["address"] as? String, IPv4Address(address) != nil,
              let number = place["port"] as? Int, let port = UInt16(exactly: number).flatMap(NWEndpoint.Port.init(rawValue:))
        else { return nil }
        return .hostPort(host: NWEndpoint.Host(address), port: port)
    }
}

/// Notices that the phone has slept: timeouts and connections of that time mean nothing
private struct SleepClock {
    private let awake = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    private let total = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)

    var hasSlept: Bool {
        let awakeFor = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - awake
        let passed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - total
        return passed > awakeFor + 1_000_000_000
    }
}

/// A connection with a timeout, reports once: nil or what has gone wrong. Everything happens on the queue
private class Connection {
    let connection: NWConnection
    private let queue: DispatchQueue
    private var completion: ((String?) -> Void)?
    private var timeout: DispatchWorkItem?

    init(to endpoint: NWEndpoint, using parameters: NWParameters, queue: DispatchQueue) {
        connection = NWConnection(to: endpoint, using: parameters)
        self.queue = queue
    }

    func start(timeout seconds: TimeInterval, completion: @escaping (String?) -> Void) {
        self.completion = completion
        let timeout = DispatchWorkItem { [weak self] in self?.finish("no answer in \(Int(seconds)) s") }
        self.timeout = timeout
        queue.asyncAfter(deadline: .now() + seconds, execute: timeout)

        connection.stateUpdateHandler = { [weak self] state in
            switch state {
            case .ready:
                self?.connected()
            case .waiting(let error):
                // it goes on trying, but a refusal is an answer
                if case .posix(.ECONNREFUSED) = error { self?.refused() }
            case .failed(let error):
                self?.finish("\(error)")
            default:
                break
            }
        }
        connection.start(queue: queue)
    }

    func cancel() {
        completion = nil
        timeout?.cancel()
        connection.stateUpdateHandler = nil
        connection.cancel()
    }

    func finish(_ failure: String?) {
        guard let completion else { return }
        cancel()
        completion(failure)
    }

    func connected() {}
    func refused() {}
}

/// Around the VPN. Prohibiting the interface of the tunnel is not enough: if the route leads there, the connection fails
/// instead of going another way
private final class DirectConnection: Connection {
    init(to endpoint: NWEndpoint, through interface: NWInterface, queue: DispatchQueue) {
        let parameters = NWParameters.tcp
        parameters.requiredInterface = interface
        super.init(to: endpoint, using: parameters, queue: queue)
    }

    override func connected() { finish(nil) }
    // the network has brought the answer
    override func refused() { finish(nil) }
}

/// A request to a site through the SOCKS port of Xray. Any HTTP answer will do
private final class SiteRequest: Connection {
    private let site: String

    init(site: String, socksPort: UInt16, queue: DispatchQueue) {
        self.site = site
        super.init(to: .hostPort(host: .ipv6(.loopback), port: NWEndpoint.Port(rawValue: socksPort) ?? .any),
                   using: .tcp, queue: queue)
    }

    override func connected() {
        // SOCKS5 without authentication
        send([5, 1, 0])
        receive(2) { [self] answer in
            guard answer == [5, 0] else { return finish("Xray has refused the connection") }
            // a name, not an address: it is resolved behind the server
            send([5, 1, 0, 3, UInt8(site.utf8.count)] + Array(site.utf8) + [0, 80])
            receive(4) { [self] answer in
                guard answer[1] == 0 else { return finish("Xray has failed to connect, code \(answer[1])") }
                receive((answer[3] == 4 ? 16 : 4) + 2) { [self] _ in
                    send(Array("HEAD /generate_204 HTTP/1.1\r\nHost: \(site)\r\nConnection: close\r\n\r\n".utf8))
                    receive(5) { [self] answer in
                        finish(answer == Array("HTTP/".utf8) ? nil : "not an HTTP answer")
                    }
                }
            }
        }
    }

    override func refused() { finish("Xray doesn't accept connections") }

    private func send(_ bytes: [UInt8]) {
        connection.send(content: Data(bytes), completion: .contentProcessed { [weak self] error in
            if let error { self?.finish("\(error)") }
        })
    }

    private func receive(_ count: Int, then next: @escaping ([UInt8]) -> Void) {
        connection.receive(minimumIncompleteLength: count, maximumLength: count) { [weak self] data, _, _, error in
            guard let data, data.count == count else {
                self?.finish(error.map { "\($0)" } ?? "the connection was closed")
                return
            }
            next([UInt8](data))
        }
    }
}
