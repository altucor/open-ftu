# Fast Track Ultra 8R USB protocol

This is how the host talks to the M-Audio Fast Track Ultra 8R (USB 0763:2081) and the Fast Track
Ultra (0763:2080, same protocol). It covers everything open-ftu sends to the device, and the
interface between the open-ftu driver and its clients (FTU Mixer, ftu-ctl).

The constants and encoders described here live in this directory:

| File | What it holds |
|---|---|
| [`include/ftu/protocol.h`](include/ftu/protocol.h) | IDs, interfaces, endpoints, units, selectors, gain format, rates, latencies |
| [`include/ftu/requests.h`](include/ftu/requests.h) | setup packets for every control request, status block decoding |
| [`include/ftu/pcm.h`](include/ftu/pcm.h) | sample format and packet sizing |
| [`include/ftu/mixer.h`](include/ftu/mixer.h), [`src/mixer.c`](src/mixer.c) | the hardware mixer model and how it turns into USB writes |

Everything in `core/` is plain C with no OS headers, so every USB backend (IOKit, libusb, a future
WinUSB one) sends exactly the same bytes, and the unit tests in `tests/` check the encoding
without hardware.

How each fact was established:

* **[hw]** measured on a Fast Track Ultra 8R with open-ftu's tools;
* **[linux]** from the Linux `snd-usb-audio` driver, which has supported the device since about 2012;
* **[mac]** from static analysis of the 2013 macOS kext (see [`docs/ANALYSIS.md`](../docs/ANALYSIS.md));
* **[win]** from static analysis of the Windows driver 6.1.8.

Multi-byte values are little-endian unless stated otherwise.

## 1. Device and interfaces

USB 2.0 High Speed, one configuration. The device class is vendor-specific (0xFF), so the macOS
USB audio class driver never claims it, and a user-space process can open interfaces 0 to 2.
The descriptors are dumped in [`docs/hw-descriptors.txt`](../docs/hw-descriptors.txt). **[hw]**

| Interface | Alt | Role | Endpoints |
|---|---|---|---|
| 0 | 0 | Audio control: mixer, effects, status. Vendor class with UAC1-style descriptors | none (control pipe only) |
| 1 | 0 | Playback, idle | none |
| 1 | 1 | Playback, 8 channels, 24-bit | 0x01 ISO OUT, async, max 312 bytes; 0x82 ISO IN feedback, 3 bytes |
| 2 | 0 | Capture, idle | none |
| 2 | 1 | Capture, 8 channels, 24-bit, **internal clock** | 0x81 ISO IN, async, max 312 bytes |
| 2 | 2 | Capture, 8 channels, 24-bit, **S/PDIF clock** (same descriptors as alt 1) | 0x81 ISO IN, async, max 312 bytes |
| 3 | 0 | MIDI, USB-MIDI class | 0x07 bulk OUT, 0x87 bulk IN, 512 bytes |
| 4 | 0 | DFU runtime (firmware update) | none |

Notes:

* The mixer units 5, 6 and 7 used below do not appear in the descriptors, but they answer
  requests. **[hw]**
* Interface 3 is left to macOS. open-ftu does not touch MIDI.
* The firmware version is the device descriptor's bcdDevice, read the way the original drivers
  show it: `0x0151` is firmware 1.5.1 (`ftu_firmware_string()`). **[hw] [win]**
* Interface 4 is only used to update the firmware. The device boots from its own flash, so a
  driver never uploads firmware. open-ftu does not use this interface. **[mac] [linux]**

## 2. Control requests

All control requests go to the default control pipe as UAC1 class requests.

| bmRequestType | Direction, recipient | Used for |
|---|---|---|
| `0x21` | host to device, interface | `SET_CUR` on a mixer unit |
| `0xA1` | device to host, interface | `GET_CUR` / `GET_MIN` / `GET_MAX` / `GET_RES` on a mixer unit, `GET_MEM` status |
| `0x22` | host to device, endpoint | `SET_CUR` sample rate |
| `0xA2` | device to host, endpoint | `GET_CUR` sample rate |

