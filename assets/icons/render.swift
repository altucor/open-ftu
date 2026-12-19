import AppKit
import WebKit
// Renders an SVG to a PNG of an exact size with WebKit (fonts and filters as in Safari).
// Usage: swiftc -O render.swift -o render && ./render <in.svg> <out.png> <width> <height>
let a = CommandLine.arguments
let svg = try! String(contentsOfFile: a[1], encoding: .utf8)
let w = CGFloat(Double(a[3])!), h = CGFloat(Double(a[4])!)
let app = NSApplication.shared
let cfg = WKWebViewConfiguration()
let wv = WKWebView(frame: NSRect(x: 0, y: 0, width: w, height: h), configuration: cfg)
wv.setValue(false, forKey: "drawsBackground")
let html = "<html><body style='margin:0;background:transparent'><div style='width:\(Int(w))px;height:\(Int(h))px'>\(svg.replacingOccurrences(of: "<svg ", with: "<svg style='width:100%;height:100%' "))</div></body></html>"
class D: NSObject, WKNavigationDelegate {
    func webView(_ v: WKWebView, didFinish n: WKNavigation!) {
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
            let c = WKSnapshotConfiguration(); c.rect = NSRect(x: 0, y: 0, width: w, height: h); c.snapshotWidth = NSNumber(value: Double(w))
            v.takeSnapshot(with: c) { img, err in
                guard let img = img else { print(err!); exit(1) }
                // Re-render into an exact-size bitmap (snapshot is in points at the screen scale).
                let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(w), pixelsHigh: Int(h), bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
                rep.size = NSSize(width: w, height: h)
                NSGraphicsContext.saveGraphicsState()
                NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
                img.draw(in: NSRect(x: 0, y: 0, width: w, height: h))
                NSGraphicsContext.restoreGraphicsState()
                try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: a[2]))
                exit(0)
            }
        }
    }
}
let d = D(); wv.navigationDelegate = d
wv.loadHTMLString(html, baseURL: nil)
app.run()
