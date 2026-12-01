/* Cursor overlay (protocol v3): instead of baking the pointer into the video,
 * tell a receiver that can draw it where it is (`M`) and what it looks like
 * (`I`). Pointer motion then costs 10 bytes instead of a ~100 KB frame, so it
 * keeps moving at ~60 Hz however slow the video is. Only started for a
 * receiver that asked with an `F` message — see ClientSession. */
import AppKit
import CoreGraphics
import Foundation

final class CursorRelay {
    static let positionHz = 60.0
    /// The image is polled at a fraction of the position rate: it changes
    /// rarely, and fetching it is the expensive half (a main-thread hop and
    /// a render).
    static let imageEvery = 6  // → 10 Hz

    private let displayID: CGDirectDisplayID
    private let contentRect: CGRect  // where the display sits on the 1024×768 canvas
    private let send: (UInt8, Data) -> Bool
    private let retry: () -> Bool
    private let waitStats: () -> (Double, Int)
    private let stopLock = NSLock()
    private var stopped = false

    init(displayID: CGDirectDisplayID, contentW: Int, contentH: Int,
         send: @escaping (UInt8, Data) -> Bool,
         retry: @escaping () -> Bool,
         waitStats: @escaping () -> (Double, Int)) {
        self.displayID = displayID
        contentRect = CGRect(x: Double(JPEGEncoder.canvasW - contentW) / 2,
                             y: Double(JPEGEncoder.canvasH - contentH) / 2,
                             width: Double(contentW), height: Double(contentH))
        self.send = send
        self.retry = retry
        self.waitStats = waitStats
    }

    func start() {
        let t = Thread { self.loop() }
        t.name = "cursor-relay"
        t.start()
    }

    func stop() {
        stopLock.lock()
        stopped = true
        stopLock.unlock()
    }

    private var isStopped: Bool {
        stopLock.lock()
        defer { stopLock.unlock() }
        return stopped
    }

    private func loop() {
        var lastPos: (Int, Int, UInt8)? = nil
        var lastImage: Data? = nil
        var tick = 0
        var sentM = 0
        var sentI = 0
        var statsT0 = Date()
        let period = 1.0 / Self.positionHz
        var next = Date()

        while !isStopped {
            let pos = position()
            // Image first, so a shape change lands before the move that
            // carries the pointer onto whatever changed it. Only while the
            // pointer is on our display: elsewhere the receiver isn't drawing
            // it, and the shape churns (I-beams, spinners) for nothing.
            // Entering the display checks straight away rather than on the
            // next 10 Hz tick.
            let entering = pos.2 == 1 && lastPos?.2 != 1
            if pos.2 == 1, entering || tick % Self.imageEvery == 0,
               let img = Self.currentImage(), img != lastImage {
                if !send(UInt8(ascii: "I"), img) { break }
                lastImage = img
                sentI += 1
            }

            if lastPos == nil || pos != lastPos! {
                var p = Data(count: 5)
                p[0] = UInt8(pos.0 >> 8 & 0xff); p[1] = UInt8(pos.0 & 0xff)
                p[2] = UInt8(pos.1 >> 8 & 0xff); p[3] = UInt8(pos.1 & 0xff)
                p[4] = pos.2
                if !send(UInt8(ascii: "M"), p) { break }
                lastPos = pos
                sentM += 1
            } else if !retry() { break }

            tick += 1
            let dt = Date().timeIntervalSince(statsT0)
            if dt >= 10 {
                let (worst, slow) = waitStats()
                if sentM > 0 || sentI > 0 {
                    log(String(format: "cursor: %.1f M/s, %d images in %.0fs; M waited worst %.0f ms, %d over 50 ms",
                               Double(sentM) / dt, sentI, dt, worst, slow))
                }
                sentM = 0; sentI = 0; statsT0 = Date()
            }

            // Fixed-rate schedule; if we fell behind (a send waited on a
            // frame), resync instead of bursting to catch up.
            next = next.addingTimeInterval(period)
            let wait = next.timeIntervalSinceNow
            if wait > 0 { Thread.sleep(forTimeInterval: wait) } else { next = Date() }
        }
    }

    /// Pointer in canvas coordinates plus the visible flag. Off this display
    /// it reads as hidden, at (0,0) so the hidden state compares equal however
    /// the pointer wanders around the other screens.
    private func position() -> (Int, Int, UInt8) {
        let bounds = CGDisplayBounds(displayID)
        guard !bounds.isEmpty, let loc = CGEvent(source: nil)?.location,
              bounds.contains(loc) else { return (0, 0, 0) }
        let fx = (loc.x - bounds.minX) / bounds.width
        let fy = (loc.y - bounds.minY) / bounds.height
        let x = Int((contentRect.minX + fx * contentRect.width).rounded(.down))
        let y = Int((contentRect.minY + fy * contentRect.height).rounded(.down))
        return (min(max(x, 0), JPEGEncoder.canvasW - 1),
                min(max(y, 0), JPEGEncoder.canvasH - 1), 1)
    }

    /// The system's current cursor as an `I` payload: u16be w, h, hot_x,
    /// hot_y, then straight-alpha RGBA rows, top row first, at 1× (the
    /// virtual display is not HiDPI), scaled down to fit 64×64 if needed.
    static func currentImage() -> Data? {
        var cursor: NSCursor?
        DispatchQueue.main.sync { cursor = NSCursor.currentSystem }
        guard let cursor else { return nil }
        let image = cursor.image
        var size = image.size
        guard size.width >= 1, size.height >= 1 else { return nil }
        let scale = min(1, 64 / max(size.width, size.height))
        size = CGSize(width: size.width * scale, height: size.height * scale)
        let w = max(1, Int(size.width.rounded())), h = max(1, Int(size.height.rounded()))
        let hx = min(w - 1, max(0, Int((cursor.hotSpot.x * scale).rounded())))
        let hy = min(h - 1, max(0, Int((cursor.hotSpot.y * scale).rounded())))

        var rgba = [UInt8](repeating: 0, count: w * h * 4)
        let drawn = rgba.withUnsafeMutableBytes { raw -> Bool in
            guard let ctx = CGContext(
                data: raw.baseAddress, width: w, height: h, bitsPerComponent: 8,
                bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
                    | CGBitmapInfo.byteOrder32Big.rawValue)
            else { return false }
            var rect = CGRect(x: 0, y: 0, width: w, height: h)
            guard let cg = image.cgImage(forProposedRect: &rect, context: nil, hints: nil)
            else { return false }
            ctx.interpolationQuality = .high
            ctx.draw(cg, in: CGRect(x: 0, y: 0, width: w, height: h))
            return true
        }
        guard drawn else { return nil }
        // CGContext memory is top row first already; just undo the
        // premultiplication the receiver doesn't expect.
        for i in stride(from: 0, to: rgba.count, by: 4) {
            let a = Int(rgba[i + 3])
            guard a > 0 && a < 255 else { continue }
            for c in 0..<3 { rgba[i + c] = UInt8(min(255, (Int(rgba[i + c]) * 255 + a / 2) / a)) }
        }

        var p = Data(capacity: 8 + rgba.count)
        for v in [w, h, hx, hy] { p.append(UInt8(v >> 8 & 0xff)); p.append(UInt8(v & 0xff)) }
        p.append(contentsOf: rgba)
        return p
    }
}
