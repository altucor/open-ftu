// User-space USB engine for the M-Audio Fast Track Ultra (8R).
// Backends implementing this API: usb/darwin (native macOS IOKit, default on Mac) and usb/libusb
// (portable: Linux, macOS fallback). A Windows (WinUSB) backend would go in usb/winusb.
// usb/src/ftu_usb_common.c adds the backend-independent helpers on top of ftu_ctl_set/get.
// Used by both the command-line probe tool and the Core Audio HAL plugin.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include "ftu/protocol.h"
#include "ftu/requests.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ftu_dev ftu_dev;

typedef struct {
    uint32_t ring_frames;        // capture/playback ring size in frames, power of two (default 16384)
    uint32_t transfers;          // ISO transfers per direction (default 16)
    uint32_t packets_per_xfer;   // ISO packets per transfer (default 8 = 1 ms at bInterval 1)
    uint32_t out_prime;          // OUT transfers queued before playback follows capture (default 8 = 8 ms playback lead)
    int      realtime_thread;    // try to give the USB event thread real-time priority
    int      clock_source;       // FTU_CLOCK_INTERNAL (default) or FTU_CLOCK_SPDIF: in S/PDIF mode the
                                 // capture interface runs alt 2 and the rate is not set (the device follows the input)
} ftu_stream_config;

// --- device -----------------------------------------------------------------
int  ftu_open(ftu_dev **out, int verbose);          // 0 on success, nonzero backend error otherwise (see ftu_strerror)
void ftu_close(ftu_dev *d);
int  ftu_dump_descriptors(ftu_dev *d, FILE *f);
uint16_t ftu_firmware_bcd(ftu_dev *d);             // bcdDevice from the device descriptor (0x0151 = firmware 1.5.1)
const char *ftu_strerror(int err);

// --- sample rate ------------------------------------------------------------
int  ftu_set_rate(ftu_dev *d, uint32_t rate);       // sets both endpoints
int  ftu_get_rate(ftu_dev *d, uint8_t ep, uint32_t *rate);

// --- mixer (UAC1 class requests on interface 0) ----------------------------
int  ftu_ctl_set(ftu_dev *d, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len);
int  ftu_ctl_get(ftu_dev *d, uint8_t req, uint8_t unit, uint8_t sel, uint8_t ch, void *data, uint16_t len);
// Adapter with the ftu_ctl_write_fn signature (ftu/mixer.h): ctx is the ftu_dev.
int  ftu_ctl_write(void *dev, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len);
int  ftu_matrix_set(ftu_dev *d, int out /*1..8*/, int in /*1..16, 9..16 = DAW*/, int16_t raw);
int  ftu_matrix_get(ftu_dev *d, int out, int in, int16_t *raw);
// DAW channel n -> output n at 0 dB, analog inputs -> outputs muted, FX sends muted.
int  ftu_mixer_init_default(ftu_dev *d);
int  ftu_get_mem_status(ftu_dev *d, uint8_t buf[54]);   // GET_MEM status block (see requests.h)
int  ftu_get_ext_clock(ftu_dev *d, ftu_ext_clock *c);   // S/PDIF lock and rate, decoded from the status block
// Puts the device on a clock while no stream runs. The clock follows the capture interface's alt
// setting, so on S/PDIF this leaves the S/PDIF alt setting selected (no transfers) and the device
// then runs from, and reports, the input's rate; the S/PDIF input also reaches the hardware mixer
// on inputs 7/8 only while it is selected. Stopping a stream returns to it. Read ftu_get_ext_clock
// ~100 ms later. Internal: back to alt setting 0 and sets `rate`.
int  ftu_select_clock(ftu_dev *d, int clock, uint32_t rate);

// --- streaming --------------------------------------------------------------
void ftu_stream_default_config(ftu_stream_config *c);
int  ftu_stream_start(ftu_dev *d, uint32_t rate, const ftu_stream_config *c);
void ftu_stream_stop(ftu_dev *d);
int  ftu_stream_running(ftu_dev *d);

// Monotonic host clock used for anchors: mach_absolute_time() on macOS, ns elsewhere.
uint64_t ftu_host_time(void);
uint64_t ftu_host_to_us(uint64_t host_delta);

// Device-clock anchor: total captured frames and host time of the latest completed IN transfer.
void     ftu_get_anchor(ftu_dev *d, uint64_t *frames, uint64_t *host_time);
uint64_t ftu_capture_frames(ftu_dev *d);
uint64_t ftu_playback_cursor(ftu_dev *d);   // next absolute frame the USB OUT path will send
uint32_t ftu_ring_frames(ftu_dev *d);

// Absolute-frame-indexed ring access, interleaved 8-channel float32.
// capture_read copies frames [frame, frame+n); data older than ring_frames is gone.
void ftu_capture_read(ftu_dev *d, uint64_t frame, uint32_t n, float *dst);
// playback_write stores frames at [frame, frame+n); the OUT path consumes and clears them.
void ftu_playback_write(ftu_dev *d, uint64_t frame, uint32_t n, const float *src);

typedef struct {
    uint64_t in_packets, in_errors, in_empty;
    uint64_t out_packets, out_errors, out_fb_underruns, out_drained;
    uint64_t out_held;              // OUT submissions held back because the queue was already at its depth
    uint32_t last_in_frames;
    uint32_t in_gap_max_us;      // longest time between IN completions (after the first second)
    uint32_t out_queue_min;      // fewest OUT transfers queued when a new one was submitted
    uint64_t in_late, out_late;  // native backend: transfers that missed their frame and had to resync (= audible gap)
    uint32_t in_last_err, out_last_err;   // status code of the most recent failed packet (diagnostics)
    uint64_t in_err_frames;      // frames carried by IN packets that came back with an error status
    uint64_t in_gap_frames;      // silence inserted for IN microframes skipped by a resync (native backend)
    uint64_t out_gap_frames;     // playback frames discarded for OUT microframes skipped by a resync
} ftu_stats;
void ftu_get_stats(ftu_dev *d, ftu_stats *s);

// Test hook: called on the USB thread for every OUT packet (n <= 16 frames) right before it is
// sent, so test signals don't depend on another thread's timing. Set before ftu_stream_start.
typedef void (*ftu_render_fn)(void *ctx, uint64_t frame, uint32_t n, float *dst);
void ftu_set_render(ftu_dev *d, ftu_render_fn fn, void *ctx);

#ifdef __cplusplus
}
#endif
