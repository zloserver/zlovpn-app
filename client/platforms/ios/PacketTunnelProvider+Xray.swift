import Foundation
import Network
import NetworkExtension

enum XrayErrors: Error {
    case noXrayConfig
    case xrayConfigIsWrong
    case cantSaveXrayConfig
    case cantStartXray
    case cantParseListenAndPort
    case cantSaveHevSocksConfig
}

extension Constants {
    static let cachesDirectory: URL = {
        if let cachesDirectoryURL = FileManager.default.urls(for: .cachesDirectory,
                                                             in: .userDomainMask).first {
            return cachesDirectoryURL
        } else {
            fatalError("Unable to retrieve caches directory.")
        }
    }()
}

/// Tells whether the tunnel that started something is still the current one
final class XrayRun {
    private let lock = NSLock()
    private var number = 0

    @discardableResult
    func next() -> Int {
        lock.lock()
        defer { lock.unlock() }
        number += 1
        return number
    }

    func isCurrent(_ run: Int) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return run == number
    }
}

/// Notices that the phone has moved to another network (Wi-Fi to cellular, another Wi-Fi) or has got the network back.
/// Xray's connections to the server belong to the old network: nothing closes them, so the traffic would wait in them
/// until they time out.
final class XrayNetworkMonitor {
    private let monitor = NWPathMonitor()
    private let queue = DispatchQueue(label: "com.zloserver.vpn.xray-network")
    private let restart: () -> Bool
    // the network Xray works in, nil before the first update, empty when there is no network
    private var current: String?
    private var pending: DispatchWorkItem?
    private var isStopped = false

    /// `restart` is called on a queue of the monitor, again in a while if it returns false
    init(restart: @escaping () -> Bool) {
        self.restart = restart
    }

    func start() {
        monitor.pathUpdateHandler = { [weak self] path in self?.update(path) }
        monitor.start(queue: queue)
    }

    /// Waits for a restart in progress. After that there are no more of them
    func stop() {
        monitor.cancel()
        queue.sync {
            isStopped = true
            pending?.cancel()
            pending = nil
        }
    }

    private func update(_ path: Network.NWPath) {
        guard !isStopped else { return }
        pending?.cancel()
        pending = nil

        // the first interface is the one in use; the tunnel itself is of the type "other"
        guard path.status == .satisfied,
              let interface = path.availableInterfaces.first(where: { $0.type != .other && $0.type != .loopback }) else {
            xrayLog(.info, message: "The network is lost")
            current = ""
            return
        }
        let network = "\(interface.name) \(Self.ipv4Address(of: interface.name) ?? "-")"
        guard let current else {
            self.current = network
            return
        }
        if network != current {
            // a new network settles in several steps
            schedule(network, delay: 1)
        }
    }

