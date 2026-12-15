import Cocoa
import WebKit

final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate, WKUIDelegate {
    var window: NSWindow!
    var webView: WKWebView!
    var serverProc: Process?
    var serverErrors = ""

    func resolveZruiDir() -> URL {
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
        for p in [
            "/opt/homebrew/opt/python@3.12/bin/python3.12",
            "/usr/local/opt/python@3.12/bin/python3.12",
            "/usr/bin/python3",
        ] {
            if FileManager.default.isExecutableFile(atPath: p) { return p }
        }
        return "/usr/bin/python3"
    }

    func launchServer() -> URL? {
        let dir = resolveZruiDir()
        let script = dir.appendingPathComponent("server.py").path
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: resolvePython())
        var args = ["-I", script, "--port", "0"]
        if CommandLine.arguments.count > 1 {
            args.append(contentsOf: CommandLine.arguments.dropFirst())
        }
        proc.arguments = args
        let pipe = Pipe()
        proc.standardOutput = pipe
        let errPipe = Pipe()
        proc.standardError = errPipe
        let errLock = NSLock()
        errPipe.fileHandleForReading.readabilityHandler = { [weak self] h in
            let d = h.availableData
            if d.isEmpty { h.readabilityHandler = nil; return }
            FileHandle.standardError.write(d)
            if let t = String(data: d, encoding: .utf8) {
                errLock.lock(); self?.serverErrors += t; errLock.unlock()
            }
        }
        do {
            try proc.run()
        } catch {
            serverErrors = "failed to launch server.py: \(error)"
            return nil
        }
        self.serverProc = proc

        // Read until "http://127.0.0.1:<port>" appears on stdout
        let fh = pipe.fileHandleForReading
        var acc = ""
        let deadline = Date().addingTimeInterval(30.0)
        while Date() < deadline {
            let data = fh.availableData
            if data.isEmpty { break }
            if let s = String(data: data, encoding: .utf8) {
                fputs(s, stdout)
                fflush(stdout)
                acc += s
                if let range = acc.range(of: #"http://127\.0\.0\.1:\d+"#, options: .regularExpression) {
                    let urlStr = String(acc[range])
                    // Drain remaining stdout asynchronously so pipe never blocks
                    DispatchQueue.global(qos: .background).async {
                        while true {
                            let d = fh.availableData
                            if d.isEmpty { break }
                            FileHandle.standardOutput.write(d)
                        }
                    }
                    return URL(string: urlStr)
                }
            }
        }
        return nil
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
        setupMenu()
        guard let url = launchServer() else {
            Thread.sleep(forTimeInterval: 0.3)
            let alert = NSAlert()
            alert.alertStyle = .critical
            alert.messageText = "zr-gui did not start"
            let tail = serverErrors.split(separator: "\n").suffix(6).joined(separator: "\n")
            alert.informativeText = tail.isEmpty ? "server.py did not report its address." : tail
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
        window.contentView?.addSubview(webView)
        webView.load(URLRequest(url: url))

        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    // Links open in the browser, never over the running camera.
    func webView(_ webView: WKWebView, createWebViewWith configuration: WKWebViewConfiguration,
                 for navigationAction: WKNavigationAction, windowFeatures: WKWindowFeatures) -> WKWebView? {
        if let url = navigationAction.request.url, url.scheme == "https" { NSWorkspace.shared.open(url) }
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

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return true
    }

    func applicationWillTerminate(_ notification: Notification) {
        if let proc = serverProc, proc.isRunning {
            proc.terminate()
            let deadline = Date().addingTimeInterval(4.0)
            while proc.isRunning && Date() < deadline {
                Thread.sleep(forTimeInterval: 0.05)
            }
            if proc.isRunning {
                kill(proc.processIdentifier, SIGKILL)
            }
        }
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let delegate = AppDelegate()
app.delegate = delegate
app.run()
