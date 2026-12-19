// ftu-loopback I/O straight over USB with the user-space engine.
#include "io.h"
#include "ftu/mixer.h"
#include "ftu/usb.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CoreAudio/CoreAudio.h>
#endif

#ifndef FTU_BUNDLE_ID_PREFIX
#define FTU_BUNDLE_ID_PREFIX "org.openftu"
#endif
#define kPropRelease 'frel'
#define LEASE_SEC 900          // the driver takes the device back by itself after this, even if we crash

// Asks the installed driver (if any) to release the USB device for `sec` seconds (0 = take it back).
// Returns 1 if a driver answered, 0 if none is installed, -1 if an installed driver cannot release.
static int driver_release(int sec) {
#ifdef __APPLE__
    CFStringRef bid = CFSTR(FTU_BUNDLE_ID_PREFIX ".driver");
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyTranslateBundleIDToPlugIn, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectID plug = kAudioObjectUnknown;
    UInt32 sz = sizeof(plug);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(bid), &bid, &sz, &plug) || plug == kAudioObjectUnknown) {
        // Not our current driver. An older build (or another driver) may still own the device.
        CFStringRef uid = CFSTR("FTUltra8R_UID");
        AudioObjectPropertyAddress t = { kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        AudioObjectID dev = kAudioObjectUnknown;
        sz = sizeof(dev);
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &t, sizeof(uid), &uid, &sz, &dev);
        return dev != kAudioObjectUnknown ? -1 : 0;
    }
    AudioObjectPropertyAddress r = { kPropRelease, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    SInt32 v = sec;
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    OSStatus st = AudioObjectSetPropertyData(plug, &r, 0, NULL, sizeof(n), &n);
    CFRelease(n);
    return st ? -1 : 1;
#else
    (void)sec;
    return 0;
#endif
}

typedef struct {
    ftu_dev *d;
    lb_render_cb render;
    lb_capture_cb capture;
    void *ctx;
    pthread_t poll;
    atomic_int run;
    uint32_t rate;
    int released;              // the driver let go of the device for us; give it back at close
} usb_io;

static void render_thunk(void *ctx, uint64_t frame, uint32_t n, float *dst) {
    usb_io *u = ctx;
    u->render(u->ctx, frame, n, dst);
}

// The engine has no capture callback; poll its ring every 2 ms (it holds 16384 frames).
static void *poll_main(void *arg) {
    usb_io *u = arg;
    uint64_t rd = 0;
    static float buf[512 * FTU_CHANNELS];
    while (atomic_load(&u->run)) {
        uint64_t have = ftu_capture_frames(u->d);
        if (have - rd > ftu_ring_frames(u->d) - 512) rd = have - 512;   // fell behind: the gap shows up as a discontinuity
        while (have > rd) {
            uint32_t k = (uint32_t)((have - rd) > 512 ? 512 : (have - rd));
            ftu_capture_read(u->d, rd, k, buf);
            u->capture(u->ctx, rd, k, buf);
            rd += k;
        }
        usleep(2000);
    }
    return NULL;
}

static int usb_open(void **impl, int verbose, char *err, size_t n) {
    usb_io *x = calloc(1, sizeof(*x));
    int drv = driver_release(LEASE_SEC);
    if (drv < 0) {
        snprintf(err, n, "an installed driver owns the device and cannot release it (older build?). Install the current open-ftu driver, or use --mode driver");
        free(x);
        return 1;
    }
    x->released = drv > 0;
    int r = -1;
    for (int i = 0; i < (drv > 0 ? 30 : 1); i++) {       // the driver lets go within about a second
        if (!(r = ftu_open(&x->d, verbose && i == 0))) break;
        usleep(200000);
    }
    if (r) {
        snprintf(err, n, "USB open failed: %s. Is the interface connected and powered?", ftu_strerror(r));
        if (x->released) driver_release(0);
        free(x);
        return 1;
    }
    *impl = x;
    return 0;
}

static int usb_start(void *impl, uint32_t rate, lb_render_cb render, lb_capture_cb capture, void *ctx, char *err, size_t n) {
    usb_io *u = impl;
    u->render = render; u->capture = capture; u->ctx = ctx; u->rate = rate;
    ftu_mix m;
    ftu_mix_defaults(&m);
    int r = ftu_mix_apply_all(ftu_ctl_write, u->d, &m);
    if (r) { snprintf(err, n, "mixer setup failed: %s", ftu_strerror(r)); return 1; }
    ftu_set_render(u->d, render_thunk, u);
    ftu_stream_config c;
    ftu_stream_default_config(&c);
    if ((r = ftu_stream_start(u->d, rate, &c))) { snprintf(err, n, "stream start failed: %s", ftu_strerror(r)); return 1; }
    atomic_store(&u->run, 1);
    pthread_create(&u->poll, NULL, poll_main, u);
    return 0;
}

static void usb_stop(void *impl) {
    usb_io *u = impl;
    if (atomic_exchange(&u->run, 0)) pthread_join(u->poll, NULL);
    ftu_stream_stop(u->d);
}

static void usb_info(void *impl, lb_io_info *i) {
    usb_io *u = impl;
    memset(i, 0, sizeof(*i));
    i->mode = "usb";
    ftu_stream_config c;
    ftu_stream_default_config(&c);
    i->buffer_frames = (unsigned)((uint64_t)u->rate * c.out_prime * c.packets_per_xfer / 8000);
}

static void usb_stats(void *impl, FILE *f) {
    ftu_stats s;
    ftu_get_stats(((usb_io *)impl)->d, &s);
    fprintf(f, "  usb: in pkts %llu err %llu empty %llu | out pkts %llu err %llu fb-underrun %llu drained %llu | late in %llu out %llu | longest IN gap %u us\n",
            (unsigned long long)s.in_packets, (unsigned long long)s.in_errors, (unsigned long long)s.in_empty,
            (unsigned long long)s.out_packets, (unsigned long long)s.out_errors, (unsigned long long)s.out_fb_underruns,
            (unsigned long long)s.out_drained, (unsigned long long)s.in_late, (unsigned long long)s.out_late, s.in_gap_max_us);
    if (s.in_late || s.out_late)
        fprintf(f, "  usb: resyncs kept the timeline: %llu frames of silence inserted (in), %llu frames discarded (out)\n",
                (unsigned long long)s.in_gap_frames, (unsigned long long)s.out_gap_frames);
    if (s.in_errors || s.out_errors)
        fprintf(f, "  usb: last error status in 0x%08x out 0x%08x, frames in errored IN packets %llu\n",
                s.in_last_err, s.out_last_err, (unsigned long long)s.in_err_frames);
}

static void usb_close(void *impl) {
    usb_io *u = impl;
    ftu_close(u->d);   // the driver restores the user's mixer the next time it opens the device
    if (u->released) driver_release(0);
    free(u);
}

const lb_io_ops lb_io_usb_ops = { "usb", usb_open, usb_start, usb_stop, usb_info, usb_stats, usb_close };