| bRequest | Name |
|---|---|
| `0x01` | `SET_CUR` |
| `0x81` | `GET_CUR` |
| `0x82` / `0x83` / `0x84` | `GET_MIN` / `GET_MAX` / `GET_RES` |
| `0x85` | `GET_MEM` |

The device answers control requests in about 1 ms, also while audio streams. **[hw]**

### 2.1 Sample rate

Set on both endpoints, playback first:

```
bmRequestType 0x22, bRequest 0x01 (SET_CUR), wValue 0x0100 (SAMPLING_FREQ_CONTROL),
wIndex 0x0001 then 0x0081, wLength 3, data = rate in Hz, 24-bit little-endian
```

Read back with `0xA2 / 0x81 GET_CUR` and the same wValue and wIndex. Supported rates: 44100, 48000,
88200, 96000 Hz. On the S/PDIF clock the host does not set the rate: the device takes it from
the input (section 4). Encoder: `ftu_setup_rate()`, `ftu_rate_encode()`. **[hw] [mac]**

### 2.2 Mixer unit requests

```
wValue = selector << 8 | channel
wIndex = unit << 8 | 0          (interface 0)
```

Encoder: `ftu_setup_unit()`.

| Control | Unit | Selector | Channel | Payload |
|---|---|---|---|---|
| Matrix: analog input *i* to output *o* | 5 | *o* (1..8) | *i* (1..8) | S16, gain |
| Matrix: DAW channel *d* to output *o* | 5 | *o* (1..8) | 8 + *d* (9..16) | S16, gain |
| Effect send from analog input *i* | 5 | 9 | *i* (1..8) | S16, gain |
| Effect send from DAW channel *d* | 5 | 9 | 8 + *d* (9..16) | S16, gain |
| Effect return to output *r* | 7 | 7 | *r* (1..4) | S16, gain |
| Effect program | 6 | 1 | 0 | U8, 0..7 |
| Effect volume | 6 | 2 | 0 | U8, 0..127 |
| Effect duration | 6 | 3 | 0 | S16, 0x0000..0x7F00 |
| Effect feedback | 6 | 4 | 0 | U8, 0..127 |

**[hw] [linux] [mac]**

**Gain format.** Signed 8.8 fixed point in dB: the value is dB × 256, so the step is 1/256 dB.
`0x0000` is 0 dB, the maximum. `0x8000` is mute (−∞). The quietest audible value is `0x8001`
(−127.996 dB). The device reports `GET_MIN 0x8000`, `GET_MAX 0x0000`, `GET_RES 0x0001` on the
matrix. Converters: `ftu_db_to_raw()`, `ftu_raw_to_db()`. **[hw]**

**Effect programs:** 0 Room 1, 1 Room 2, 2 Room 3, 3 Hall 1, 4 Hall 2, 5 Plate, 6 Delay, 7 Echo.
Changing the program loads that program's preset parameters in the DSP, so a host has to send
volume, duration and feedback again after a program change (`ftu_mix_send_diff()` does). **[hw]**

**Effect returns** exist only for outputs 1 to 4. Outputs 5 to 8 have none.

### 2.3 Status block (GET_MEM)

```
bmRequestType 0xA1, bRequest 0x85 (GET_MEM), wValue 0x0100, wIndex 0x0504, wLength 54
```

The low byte of wIndex (4) does not name interface 0. This is simply what the original drivers
send. Encoder: `ftu_setup_mem_status()`. **[mac] [win]**

The 16-bit word at bytes 52..53 holds the clock state. Decoder: `ftu_ext_clock_decode()`.

| Bits | Meaning |
|---|---|
| 8..9 | Rate the device runs at: 0 = 44.1 kHz, 1 = 48 kHz, 2 = 88.2 kHz, 3 = 96 kHz |
| 12 | Set = no valid S/PDIF signal **[win]** |
| 13 | Set = no valid S/PDIF signal. This is the bit that sets when the cable is pulled while streaming on capture alt 2 **[hw]** |

