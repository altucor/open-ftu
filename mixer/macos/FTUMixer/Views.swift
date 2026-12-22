// FTU Mixer UI: plain SwiftUI, no extra libraries.
import AppKit
import SwiftUI

// MARK: - Theme

enum Theme {
    static let bg = LinearGradient(colors: [Color(red: 0.08, green: 0.09, blue: 0.11), Color(red: 0.05, green: 0.05, blue: 0.07)],
                                   startPoint: .top, endPoint: .bottom)
    static let card = Color.white.opacity(0.045)
    static let cardStroke = Color.white.opacity(0.08)
    static let track = Color.white.opacity(0.10)
    static let text2 = Color.white.opacity(0.55)
    static let input = Color(red: 0.25, green: 0.78, blue: 0.85)     // hardware inputs: teal
    static let daw = Color(red: 0.62, green: 0.48, blue: 1.0)        // software returns: violet
    static let fx = Color(red: 1.0, green: 0.62, blue: 0.25)         // effects: amber
    static let mute = Color(red: 1.0, green: 0.30, blue: 0.32)
}

struct Card<Content: View>: View {
    var padding: CGFloat = 14
    @ViewBuilder var content: Content
    var body: some View {
        content
            .padding(padding)
            .background(RoundedRectangle(cornerRadius: 14, style: .continuous).fill(Theme.card))
            .overlay(RoundedRectangle(cornerRadius: 14, style: .continuous).stroke(Theme.cardStroke, lineWidth: 1))
            .layoutBarrier()
    }
}

// MARK: - Layout performance

/// Answers the common alignment questions at this view, so a parent stack doesn't walk the whole
/// subtree for them. Without it every update re-ran alignment queries through all 16 strips
/// (~70 ms per change), which made the window lag.
extension View {
    func layoutBarrier() -> some View {
        self.alignmentGuide(.top) { _ in 0 }
            .alignmentGuide(.bottom) { $0.height }
            .alignmentGuide(VerticalAlignment.center) { $0.height / 2 }
            .alignmentGuide(.leading) { _ in 0 }
            .alignmentGuide(.trailing) { $0.width }
            .alignmentGuide(HorizontalAlignment.center) { $0.width / 2 }
    }
}

// MARK: - Level taper (shared by all level controls)

/// Position 0..1 <-> dB, console style: fine control near the top, -70 dB at the bottom.
/// Piecewise linear between these points; meters and faders share it so their marks line up.
private let taper: [(db: Double, pos: Double)] = [(kMinDB, 0), (-60, 0.07), (-40, 0.25), (-24, 0.45), (-12, 0.67), (-6, 0.83), (0, 1)]
func faderPos(_ db: Double) -> Double {
    if db <= kMinDB { return 0 }
    if db >= 0 { return 1 }
    for i in 1..<taper.count where db <= taper[i].db {
        let a = taper[i - 1], b = taper[i]
        return a.pos + (db - a.db) / (b.db - a.db) * (b.pos - a.pos)
    }
    return 1
}
func faderDB(_ p: Double) -> Double {
    if p <= 0.001 { return -.infinity }
    if p >= 1 { return 0 }
    for i in 1..<taper.count where p <= taper[i].pos {
        let a = taper[i - 1], b = taper[i]
        return a.db + (p - a.pos) / (b.pos - a.pos) * (b.db - a.db)
    }
    return 0
}
/// One way to show dB everywhere: "−∞" for silence, a typographic minus for negative values.
func dbText(_ db: Double) -> String {
    guard db.isFinite, db > -200 else { return "−∞" }
    let t = String(format: "%.1f", db)
    return t == "-0.0" ? "0.0" : t.replacingOccurrences(of: "-", with: "−")
}
/// Outputs 7/8 also feed S/PDIF out, and inputs 7/8 carry S/PDIF in on the S/PDIF clock.
func pairName(_ p: Int) -> String { "Out \(2 * p + 1)/\(2 * p + 2)" + (p == 3 ? " / SPDIF" : "") }

// MARK: - Controls

/// Vertical fader. Drag anywhere on it; double-click for 0 dB.
struct Fader: View {
    var db: Double
    var tint: Color
    var dimmed = false
    var onChange: (Double) -> Void
    private let marks: [Double] = [0, -6, -12, -24, -40, -60]

