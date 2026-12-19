// Fast Track Ultra 8R USB protocol constants. See docs/ANALYSIS.md.
// Platform independent: no OS headers. Shared by every USB backend, driver, tool and test.
#pragma once
#include <stdint.h>

#define FTU_VID              0x0763
#define FTU_PID_8R           0x2081
#define FTU_PID_ULTRA        0x2080   // non-8R model, same protocol

#define FTU_IFACE_CONTROL    0
#define FTU_IFACE_PLAYBACK   1
#define FTU_IFACE_CAPTURE    2
#define FTU_IFACE_MIDI       3
#define FTU_ALT_STREAM       1        // 8ch S24_3LE

// Clock source. The capture interface has two identical alt settings: alt 1 runs the device on its
// internal clock, alt 2 makes it follow the S/PDIF input (this is how the Windows driver switches).
// In S/PDIF mode the host does not set the sample rate: the device reports lock and the incoming
// rate in the GET_MEM status block (ftu_ext_clock_decode in requests.h).
#define FTU_CLOCK_INTERNAL   0
#define FTU_CLOCK_SPDIF      1
#define FTU_ALT_CAPTURE_SPDIF 2
static inline uint8_t ftu_capture_alt(int clock) { return clock == FTU_CLOCK_SPDIF ? FTU_ALT_CAPTURE_SPDIF : FTU_ALT_STREAM; }

#define FTU_EP_PLAYBACK      0x01     // ISO OUT, adaptive
#define FTU_EP_CAPTURE       0x81     // ISO IN, async (clock master)

#define FTU_CHANNELS         8
#define FTU_BYTES_PER_SAMPLE 3
#define FTU_BYTES_PER_FRAME  (FTU_CHANNELS * FTU_BYTES_PER_SAMPLE)

// UAC1 requests
#define UAC_SET_CUR 0x01
#define UAC_GET_CUR 0x81
#define UAC_GET_MIN 0x82
#define UAC_GET_MAX 0x83
#define UAC_GET_RES 0x84
#define UAC_GET_MEM 0x85
#define UAC_EP_SAMPLING_FREQ 0x01

// Mixer units
#define FTU_UNIT_MATRIX      5   // selector 1..8 = output, channel 1..8 analog in, 9..16 DAW in
#define FTU_UNIT_EFFECT      6
#define FTU_UNIT_FX_RETURN   7
#define FTU_SEL_FX_SEND      9   // on unit 5
#define FTU_SEL_FX_RETURN    7   // on unit 7, channel 1..4
#define FTU_SEL_FX_PROGRAM   1   // on unit 6, U8 0..7
#define FTU_SEL_FX_VOLUME    2   // U8 0..127
#define FTU_SEL_FX_DURATION  3   // S16 0..0x7f00
#define FTU_SEL_FX_FEEDBACK  4   // U8 0..127

// Mixer gains are signed 8.8 fixed point dB (1/256 dB steps). 0x8000 means mute.
// The hardware range is mute .. 0 dB.
#define FTU_DB_MUTE ((int16_t)0x8000)
#define FTU_DB_MIN  (-127.99609375)       // quietest non-muted value (raw -32767)

// dB -> raw, rounded to the nearest 1/256 dB and clamped to the hardware range.
// Anything at or below -128 dB (including -inf) is mute.
static inline int16_t ftu_db_to_raw(double db) {
    if (!(db > -128.0)) return FTU_DB_MUTE;              // also catches NaN and -inf
    if (db > 0.0) db = 0.0;
    double r = db * 256.0;
    long v = (long)(r < 0 ? r - 0.5 : r + 0.5);
    if (v < -32767) v = -32767;
    return (int16_t)v;
}
static inline int ftu_raw_is_mute(int16_t raw) { return raw == FTU_DB_MUTE; }
static inline double ftu_raw_to_db(int16_t raw) { return raw / 256.0; }   // check ftu_raw_is_mute first

#define FTU_NUM_RATES 4
static const uint32_t kFTURates[FTU_NUM_RATES] = { 44100, 48000, 88200, 96000 };
static inline int ftu_rate_supported(uint32_t rate) {
    for (int i = 0; i < FTU_NUM_RATES; i++) if (kFTURates[i] == rate) return 1;
    return 0;
}

// From kext table kSampleLatencyAndOffset (frames)
static inline uint32_t ftu_latency_frames(uint32_t rate) {
    switch (rate) { case 96000: return 192; case 88200: return 176; case 48000: return 96; default: return 88; }
}
// Round trip (output sample time -> input sample time) measured with ftu-loopback through the HAL
// driver, analog Out N -> In N, USB buffer 5 ms. The old kext
// table above is 2-3x too high for this driver's time stamps. It moves by a few frames with the USB
// buffer setting and between stream starts.
static inline uint32_t ftu_roundtrip_frames(uint32_t rate) {
    switch (rate) { case 96000: return 124; case 88200: return 118; case 48000: return 89; default: return 85; }
}
static inline uint32_t ftu_input_latency_frames(uint32_t rate) { return ftu_roundtrip_frames(rate) / 2; }
static inline uint32_t ftu_output_latency_frames(uint32_t rate) { return ftu_roundtrip_frames(rate) - ftu_roundtrip_frames(rate) / 2; }
static inline uint32_t ftu_safety_offset_frames(uint32_t rate) {
    switch (rate) { case 96000: return 61; case 88200: return 59; case 48000: return 41; default: return 48; }
}
