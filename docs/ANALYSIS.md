# M-Audio Fast Track Ultra 8R: analysis of the 2.3.2 macOS driver

Source: `FastTrackUltra8R_2_3_2_Mac_83294.dmg` (installer built Sept 2014, kext copyright 2013).
Nothing from the image was executed. Everything below comes from static inspection
(plists, symbol tables, x86_64 disassembly of the kext, string tables) and is
cross-checked against the Linux `snd-usb-audio` driver, which has supported this
device since around 2012.

Confidence markers: **[confirmed]** = seen in the binary and agrees with Linux;
**[kext]** = seen only in the Mac binary; **[linux]** = only from the Linux driver;
**[guess]** = my interpretation, verify on hardware.

## 1. What is in the image

| Path (installed) | What it is |
|---|---|
| `/Library/Extensions/M-AudioFastTrackUltra8R.kext` (v2.4.2) | IOAudioFamily kernel driver, **x86_64 only** |
| `/System/Library/Extensions/M-AudioFastTrackUltra8R.kext` (v2.3.2) | Same driver, i386+x86_64, for 10.6–10.8 |
| `/Library/Application Support/Avid/{1F94A248-…}/LaunchdDaemon` | i386 helper daemon (mixer state persistence, clock source, firmware updater) |
| `…/DeviceInterface.dylib` | i386 library the panel uses to talk to the daemon (CFMessagePort) |
| `…/firmware.dfu` | 21,334-byte firmware image for **updates only** |
| `/Applications/M-Audio Fast Track Ultra 8R Control Panel.app` | i386 Carbon/Cocoa mixer UI |
| `/Library/PreferencePanes/…prefPane` | Trampoline that opens the panel |
| `/Library/LaunchAgents/com.m-audio.fasttrackultra8r.helper.plist` | Starts the daemon at login |

The installer requires 10.6.8+. Nothing here can run on modern macOS:
everything is either an IOAudioFamily kext (IOAudioFamily is gone, and the kext
has no arm64 slice so it can never load on Apple Silicon) or 32-bit i386 code
(dropped in 10.15). The driver has to be rewritten, not patched.

## 2. USB identity [confirmed]

* **idVendor 0x0763** (M-Audio), **idProduct 0x2081** (Fast Track Ultra 8R).
  The non-8R Fast Track Ultra is 0x2080 and speaks the same protocol.
* USB 2.0 High Speed.
* Kext matches the whole `IOUSBDevice` (class `MaudioUsbMotherUserClientDevice`,
  probe score 5000). The internal codename is **"Mother"** (`MaudioUsbMother*`,
  `MaudioShDrMother*`, "ShDr" = shared driver).
* A second personality attaches `AppleUSBMergeNub` to **interface 3** with
  `Out of spec MPS OK = true`. Interface 3 is the MIDI interface; its endpoint
  max-packet-size is out of spec, and Apple's MIDI driver needed that flag to accept it.

## 3. Interface and endpoint layout

| Interface | Role | Class | Notes |
|---|---|---|---|
| 0 | Audio control (mixer/DSP) | vendor-specific (0xFF), UAC1-style descriptors | Units 5, 6, 7 below |
| 1 | Playback stream | vendor-specific, UAC1-style | alt 0 = idle, alt 1 = 8 ch, 24-bit |
| 2 | Capture stream | vendor-specific, UAC1-style | alt 0 = idle, alt 1 = 8 ch, 24-bit |
| 3 | MIDI | USB-MIDI class compliant | MPS out of spec |

> **Verified on hardware (2026-12-19), see `hw-descriptors.txt`.** Two corrections to what the
> Linux driver says: the OUT endpoint is **asynchronous (0x05), not adaptive**, and interface 1
> has an **explicit feedback endpoint 0x82** (3-byte 10.14 format). Linux ignores it and uses
> implicit feedback from capture, which our engine copies. Interface 4 is a DFU runtime interface.
> The mixer units 5/6/7 aren't in the descriptors but they answer requests.

Streaming **[confirmed]**:

* **Playback:** interface 1 alt 1, **EP 0x01 OUT**, isochronous *async* (`bmAttributes 0x05` on hardware; Linux's table says 0x09), max packet 312 bytes, plus feedback EP 0x82.
* **Capture:** interface 2 alt 1, **EP 0x81 IN**, isochronous *asynchronous* (`bmAttributes 0x05`).
* Format: **8 channels, 24-bit packed little-endian (S24_3LE, 3 bytes/sample, 24 bytes/frame)**
  each way.
* Sample rates: **44100, 48000, 88200, 96000** (kext table `kValidSampleRate`).
* Rate is set with the standard UAC1 endpoint request:
  `bmRequestType 0x22, bRequest 0x01 (SET_CUR), wValue 0x0100 (SAMPLING_FREQ_CONTROL),
  wIndex = endpoint address, wLength 3`, payload = rate as 24-bit LE.
  The kext reads it back with `0xA2 / 0x81 GET_CUR` (`GetSampleRateFromInterface`).
  Both endpoints are set.
* **Clocking / feedback:** there is no explicit feedback endpoint. The capture endpoint
  is async, so the device is the clock master. Playback packet sizes have to follow
  the capture packet sizes ("implicit feedback"). Linux sets `QUIRK_FLAG_GENERIC_IMPLICIT_FB`
  for 0x2080/0x2081. **Playback cannot run without capture running.**
* **Gotcha [linux]:** the device *stops streaming permanently* if it receives a
  0-byte OUT packet. Every OUT packet must carry at least one frame.
* The kext also lists a second alt setting per interface (`kAltInfo`, 5 entries, combinations of
  alt 1/2). Alt 2 is probably a 16-bit format **[guess]**. Linux uses only alt 1 / 24-bit, and so will we.
* Kext timing constants: 400 frames per buffer, 2 frame-lists queued, 8 µframe packets per frame;
  `kSampleLatencyAndOffset` per rate:

  | Rate | Latency (frames) | Safety offset (frames) |
  |---|---|---|
  | 96000 | 192 | 61 |
  | 88200 | 176 | 59 |
  | 48000 | 96 | 41 |
  | 44100 | 88 | 48 |

  These are good starting values for the HAL plugin's `kAudioDevicePropertyLatency` /
  `kAudioDevicePropertySafetyOffset` **[kext]**.

## 4. Mixer / DSP control protocol [confirmed]

The hardware has an internal DSP: an 8-output monitor matrix fed by the 8 analog inputs
and the 8 DAW playback channels, plus a reverb/delay effect with per-channel sends and returns.
**The DAW playback channels do not reach the outputs directly. They go through this matrix.**
After a power cycle the matrix may not route DAW channel *n* to output *n* (Linux users
have to set "DIn1 - Out1" by hand). The driver therefore has to initialise the matrix and
keep its state. The old LaunchdDaemon did that.

All controls are UAC1 class requests to the control interface (interface 0):

* Set: `bmRequestType 0x21, bRequest 0x01 (SET_CUR)`
* Get: `bmRequestType 0xA1, bRequest 0x81 (GET_CUR)`; MIN/MAX/RES 0x82/0x83/0x84 also work
* `wIndex = (unitID << 8) | 0`
* `wValue = (controlSelector << 8) | channel`

The kext forwards these unchanged from user space (`UcUsbClassRequestSetPerform` builds
`0x21` with bRequest/wValue/wIndex/wLength from the panel; `UcUsbClassRequestGetPerform`
builds `0xA1`). So the panel worked by talking UAC1 directly, and so can we.

| Control | Unit | Selector | Channel | Type / range |
|---|---|---|---|---|
| Monitor matrix: analog in *i* → out *o* | 5 | *o* (1..8) | *i* (1..8) | S16 LE, 1/256 dB |
| Monitor matrix: DAW playback *d* → out *o* | 5 | *o* (1..8) | 8+*d* (9..16) | S16 LE, 1/256 dB |
| Effect send, analog in *i* | 5 | 9 | *i* (1..8) | S16 LE, 1/256 dB |
| Effect send, DAW channel *d* | 5 | 9 | 8+*d* (9..16) | S16 LE, 1/256 dB |
| Effect return to out pair *r* | 7 | 7 | *r* (1..4) | S16 LE, 1/256 dB |
| Effect program | 6 | 1 | 0 | U8 0..7: Room 1, Room 2, Room 3, Hall 1, Hall 2, Plate, Delay, Echo |
| Effect volume | 6 | 2 | 0 | U8 0..127 |
| Effect duration | 6 | 3 | 0 | S16 0x0000..0x7F00, step 0x0100 |
| Effect feedback | 6 | 4 | 0 | U8 0..127 |

0x8000 means −∞ (mute) and 0x0000 is 0 dB. Query MIN/MAX/RES on hardware for the exact range.

**Status block [kext]:** `GetMixerData` sends `0xA1, bRequest 0x85 (UAC1 GET_MEM),
wValue 0x0100, wIndex 0x0504, wLength 54`. Bits 8–9 of the 16-bit word at byte offset 52
give the rate the hardware is currently running at (0 = 44.1k, 1 = 48k, 2 = 88.2k, 3 = 96k).
Treat this request as experimental: wIndex low byte 4 does not match interface 0.

**Clock source [kext, re-checked]:** the kext exposes Internal (`'int '`) / S/PDIF (`'spdf'`)
and a "clock valid" flag, but `MaudioUsbMotherDevice::SetDeviceClockSource` only pauses the
engine and sets valid = (source == Internal). No USB request is sent, and
`UcGetExternalClockStatus` returns kIOReturnUnsupported. The 8R descriptors show only line
terminals. The control panel's clock and "Preferred Buffer Size" strings come from the shared
Avid panel framework (the Mac "load settings" option mentions only clock, the Windows one
latency and clock). Conclusion: the 8R always runs on its internal clock. **Nothing to implement.**

## 5. Firmware [confirmed]

`firmware.dfu` has a standard DFU 1.0 suffix (`UFD`, 16 bytes). Its header reads
"FAST TRACK ULTRA 8R USB2.0 FIRMWARE COPYRIGHT AVID 2006-2008". The daemon contains
`FirmwareLoader_DFU`, `FirmwareLoader_DFU_AppMode` and `FirmwareLoader_Cypress`. It is an
**update** path only. The device boots from its own flash (Linux never uploads anything).
**A new driver does not need to upload firmware.** Do not try to reflash unless something is broken.

## 6. Other observations

* `DigiHandshake` (Stage1–4, `HandleDigiHandshakeProperty`) is a Digidesign/Avid
  challenge-response exposed as an IORegistry property. Pro Tools M-Powered used it to check
  that genuine hardware was attached. The audio path doesn't need it.
* AC-3 passthrough code (`ProcessOutputSamplesForAc3`, `AddAc3Format`) is shared M-Audio
  driver code and is not used for this device.
* The control panel source tree names (`Mixer8`, `FXSends8`, `FXReturns`, `EffectSettings`)
  match the four control groups in the table above one-to-one.
* Volume is converted by `ConvertGainInDbToFloat32` / `ConvertGainInDbToIndex`. The device has
  no host-side volume control on the streams. The HAL plugin can leave volume to the matrix.

## 7. Implications for a modern driver

1. Vendor-specific class means **macOS's built-in USB audio driver will never claim it**,
   which also means no kernel driver competes for interfaces 0–2. A user-space process can open them.
2. Needed: set alt 1 on interfaces 1 and 2, set the rate on 0x01 and 0x81, start ISO IN,
   derive OUT packet sizes from IN packet sizes, never send empty OUT packets, initialise the
   matrix (DAW *n* → Out *n* at 0 dB, analog monitor muted or user-set).
3. MIDI (interface 3) may just work with Apple's class driver. If it doesn't, the
   "out of spec MPS" problem is why, and it can be bridged in user space later.

## References

* Linux `sound/usb/quirks-table.h` (entry 0x0763:0x2081), `mixer_quirks.c`
  (`snd_ftu_create_mixer`), `mixer.c` (FTU range quirks), `quirks.c` (implicit FB),
  `endpoint.c` (0-byte OUT packet comment): https://github.com/torvalds/linux/tree/master/sound/usb
* Ardour forum thread on porting the ALSA support:
  https://discourse.ardour.org/t/possibility-of-porting-alsa-driver-to-coreaudio-m-audio-fast-track-ultra-8r/107021
* `docs/kext-symbols.txt`: full demangled symbol list of the 2.4.2 kext.
* `scripts/dumpsyms.py`: dumps the kext's constant tables (`python3 -I scripts/dumpsyms.py <kext binary> kAlt kValid`).