    private func schedule(_ network: String, delay: TimeInterval) {
        let work = DispatchWorkItem { [weak self] in
            guard let self, !self.isStopped else { return }
            self.pending = nil
            xrayLog(.info, message: "The network has changed, restarting Xray")
            if self.restart() {
                self.current = network
            } else {
                // Xray is stopped now, so going back to the previous network also counts as a change
                self.current = ""
                self.schedule(network, delay: 3)
            }
        }
        pending = work
        queue.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private static func ipv4Address(of interface: String) -> String? {
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0 else { return nil }
        defer { freeifaddrs(list) }

        var item = list
        while let entry = item?.pointee {
            item = entry.ifa_next
            guard let address = entry.ifa_addr, address.pointee.sa_family == UInt8(AF_INET),
                  String(cString: entry.ifa_name) == interface else { continue }
            var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
            if getnameinfo(address, socklen_t(address.pointee.sa_len), &host, socklen_t(host.count),
                           nil, 0, NI_NUMERICHOST) == 0 {
                return String(cString: host)
            }
        }
        return nil
    }
}

extension PacketTunnelProvider {
    func startXray(completionHandler: @escaping (Error?) -> Void) {

        // Xray configuration
        guard let protocolConfiguration = self.protocolConfiguration as? NETunnelProviderProtocol,
              let providerConfiguration = protocolConfiguration.providerConfiguration,
              let configData = providerConfiguration[Constants.xrayConfigKey] as? Data else {
            xrayLog(.error, message: "Can't get xray configuration")
            completionHandler(XrayErrors.noXrayConfig)
            return
        }

        // Tunnel settings
        let ipv6Enabled = false
        let hideVPNIcon = false

        let settings = NEPacketTunnelNetworkSettings(tunnelRemoteAddress: "254.1.1.1")
        settings.mtu = 9000

        settings.ipv4Settings = {
            let settings = NEIPv4Settings(addresses: ["198.18.0.1"], subnetMasks: ["255.255.0.0"])
            settings.includedRoutes = [NEIPv4Route.default()]
            return settings
        }()

        settings.ipv6Settings = {
            guard ipv6Enabled else {
                return nil
            }
            let settings = NEIPv6Settings(addresses: ["fd6e:a81b:704f:1211::1"], networkPrefixLengths: [64])
            settings.includedRoutes = [NEIPv6Route.default()]
            if hideVPNIcon {
                settings.excludedRoutes = [NEIPv6Route(destinationAddress: "::", networkPrefixLength: 128)]
            }
            return settings
        }()

        do {
            let xrayConfig = try JSONDecoder().decode(XrayConfig.self,
                                                      from: configData)

            var dnsArray = [String]()
            if let dns1 = xrayConfig.dns1 {
                dnsArray.append(dns1)
            }
            if let dns2 = xrayConfig.dns2 {
                dnsArray.append(dns2)
            }

            settings.dnsSettings = !dnsArray.isEmpty
            ? NEDNSSettings(servers: dnsArray)
            : NEDNSSettings(servers: ["1.1.1.1"])

            // split tunneling, "Exclude local networks" included (docs: design.md, section 8)
            let splitTunnelRoutes = (xrayConfig.splitTunnelSites ?? []).compactMap(ipv4Route)
            switch xrayConfig.splitTunnelType {
            case 1 where !splitTunnelRoutes.isEmpty:
                settings.ipv4Settings?.includedRoutes = splitTunnelRoutes
            case 2:
                settings.ipv4Settings?.excludedRoutes = splitTunnelRoutes
            default:
                break
            }

            let xrayConfigData = xrayConfig.config.data(using: .utf8)

            guard let xrayConfigData else {
                xrayLog(.error, message: "Can't encode config to data")
                completionHandler(XrayErrors.xrayConfigIsWrong)
                return
            }

            let jsonDict = try JSONSerialization.jsonObject(with: xrayConfigData,
                                                            options: []) as? [String: Any]

            guard var jsonDict else {
                xrayLog(.error, message: "Can't parse address and port for hevSocks")
                completionHandler(XrayErrors.cantParseListenAndPort)
                return
            }

            let port = 10833
            let address = "::1"

            if var inboundsArray = jsonDict["inbounds"] as? [[String: Any]], !inboundsArray.isEmpty {
                inboundsArray[0]["port"] = port
                inboundsArray[0]["listen"] = address
                jsonDict["inbounds"] = inboundsArray
            }

            let updatedData = try JSONSerialization.data(withJSONObject: jsonDict, options: [])

            setTunnelNetworkSettings(settings) { [weak self] error in
                if let error {
                    completionHandler(error)
                    return
                }

                // Launch xray
                self?.setupAndStartXray(configData: updatedData) { xrayError in
                    if let xrayError {
                        completionHandler(xrayError)
                        return
                    }

                    self?.startXrayNetworkMonitor()

                    // Launch hevSocks
                    self?.setupAndRunTun2socks(configData: updatedData,
                                               address: address,
                                               port: port,
                                               completionHandler: completionHandler)

                    self?.serverCheck?.stop()
                    let serverCheck = ServerCheck(serverId: xrayConfig.serverId ?? "", socksPort: UInt16(port),
                                                  xrayConfig: jsonDict)
                    self?.serverCheck = serverCheck
                    serverCheck.start()
                }
            }
        } catch {
            completionHandler(error)
            return
        }
    }

    // "10.0.0.0/8" or "1.2.3.4" as a route; nil for IPv6 and anything that is not an IPv4 network
    private func ipv4Route(_ site: String) -> NEIPv4Route? {
        let parts = site.split(separator: "/", omittingEmptySubsequences: false)
        let address = String(parts[0])
        var parsed = in_addr()
        guard parts.count <= 2, inet_pton(AF_INET, address, &parsed) == 1 else {
            return nil
        }

        let prefix = parts.count == 2 ? Int(parts[1]) : 32
        guard let prefix, (0...32).contains(prefix) else {
            return nil
        }

        let mask: UInt32 = prefix == 0 ? 0 : UInt32.max << (32 - prefix)
        let subnetMask = [24, 16, 8, 0].map { String((mask >> UInt32($0)) & 0xFF) }.joined(separator: ".")
        return NEIPv4Route(destinationAddress: address, subnetMask: subnetMask)
    }