    var body: some View {
        GeometryReader { g in
            let h = g.size.height, knobH: CGFloat = 22
            let p = faderPos(db)
            ZStack(alignment: .bottom) {
                // scale
                ForEach(marks, id: \.self) { m in
                    Rectangle().fill(Color.white.opacity(m == 0 ? 0.35 : 0.15))
                        .frame(width: 22, height: 1)
                        .offset(y: -(h - knobH) * faderPos(m) - knobH / 2)
                }
                Capsule().fill(Theme.track).frame(width: 6)
                Capsule()
                    .fill(LinearGradient(colors: [tint.opacity(0.55), tint], startPoint: .bottom, endPoint: .top))
                    .frame(width: 6, height: max(6, (h - knobH) * p + knobH / 2))
                    .shadow(color: tint.opacity(0.6), radius: p > 0 ? 6 : 0)
                RoundedRectangle(cornerRadius: 6, style: .continuous)
                    .fill(LinearGradient(colors: [Color(white: 0.92), Color(white: 0.70)], startPoint: .top, endPoint: .bottom))
                    .overlay(Rectangle().fill(Color.black.opacity(0.5)).frame(height: 1.5).padding(.horizontal, 5))
                    .frame(width: 30, height: knobH)
                    .shadow(color: .black.opacity(0.5), radius: 3, y: 2)
                    .offset(y: -(h - knobH) * p)
            }
            .frame(maxWidth: .infinity)
            .opacity(dimmed ? 0.35 : 1)
            .contentShape(Rectangle())
            .gesture(DragGesture(minimumDistance: 0).onChanged { v in
                let y = Double((v.location.y - knobH / 2) / (h - knobH))
                onChange(faderDB(max(0, min(1, 1 - y))))
            })
            .onTapGesture(count: 2) { onChange(0) }
        }
        .frame(width: 44, height: 170)
        .layoutBarrier()
    }
}

/// Rotary knob, 270° sweep. Drag up/down; double-click resets.
struct Knob: View {
    var value: Double                  // 0..1
    var tint: Color
    var bipolar = false                // arc grows from the centre (pan)
    var size: CGFloat = 34
    var resetValue: Double = 0
    var onChange: (Double) -> Void
    @State private var start: Double?

    var body: some View {
        let from = bipolar ? min(0.5, value) : 0, to = bipolar ? max(0.5, value) : value
        ZStack {
            Circle().trim(from: 0, to: 0.75).stroke(Theme.track, style: StrokeStyle(lineWidth: 4, lineCap: .round))
                .rotationEffect(.degrees(135))
            Circle().trim(from: from * 0.75, to: to * 0.75).stroke(tint, style: StrokeStyle(lineWidth: 4, lineCap: .round))
                .rotationEffect(.degrees(135))
                .shadow(color: tint.opacity(0.5), radius: 3)
            Circle().fill(LinearGradient(colors: [Color(white: 0.30), Color(white: 0.16)], startPoint: .top, endPoint: .bottom))
                .padding(7)
            Capsule().fill(Color.white.opacity(0.9)).frame(width: 2, height: size * 0.22)
                .offset(y: -size * 0.2)
                .rotationEffect(.degrees(-135 + 270 * value))
        }
        .frame(width: size, height: size)
        .layoutBarrier()
        .contentShape(Circle())
        .gesture(DragGesture(minimumDistance: 1)
            .onChanged { g in
                if start == nil { start = value }
                onChange(max(0, min(1, (start ?? value) - Double(g.translation.height) / 160)))
            }
            .onEnded { _ in start = nil })
        .onTapGesture(count: 2) { onChange(resetValue) }
    }
}

struct MuteButton: View {
    var on: Bool
    var action: () -> Void
    var body: some View {
        Button(action: action) {
            Text("M").font(.system(size: 11, weight: .bold, design: .rounded))
                .frame(width: 44, height: 20)
                .foregroundStyle(on ? Color.white : Theme.text2)
                .background(Capsule().fill(on ? Theme.mute : Color.white.opacity(0.07)))
                .shadow(color: on ? Theme.mute.opacity(0.6) : .clear, radius: 5)
        }
        .buttonStyle(.plain)
        .help("Mute in this mix")
    }
}

/// Capsule segmented selector.
struct Segments: View {
    let items: [String]
    @Binding var selection: Int
    var tint: Color = .accentColor
    var body: some View {
        HStack(spacing: 2) {
            ForEach(items.indices, id: \.self) { i in
                Button { withAnimation(.easeOut(duration: 0.15)) { selection = i } } label: {
                    Text(items[i]).font(.system(size: 12, weight: .semibold))
                        .padding(.horizontal, 14).padding(.vertical, 6)
                        .foregroundStyle(selection == i ? Color.white : Theme.text2)
                        .background(Capsule().fill(selection == i ? tint : Color.clear))
                }
                .buttonStyle(.plain)
            }
        }
        .padding(3)
        .background(Capsule().fill(Color.white.opacity(0.06)))
    }
}

/// A small "?" button that shows an explanation in a popover.
struct HelpButton: View {
    let title: String
    let text: String
    @State private var shown = false
    var body: some View {
        Button { shown.toggle() } label: {
            Image(systemName: "questionmark.circle").font(.system(size: 13))
                .foregroundStyle(Theme.text2)
        }
        .buttonStyle(.plain)
        .help(title)
        .popover(isPresented: $shown, arrowEdge: .bottom) {
            VStack(alignment: .leading, spacing: 8) {
                Text(title).font(.system(size: 13, weight: .semibold))
                Text(text).font(.system(size: 12)).fixedSize(horizontal: false, vertical: true)
            }
            .padding(14).frame(width: 300)
        }
    }
}

