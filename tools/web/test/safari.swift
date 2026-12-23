// The whole preparation in Safari's engine, without Safari: opens the page in a window, gives it a disc, prints the
// page's memory every few seconds, then READY, or why it stopped (Safari itself only says "a problem occurred").
//   swiftc -O safari.swift -o safari; ./safari http://localhost:8462/ <disc> <seconds> [javascript run just before]
import AppKit
import WebKit
setvbuf(stdout, nil, _IOLBF, 0)
let A = CommandLine.arguments, t0 = Date()
func say(_ s: String) { print(String(format: "%6.1f  %@", -t0.timeIntervalSinceNow, s)) }
func footprint(_ pid: Int32) -> Double {
    var r = rusage_info_v4()
    let ok = withUnsafeMutablePointer(to: &r) { $0.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) { proc_pid_rusage(pid, RUSAGE_INFO_V4, $0) } }
    return ok == 0 ? Double(r.ri_phys_footprint) / 1e6 : 0
}
class Page: NSObject, WKNavigationDelegate, WKUIDelegate {
    var web: WKWebView!, window: NSWindow!, peak = 0.0, started = false, last = "", lastSaid = 0.0
    func start() {
        let c = WKWebViewConfiguration()
        web = WKWebView(frame: NSRect(x: 0, y: 0, width: 900, height: 600), configuration: c)
        web.navigationDelegate = self; web.uiDelegate = self
        window = NSWindow(contentRect: NSRect(x: 40, y: 40, width: 900, height: 600), styleMask: [.titled], backing: .buffered, defer: false)
        window.title = "Essai Safari (Claude)"; window.contentView = web; window.orderFrontRegardless()
        web.load(URLRequest(url: URL(string: A[1])!, cachePolicy: .reloadIgnoringLocalCacheData))
        Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { _ in self.tick() }
    }
    var pid: Int32 { (web.value(forKey: "_webProcessIdentifier") as? NSNumber)?.int32Value ?? 0 }
    func js(_ s: String, _ done: @escaping (Any?) -> Void = { _ in }) {
        web.callAsyncJavaScript("const m = await import(new URL('app.js', location.href).href), app = m.app; " + s, arguments: [:], in: nil, in: .page) { r in
            switch r { case .success(let v): done(v); case .failure(let e): say("js: \(e)"); done(nil) }
        }
    }
    func webView(_ w: WKWebView, didFinish n: WKNavigation!) {
        guard !started else { return }
        started = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) { w.evaluateJavaScript("document.querySelector('[data-act=choose]').click()") }
    }
    func webView(_ w: WKWebView, runOpenPanelWith p: WKOpenPanelParameters, initiatedByFrame f: WKFrameInfo, completionHandler done: @escaping ([URL]?) -> Void) {
        done([URL(fileURLWithPath: A[2])])
        waitDisc()
    }
    func waitDisc() {
        js("return JSON.stringify([!!app.disc?.ok, !!app.ready, app.disc?.why ?? ''])") { v in
            let s = v as? String ?? ""
            if s.hasPrefix("[true") {
                say("disc accepted \(s)")
                self.js((A.count > 4 ? A[4] + "; " : "") + "document.querySelector('[data-act=prepare]').click(); return [navigator.hardwareConcurrency, navigator.deviceMemory ?? 'no deviceMemory'].join(', ')") { say("started, cores: \($0 ?? "?")") }
            } else { DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { self.waitDisc() } }
        }
    }
    func tick() {
        let t = -t0.timeIntervalSinceNow, m = footprint(pid)
        peak = max(peak, m)
        if t > Double(A[3])! { finish("time is up", 3) }
        if t - lastSaid < 4 { return }
        lastSaid = t
        js("return JSON.stringify({page: app.page, step: app.step, detail: app.detail ?? '', fail: app.fail, ready: !!app.ready, log: app.log?.slice(-14)})") { v in
            guard let s = v as? String, let d = try? JSONSerialization.jsonObject(with: Data(s.utf8)) as? [String: Any] else { return }
            say("\(Int(m)) MB (peak \(Int(self.peak)))  step \(d["step"] ?? "") \(d["detail"] ?? "")")
            if let f = d["fail"] as? String { print((d["log"] as? [String] ?? []).joined(separator: "\n")); self.finish("STOPPED: \(f)", 1) }
            if d["ready"] as? Bool == true { print((d["log"] as? [String] ?? []).joined(separator: "\n")); self.finish("READY", 0) }
        }
    }
    @objc(_webView:webContentProcessDidTerminateWithReason:) func ended(_ w: WKWebView, reason: Int) {
        finish("the page's process ended, reason: " + (["too much memory", "too much processor", "asked", "CRASH"].indices.contains(reason) ? ["too much memory", "too much processor", "asked", "CRASH"][reason] : "\(reason)"), 2)
    }
    func webViewWebContentProcessDidTerminate(_ w: WKWebView) { finish("the page's process was KILLED", 2) }
    func finish(_ s: String, _ code: Int32) { say("\(s); peak \(Int(peak)) MB"); exit(code) }
}
let app = NSApplication.shared; app.setActivationPolicy(.accessory)
let page = Page(); page.start(); app.run()