Treat the S/PDIF input as locked only when bits 12 and 13 are both clear. The S/PDIF bits are
meaningful only while capture alt 2 is selected. Words read on the hardware: **[hw]**

| State | Word |
|---|---|
| Capture alt 0 (idle, internal clock), running at 48 kHz | `0x0100` |
| Capture alt 2, streaming, S/PDIF input at 44.1 kHz | `0x0000` |
| Capture alt 2, streaming, S/PDIF cable pulled (device falls back to 48 kHz) | `0x2100` |

Bytes 0..11 change all the time while audio streams, by small amounts. Their meaning is unknown,
and open-ftu does not use them.

## 3. Audio streaming

### 3.1 Format

8 channels each way, 24-bit signed little-endian packed (S24_3LE): 3 bytes per sample, 24 bytes
per frame, channels interleaved. Conversion: `ftu_s24le_to_float()`, `ftu_float_to_s24le()`.
**[hw] [linux]**

High-speed isochronous with bInterval 1: one packet per 125 µs microframe, 8000 packets a second.
At 48 kHz that is 6 frames (144 bytes) per packet on average, at 96 kHz 12 frames (288 bytes).
The maximum packet is 312 bytes (13 frames).

### 3.2 Start sequence

1. Select playback interface 1 alt 1.
2. Select capture interface 2 alt 1 (internal clock) or alt 2 (S/PDIF clock). See section 4.
3. Internal clock only: set the rate on both endpoints (2.1).
4. Queue isochronous IN transfers on 0x81.
5. Queue isochronous OUT transfers on 0x01, sized from the IN packets (3.3).

To stop, cancel the transfers and select alt 0 on interface 1. Interface 2 goes back to its idle
alt setting: 0 on the internal clock, 2 on the S/PDIF clock (section 4).

### 3.3 Clocking and packet sizes

* The capture endpoint is asynchronous, so the device is the clock master. Each IN packet carries
  as many frames as the device produced in that microframe.
* Playback packet sizes follow the capture packet sizes: each OUT packet carries exactly as many
  frames as the matching IN packet (implicit feedback). **[linux] [hw]**
* The device also has an explicit feedback endpoint 0x82 (3 bytes, 10.14 format). Linux ignores
  it, and so does open-ftu. **[hw]**
* **Playback cannot run without capture running**, because the OUT sizes come from IN. **[linux]**
* **Never send an empty OUT packet.** The device stops streaming for good when it receives a
  0-byte OUT packet. Until the first IN packets arrive, the OUT path uses nominal sizes
  (`ftu_nominal_packet_frames()`, at least 1 frame). **[linux]**

### 3.4 Latency

Measured round trip from output to input (analog Out N to In N cables, through the macOS driver,
USB buffer 5 ms), in frames. The old kext's table is two to three times higher than what the
driver's timestamps need. **[hw]**

| Rate | Round trip | Safety offset |
|---|---|---|
| 44.1 kHz | 85 | 48 |
| 48 kHz | 89 | 41 |
| 88.2 kHz | 118 | 59 |
| 96 kHz | 124 | 61 |

## 4. Clock source and S/PDIF

The device has no clock-source control request. The clock follows the alt setting of the capture
interface, which is how the Windows driver switches it. **[win] [hw]**

| Clock | Capture alt | Rate |
|---|---|---|
| Internal | 1 while streaming, 0 while idle | set by the host (2.1) |
| S/PDIF | 2, kept selected while idle | taken from the S/PDIF input, read from the status block (2.3) |

How the S/PDIF clock behaves: **[hw]**

* The device follows the input's rate. With no valid signal it runs at 48 kHz.
* Read the status block about 100 ms after selecting alt 2, then about once a second, to follow
  lock and rate changes. Reading is enough. Selecting alt 2 again on every poll causes audible
  glitches.