/// Pill-style menu for header settings.
struct PillMenu<T: Hashable>: View {
    let title: String
    let options: [T]
    let label: (T) -> String
    let selection: T
    let onSelect: (T) -> Void
    var body: some View {
        Menu {
            // An inline picker gives the menu items a checkmark on the current value.
            Picker(title, selection: Binding(get: { selection }, set: { onSelect($0) })) {
                ForEach(options, id: \.self) { o in Text(label(o)).tag(o) }
            }
            .pickerStyle(.inline)
            .labelsHidden()
        } label: {
            // One concatenated Text: a borderless-button menu on macOS shows only the first view
            // of a label, which hid the current value.
            (Text(title + "  ").foregroundColor(Theme.text2) + Text(label(selection)).fontWeight(.semibold))
                .font(.system(size: 12))
        }
        .menuStyle(.borderlessButton)
        .fixedSize()
        .padding(.horizontal, 12).padding(.vertical, 6)
        .background(Capsule().fill(Color.white.opacity(0.06)))
    }
}

// MARK: - Meters

/// Vertical peak meter with a peak-hold line. Green / amber / red zones.
/// It uses the fader's taper and travel (the knob's centre line), so a level on the meter sits
/// right next to the same dB mark on the fader beside it.
struct Meter: View {
    var level: Double                 // linear peak
    var hold: Double = 0              // linear peak-hold
    var width: CGFloat = 5
    var height: CGFloat = 170
    static let inset: CGFloat = 11    // = half the fader knob: where the fader's 0 and -inf lines are
    static func pos(_ lin: Double) -> Double { faderPos(linToDB(lin)) }
    var body: some View {
        // Drawn in a Canvas: a level change only repaints, it never re-runs layout.
        let p = Meter.pos(level), hp = Meter.pos(hold), holdLin = hold
        Canvas { ctx, size in
            let h = size.height - 2 * Meter.inset, w = size.width
            let track = Path(roundedRect: CGRect(x: 0, y: Meter.inset, width: w, height: h), cornerRadius: w / 2)
            ctx.fill(track, with: .color(.black.opacity(0.45)))
            if p > 0 {
                let grad = Gradient(stops: [.init(color: .green, location: 0), .init(color: .green, location: faderPos(-12)),
                                            .init(color: .yellow, location: faderPos(-3)), .init(color: .red, location: 1)])
                var c = ctx
                c.clip(to: Path(CGRect(x: 0, y: Meter.inset + h * (1 - p), width: w, height: h * p)))
                c.fill(track, with: .linearGradient(grad, startPoint: CGPoint(x: 0, y: Meter.inset + h), endPoint: CGPoint(x: 0, y: Meter.inset)))
            }
            if hp > 0.01 {
                let col: Color = holdLin >= 0.999 ? .red : holdLin >= dbToLin(-6) ? .yellow : .white
                ctx.fill(Path(CGRect(x: 0, y: Meter.inset + h * (1 - hp) - 1, width: w, height: 2)), with: .color(col))
            }
        }
        .frame(width: width, height: height)
        .layoutBarrier()
    }
}

/// dB marks for a meter column. Same positions as the Meter and as the fader's tick marks.
struct MeterScale: View {
    var height: CGFloat = 170
    private let marks: [Int] = [0, -6, -12, -24, -40, -60]
    var body: some View {
        ZStack(alignment: .bottomLeading) {
            ForEach(marks, id: \.self) { m in
                HStack(spacing: 1) {
                    Rectangle().fill(Color.white.opacity(0.3)).frame(width: 3, height: 1)
                    Text(m == 0 ? "0" : "\(-m)").font(.system(size: 7, design: .monospaced)).foregroundStyle(Theme.text2)
                }
                .frame(height: 8)
                .offset(y: -(Meter.inset + (height - 2 * Meter.inset) * faderPos(Double(m))) + 4)
            }
        }
        .frame(width: 14, height: height, alignment: .bottomLeading)
        .layoutBarrier()
    }
}

/// Meter bound to the MeterStore, so only it redraws on meter updates.
struct LiveMeter: View {
    @ObservedObject var store: MeterStore
    var index: Int                    // 0..15 = sources, 16/17 = output L/R
    var width: CGFloat = 5
    var body: some View { Meter(level: store.value(index), hold: store.hold[index], width: width) }
}

/// Max-peak readout; refreshes after 10 s without a higher peak, click to reset.
struct PeakReadout: View {
    @ObservedObject var store: MeterStore
    var indices: [Int]
    var body: some View {
        let v = indices.map { store.maxPeak[$0] }.max() ?? 0
        let db = linToDB(v)
        Text("pk " + dbText(db))
            .font(.system(size: 9, weight: .medium, design: .monospaced))
            .foregroundStyle(v >= 0.999 ? Color.red : db >= -6 ? Color.yellow : Theme.text2)
            .lineLimit(1)
            .frame(width: 62, height: 12)          // fixed: a changing number must not re-run layout
            .onTapGesture { indices.forEach(store.resetPeak) }
            .help("Highest peak of the last 10 seconds in dBFS (0 dBFS = clipping). Refreshes on its own; click to reset.")
    }
}

