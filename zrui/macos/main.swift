import Cocoa
import WebKit

final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate, WKUIDelegate, WKNavigationDelegate {
    private var terminationSignal: DispatchSourceSignal?
    private var stopping = false
    private var serverURL: URL?
    private let output = ServerOutput()
    private var launchFinished = false
    private var shutdownTimer: Timer?
    var window: NSWindow!
    var webView: WKWebView!
    var serverProc: Process?

    func resolveZruiDir() -> URL {
        if let source = ProcessInfo.processInfo.environment["ZRUI_SOURCE_DIR"], !source.isEmpty {
            return URL(fileURLWithPath: source, isDirectory: true)
        }
        // When run from zrui/build/ZR.app/Contents/MacOS/ZR -> 4 levels up is zrui/
        let exe = URL(fileURLWithPath: CommandLine.arguments[0]).resolvingSymlinksInPath()
        var cur = exe.deletingLastPathComponent()
        for _ in 0..<6 {
            let candidate = cur.appendingPathComponent("server.py")
            if FileManager.default.fileExists(atPath: candidate.path) {
                return cur
            }
            cur.deleteLastPathComponent()
        }
        return URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
    }

    func resolvePython() -> String {
        if let python = ProcessInfo.processInfo.environment["ZRUI_PYTHON"], !python.isEmpty {
            return python
        }
        for p in [
            "/opt/homebrew/opt/python@3.12/bin/python3.12",
            "/usr/local/opt/python@3.12/bin/python3.12",
            "/usr/bin/python3",
        ] {
            if FileManager.default.isExecutableFile(atPath: p) { return p }
        }
        return "/usr/bin/python3"
    }

    func launchServer() {
        let since = ProcessInfo.processInfo.systemUptime
        let dir = resolveZruiDir()
        let script = dir.appendingPathComponent("server.py").path
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: resolvePython())
        var args = ["-B", "-I", script, "--port", "0"]
        if CommandLine.arguments.count > 1 {
            args.append(contentsOf: CommandLine.arguments.dropFirst())
        }
        proc.arguments = args
        var env = ProcessInfo.processInfo.environment
        env["ZRUI_APP_GROUP"] = "1"
        proc.environment = env
        let pipe = Pipe()
        proc.standardOutput = pipe
        let errPipe = Pipe()
        proc.standardError = errPipe
        errPipe.fileHandleForReading.readabilityHandler = { [output] h in
            let d = h.availableData
            if d.isEmpty { h.readabilityHandler = nil; return }
            output.stderr(d, now: ProcessInfo.processInfo.systemUptime)
            FileHandle.standardError.write(d)
        }
        // Never block AppKit on a silent child. Keep draining after startup.
        pipe.fileHandleForReading.readabilityHandler = { [weak self, output] h in
            let d = h.availableData
            if d.isEmpty {
                h.readabilityHandler = nil
                DispatchQueue.main.async { self?.finishLaunch(nil) }
                return
            }
            if let url = output.stdout(d) {
                DispatchQueue.main.async { self?.finishLaunch(url) }
            }
            FileHandle.standardOutput.write(d)
        }
        proc.terminationHandler = { [weak self] _ in
            RunLoop.main.perform(inModes: [.common, .modalPanel]) { self?.finishShutdown() }
        }
        do {
            try proc.run()
        } catch {
            pipe.fileHandleForReading.readabilityHandler = nil
            errPipe.fileHandleForReading.readabilityHandler = nil
            finishLaunch(nil, message: "Failed to launch server.py: \(error)")
            return
        }
        self.serverProc = proc
        watchStartup(since: since)
    }

    private func watchStartup(since: Double) {
        guard !launchFinished, !stopping else { return }
        let left = output.startupRemaining(since: since, now: ProcessInfo.processInfo.systemUptime)
        guard left > 0 else { finishLaunch(nil); return }
        DispatchQueue.main.asyncAfter(deadline: .now() + left) { [weak self] in
            self?.watchStartup(since: since)
        }
    }

    func setupMenu() {
        let mainMenu = NSMenu()
        let appItem = NSMenuItem()
        mainMenu.addItem(appItem)
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "Quit zr-gui", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appItem.submenu = appMenu

        let editItem = NSMenuItem()
        mainMenu.addItem(editItem)
        let editMenu = NSMenu(title: "Edit")
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editItem.submenu = editMenu
        NSApp.mainMenu = mainMenu
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        signal(SIGTERM, SIG_IGN)
        let source = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
        // terminateLater enters AppKit's modal run loop. Leave the dispatch
        // callback first so the main queue can still service WebKit and timers.
        source.setEventHandler {
            RunLoop.main.perform { NSApp.terminate(nil) }
        }
        terminationSignal = source
        source.resume()
        setupMenu()
        launchServer()
    }

    private func finishLaunch(_ address: URL?, message: String? = nil) {
        guard !launchFinished, !stopping else { return }
        launchFinished = true
        guard let url = address else {
            let alert = NSAlert()
            alert.alertStyle = .critical
            alert.messageText = "zr-gui did not start"
            let tail = output.errors.split(separator: "\n").suffix(6).joined(separator: "\n")
            alert.informativeText = message ?? (tail.isEmpty ? "server.py did not report its address." : tail)
            NSApp.activate(ignoringOtherApps: true)
            alert.runModal()
            NSApp.terminate(nil)
            return
        }

        let rect = NSRect(x: 0, y: 0, width: 1460, height: 920)
        window = NSWindow(
            contentRect: rect,
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.title = "zr-gui"
        window.minSize = NSSize(width: 1020, height: 680)
        window.center()
        window.delegate = self

        let cfg = WKWebViewConfiguration()
        cfg.preferences.setValue(true, forKey: "developerExtrasEnabled")
        webView = WKWebView(frame: window.contentView!.bounds, configuration: cfg)
        webView.autoresizingMask = [.width, .height]
        webView.uiDelegate = self
        serverURL = url
        webView.navigationDelegate = self
        window.contentView?.addSubview(webView)
        webView.load(URLRequest(url: url))

        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    private func localDownload(_ url: URL) -> Bool {
        guard url.scheme == "http", url.host == "127.0.0.1", url.port == serverURL?.port,
              url.user == nil, url.password == nil else { return false }
        return ["/api/diag/bundle", "/api/diag/inspector/export", "/api/clips"].contains(url.path)
            || url.path.hasPrefix("/api/photo/") || url.path.hasPrefix("/api/clip/")
    }

    func webView(_ webView: WKWebView, decidePolicyFor action: WKNavigationAction,
                 decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
        if let url = action.request.url, localDownload(url) {
            NSWorkspace.shared.open(url)
            decisionHandler(.cancel)
        } else {
            decisionHandler(.allow)
        }
    }

    // Links open in the browser, never over the running camera.
    func webView(_ webView: WKWebView, createWebViewWith configuration: WKWebViewConfiguration,
                 for navigationAction: WKNavigationAction, windowFeatures: WKWindowFeatures) -> WKWebView? {
        if let url = navigationAction.request.url, url.scheme == "https" || localDownload(url) { NSWorkspace.shared.open(url) }
        return nil
    }

    // JS alert()/confirm() need a UI delegate in WKWebView (instance manager uses confirm).
    func webView(_ webView: WKWebView, runJavaScriptAlertPanelWithMessage message: String,
                 initiatedByFrame frame: WKFrameInfo, completionHandler: @escaping () -> Void) {
        let a = NSAlert(); a.messageText = message; a.runModal(); completionHandler()
    }

    func webView(_ webView: WKWebView, runJavaScriptConfirmPanelWithMessage message: String,
                 initiatedByFrame frame: WKFrameInfo, completionHandler: @escaping (Bool) -> Void) {
        let a = NSAlert(); a.messageText = message
        a.addButton(withTitle: "OK"); a.addButton(withTitle: "Cancel")
        completionHandler(a.runModal() == .alertFirstButtonReturn)
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        guard let win = notification.object as? NSWindow, win === window else { return }
        let occluded = !win.occlusionState.contains(.visible)
        webView?.evaluateJavaScript("window.zrHostOcclusionChanged && window.zrHostOcclusionChanged(\(occluded ? "true" : "false"))", completionHandler: nil)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return true
    }

    private func finishShutdown() {
        guard stopping, let timer = shutdownTimer else { return }
        timer.invalidate()
        shutdownTimer = nil
        NSApp.reply(toApplicationShouldTerminate: true)
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard let proc = serverProc, proc.isRunning else { return .terminateNow }
        if stopping { return .terminateLater }
        stopping = true
        webView?.stopLoading()
        var since = ProcessInfo.processInfo.systemUptime
        let pid = proc.processIdentifier
        proc.terminate() // server.py owns QEMU and drains the card before reaping it
        // The termination handler replies immediately. Retain the watchdog
        // in modal mode too, including a fallback for an already exited child.
        let timer = Timer(timeInterval: 1.0, repeats: true) { [self] _ in
            if !proc.isRunning {
                finishShutdown()
                return
            }
            let now = ProcessInfo.processInfo.systemUptime
            if output.stalled(since: since, now: now) && proc.isRunning {
                if getpgid(pid) == pid && pid != getpgrp() {
                    kill(-pid, SIGKILL)
                } else if proc.isRunning {
                    kill(pid, SIGKILL)
                }
                since = now
            }
        }
        shutdownTimer = timer
        RunLoop.main.add(timer, forMode: .common)
        RunLoop.main.add(timer, forMode: .modalPanel)
        return .terminateLater
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let delegate = AppDelegate()
app.delegate = delegate
app.run()
