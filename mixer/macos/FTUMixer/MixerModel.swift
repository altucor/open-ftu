// App-side model. The hardware is an 8 x 16 matrix (8 outputs x [8 analog inputs + 8 DAW
// channels]). The app presents it like the original control panel: one stereo mix per output
// pair. Each source has level, pan, mute, solo and an optional stereo link with its neighbour;
// each mix has a master section (level, balance, width, L/R mute, swap). All of that is folded
// into the two matrix points (left output, right output) per source, so the hardware just sees
// matrix gains.
import CoreAudio
import Foundation
import SwiftUI
import AppKit

let kMute: Int = -32768          // 0x8000 in the driver's 1/256 dB units
let kMinDB: Double = -70         // fader bottom; below this the point is muted

func rawToDB(_ raw: Int) -> Double { raw <= kMute ? -.infinity : Double(raw) / 256.0 }
func dbToRaw(_ db: Double) -> Int { db <= kMinDB ? kMute : max(kMute + 1, min(0, Int((db * 256).rounded()))) }
func linToDB(_ g: Double) -> Double { g <= 0.000_001 ? -.infinity : 20 * log10(g) }
func dbToLin(_ db: Double) -> Double { db == -.infinity ? 0 : pow(10, db / 20) }

struct Strip: Codable, Equatable {
    var db: Double = -.infinity   // fader level
    var pan: Double = 0           // -1 left .. +1 right (balance law: centre = 0 dB on both sides)
    var mute = false
    var solo = false
}

struct Master: Codable, Equatable {
    var db: Double = 0
    var balance: Double = 0       // -1 .. +1
    var width: Double = 1         // 0 (mono) .. 1 (full stereo)
    var muteL = false
    var muteR = false
    var swap = false
}

/// Everything the app remembers per output pair.
struct Mix: Codable, Equatable {
    var strips: [Strip] = Array(repeating: Strip(), count: 16)
    var links: [Bool] = Array(repeating: false, count: 8)      // link k joins sources 2k and 2k+1
    var master = Master()
}

/// Meter levels live in their own object so 25 Hz meter updates redraw only the meters,
/// not every fader and knob in the window.
@MainActor
final class MeterStore: ObservableObject {
    @Published var levels: [Double] = Array(repeating: 0, count: 16)   // linear peak, decaying
    @Published var out: [Double] = [0, 0]                              // estimated, current pair
    // Peak hold, indices 0..15 sources, 16/17 output L/R. `hold` is the line on the meter
    // (held 1.5 s, then falls); `maxPeak` is the readout: it keeps the highest peak until clicked
    // or until 10 s pass without a higher one, then starts over from the current level.
    @Published var hold: [Double] = Array(repeating: 0, count: 18)
    @Published var maxPeak: [Double] = Array(repeating: 0, count: 18)
    private var holdAt: [Date] = Array(repeating: .distantPast, count: 18)
    private var maxPeakAt: [Date] = Array(repeating: .distantPast, count: 18)
    static let peakReadoutSeconds = 10.0

    func value(_ i: Int) -> Double { i < 16 ? levels[i] : out[i - 16] }

    func updateHolds() {
        let now = Date()
        var h = hold, mp = maxPeak
        for i in 0..<18 {
            let v = value(i)
            if v >= h[i] { h[i] = v; holdAt[i] = now }
            else if now.timeIntervalSince(holdAt[i]) > 1.5 { h[i] = max(v, h[i] * 0.9) }
            if v > mp[i] { mp[i] = v; maxPeakAt[i] = now }
            else if now.timeIntervalSince(maxPeakAt[i]) > Self.peakReadoutSeconds { mp[i] = v; maxPeakAt[i] = now }
        }
        if h != hold { hold = h }
        if mp != maxPeak { maxPeak = mp }
    }

    func resetPeak(_ i: Int) { maxPeak[i] = 0; hold[i] = 0 }
    func resetAllPeaks() { maxPeak = Array(repeating: 0, count: 18); hold = Array(repeating: 0, count: 18) }
}

/// The dictionary is built once and never mutated after it is handed to the send queue.
struct PlistBox: @unchecked Sendable { let value: NSDictionary }