* The S/PDIF input replaces analog inputs 7/8: on alt 2 it is recorded on inputs 7/8 and feeds
  matrix channels 7 and 8.
* The S/PDIF input reaches the hardware mixer only while audio actually streams over USB. To
  monitor S/PDIF through the mixer with no app running, the host has to keep a stream running.
  The open-ftu driver plays silence for that.
* S/PDIF out always carries outputs 7/8, on either clock.
* Do not loop S/PDIF out into S/PDIF in while on the S/PDIF clock: the device would follow its
  own output.

## 5. Mixer model

The DSP is an 8 × 16 gain matrix: 8 outputs, each a sum of the 8 analog inputs and the 8 DAW
playback channels, plus the effect with one send per source and returns to outputs 1 to 4.

**DAW playback does not reach the outputs directly. It goes through the matrix.** After power-up
the matrix may not route DAW channel *n* to output *n*, so the host has to set the matrix up and
keep its state. The defaults (`ftu_mix_defaults()`): DAW *n* to output *n* at 0 dB, everything else
muted, effect sends and returns muted, program Room 1, volume 100, feedback 64, duration 0x4000.
**[linux] [hw]**

The device can't be relied on to keep the mixer state across power cycles, so the open-ftu driver
stores it and sends all of it again whenever the device appears (`ftu_mix_apply_all()`). After that it sends only
the controls that changed (`ftu_mix_send_diff()`).

FTU Mixer shows one stereo mix per output pair, with pan, stereo links, solo and a master section.
None of that exists in the hardware: the app folds it into the two matrix points (left and right
output) of each source, so the device only ever sees matrix gains.

## 6. Driver interface for clients

The macOS driver (a Core Audio HAL plug-in) owns the USB device. FTU Mixer and ftu-ctl talk to it
through Core Audio properties, never to USB directly. These are custom properties in the global
scope, element main. Their values are Core Foundation property lists, since Core Audio requires that
for custom properties.

On the device object:

| Selector | Access | Value |
|---|---|---|
| `'fmix'` | read/write | Mixer state, a dictionary: `matrix` (8 arrays of 16 numbers), `fx_send` (16), `fx_return` (4), `fx_program`, `fx_volume`, `fx_duration`, `fx_feedback`. Raw device values. A write may be partial, and may also use `matrix_point` = `[out 1..8, src 1..16, value]` or `matrix_points` = an array of those |
| `'fmtr'` | read | 16 peak levels, linear 0..1, inputs 1..8 then DAW 1..8, since the last read. Reading resets them |
| `'fusb'` | read/write | USB buffer in ms, 4..12 |
| `'fclk'` | read/write | Clock source: 0 = internal, 1 = S/PDIF |
| `'fcls'` | read | S/PDIF input state: `{ locked = bool, rate = Hz }` |
| `'fsvo'` | read/write | 1 = outputs 1/2 follow the Mac volume, 0 = they ignore it |
| `'ffwv'` | read | Firmware version string, such as "1.5.1" |

On the plug-in object:

| Selector | Access | Value |
|---|---|---|
| `'frel'` | write | Seconds for which the driver lets go of the USB device (0 = take it back now, at most 3600). Test tools use it to talk to the device directly |

The driver also answers the standard `kAudioObjectPropertyFirmwareVersion`, but the HAL does not
pass that property on to clients, so apps read `'ffwv'`. The device also has the standard Core Audio clock source control (Internal / S/PDIF), so Audio MIDI
Setup and DAWs can switch the clock too, and volume and mute controls on output elements 1 and 2
for the Mac volume.

## 7. Tools for working on the protocol

* `ftu-probe` talks to the device directly, without the driver: descriptors, rate, matrix,
  effects, the raw status block, and test streams (`FTU_CLOCK=spdif` streams on the S/PDIF clock).
* `ftu-ctl` uses the driver's properties (section 6).
* `ftu-loopback` checks the whole audio path with loopback cables: latency, levels, channel
  mapping, dropouts.