struct SmallToggle: View {
    var label: String
    var on: Bool
    var tint: Color
    var width: CGFloat = 21
    var action: () -> Void
    var body: some View {
        Button(action: action) {
            Text(label).font(.system(size: 10, weight: .bold, design: .rounded))
                .frame(width: width, height: 19)
                .foregroundStyle(on ? Color.black : Theme.text2)
                .background(RoundedRectangle(cornerRadius: 5, style: .continuous).fill(on ? tint : Color.white.opacity(0.07)))
                .shadow(color: on ? tint.opacity(0.6) : .clear, radius: 4)
        }
        .buttonStyle(.plain)
    }
}

// MARK: - Strip

/// One channel strip. Takes its values, not the whole model, and is Equatable on them, so moving
/// one fader re-renders one strip instead of all sixteen (that made fader drags lag and step).
struct StripView: View, Equatable {
    let model: MixerModel                 // for actions only; not observed
    let source: Int
    let s: Strip
    let fxSend: Double
    let anySolo: Bool

    static func == (a: StripView, b: StripView) -> Bool {
        a.source == b.source && a.s == b.s && a.fxSend == b.fxSend && a.anySolo == b.anySolo
    }

    var isInput: Bool { source < 8 }
    var name: String { isInput ? "IN \(source + 1)" : "DAW \(source - 7)" }
    var tint: Color { isInput ? Theme.input : Theme.daw }

    var body: some View {
        let silenced = s.mute || (anySolo && !s.solo)
        VStack(spacing: 8) {
            VStack(spacing: 1) {
                HStack(spacing: 5) {
                    Circle().fill(tint).frame(width: 6, height: 6)
                    Text(name).font(.system(size: 11, weight: .bold, design: .rounded)).lineLimit(1).fixedSize()
                }
                // Inputs 7/8 carry S/PDIF in on the S/PDIF clock. Every strip keeps the line so they align.
                Text(source == 6 || source == 7 ? "/ SPDIF" : " ")
                    .font(.system(size: 8, weight: .semibold)).foregroundStyle(Theme.text2).fixedSize()
            }
            Knob(value: (s.pan + 1) / 2, tint: tint, bipolar: true, resetValue: 0.5) { v in
                model.setPan(abs(v - 0.5) < 0.02 ? 0 : v * 2 - 1, source: source)
            }
            .help("Pan. Double-click to centre.")
            Text(s.pan == 0 ? "C" : s.pan < 0 ? "L\(Int((-s.pan * 100).rounded()))" : "R\(Int((s.pan * 100).rounded()))")
                .font(.system(size: 10, design: .monospaced)).foregroundStyle(Theme.text2)
            HStack(spacing: 0) {
                MeterScale()
                LiveMeter(store: model.meterStore, index: source)
                Fader(db: s.db, tint: tint, dimmed: silenced) { model.setLevel($0, source: source) }
            }
            PeakReadout(store: model.meterStore, indices: [source])
            Text(dbText(s.db) + " dB").font(.system(size: 11, weight: .medium, design: .monospaced))
                .foregroundStyle(silenced ? Theme.text2 : .white).lineLimit(1).fixedSize()
                .help("Fader gain in dB (0 dB = unchanged)")
            HStack(spacing: 4) {
                SmallToggle(label: "S", on: s.solo, tint: .yellow) { model.toggleSolo(source) }.help("Solo in this mix")
                SmallToggle(label: "M", on: s.mute, tint: Theme.mute) { model.toggleMute(source) }.help("Mute in this mix")
            }
            Divider().overlay(Theme.cardStroke)
            Knob(value: faderPos(fxSend), tint: Theme.fx, size: 28) { v in
                model.setFxSend(faderDB(v), source: source)
            }
            .help("FX send. Double-click for off.")
            Text("FX \(dbText(fxSend)) dB").font(.system(size: 9, design: .monospaced)).foregroundStyle(Theme.text2)
                .lineLimit(1).fixedSize()
        }
        .padding(.vertical, 10)
        .frame(width: 72)
        .background(RoundedRectangle(cornerRadius: 12, style: .continuous)
            .fill(LinearGradient(colors: [Color.white.opacity(0.07), Color.white.opacity(0.03)], startPoint: .top, endPoint: .bottom)))
        .overlay(RoundedRectangle(cornerRadius: 12, style: .continuous).stroke(Theme.cardStroke, lineWidth: 1))
        .layoutBarrier()
    }
}