let fxPrograms = ["Room 1", "Room 2", "Room 3", "Hall 1", "Hall 2", "Plate", "Delay", "Echo"]

@MainActor
final class MixerModel: ObservableObject {
    @Published var connected = false
    /// Why the device is missing: nil = driver not loaded, 0 = interface not found, >0 = a test
    /// tool has borrowed it for up to that many more seconds.
    @Published var releasedSeconds: Int? = 0
    @Published var presetNames: [String] = PresetLibrary.names()
    @Published var currentPreset: String?
    @Published var presetModified = false
    @Published var presetError: String?
    @Published var pair = 0                                  // output pair 0..3 (Out 1/2 .. 7/8)
    @Published var mixes: [Mix] = Array(repeating: Mix(), count: 4)
    @Published var fxSend: [Double] = Array(repeating: -.infinity, count: 16)
    @Published var fxReturn: [Double] = Array(repeating: -.infinity, count: 4)
    @Published var fxProgram = 0
    @Published var fxVolume = 100.0
    @Published var fxDuration = 64.0                         // 0..127 (hardware 0..0x7f00)
    @Published var fxFeedback = 64.0
    @Published var sampleRate = 48000.0
    @Published var usbBufferMs = 5
    @Published var useSystemVolume = true   // outs 1/2 follow the Mac volume
    @Published var systemVolumeSilent = false
    @Published var clockSource = 0          // 0 internal, 1 S/PDIF
    @Published var spdifLocked = false
    @Published var latencyMs = 0.0
    @Published var firmware: String?
    let meterStore = MeterStore()
    // Off by default: running our own stream makes the device start/stop streaming when the window
    // opens/closes, which is audible as a click. Meters still move whenever another app plays or records.
    @Published var keepAlive = UserDefaults.standard.bool(forKey: "keepAlive") {
        didSet { UserDefaults.standard.set(keepAlive, forKey: "keepAlive"); updateKeepAlive() }
    }

    private var dev: AudioObjectID?
    private var matrix: [[Int]] = Array(repeating: Array(repeating: kMute, count: 16), count: 8)
    private var listening = Set<AudioObjectID>()
    private let savedKey = "mixes.v2"
    private var haveSaved = false
    private var meterTimer: Timer?
    private var statusTimer: Timer?
    private var ioProc: AudioDeviceIOProcID?
    private var ioDev: AudioObjectID?
    // Outgoing changes are coalesced and sent off the main thread: each property set is a
    // round trip to the audio service plus USB requests, too slow to do per mouse event.
    private let sendQ = DispatchQueue(label: "ftu.mixer.send", qos: .userInteractive)
    private var pendingPoints: [Int: Int] = [:]      // (out-1)*16 + (src-1) -> raw
    private var pendingDict: [String: Any] = [:]
    private var inFlight = false
    private var lastSend = Date.distantPast

    var mix: Mix { mixes[pair] }

