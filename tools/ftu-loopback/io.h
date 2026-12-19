// Audio I/O for ftu-loopback. Two ways to reach the interface:
//   driver: through the installed driver as a Core Audio device (tests the whole driver path)
//   usb:    straight over USB with the user-space engine (driver not installed / not loaded)
// Both deliver absolute frame indices so the analysis can line output and input up exactly.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef void (*lb_render_cb)(void *ctx, uint64_t out_frame, uint32_t n, float *out);        // 8 ch interleaved
typedef void (*lb_capture_cb)(void *ctx, uint64_t in_frame, uint32_t n, const float *in);

typedef struct lb_io lb_io;

typedef struct {
    const char *mode;
    unsigned lat_in, lat_out, safety_in, safety_out;   // frames, as reported to apps (driver mode)
    unsigned buffer_frames;
} lb_io_info;

int  lb_io_open(lb_io **io, const char *mode, int verbose, char *err, size_t n);
// Sets the rate, mutes direct monitoring and FX, routes DAW n -> Out n at 0 dB, starts streaming.
int  lb_io_start(lb_io *io, uint32_t rate, lb_render_cb render, lb_capture_cb capture, void *ctx, char *err, size_t n);
void lb_io_stop(lb_io *io);
void lb_io_get_info(lb_io *io, lb_io_info *i);
void lb_io_print_stats(lb_io *io, FILE *f);   // backend counters (USB packet stats in usb mode)
void lb_io_close(lb_io *io);                  // restores the mixer state found at open

// Backends (io_usb.c, io_coreaudio.c); io.c picks one by mode name.
typedef struct {
    const char *name;
    int  (*open)(void **impl, int verbose, char *err, size_t n);
    int  (*start)(void *impl, uint32_t rate, lb_render_cb render, lb_capture_cb capture, void *ctx, char *err, size_t n);
    void (*stop)(void *impl);
    void (*info)(void *impl, lb_io_info *i);
    void (*stats)(void *impl, FILE *f);
    void (*close)(void *impl);
} lb_io_ops;
extern const lb_io_ops lb_io_usb_ops;
extern const lb_io_ops lb_io_driver_ops;