/// Two neighbouring strips with a stereo-link button underneath them.
struct StripPair: View {
    @ObservedObject var model: MixerModel
    let first: Int
    var tint: Color
    var body: some View {
        let linked = model.isLinked(first)
        VStack(spacing: 6) {
            HStack(alignment: .top, spacing: 6) {
                strip(first)
                strip(first + 1)
            }
            .padding(linked ? 3 : 0)
            .background(RoundedRectangle(cornerRadius: 14, style: .continuous).stroke(linked ? tint.opacity(0.7) : .clear, lineWidth: 1.5))
            Button { model.toggleLink(first / 2) } label: {
                HStack(spacing: 4) {
                    Image(systemName: linked ? "link" : "link.badge.plus")
                    Text(linked ? "Stereo" : "Link")
                }
                .font(.system(size: 10, weight: .semibold))
                .foregroundStyle(linked ? Color.black : Theme.text2)
                .padding(.horizontal, 10).padding(.vertical, 3)
                .background(Capsule().fill(linked ? tint : Color.white.opacity(0.06)))
            }
            .buttonStyle(.plain)
            .help(linked ? "Unlink (pans return to centre)" : "Link as a stereo pair: pans hard L/R, level, mute and solo move together")
        }
    }

    private func strip(_ i: Int) -> some View {
        StripView(model: model, source: i, s: model.mix.strips[i], fxSend: model.fxSend[i], anySolo: model.anySolo).equatable()
    }
}

/// Which unit each number is in: meters and peaks are dBFS (0 = digital full scale, the clipping
/// point), faders, sends and returns are dB of gain (0 = the signal passes unchanged).
struct UnitsLegend: View {
    var body: some View {
        Text("meters dBFS · faders dB").font(.system(size: 9, weight: .medium)).foregroundStyle(Theme.text2)
            .help("Meters and peak readouts are in dBFS: 0 dBFS is digital full scale, where the signal clips. "
                  + "Faders, FX sends and returns are in dB of gain: 0 dB passes the signal unchanged, −6 dB halves it.")
    }
}

struct StripRow: View {
    @ObservedObject var model: MixerModel
    let title: String
    let sources: Range<Int>
    let tint: Color
    var body: some View {
        Card(padding: 12) {
            VStack(alignment: .leading, spacing: 10) {
                HStack(spacing: 8) {
                    RoundedRectangle(cornerRadius: 2).fill(tint).frame(width: 3, height: 12)
                    Text(title.uppercased()).font(.system(size: 11, weight: .semibold)).kerning(0.8).foregroundStyle(Theme.text2)
                    Spacer()
                    UnitsLegend()
                    if sources.lowerBound < 8 { groupButtons(0..<8) }
                    if sources.upperBound > 8 { groupButtons(8..<16) }
                }
                HStack(alignment: .top, spacing: 8) {
                    ForEach(Array(stride(from: sources.lowerBound, to: sources.upperBound, by: 2)), id: \.self) { f in
                        StripPair(model: model, first: f, tint: f < 8 ? Theme.input : Theme.daw)
                    }
                }
            }
        }
    }

    private func groupButtons(_ g: Range<Int>) -> some View {
        HStack(spacing: 4) {
            Text(g.lowerBound == 0 ? "INPUTS" : "DAW").font(.system(size: 9, weight: .semibold)).foregroundStyle(Theme.text2)
            SmallToggle(label: "Mute all", on: model.groupMuted(g), tint: Theme.mute, width: 58) { model.toggleGroupMute(g) }
        }
    }
}

// MARK: - Master

struct MasterPanel: View {
    @ObservedObject var model: MixerModel
    var body: some View {
        let m = model.mix.master
        Card {
            VStack(spacing: 10) {
                HStack(spacing: 6) {
                    RoundedRectangle(cornerRadius: 2).fill(Color.white).frame(width: 3, height: 12)
                    Text("MASTER \(pairName(model.pair).uppercased())").font(.system(size: 11, weight: .semibold)).kerning(0.8)
                        .foregroundStyle(Theme.text2)
                    Spacer()
                }
                HStack(alignment: .top, spacing: 16) {
                    VStack(spacing: 4) {
                        Knob(value: (m.balance + 1) / 2, tint: .white, bipolar: true, size: 40, resetValue: 0.5) { v in
                            model.setMaster { $0.balance = abs(v - 0.5) < 0.02 ? 0 : v * 2 - 1 }
                        }
                        Text("BALANCE").font(.system(size: 9, weight: .semibold)).foregroundStyle(Theme.text2)
                        Knob(value: m.width, tint: .white, size: 40, resetValue: 1) { v in
                            model.setMaster { $0.width = v }
                        }
                        .help("Stereo width: 100% = as panned, 0% = mono. Double-click for 100%.")
                        .padding(.top, 6)
                        Text(String(format: "WIDTH %d%%", Int((m.width * 100).rounded()))).font(.system(size: 9, weight: .semibold))
                            .foregroundStyle(Theme.text2).lineLimit(1).fixedSize()
                        HStack(spacing: 4) {
                            SmallToggle(label: "L", on: m.muteL, tint: Theme.mute) { model.setMaster { $0.muteL.toggle() } }
                            SmallToggle(label: "R", on: m.muteR, tint: Theme.mute) { model.setMaster { $0.muteR.toggle() } }
                        }
                        .padding(.top, 6)
                        .help("Mute left / right output")
                        SmallToggle(label: "SWAP", on: m.swap, tint: .white, width: 46) { model.setMaster { $0.swap.toggle() } }
                            .help("Swap left and right")
                        if model.anySolo {
                            SmallToggle(label: "SOLO", on: true, tint: .yellow, width: 46) { model.clearSolo() }
                                .help("Clear all solos in this mix")
                        }
                    }
                    VStack(spacing: 6) {
                        HStack(spacing: 3) {
                            MeterScale()
                            LiveMeter(store: model.meterStore, index: 16, width: 6)
                            LiveMeter(store: model.meterStore, index: 17, width: 6)
                            Fader(db: m.db, tint: .white) { v in model.setMaster { $0.db = v } }
                        }
                        Text(dbText(m.db) + " dB").font(.system(size: 11, weight: .medium, design: .monospaced))
                            .help("Master gain in dB (0 dB = unchanged)")
                        PeakReadout(store: model.meterStore, indices: [16, 17])
                    }
                }
                Text("Meters in dBFS. The output meter is estimated from the source levels.")
                    .font(.system(size: 9)).foregroundStyle(Theme.text2).fixedSize(horizontal: false, vertical: true)
            }
            .frame(width: 196)
        }
    }
}

