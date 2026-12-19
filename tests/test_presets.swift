// FTU Mixer presets: the Swift side of the shared preset format (run by ctest on macOS).
import Foundation

func check(_ c: Bool, _ what: String, line: Int = #line) { if !c { print("FAIL line \(line): \(what)"); exit(1) } }

@main
struct TestPresets {
    static func main() throws {
        var hw = ftu_mix.defaults()
        var rows = hw.matrixRows
        rows[0][0] = -6 * 256; rows[1][0] = -6 * 256
        hw.matrixRows = rows
        hw.fx_program = 3; hw.fx_volume = 90
        var mixes = Array(repeating: Mix(), count: 4)
        mixes[0].strips[0] = Strip(db: -6, pan: 0)
        mixes[0].master.width = 0.5
        let text = try PresetCodec.encode(PresetState(hw: hw, mixes: mixes))
        let back = try PresetCodec.decode(text)
        check(back.hw.matrixRows == hw.matrixRows, "back.hw.matrixRows == hw.matrixRows")
        check(back.hw.fx_program == 3 && back.hw.fx_volume == 90, "back.hw.fx_program == 3 && back.hw.fx_volume == 90")
        check(back.mixes?[0].master.width == 0.5, "back.mixes?[0].master.width == 0.5")
        check(back.mixes?[1].strips[3].db == -.infinity, "back.mixes?[1].strips[3].db == -.infinity")
        let partial = try PresetCodec.decode("fx_volume = 5\n")
        check(partial.mixes == nil && partial.hw.fx_volume == 5, "partial.mixes == nil && partial.hw.fx_volume == 5")
        do { _ = try PresetCodec.decode("bogus = 1\n"); check(false, "invalid preset accepted") } catch { print("bad preset ->", error.localizedDescription) }
        print("OK")
    }
}
