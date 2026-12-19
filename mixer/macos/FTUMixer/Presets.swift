// Mixer presets: the same text files ftu-ctl reads and writes ("mix save/load"), in the same
// shared folder, so a preset made in either one loads in the other.
//
// The hardware part (matrix, FX sends/returns, FX program and parameters) is written and parsed
// by the shared C codec (core/src/mixer.c). The app's own layout, which the matrix alone can't
// express (pan, stereo links, master section, mute/solo), goes in "#@ui" comment lines that
// ftu-ctl skips. When a preset has no such lines, or they don't match the matrix (it was edited
// by hand or by ftu-ctl), the strips are derived from the matrix instead.
import Foundation

let kPresetExt = "ftupreset"

/// What a preset holds, in app terms.
struct PresetState {
    var hw: ftu_mix
    var mixes: [Mix]?          // nil: derive the strips from hw.matrix
}

enum PresetError: LocalizedError {
    case invalid(line: Int32)
    case io(String)
    var errorDescription: String? {
        switch self {
        case .invalid(let l): return "This is not a valid mixer preset (problem at line \(l))."
        case .io(let s): return s
        }
    }
}

// MARK: ftu_mix <-> Swift arrays (C fixed arrays import as tuples)

extension ftu_mix {
    static func defaults() -> ftu_mix { var m = ftu_mix(); ftu_mix_defaults(&m); return m }

    var matrixRows: [[Int]] {
        get {
            var c = matrix
            return withUnsafeBytes(of: &c) { b in
                let v = b.bindMemory(to: Int16.self)
                return (0..<Int(FTU_MIX_OUTS)).map { o in (0..<Int(FTU_MIX_SRCS)).map { Int(v[o * Int(FTU_MIX_SRCS) + $0]) } }
            }
        }
        set {
            withUnsafeMutableBytes(of: &matrix) { b in
                let v = b.bindMemory(to: Int16.self)
                for o in 0..<Int(FTU_MIX_OUTS) { for s in 0..<Int(FTU_MIX_SRCS) { v[o * Int(FTU_MIX_SRCS) + s] = Int16(clamping: newValue[o][s]) } }
            }
        }
    }
    var sends: [Int] {
        get { var c = fx_send; return withUnsafeBytes(of: &c) { $0.bindMemory(to: Int16.self).map(Int.init) } }
        set { withUnsafeMutableBytes(of: &fx_send) { b in for (i, x) in newValue.enumerated() { b.bindMemory(to: Int16.self)[i] = Int16(clamping: x) } } }
    }
    var returns: [Int] {
        get { var c = fx_return; return withUnsafeBytes(of: &c) { $0.bindMemory(to: Int16.self).map(Int.init) } }
        set { withUnsafeMutableBytes(of: &fx_return) { b in for (i, x) in newValue.enumerated() { b.bindMemory(to: Int16.self)[i] = Int16(clamping: x) } } }
    }
}

// MARK: codec

enum PresetCodec {
    private static let uiTag = "#@ui "

    private static func encoder() -> JSONEncoder {
        let e = JSONEncoder()
        e.nonConformingFloatEncodingStrategy = .convertToString(positiveInfinity: "inf", negativeInfinity: "-inf", nan: "nan")
        e.outputFormatting = [.sortedKeys]
        return e
    }
    static func decoder() -> JSONDecoder {
        let d = JSONDecoder()
        d.nonConformingFloatDecodingStrategy = .convertFromString(positiveInfinity: "inf", negativeInfinity: "-inf", nan: "nan")
        return d
    }
    static var jsonEncoder: JSONEncoder { encoder() }

    static func encode(_ st: PresetState) throws -> String {
        var hw = st.hw
        // open_memstream gives the C writer a FILE* that collects into memory.
        var buf: UnsafeMutablePointer<CChar>?
        var len = 0
        guard let f = open_memstream(&buf, &len) else { throw PresetError.io("Out of memory.") }
        let r = ftu_mix_write_text(&hw, f)
        fclose(f)
        defer { free(buf) }
        guard r == 0, let buf else { throw PresetError.io("Could not write the preset.") }
        var text = String(cString: buf)
        if let mixes = st.mixes {
            text += "# FTU Mixer layout (pan, links, master); ftu-ctl ignores these lines\n"
            for (i, m) in mixes.enumerated() {
                let json = String(decoding: try encoder().encode(m), as: UTF8.self)
                text += "\(uiTag)mix\(i + 1) = \(json)\n"
            }
        }
        return text
    }

    /// Parses over the defaults, so a partial preset (ftu-ctl allows them) only changes what it names.
    static func decode(_ text: String, over base: ftu_mix = .defaults()) throws -> PresetState {
        var hw = base
        let line = text.withCString { ftu_mix_parse_text(&hw, $0) }
        if line != 0 { throw PresetError.invalid(line: line) }
        var mixes: [Mix?] = Array(repeating: nil, count: 4)
        for raw in text.split(whereSeparator: \.isNewline) {
            let l = raw.trimmingCharacters(in: .whitespaces)
            guard l.hasPrefix(uiTag), let eq = l.firstIndex(of: "=") else { continue }
            let key = l[l.index(l.startIndex, offsetBy: uiTag.count)..<eq].trimmingCharacters(in: .whitespaces)
            guard key.hasPrefix("mix"), let n = Int(key.dropFirst(3)), (1...4).contains(n) else { continue }
            let json = l[l.index(after: eq)...].trimmingCharacters(in: .whitespaces)
            if let m = try? decoder().decode(Mix.self, from: Data(json.utf8)),
               m.strips.count == 16, m.links.count == 8 { mixes[n - 1] = m }
        }
        return PresetState(hw: hw, mixes: mixes.allSatisfy { $0 != nil } ? mixes.map { $0! } : nil)
    }
}

// MARK: library folder (same one as ftu-ctl's "mix save <name>")

enum PresetLibrary {
    static var folder: URL {
        if let o = ProcessInfo.processInfo.environment["FTU_PRESET_DIR"], !o.isEmpty { return URL(fileURLWithPath: o) }
        return FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/open-ftu/Presets", isDirectory: true)
    }

    static func url(_ name: String) -> URL { folder.appendingPathComponent(name).appendingPathExtension(kPresetExt) }

    static func names() -> [String] {
        let files = (try? FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)) ?? []
        return files.filter { $0.pathExtension == kPresetExt }
            .map { $0.deletingPathExtension().lastPathComponent }
            .sorted { $0.localizedStandardCompare($1) == .orderedAscending }
    }

    /// Names must work as ftu-ctl arguments too: no path characters, no dots.
    static func cleanName(_ s: String) -> String {
        let bad = CharacterSet(charactersIn: "/\\:.")
        return s.components(separatedBy: bad).joined(separator: "-").trimmingCharacters(in: .whitespaces)
    }

    static func write(_ text: String, to url: URL) throws {
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try text.write(to: url, atomically: true, encoding: .utf8)
    }

    static func delete(_ name: String) throws { try FileManager.default.trashItem(at: url(name), resultingItemURL: nil) }
}