// MARK: - FX panel

struct FXPanel: View {
    @ObservedObject var model: MixerModel

    private func knob(_ title: String, _ v: Double, _ set: @escaping (Double) -> Void) -> some View {
        VStack(spacing: 6) {
            Knob(value: v / 127, tint: Theme.fx, size: 46) { set($0 * 127) }
            Text(title).font(.system(size: 10, weight: .semibold)).foregroundStyle(Theme.text2)
            Text("\(Int(v))").font(.system(size: 10, design: .monospaced))
        }
        .frame(maxWidth: .infinity)
    }

    var body: some View {
        Card {
            VStack(alignment: .leading, spacing: 14) {
                HStack(spacing: 6) {
                    RoundedRectangle(cornerRadius: 2).fill(Theme.fx).frame(width: 3, height: 12)
                    Text("EFFECTS").font(.system(size: 11, weight: .semibold)).kerning(0.8).foregroundStyle(Theme.text2)
                }
                LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6), count: 4), spacing: 6) {
                    ForEach(fxPrograms.indices, id: \.self) { i in
                        Button { model.fxProgram = i; model.pushFx() } label: {
                            Text(fxPrograms[i]).font(.system(size: 11, weight: .semibold))
                                .frame(maxWidth: .infinity).padding(.vertical, 7)
                                .foregroundStyle(model.fxProgram == i ? Color.black : .white)
                                .background(RoundedRectangle(cornerRadius: 8, style: .continuous)
                                    .fill(model.fxProgram == i ? Theme.fx : Color.white.opacity(0.06)))
                        }
                        .buttonStyle(.plain)
                    }
                }
                HStack {
                    knob("VOLUME", model.fxVolume) { model.fxVolume = $0; model.pushFx() }
                    knob("DURATION", model.fxDuration) { model.fxDuration = $0; model.pushFx() }
                    knob("FEEDBACK", model.fxFeedback) { model.fxFeedback = $0; model.pushFx() }
                }
                Divider().overlay(Theme.cardStroke)
                if model.pair < 2 {
                    VStack(alignment: .leading, spacing: 6) {
                        HStack {
                            Text("Return to \(pairName(model.pair))").font(.system(size: 12, weight: .medium))
                            Spacer()
                            Text(dbText(model.fxReturnDB(pair: model.pair)) + " dB").font(.system(size: 11, design: .monospaced))
                                .foregroundStyle(Theme.text2)
                        }
                        Slider(value: Binding(get: { faderPos(model.fxReturnDB(pair: model.pair)) },
                                              set: { model.setFxReturn(faderDB($0), pair: model.pair) }), in: 0...1)
                            .tint(Theme.fx)
                    }
                } else {
                    Text("The hardware has FX returns only on Out 1/2 and Out 3/4.")
                        .font(.system(size: 11)).foregroundStyle(Theme.text2)
                }
            }
            .frame(width: 300)
        }
    }
}

// MARK: - Presets

/// Preset menu: load from the shared library (the folder ftu-ctl's "mix save <name>" uses too),
/// save the current mixer under a name, delete, and import/export single files.
struct PresetMenu: View {
    @ObservedObject var model: MixerModel
    @State private var askName = false
    @State private var name = ""
    @State private var confirmDelete: String?

    private var title: String {
        guard let p = model.currentPreset else { return "None" }
        return model.presetModified ? "\(p) (edited)" : p
    }

