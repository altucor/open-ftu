// Talks to the FTUltra driver through Core Audio: finds the device, reads/writes the driver's
// custom properties ('fmix' mixer state, 'fusb' USB buffer) and standard ones (sample rate).
import CoreAudio
import Foundation

let kFTUDeviceUID = "FTUltra8R_UID" as CFString
let kPropMixer: AudioObjectPropertySelector = 0x666D_6978      // 'fmix'
let kPropUsbBuffer: AudioObjectPropertySelector = 0x6675_7362  // 'fusb'
let kPropClock: AudioObjectPropertySelector = 0x6663_6C6B      // 'fclk' 0 internal, 1 S/PDIF
let kPropClockStatus: AudioObjectPropertySelector = 0x6663_6C73 // 'fcls' { locked, rate }
let kPropMeters: AudioObjectPropertySelector = 0x666D_7472     // 'fmtr'

private func addr(_ sel: AudioObjectPropertySelector, _ scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal) -> AudioObjectPropertyAddress {
    AudioObjectPropertyAddress(mSelector: sel, mScope: scope, mElement: kAudioObjectPropertyElementMain)
}

let kPropRelease: AudioObjectPropertySelector = 0x6672_656C   // 'frel' (on the plug-in object)

/// The driver's bundle ID: the app's own ID with ".driver" in place of ".mixer".
let kDriverBundleID: String = {
    let id = Bundle.main.bundleIdentifier ?? "org.openftu.mixer"
    return (id.split(separator: ".").dropLast().joined(separator: ".")) + ".driver"
}()

enum DeviceLink {
    /// Seconds left on a release lease, i.e. while a test tool (ftu-loopback) has borrowed the USB
    /// device from the driver. 0 when not released, nil when the driver isn't loaded at all.
    static func releaseSecondsLeft() -> Int? {
        var a = addr(kAudioHardwarePropertyTranslateBundleIDToPlugIn)
        var bid = kDriverBundleID as CFString
        var plug = AudioObjectID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioObjectID>.size)
        let st = withUnsafePointer(to: &bid) { p in
            AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a,
                                       UInt32(MemoryLayout<CFString>.size), p, &size, &plug)
        }
        guard st == noErr, plug != kAudioObjectUnknown else { return nil }
        return (getPlist(plug, kPropRelease) as? Int) ?? 0
    }

    static func findDevice() -> AudioObjectID? {
        var a = addr(kAudioHardwarePropertyTranslateUIDToDevice)
        var uid = kFTUDeviceUID
        var dev = AudioObjectID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioObjectID>.size)
        let st = withUnsafePointer(to: &uid) { p in
            AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a,
                                       UInt32(MemoryLayout<CFString>.size), p, &size, &dev)
        }
        return (st == noErr && dev != kAudioObjectUnknown) ? dev : nil
    }

    static func getPlist(_ dev: AudioObjectID, _ sel: AudioObjectPropertySelector) -> Any? {
        var a = addr(sel)
        var size = UInt32(MemoryLayout<Unmanaged<CFPropertyList>?>.size)
        var value: Unmanaged<CFPropertyList>?
        let st = AudioObjectGetPropertyData(dev, &a, 0, nil, &size, &value)
        guard st == noErr, let v = value else { return nil }
        return v.takeRetainedValue()
    }

    @discardableResult
    static func setPlist(_ dev: AudioObjectID, _ sel: AudioObjectPropertySelector, _ obj: CFPropertyList) -> OSStatus {
        var a = addr(sel)
        var cf: CFPropertyList = obj
        return withUnsafePointer(to: &cf) { p in
            AudioObjectSetPropertyData(dev, &a, 0, nil, UInt32(MemoryLayout<CFPropertyList>.size), p)
        }
    }

    static func sampleRate(_ dev: AudioObjectID) -> Double {
        var a = addr(kAudioDevicePropertyNominalSampleRate)
        var r: Float64 = 0
        var size = UInt32(MemoryLayout<Float64>.size)
        AudioObjectGetPropertyData(dev, &a, 0, nil, &size, &r)
        return r
    }

    static func setSampleRate(_ dev: AudioObjectID, _ rate: Double) {
        var a = addr(kAudioDevicePropertyNominalSampleRate)
        var r = rate
        AudioObjectSetPropertyData(dev, &a, 0, nil, UInt32(MemoryLayout<Float64>.size), &r)
    }

    static func outputLatencyFrames(_ dev: AudioObjectID) -> UInt32 {
        var total: UInt32 = 0
        for sel in [kAudioDevicePropertyLatency, kAudioDevicePropertySafetyOffset] {
            var a = addr(sel, kAudioObjectPropertyScopeOutput)
            var v: UInt32 = 0
            var size = UInt32(MemoryLayout<UInt32>.size)
            if AudioObjectGetPropertyData(dev, &a, 0, nil, &size, &v) == noErr { total += v }
        }
        return total
    }

    /// Calls `handler` on the main queue whenever one of the selectors changes on `obj`.
    static func listen(_ obj: AudioObjectID, _ sels: [AudioObjectPropertySelector], _ handler: @escaping @MainActor () -> Void) {
        for sel in sels {
            var a = addr(sel)
            AudioObjectAddPropertyListenerBlock(obj, &a, DispatchQueue.main) { _, _ in MainActor.assumeIsolated { handler() } }   // delivered on main
        }
    }
}
