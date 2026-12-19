// Sample format and packet sizing helpers for the 8 x 24-bit isochronous streams.
// Pure functions shared by all USB backends.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 3-byte little-endian signed sample -> float in [-1, 1).
static inline float ftu_s24le_to_float(const uint8_t *p) {
    int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
    return (float)v * (1.0f / 2147483648.0f);
}

// float -> 3-byte little-endian signed sample, clipped to [-1, 1].
static inline void ftu_float_to_s24le(float f, uint8_t *p) {
    if (f > 1.0f) f = 1.0f; else if (f < -1.0f) f = -1.0f;
    int32_t v = (int32_t)(f * 8388607.0f);
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16);
}

// Frames in the next packet at the nominal rate, for packets_per_sec packets a second
// (8000 at high speed, bInterval 1). *acc carries the fractional part between calls.
// Never returns 0: an empty OUT packet stops the device.
static inline uint32_t ftu_nominal_packet_frames(uint32_t *acc, uint32_t rate, uint32_t packets_per_sec) {
    *acc += rate;
    uint32_t n = *acc / packets_per_sec;
    *acc -= n * packets_per_sec;
    return n ? n : 1;
}

#ifdef __cplusplus
}
#endif