    var body: some View {
        Menu {
            if model.presetNames.isEmpty {
                Text("No saved presets")
            } else {
                ForEach(model.presetNames, id: \.self) { n in
                    Button(n) { model.loadPreset(named: n) }
                }
            }
            Divider()
            Button("Save…") { name = model.currentPreset ?? ""; askName = true }
            if let p = model.currentPreset, model.presetNames.contains(p) {
                Button("Update “\(p)”") { model.savePreset(named: p) }
            }
            if !model.presetNames.isEmpty {
                Menu("Delete") {
                    ForEach(model.presetNames, id: \.self) { n in Button(n) { confirmDelete = n } }
                }
            }
            Divider()
            Button("Import from File…") { importFile() }
            Button("Export to File…") { exportFile() }
            Button("Show Presets Folder") { showFolder() }
        } label: {
            (Text("Preset  ").foregroundColor(Theme.text2) + Text(title).fontWeight(.semibold))
                .font(.system(size: 12))
        }
        .menuStyle(.borderlessButton)
        .fixedSize()
        .padding(.horizontal, 12).padding(.vertical, 6)
        .background(Capsule().fill(Color.white.opacity(0.06)))
        .onAppear { model.refreshPresets() }
        .alert("Save preset", isPresented: $askName) {
            TextField("Name", text: $name)
            Button("Save") { model.savePreset(named: name) }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Saves the mix of all outputs, the effects, and the pan, link and master settings. An existing preset with the same name is replaced.")
        }
        .confirmationDialog("Delete “\(confirmDelete ?? "")”?", isPresented: Binding(get: { confirmDelete != nil }, set: { if !$0 { confirmDelete = nil } })) {
            Button("Move to Trash", role: .destructive) { if let n = confirmDelete { model.deletePreset(named: n) } }
        }
    }

    private func importFile() {
        let p = NSOpenPanel()
        p.allowedContentTypes = []
        p.allowsOtherFileTypes = true
        p.canChooseDirectories = false
        p.message = "Choose a mixer preset (.ftupreset, or a file saved with ftu-ctl mix save)"
        if p.runModal() == .OK, let url = p.url { model.importPreset(from: url) }
    }

    private func exportFile() {
        let p = NSSavePanel()
        p.nameFieldStringValue = (model.currentPreset ?? "Mixer") + "." + kPresetExt
        p.allowsOtherFileTypes = true
        if p.runModal() == .OK, let url = p.url { model.exportPreset(to: url) }
    }

    private func showFolder() {
        try? FileManager.default.createDirectory(at: PresetLibrary.folder, withIntermediateDirectories: true)
        NSWorkspace.shared.open(PresetLibrary.folder)
    }
}

// MARK: - Window

struct ContentView: View {
    @StateObject var model = MixerModel()

    private var statusText: String {
        if model.connected {
            let fw = model.firmware.map { " · firmware \($0)" } ?? ""
            return String(format: "Connected · output latency %.1f ms", model.latencyMs) + fw
        }
        switch model.releasedSeconds {
        case nil: return "Driver not loaded. Is it installed?"
        case let s? where s > 0: return "In use by the test tool (ftu-loopback). It comes back when the test ends."
        default: return "Interface not found. Is it connected and powered on?"
        }
    }

