// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// FileHandle notifications split lines and UTF-8 characters arbitrarily.
/// Preserve the server's complete address and bound the diagnostic tail.
final class ServerOutput {
    private let lock = NSLock()
    private let limit = 16 * 1024
    private let progress = Data("zrui: card drain progress".utf8)
    private var pending = Data()
    private var errorTail = Data()
    private var listening = false
    private var lastProgress = 0.0

    func stdout(_ data: Data) -> URL? {
        lock.lock()
        defer { lock.unlock() }
        guard !listening else { return nil }
        pending.append(data)
        while let end = pending.firstIndex(of: 10) {
            let line = String(decoding: pending[..<end], as: UTF8.self)
            pending.removeSubrange(...end)
            guard line.hasPrefix("zrui listening on ") || line.hasPrefix("zrui already running at "),
                  let range = line.range(of: #"http://127\.0\.0\.1:\d+(?=\s|$)"#, options: .regularExpression),
                  let url = URL(string: String(line[range])),
                  let port = url.port, (1...65535).contains(port) else { continue }
            listening = true
            pending.removeAll()
            return url
        }
        if pending.count > limit { pending.removeAll() }
        return nil
    }

    func stderr(_ data: Data, now: Double) {
        lock.lock()
        defer { lock.unlock() }
        // Check the boundary with the previous chunk. Old progress must not
        // extend the watchdog when an unrelated line arrives.
        var boundary = Data(errorTail.suffix(progress.count - 1))
        boundary.append(data)
        if boundary.range(of: progress) != nil { lastProgress = now }
        errorTail.append(data)
        if errorTail.count > limit { errorTail = Data(errorTail.suffix(limit)) }
    }

    var errors: String {
        lock.lock()
        defer { lock.unlock() }
        return String(decoding: errorTail, as: UTF8.self)
    }

    func stalled(since: Double, now: Double) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        // Allow CardWait's 180 s stall interval and final QMP/child cleanup.
        return now - max(since, lastProgress) > 210
    }

    func startupRemaining(since: Double, now: Double) -> Double {
        lock.lock()
        defer { lock.unlock() }
        // A previous instance can still be writing this card when we reopen.
        // Wait for that writer only if the server reported real progress.
        return (lastProgress > since ? lastProgress + 210 : since + 30) - now
    }
}
