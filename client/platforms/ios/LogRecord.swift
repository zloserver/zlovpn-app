import Foundation
import os.log

extension Log {
  struct Record {
    let date: Date
    let level: Level
    let message: String

    init?(_ str: String) {
      let dateStr = String(str.prefix(19))
      guard let date = Log.dateFormatter.date(from: dateStr) else { return nil }

      let str = str.dropFirst(20)

      guard let endIndex = str.firstIndex(of: " ") else { return nil }
      let levelStr = String(str[str.startIndex..<endIndex])
      guard let level = Level(rawValue: levelStr) else { return nil }

      let messageStartIndex = str.index(after: endIndex)
      let message = String(str[messageStartIndex..<str.endIndex])

      self.init(date: date, level: level, message: message)
    }

    init(date: Date, level: Level, message: String) {
      self.date = date
      self.level = level
      self.message = message
    }

    func save(at url: URL) {
      osLog.log(level: level.osLogType, "\(message)")

      guard let data = "\n\(description)".data(using: .utf8) else { return }

      // Lines come from several threads at once. The system appends each one whole; looking for the end of the file
      // before writing made them overwrite each other
      let file = Darwin.open(url.path, O_WRONLY | O_CREAT | O_APPEND, 0o644)
      guard file >= 0 else { return }

      defer { Darwin.close(file) }

      data.withUnsafeBytes { _ = Darwin.write(file, $0.baseAddress, $0.count) }
    }
  }
}

extension Log.Record: CustomStringConvertible {
  var description: String {
    "\(Log.dateFormatter.string(from: date)) \(level.rawValue) \(message)"
  }
}

extension Log.Record {
  enum Level: String {
    case debug
    case warning
    case error
    case critical
    case fatal
    case info
    case system // critical

    init(from osLogType: OSLogType) {
      switch osLogType {
      case .default:
        self = .info
      case .info:
        self = .info
      case .debug:
        self = .debug
      case .error:
        self = .error
      case .fault:
        self = .fatal
      default:
        self = .info
      }
    }

    var osLogType: OSLogType {
      switch self {
      case .info:
        return .info
      case .debug:
        return .debug
      case .error:
        return .error
      case .fatal:
        return .fault
      case .warning:
        return .info
      case .critical:
        return .fault
      case .system:
        return .fault
      }
    }
  }
}