    private var rows: some View {
        VStack(alignment: .leading, spacing: 14) {
            StripRow(model: model, title: "Hardware inputs · direct monitoring", sources: 0..<8, tint: Theme.input)
            StripRow(model: model, title: "Software returns · DAW / system playback", sources: 8..<16, tint: Theme.daw)
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            // header
            HStack(spacing: 12) {
                Circle().fill(model.connected ? Color.green : Theme.mute).frame(width: 9, height: 9)
                    .shadow(color: model.connected ? .green : Theme.mute, radius: 4)
                VStack(alignment: .leading, spacing: 1) {
                    Text("Fast Track Ultra 8R").font(.system(size: 17, weight: .bold, design: .rounded))
                    Text(statusText)
                        .font(.system(size: 11)).foregroundStyle(Theme.text2)
                }
                Spacer()
                HStack(spacing: 4) {
                    PillMenu(title: "Clock", options: [0, 1], label: { $0 == 1 ? "S/PDIF" : "Internal" },
                             selection: model.clockSource) { model.setClock($0) }
                    if model.clockSource == 1 {
                        Circle().fill(model.spdifLocked ? Color.green : Color.red).frame(width: 7, height: 7)
                            .help(model.spdifLocked ? "S/PDIF input locked" : "No S/PDIF signal: running at 48 kHz")
                    }
                    HelpButton(title: "Clock source", text: """
                        Internal: the interface makes its own clock, and you pick the sample rate.

                        S/PDIF: the interface follows the digital input on the breakout cable, \
                        and the sample rate follows that input. The S/PDIF input is then recorded \
                        on inputs 7/8 instead of the analog jacks 7/8. With no signal it runs at 48 kHz \
                        (red dot).

                        S/PDIF out always carries outputs 7/8. Don't loop S/PDIF out back into \
                        S/PDIF in while on the S/PDIF clock: the interface would follow its own \
                        clock and the audio drops out.
                        """)
                }
                PillMenu(title: "Rate", options: model.clockSource == 1 ? [model.sampleRate] : [44100.0, 48000.0, 88200.0, 96000.0],
                         label: { String(format: "%.1f kHz", $0 / 1000) }, selection: model.sampleRate) { model.setRate($0) }
                HStack(spacing: 4) {
                    Toggle("Always-on meters", isOn: $model.keepAlive).toggleStyle(.switch).controlSize(.mini)
                        .font(.system(size: 12))
                    HelpButton(title: "Always-on meters", text: """
                        The meters only move while the audio stream runs, and the stream normally \
                        runs only while some app plays or records through the interface.

                        When this is on, FTU Mixer starts the stream itself (it plays silence) for as \
                        long as its window is open, so the meters work even when nothing else uses \
                        the interface.

                        The interface may click when the stream starts and stops, and it keeps the \
                        USB stream busy while the window is open. Leave it off unless you need meters \
                        with no other audio app running.
                        """)
                }
                PillMenu(title: "USB buffer", options: Array(4...12), label: { "\($0) ms" },
                         selection: model.usbBufferMs) { model.setUsbBuffer($0) }
            }
            .disabled(!model.connected)

            HStack {
                Text("MIX FOR").font(.system(size: 11, weight: .semibold)).kerning(0.8).foregroundStyle(Theme.text2)
                Segments(items: (0..<4).map(pairName), selection: $model.pair)
                Spacer()
                HStack(spacing: 4) {
                    Toggle("Mac volume on Out 1/2", isOn: Binding(get: { model.useSystemVolume },
                                                                   set: { model.setUseSystemVolume($0) }))
                        .toggleStyle(.switch).controlSize(.mini).font(.system(size: 12))
                    if model.useSystemVolume && model.systemVolumeSilent {
                        Image(systemName: "speaker.slash.fill").font(.system(size: 11)).foregroundStyle(.orange)
                            .help("The Mac volume for outputs 1/2 is muted or at zero, so nothing plays on them.")
                    }
                    HelpButton(title: "Mac volume on Out 1/2", text: """
                        On: the Mac's volume keys, menu bar slider and mute control outputs 1/2 \
                        whenever the interface is the Mac's main output.

                        That volume stays in effect when another device becomes the main output, \
                        and it also applies to DAWs playing on outputs 1/2. If it was left low or \
                        muted, a DAW sounds quiet or silent there (an orange icon shows when it is \
                        muted or at zero).

                        Off: outputs 1/2 always play at full level and the Mac volume is ignored. \
                        Its setting is kept for when you turn this back on.
                        """)
                }
                PresetMenu(model: model)
                Button("Reset to defaults") { model.resetDefaults() }
                    .buttonStyle(.plain).font(.system(size: 12, weight: .medium))
                    .padding(.horizontal, 12).padding(.vertical, 6)
                    .background(Capsule().stroke(Theme.cardStroke))
            }
            .disabled(!model.connected)

            // Adaptive: one row of 16 strips + effects when wide, two rows + effects when
            // medium, effects below when narrow. Anything that still doesn't fit scrolls.
            GeometryReader { g in
                ScrollView([.horizontal, .vertical]) {
                    Group {
                        if g.size.width >= 1900 {
                            HStack(alignment: .top, spacing: 14) {
                                StripRow(model: model, title: "Inputs · DAW returns", sources: 0..<16, tint: Theme.input)
                                MasterPanel(model: model)
                                FXPanel(model: model)
                            }
                        } else if g.size.width >= 1040 {
                            HStack(alignment: .top, spacing: 14) {
                                rows
                                VStack(alignment: .leading, spacing: 14) { MasterPanel(model: model); FXPanel(model: model) }
                            }
                        } else {
                            VStack(alignment: .leading, spacing: 14) {
                                rows
                                HStack(alignment: .top, spacing: 14) { MasterPanel(model: model); FXPanel(model: model) }
                            }
                        }
                    }
                    .frame(minWidth: g.size.width, alignment: .topLeading)
                }
            }
            .scrollIndicators(.automatic)
            .disabled(!model.connected)
            .opacity(model.connected ? 1 : 0.5)
        }
        .padding(18)
        .alert("Preset", isPresented: Binding(get: { model.presetError != nil }, set: { if !$0 { model.presetError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: { Text(model.presetError ?? "") }
        .frame(minWidth: 640, idealWidth: 1180, minHeight: 420, idealHeight: 860)
        .background(Theme.bg.ignoresSafeArea())
        .preferredColorScheme(.dark)
    }
}

@main
struct FTUMixerApp: App {
    init() { NSApplication.shared.setActivationPolicy(.regular) }
    var body: some Scene {
        WindowGroup("FTU Mixer") { ContentView() }
            .windowResizability(.contentMinSize)
            .defaultSize(width: 1180, height: 860)
            .commands {
                // About shows the full version, commit included (1.0.0+abc1234).
                CommandGroup(replacing: .appInfo) {
                    Button("About FTU Mixer") {
                        let full = Bundle.main.object(forInfoDictionaryKey: "OpenFTUVersion") as? String ?? "?"
                        NSApplication.shared.orderFrontStandardAboutPanel(options: [.applicationVersion: full, .version: ""])
                        NSApplication.shared.activate(ignoringOtherApps: true)
                    }
                }
            }
    }
}
