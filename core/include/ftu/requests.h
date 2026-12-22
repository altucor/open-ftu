// USB control request encoding for the Fast Track Ultra (UAC1 class requests).
// Pure functions that build setup packets and payloads, so every USB backend (IOKit, libusb,
// and later WinUSB) sends exactly the same bytes, and the encoding is unit tested.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "ftu/protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} ftu_setup;

// bmRequestType values used by the device
#define FTU_RT_IFACE_OUT 0x21   // class, interface, host->device
#define FTU_RT_IFACE_IN  0xA1   // class, interface, device->host
#define FTU_RT_EP_OUT    0x22   // class, endpoint, host->device
#define FTU_RT_EP_IN     0xA2   // class, endpoint, device->host

// Unit control on the control interface: wValue = selector << 8 | channel, wIndex = unit << 8 | interface.
// The direction follows the request (SET_* is OUT, GET_* is IN).
static inline ftu_setup ftu_setup_unit(uint8_t req, uint8_t unit, uint8_t sel, uint8_t ch, uint16_t len) {
    ftu_setup s;
    s.bmRequestType = (req & 0x80) ? FTU_RT_IFACE_IN : FTU_RT_IFACE_OUT;
    s.bRequest = req;
    s.wValue = (uint16_t)((sel << 8) | ch);
    s.wIndex = (uint16_t)((unit << 8) | FTU_IFACE_CONTROL);
    s.wLength = len;
    return s;
}

// Endpoint sampling frequency (3-byte little-endian Hz).
static inline ftu_setup ftu_setup_rate(int get, uint8_t ep) {
    ftu_setup s;
    s.bmRequestType = get ? FTU_RT_EP_IN : FTU_RT_EP_OUT;
    s.bRequest = get ? UAC_GET_CUR : UAC_SET_CUR;
    s.wValue = (uint16_t)(UAC_EP_SAMPLING_FREQ << 8);
    s.wIndex = ep;
    s.wLength = 3;
    return s;
}

// 54-byte status block (GET_MEM). The old kext and the Windows driver both read it.
#define FTU_MEM_STATUS_LEN 54
static inline ftu_setup ftu_setup_mem_status(void) {
    ftu_setup s = { FTU_RT_IFACE_IN, UAC_GET_MEM, 0x0100, 0x0504, FTU_MEM_STATUS_LEN };
    return s;
}

// External (S/PDIF) clock state from the status block: the little-endian word at bytes 52..53.
// Bits 12 and 13 clear = a valid S/PDIF signal is present (bit 13 is the one that sets when the
// cable is pulled while streaming on the S/PDIF alt); bits 8..9 = the rate (44.1 / 48 / 88.2 / 96 kHz).
typedef struct {
    int      locked;
    uint32_t rate;      // rate of the incoming signal; meaningful only when locked
} ftu_ext_clock;
static inline ftu_ext_clock ftu_ext_clock_decode(const uint8_t b[FTU_MEM_STATUS_LEN]) {
    static const uint32_t rates[4] = { 44100, 48000, 88200, 96000 };
    uint16_t w = (uint16_t)(b[52] | (b[53] << 8));
    ftu_ext_clock c = { !(w & 0x3000), rates[(w >> 8) & 3] };
    return c;
}

// Firmware version from the USB device descriptor's bcdDevice, as the original drivers show it:
// 0x0151 -> "1.5.1" (major in the high byte, then one digit per nibble of the low byte).
static inline void ftu_firmware_string(uint16_t bcd, char *buf, size_t n) {
    snprintf(buf, n, "%u.%u.%u", (unsigned)(bcd >> 12) * 10 + ((bcd >> 8) & 15), (unsigned)(bcd >> 4) & 15, (unsigned)bcd & 15);
}

static inline void ftu_rate_encode(uint32_t rate, uint8_t b[3]) {
    b[0] = (uint8_t)(rate & 0xff); b[1] = (uint8_t)((rate >> 8) & 0xff); b[2] = (uint8_t)((rate >> 16) & 0xff);
}
static inline uint32_t ftu_rate_decode(const uint8_t b[3]) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16);
}
static inline void ftu_le16_encode(int16_t v, uint8_t b[2]) {
    b[0] = (uint8_t)(v & 0xff); b[1] = (uint8_t)((uint16_t)v >> 8);
}
static inline int16_t ftu_le16_decode(const uint8_t b[2]) {
    return (int16_t)(uint16_t)(b[0] | (b[1] << 8));
}

#ifdef __cplusplus
}
#endif