    init() {
        if let data = UserDefaults.standard.data(forKey: savedKey),
           let m = try? PresetCodec.decoder().decode([Mix].self, from: data), m.count == 4 { mixes = m; haveSaved = true }
        DeviceLink.listen(AudioObjectID(kAudioObjectSystemObject), [kAudioHardwarePropertyDevices]) { [weak self] in
            self?.connect()
        }
        connect()
        // While the device is away, check every second whether a test tool has it (the device
        // list listener brings it back when it reappears).
        statusTimer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, !self.connected else { return }
                self.releasedSeconds = DeviceLink.releaseSecondsLeft()
                if DeviceLink.findDevice() != nil { self.connect() }
            }
        }
        // .common modes: keep the meters running while a knob or fader is being dragged
        // (mouse tracking runs the run loop in a mode default-mode timers don't fire in).
        let t = Timer(timeInterval: 1.0 / 25, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                // No meter work while the window is hidden, minimised or fully covered.
                guard NSApplication.shared.occlusionState.contains(.visible) else { return }
                self?.pollMeters()
            }
        }
        RunLoop.main.add(t, forMode: .common)
        meterTimer = t
    }

    func connect() {
        dev = DeviceLink.findDevice()
        connected = dev != nil
        firmware = nil                      // read again from the (maybe different) unit
        updateKeepAlive()
        guard let dev else { releasedSeconds = DeviceLink.releaseSecondsLeft(); return }
        releasedSeconds = 0
        if !listening.contains(dev) {
            listening.insert(dev)
            // Our own edits echo back as 'fmix' changes; ignore them while we are sending.
            DeviceLink.listen(dev, [kPropMixer]) { [weak self] in
                guard let self, !self.inFlight, Date().timeIntervalSince(self.lastSend) > 0.5 else { return }
                self.refreshMixer()
            }
            DeviceLink.listenSystemVolume(dev) { [weak self] in self?.refreshSettings() }
            DeviceLink.listen(dev, [kPropUsbBuffer, kPropSysVolume, kPropClock, kPropClockStatus, kAudioDevicePropertyNominalSampleRate,
                                    kAudioDevicePropertySafetyOffset]) { [weak self] in self?.refreshSettings() }
        }
        refresh()
        if haveSaved { for p in 0..<4 { applyMix(p) } }        // app state is the authority once saved
    }

    /// Pulls the driver's state. On first run (nothing saved yet) the strips are derived from the
    /// hardware matrix; afterwards the app's own mix model wins.
    func refresh() { refreshMixer(); refreshSettings() }

    func refreshSettings() {
        guard let dev else { return }
        if let ms = DeviceLink.getPlist(dev, kPropUsbBuffer) as? Int { usbBufferMs = ms }
        if let c = DeviceLink.getPlist(dev, kPropClock) as? Int { clockSource = c }
        if let v = DeviceLink.getPlist(dev, kPropSysVolume) as? Int { useSystemVolume = v != 0 }
        systemVolumeSilent = DeviceLink.systemVolumeSilent(dev)
        if let s = DeviceLink.getPlist(dev, kPropClockStatus) as? [String: Any] { spdifLocked = s["locked"] as? Bool ?? false }
        sampleRate = DeviceLink.sampleRate(dev)
        if firmware == nil { firmware = DeviceLink.firmwareVersion(dev) }
        latencyMs = sampleRate > 0 ? Double(DeviceLink.outputLatencyFrames(dev)) / sampleRate * 1000 : 0
    }

    func refreshMixer() {
        guard let dev, let d = DeviceLink.getPlist(dev, kPropMixer) as? [String: Any] else { connected = false; return }
        connected = true
        if let m = d["matrix"] as? [[Int]], m.count == 8 { matrix = m }
        if let a = d["fx_send"] as? [Int], a.count == 16 { fxSend = a.map(rawToDB) }
        if let a = d["fx_return"] as? [Int], a.count == 4 { fxReturn = a.map(rawToDB) }
        if let v = d["fx_program"] as? Int { fxProgram = v }
        if let v = d["fx_volume"] as? Int { fxVolume = Double(v) }
        if let v = d["fx_duration"] as? Int { fxDuration = Double(v) / 256 }
        if let v = d["fx_feedback"] as? Int { fxFeedback = Double(v) }
        if !haveSaved {
            for p in 0..<4 { for s in 0..<16 { mixes[p].strips[s] = derive(l: matrix[2 * p][s], r: matrix[2 * p + 1][s]) } }
            haveSaved = true
            save()
        }
    }

    private func save() {
        if let data = try? PresetCodec.jsonEncoder.encode(mixes) { UserDefaults.standard.set(data, forKey: savedKey) }
    }

    // MARK: mix -> matrix

    /// Final (left, right) matrix values for one source in one mix.
    private func points(_ m: Mix, _ s: Int) -> (Int, Int) {
        let st = m.strips[s]
        let soloActive = m.strips.contains { $0.solo }
        if st.mute || st.db == -.infinity || (soloActive && !st.solo) { return (kMute, kMute) }
        let ms = m.master
        let g = dbToLin(st.db) * dbToLin(ms.db)
        let pan = max(-1, min(1, st.pan * ms.width))
        var l = g * min(1, 1 - pan), r = g * min(1, 1 + pan)
        l *= min(1, 1 - ms.balance); r *= min(1, 1 + ms.balance)
        if ms.swap { swap(&l, &r) }
        if ms.muteL { l = 0 }
        if ms.muteR { r = 0 }
        return (dbToRaw(linToDB(l)), dbToRaw(linToDB(r)))
    }

    private func derive(l: Int, r: Int) -> Strip {
        let gl = dbToLin(rawToDB(l)), gr = dbToLin(rawToDB(r))
        let g = max(gl, gr)
        if g == 0 { return Strip() }
        let pan = gl >= gr ? -(1 - gr / gl) : (1 - gl / gr)
        return Strip(db: linToDB(g), pan: pan)
    }

    /// Sends every changed point of mix p (no-ops are skipped).
    private func applyMix(_ p: Int) {
        for s in 0..<16 {
            let (l, r) = points(mixes[p], s)
            send(out: 2 * p + 1, src: s + 1, raw: l)
            send(out: 2 * p + 2, src: s + 1, raw: r)
        }
    }

    private func send(out: Int, src: Int, raw: Int) {
        guard dev != nil, matrix[out - 1][src - 1] != raw else { return }
        matrix[out - 1][src - 1] = raw
        pendingPoints[(out - 1) * 16 + (src - 1)] = raw
        flush()
    }

    /// Sends everything pending as one property set; while one is in flight, newer edits pile up
    /// (latest value wins) and go out together as soon as it returns.
    private func flush() {
        guard !inFlight, let dev, !(pendingPoints.isEmpty && pendingDict.isEmpty) else { return }
        var d = pendingDict
        if !pendingPoints.isEmpty {
            d["matrix_points"] = pendingPoints.map { [$0.key / 16 + 1, $0.key % 16 + 1, $0.value] }
        }
        pendingPoints.removeAll(); pendingDict.removeAll()
        inFlight = true
        let payload = PlistBox(value: d as NSDictionary)
        sendQ.async { [weak self] in
            DeviceLink.setPlist(dev, kPropMixer, payload.value)
            DispatchQueue.main.async {
                MainActor.assumeIsolated {
                    guard let self else { return }
                    self.inFlight = false
                    self.lastSend = Date()
                    self.flush()
                }
            }
        }
    }

    private var saveScheduled = false
    private func commit() {
        presetModified = true
        applyMix(pair)
        if !saveScheduled {                       // UserDefaults write at most every 0.5 s
            saveScheduled = true
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { MainActor.assumeIsolated { self.saveScheduled = false; self.save() } }
        }
    }

    // MARK: strip edits (linked partners follow level, mute and solo)

    func partner(_ s: Int) -> Int? { mix.links[s / 2] ? (s ^ 1) : nil }
    func isLinked(_ s: Int) -> Bool { mix.links[s / 2] }

    func setLevel(_ db: Double, source s: Int) {
        mixes[pair].strips[s].db = db
        if let o = partner(s) { mixes[pair].strips[o].db = db }
        commit()
    }
    func setPan(_ pan: Double, source s: Int) { mixes[pair].strips[s].pan = pan; commit() }
    func toggleMute(_ s: Int) {
        let v = !mix.strips[s].mute
        mixes[pair].strips[s].mute = v
        if let o = partner(s) { mixes[pair].strips[o].mute = v }
        commit()
    }
    func toggleSolo(_ s: Int) {
        let v = !mix.strips[s].solo
        mixes[pair].strips[s].solo = v
        if let o = partner(s) { mixes[pair].strips[o].solo = v }
        commit()
    }
    /// Linking pans the pair hard left/right and makes the right strip follow the left one.
    func toggleLink(_ k: Int) {
        let on = !mix.links[k]
        mixes[pair].links[k] = on
        if on {
            var a = mix.strips[2 * k], b = mix.strips[2 * k + 1]
            a.pan = -1; b.pan = 1; b.db = a.db; b.mute = a.mute; b.solo = a.solo
            mixes[pair].strips[2 * k] = a; mixes[pair].strips[2 * k + 1] = b
        } else {
            mixes[pair].strips[2 * k].pan = 0; mixes[pair].strips[2 * k + 1].pan = 0
        }
        commit()
    }

    // MARK: group buttons (a group = the 8 inputs or the 8 DAW returns)

    func groupMuted(_ g: Range<Int>) -> Bool { g.allSatisfy { mix.strips[$0].mute } }
    func toggleGroupMute(_ g: Range<Int>) {
        let v = !groupMuted(g)
        for s in g { mixes[pair].strips[s].mute = v }
        commit()
    }
    var anySolo: Bool { mix.strips.contains { $0.solo } }
    func clearSolo() { for s in 0..<16 { mixes[pair].strips[s].solo = false }; commit() }

    // MARK: master

    func setMaster(_ f: (inout Master) -> Void) { f(&mixes[pair].master); commit() }

    // MARK: FX and device settings

    func setFxSend(_ db: Double, source: Int) {
        fxSend[source] = db
        if let o = partner(source) { fxSend[o] = db }
        push(["fx_send": fxSend.map(dbToRaw)])
    }
    /// FX returns are per output channel: hardware channels 1..4 = Out 1..4, so only
    /// Out 1/2 and Out 3/4 have one. A pair's return sets both its channels.
    func fxReturnDB(pair p: Int) -> Double { p < 2 ? fxReturn[2 * p] : -.infinity }
    func setFxReturn(_ db: Double, pair p: Int) {
        guard p < 2 else { return }
        fxReturn[2 * p] = db; fxReturn[2 * p + 1] = db
        push(["fx_return": fxReturn.map(dbToRaw)])
    }
    func pushFx() {
        push(["fx_program": fxProgram, "fx_volume": Int(fxVolume), "fx_feedback": Int(fxFeedback),
              "fx_duration": min(0x7f00, Int(fxDuration * 256))])
    }
    private func push(_ d: [String: Any]) { presetModified = true; pendingDict.merge(d) { $1 }; flush() }

    func setUsbBuffer(_ ms: Int) { if let dev { DeviceLink.setPlist(dev, kPropUsbBuffer, NSNumber(value: ms)) } }
    func setUseSystemVolume(_ on: Bool) { if let dev { DeviceLink.setPlist(dev, kPropSysVolume, NSNumber(value: on ? 1 : 0)) } }
    func setClock(_ c: Int) { if let dev { DeviceLink.setPlist(dev, kPropClock, NSNumber(value: c)) } }
    func setRate(_ r: Double) { if let dev { DeviceLink.setSampleRate(dev, r) } }

    /// Original-driver default: DAW n -> output n, everything else off.
    func resetDefaults() {
        for p in 0..<4 {
            var m = Mix()
            m.strips[8 + 2 * p] = Strip(db: 0, pan: -1)
            m.strips[9 + 2 * p] = Strip(db: 0, pan: 1)
            m.links[4 + p] = true
            mixes[p] = m
            applyMix(p)
        }
        save()
        fxSend = Array(repeating: -.infinity, count: 16); fxReturn = Array(repeating: -.infinity, count: 4)
        push(["fx_send": fxSend.map(dbToRaw), "fx_return": fxReturn.map(dbToRaw)])
    }

    // MARK: presets (shared with ftu-ctl: same text format, same folder)

    /// The whole mixer as a preset: hardware state plus the app's strip layout.
    func presetState() -> PresetState {
        var hw = ftu_mix.defaults()
        hw.matrixRows = matrix
        hw.sends = fxSend.map(dbToRaw)
        hw.returns = fxReturn.map(dbToRaw)
        hw.fx_program = UInt8(clamping: fxProgram)
        hw.fx_volume = UInt8(clamping: Int(fxVolume))
        hw.fx_feedback = UInt8(clamping: Int(fxFeedback))
        hw.fx_duration = Int16(clamping: min(0x7f00, Int(fxDuration * 256)))
        return PresetState(hw: hw, mixes: mixes)
    }

    func apply(_ st: PresetState) {
        let rows = st.hw.matrixRows
        for p in 0..<4 {
            // Use the saved layout only if it still produces this matrix; else derive it.
            if let m = st.mixes?[p], (0..<16).allSatisfy({ s in let (l, r) = points(m, s); return l == rows[2 * p][s] && r == rows[2 * p + 1][s] }) {
                mixes[p] = m
            } else {
                var m = Mix()
                for s in 0..<16 { m.strips[s] = derive(l: rows[2 * p][s], r: rows[2 * p + 1][s]) }
                mixes[p] = m
            }
        }
        for o in 0..<8 { for s in 0..<16 { send(out: o + 1, src: s + 1, raw: rows[o][s]) } }   // exactly the preset
        fxSend = st.hw.sends.map(rawToDB)
        fxReturn = st.hw.returns.map(rawToDB)
        fxProgram = Int(st.hw.fx_program)
        fxVolume = Double(st.hw.fx_volume)
        fxFeedback = Double(st.hw.fx_feedback)
        fxDuration = Double(st.hw.fx_duration) / 256
        push(["fx_send": fxSend.map(dbToRaw), "fx_return": fxReturn.map(dbToRaw)])
        pushFx()
        save()
    }

    func refreshPresets() { presetNames = PresetLibrary.names() }

    func savePreset(named raw: String) {
        let name = PresetLibrary.cleanName(raw)
        guard !name.isEmpty else { return }
        exportPreset(to: PresetLibrary.url(name))
        if presetError == nil { currentPreset = name; presetModified = false }
        refreshPresets()
    }

    func loadPreset(named name: String) {
        importPreset(from: PresetLibrary.url(name))
        if presetError == nil { currentPreset = name; presetModified = false }
    }

    func exportPreset(to url: URL) {
        do { try PresetLibrary.write(try PresetCodec.encode(presetState()), to: url); presetError = nil }
        catch { presetError = "Could not save the preset: \(error.localizedDescription)" }
    }

    func importPreset(from url: URL) {
        do {
            let text = try String(contentsOf: url, encoding: .utf8)
            apply(try PresetCodec.decode(text, over: presetState().hw))
            presetError = nil
            currentPreset = url.deletingPathExtension().lastPathComponent
            presetModified = false
        } catch { presetError = "Could not load \(url.lastPathComponent): \(error.localizedDescription)" }
    }

    func deletePreset(named name: String) {
        do { try PresetLibrary.delete(name); presetError = nil } catch { presetError = error.localizedDescription }
        if currentPreset == name { currentPreset = nil }
        refreshPresets()
    }

    // MARK: meters

    private func pollMeters() {
        let ms = meterStore
        // (The driver skips the inputs' settling time after a stream start, so no hold-off here.)
        guard let dev, let a = DeviceLink.getPlist(dev, kPropMeters) as? [Double], a.count == 16 else {
            if ms.levels.contains(where: { $0 > 0.0005 }) || ms.out.contains(where: { $0 > 0.0005 }) {
                ms.levels = ms.levels.map { $0 * 0.8 }; ms.out = ms.out.map { $0 * 0.8 }
            }
            ms.updateHolds()
            return
        }
        ms.levels = zip(ms.levels, a).map { max($1, $0 * 0.8) }   // fast attack, ~200 ms fall
        // Output meter: estimated from source peaks and this mix's matrix gains (worst case sum).
        var o = [0.0, 0.0]
        for s in 0..<16 {
            o[0] += a[s] * dbToLin(rawToDB(matrix[2 * pair][s]))
            o[1] += a[s] * dbToLin(rawToDB(matrix[2 * pair + 1][s]))
        }
        ms.out = zip(ms.out, o).map { max(min($1, 1.5), $0 * 0.8) }
        ms.updateHolds()
    }

    /// While the window is open, a silent output IOProc keeps the USB stream running so the
    /// meters move even when no other app is playing or recording.
    private func updateKeepAlive() {
        if let p = ioProc, let d = ioDev, !(keepAlive && dev == d) {
            AudioDeviceStop(d, p); AudioDeviceDestroyIOProcID(d, p); ioProc = nil; ioDev = nil
        }
        guard keepAlive, ioProc == nil, let dev else { return }
        var id: AudioDeviceIOProcID?
        let st = AudioDeviceCreateIOProcIDWithBlock(&id, dev, nil) { _, _, _, out, _ in
            for b in UnsafeMutableAudioBufferListPointer(out) { if let d = b.mData { memset(d, 0, Int(b.mDataByteSize)) } }
        }
        if st == noErr, let id { AudioDeviceStart(dev, id); ioProc = id; ioDev = dev }
    }
}
