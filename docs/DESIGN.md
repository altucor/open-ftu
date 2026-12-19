# Driver design and test plan

Status (2026-12-19): **working on hardware.** The Core Audio driver loads,
appears as "Fast Track Ultra 8R" (8 in / 8 out) and plays system audio as the default output.

What we learned on the hardware:
* Descriptors are in `hw-descriptors.txt`. The OUT EP is async, with feedback EP 0x82. We use implicit
  feedback from capture, like Linux.
* Cracks had three causes, all fixed:
  1. OUT packets weren't strictly sized from IN packets.
  2. The playback lead was 4 ms or less. libusb-darwin schedules a late transfer at now+4 frames,
     so the lead must stay well above that. The default is 8 ms.
  3. libusb's internal CFRunLoop thread ("org.libusb.device-hotplug") delivers completions at normal
     priority. It is now given real-time priority (13 ms worst-case stalls went down to about 2 ms).
* HAL plug-ins run in `Core-Audio-Driver-Service.helper`, not in coreaudiod. libusb USB access worked
  from there without sandbox changes.
* Every file in the installed bundle must be world-readable. Otherwise the plug-in is skipped
  silently.

## 1. Why a user-space HAL plug-in

| Option | Verdict |
|---|---|
| Patch/load the old kext | Impossible. It is x86_64-only (your Mac is arm64), built on IOAudioFamily, which no longer exists, and kexts need reduced security mode anyway. |
| **AudioServerPlugIn (HAL plug-in) + user-space USB** | **Chosen.** Ad-hoc signing is enough, it doesn't touch SIP or the security policy, and it installs or uninstalls by copying one folder. The device is vendor-class, so no Apple driver competes for the interfaces. |
| AudioDriverKit + USBDriverKit dext | Fallback. It is Apple's "proper" path, but it needs DriverKit entitlements tied to a USB vendor ID (Apple must grant `com.apple.developer.driverkit.transport.usb`) or SIP-off development mode (`systemextensionsctl developer on`). Only worth it if the plug-in can't get USB access from inside coreaudiod or can't hold latency. |

## 2. Architecture

```
 DAW / Core Audio clients
          │
    coreaudiod ── loads ── FTUltraDriver.driver  (driver/macos/FTUltraDriver.c)
                               │  HAL sample time == absolute capture frame index
                               │  ReadInput  ← capture ring (float, 16384 frames)
                               │  WriteMix   → playback ring
                               ▼
                        ftu_usb engine (usb/darwin, native IOKit, RT run-loop thread)
                               │  4 × 8-packet ISO IN on EP 0x81  (device = clock master)
                               │  4 × 8-packet ISO OUT on EP 0x01 (sizes mirror IN = implicit feedback,
                               │                                    never 0-byte packets)
                               │  UAC1 SET_CUR: rate on both EPs, matrix/FX on iface 0
                               ▼
                    Fast Track Ultra 8R (0763:2081)
```

* **Clock.** Each completed IN transfer stores `(total frames, mach_absolute_time)`.
  `GetZeroTimeStamp` returns the latest multiple of the 8192-frame period and extrapolates
  its host time with the nominal rate. The HAL then follows the device's real clock.
* **Latency/safety offset.** Device latency comes from the kext table (88–192 frames).
  The input safety offset is kext offset + 1 ms (one IN transfer). The output safety offset
  is kext offset + 4 ms (queued OUT transfers). At 48 kHz that is about 2 ms in and 5 ms out
  on top of the IO buffer. It can be tuned down once it's stable.
* **Mixer.** On open, the engine writes DAW *n* → Out *n* at 0 dB and mutes direct
  monitoring and FX sends, so playback is audible. Persisting user mixer settings and a small
  SwiftUI mixer app (talking to the plug-in through a custom property) is phase 2.
* **MIDI.** Interface 3 is left alone for Apple's class driver. Test whether it shows up in
  Audio MIDI Setup. If it doesn't, a CoreMIDI driver can reuse the same engine (phase 3).

### Known gaps in the prototype
* Hot-plug: the device is found by polling every 2 s; unplug isn't handled yet
  (unplug while running = coreaudiod log errors until restart).
* Sample-rate change while running isn't wired (stop IO, change, restart).
* Clock source S/PDIF: not supported (doesn't work on Linux either).
* Rate tracking uses nominal ticks per frame between anchors. Good enough for a prototype;
  a smoothed rate estimate would reduce jitter.

### Plan B if coreaudiod's sandbox blocks USB
If logs show sandbox denials for IOKit even with `AudioServerPlugIn_IOKitUserClients`,
split it in two: a small **LaunchDaemon** owns USB (same `ftu_usb` engine) and shares the two rings
through POSIX shared memory. The plug-in only reaches it via `AudioServerPlugIn_MachServices`.
The ring/anchor API in `ftu_usb.h` was kept to plain memory + atomics so this split is mechanical.

### Settings: USB buffer and clock source

* **App IO buffer** (the 64/128/256 choice in a DAW) is handled by Core Audio for every
  driver. It covers the app's own render time.
* **USB buffer** is how many ms of playback the driver queues to the device ahead of "now"
  (4 to 12 ms, default 5). It is what absorbs USB scheduling stalls, and it adds to output
  latency. It is a custom device property (`'fusb'`, CFNumber), stored through the HAL's
  plug-in storage so it survives restarts. Change it with `ftu-ctl usb-buffer 6`. A
  running stream restarts with the new value.
* **Clock source:** the 8R reports only line inputs/outputs in its descriptors (no digital
  terminal). The old kext's `SetDeviceClockSource` sends nothing to the device; it only marks
  the clock "valid" when the source is Internal, and `UcGetExternalClockStatus` is a stub.
  The clock-source strings in the control panel belong to the shared M-Audio/Avid panel
  framework. The device always runs on its internal clock, so the driver exposes none.

## 3. Build

See the README: `cmake --preset release && cmake --build --preset release`.

## 4. Test plan

Automated, with loopback cables (Out N -> In N): `ftu-loopback --rate all --seconds 60`.
It checks latency and its repeatability, levels, channel mapping, crosstalk, noise floor and
dropouts/clicks.

Manual steps, mostly for bring-up of a new platform:

* `ftu-probe info`: descriptors, rates and the matrix (compare with `hw-descriptors.txt`).
* `ftu-probe mixer-default`, `ftu-probe matrix 1 1 0`: input 1 heard on output 1 (direct
  monitoring, no streaming); `ftu-probe matrix 1 1 mute` silences it.
* `ftu-probe capture 10 /tmp/in.wav 48000`, `ftu-probe sine 10 48000 1`, `ftu-probe duplex 60 96000`:
  streaming without the driver, with packet statistics.
* Driver: install (`sudo cmake --install build/release` or the .pkg), check that "Fast Track Ultra 8R"
  shows 8 in / 8 out in Audio MIDI Setup, play and record, change the rate while playing.
  Logs: `log show --last 5m --predicate 'subsystem == "org.openftu.driver"'`.

## 5. Roadmap

1. Get steps 1–3 green (protocol proven on hardware).
2. Plug-in loads and plays (step 4). Decide whether Plan B is needed.
3. Unplug/replug, rate change while running, persisted mixer state.
4. Mixer UI app (matrix, FX, sends/returns), modelled on the old panel's four pages.
5. MIDI if the class driver doesn't handle it; a signed .pkg installer.