    private func startXrayNetworkMonitor() {
        xrayNetworkMonitor?.stop()
        let monitor = XrayNetworkMonitor { [weak self] in self?.restartXray() ?? true }
        xrayNetworkMonitor = monitor
        monitor.start()
    }

    // With the same configuration. The tunnel and tun2socks stay, the latter connects to Xray anew by itself
    private func restartXray() -> Bool {
        // iOS may clear the caches while the tunnel works
        guard let configData = xrayConfigData,
              FileManager.default.createFile(atPath: xrayConfigPath, contents: configData) else {
            xrayLog(.error, message: "Can't save xray configuration")
            return false
        }

        reasserting = true
        defer { reasserting = false }

        free(LibXrayStopXray())
        // 0: the memory limit is set by the first start, and with a limit libXray starts one more endless loop of
        // debug.FreeOSMemory each time
        guard let result = LibXrayRunXray(nil, xrayConfigPath, 0) else { return false }
        defer { free(result) }
        guard result.pointee == 0 else {
            xrayLog(.error, message: "Xray failed to restart")
            return false
        }
        xrayLog(.info, message: "Xray restarted")
        serverCheck?.networkChanged()
        return true
    }

    private var xrayConfigPath: String {
        Constants.cachesDirectory.appendingPathComponent("config.json", isDirectory: false).path
    }

    func stopXray(completionHandler: () -> Void) {
        xrayRun.next()
        xrayNetworkMonitor?.stop()
        xrayNetworkMonitor = nil
        serverCheck?.stop()
        serverCheck = nil
        Socks5Tunnel.quit()
        free(LibXrayStopXray())
        completionHandler()
    }

    private func setupAndStartXray(configData: Data,
                                   completionHandler: @escaping (Error?) -> Void) {
        let path = xrayConfigPath
        guard FileManager.default.createFile(atPath: path, contents: configData) else {
            xrayLog(.error, message: "Can't save xray configuration")
            completionHandler(XrayErrors.cantSaveXrayConfig)
            return
        }
        xrayConfigData = configData

        guard let result = LibXrayRunXray(nil, path, Int64.max) else {
            completionHandler(XrayErrors.cantStartXray)
            return
        }
        defer { free(result) }
        guard result.pointee == 0 else {
            free(LibXrayStopXray())
            xrayLog(.error, message: "Xray rejected the configuration or failed to start")
            completionHandler(XrayErrors.cantStartXray)
            return
        }

        completionHandler(nil)
        xrayLog(.info, message: "Xray started")
    }

    private func setupAndRunTun2socks(configData: Data,
                                      address: String,
                                      port: Int,
                                      completionHandler: @escaping (Error?) -> Void) {
        let config = """
        tunnel:
          mtu: 9000
        socks5:
          port: \(port)
          address: \(address)
          udp: 'udp'
        misc:
          task-stack-size: 20480
          connect-timeout: 5000
          read-write-timeout: 60000
          log-file: stderr
          log-level: error
          limit-nofile: 65535
        """

        let configurationFilePath = Constants.cachesDirectory.appendingPathComponent("config.yml", isDirectory: false).path
        guard FileManager.default.createFile(atPath: configurationFilePath, contents: config.data(using: .utf8)!) else {
            xrayLog(.info, message: "Cant save hevSocks configuration")
            completionHandler(XrayErrors.cantSaveHevSocksConfig)
            return
        }

        let run = xrayRun.next()
        DispatchQueue.global().async { [weak self] in
            xrayLog(.info, message: "Hev socks started")
            completionHandler(nil)

            // it works until it is told to quit. Without it the VPN stays "connected" and nothing opens
            var delay: TimeInterval = 1
            while true {
                let startedAt = Date()
                let code = Socks5Tunnel.run(withConfig: configurationFilePath)
                guard self?.xrayRun.isCurrent(run) == true else { return }
                delay = Date().timeIntervalSince(startedAt) > 60 ? 1 : min(delay * 2, 30)
                xrayLog(.error, message: "Hev socks stopped by itself, code \(code), starting it again in \(Int(delay)) s")
                Thread.sleep(forTimeInterval: delay)
                guard self?.xrayRun.isCurrent(run) == true else { return }
            }
        }
    }
}
