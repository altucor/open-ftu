// Native macOS USB backend for the Fast Track Ultra engine (implements ftu_usb.h without libusb).
//
// Why: libusb-darwin schedules every isochronous transfer at max(now + 4 ms, next frame), so any
// OUT transfer submitted less than 4 ms ahead silently leaves a gap (heard as a click), and it
// delivers completions on its own normal-priority thread. Here we:
//   * own the CFRunLoop thread that receives completions and give it real-time priority;
//   * keep our own frame counter per direction and schedule every transfer at an explicit
//     bus frame, so playback stays contiguous and lateness is detected and counted;
//   * which lets the playback lead go down to ~2-4 ms instead of 8 ms.
//
// Same streaming model as ftu_usb.c: capture (EP 0x81) is the clock master, every OUT packet
// carries exactly as many frames as the matching IN packet (implicit feedback), and OUT packets
// are never empty.

#include "ftu/usb.h"
#include "ftu/pcm.h"
#include "ftu/requests.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FB_QUEUE 1024
#define MAX_XFERS 64

typedef IOUSBDeviceInterface650 **DevIf;
typedef IOUSBInterfaceInterface650 **IntfIf;

typedef struct xfer {
    struct ftu_dev *d;
    int is_in;
    uint8_t *buf;
    IOUSBIsocFrame *fl;
    uint32_t np;
    uint32_t gap_pkts;             // IN: packets skipped (late resync) right before this transfer
} xfer;

struct ftu_dev {
    DevIf dev;
    IntfIf intf[3];                // interfaces 0..2
    int idle_capture_alt;          // capture alt setting while not streaming (the clock, see ftu_select_clock)
    CFRunLoopSourceRef src[3];
    int verbose;

    // run loop thread
    pthread_t rl_thread;
    CFRunLoopRef rl;
    dispatch_semaphore_t rl_ready;

    // streaming
    ftu_stream_config cfg;
    uint32_t rate;
    int in_maxpkt, out_maxpkt;
    UInt8 in_pipe, out_pipe;
    xfer in_x[MAX_XFERS], out_x[MAX_XFERS];
    xfer *out_free[MAX_XFERS];
    int n_out_free;
    atomic_int out_inflight, in_inflight;
    atomic_int running;
    UInt64 in_next, out_next;      // next bus frame (ms) for each direction
    UInt64 ahead;                  // a transfer must start at least this many ms frames in the future (FTU_AHEAD, default 2)

    // rings
    float *cap_ring, *play_ring;
    uint32_t ring_mask;
    _Atomic uint64_t cap_frames, anchor_frames, anchor_host, play_cursor_pub;
    uint64_t play_cursor;

    uint16_t fb[FB_QUEUE];
    uint32_t fb_head, fb_tail, nominal_acc, gap_acc;

    ftu_stats st;
    uint64_t last_in_host;
    ftu_render_fn render; void *render_ctx;
};

const char *ftu_strerror(int err) {
    static char buf[96];
    snprintf(buf, sizeof(buf), "0x%08x (%s)", (unsigned)err, mach_error_string((mach_error_t)err));
    return buf;
}

uint64_t ftu_host_time(void) { return mach_absolute_time(); }
uint64_t ftu_host_to_us(uint64_t t) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return t * tb.numer / tb.denom / 1000;
}

static kern_return_t set_time_constraint(thread_act_t th) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double ms = 1000000.0 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t pol = {
        .period = (uint32_t)ms, .computation = (uint32_t)(ms * 0.5),
        .constraint = (uint32_t)(ms * 1.0), .preemptible = 1 };
    return thread_policy_set(th, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

// ---------------------------------------------------------------------------
// run loop thread: receives every USB completion

static void noop_timer(CFRunLoopTimerRef t, void *i) { (void)t; (void)i; }

static void *rl_main(void *arg) {
    ftu_dev *d = arg;
    pthread_setname_np("ftu.usb.runloop");
    kern_return_t kr = set_time_constraint(pthread_mach_thread_np(pthread_self()));
    if (d->verbose) fprintf(stderr, "ftu: usb run loop thread realtime: %s\n", kr == KERN_SUCCESS ? "ok" : "failed");
    d->rl = CFRunLoopGetCurrent();
    CFRetain(d->rl);
    // keep the run loop alive even with no sources attached
    CFRunLoopTimerRef t = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, noop_timer, NULL);
    CFRunLoopAddTimer(d->rl, t, kCFRunLoopDefaultMode);
    dispatch_semaphore_signal(d->rl_ready);
    CFRunLoopRun();
    CFRunLoopRemoveTimer(d->rl, t, kCFRunLoopDefaultMode);
    CFRelease(t);
    return NULL;
}

// Runs fn(ctx) on the run loop thread and waits for it (keeps all stream state single-threaded).
typedef struct { void (*fn)(ftu_dev *, void *); ftu_dev *d; void *ctx; dispatch_semaphore_t done; } rl_call;
static void rl_call_perform(void *info) { rl_call *c = info; c->fn(c->d, c->ctx); dispatch_semaphore_signal(c->done); }
static void run_on_rl(ftu_dev *d, void (*fn)(ftu_dev *, void *), void *ctx) {
    rl_call c = { fn, d, ctx, dispatch_semaphore_create(0) };
    CFRunLoopSourceContext sc = { 0 };
    sc.info = &c;
    sc.perform = rl_call_perform;
    CFRunLoopSourceRef s = CFRunLoopSourceCreate(NULL, 0, &sc);
    CFRunLoopAddSource(d->rl, s, kCFRunLoopDefaultMode);
    CFRunLoopSourceSignal(s);
    CFRunLoopWakeUp(d->rl);
    dispatch_semaphore_wait(c.done, DISPATCH_TIME_FOREVER);
    CFRunLoopRemoveSource(d->rl, s, kCFRunLoopDefaultMode);
    CFRelease(s);
    dispatch_release(c.done);
}

// ---------------------------------------------------------------------------
// open / close

static int plugin_query(io_service_t svc, CFUUIDRef type, CFUUIDRef iface, void **out) {
    IOCFPlugInInterface **plug = NULL;
    SInt32 score;
    kern_return_t kr = IOCreatePlugInInterfaceForService(svc, type, kIOCFPlugInInterfaceID, &plug, &score);
    if (kr != KERN_SUCCESS || !plug) return kr ? (int)kr : (int)kIOReturnError;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(iface), out);
    IODestroyPlugInInterface(plug);
    return hr ? (int)kIOReturnUnsupported : 0;
}

static io_service_t find_device(void) {
    const int pids[2] = { FTU_PID_8R, FTU_PID_ULTRA };
    for (int i = 0; i < 2; i++) {
        CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
        int vid = FTU_VID, pid = pids[i];
        CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &vid), p = CFNumberCreate(NULL, kCFNumberIntType, &pid);
        CFDictionarySetValue(m, CFSTR("idVendor"), v);
        CFDictionarySetValue(m, CFSTR("idProduct"), p);
        CFRelease(v); CFRelease(p);
        io_service_t s = IOServiceGetMatchingService(MACH_PORT_NULL, m);   // consumes m
        if (s) return s;
    }
    return 0;
}

int ftu_open(ftu_dev **out, int verbose) {
    io_service_t svc = find_device();
    if (!svc) return (int)kIOReturnNoDevice;
    ftu_dev *d = calloc(1, sizeof(*d));
    if (!d) { IOObjectRelease(svc); return (int)kIOReturnNoMemory; }
    d->verbose = verbose;

    int r = plugin_query(svc, kIOUSBDeviceUserClientTypeID, kIOUSBDeviceInterfaceID650, (void **)&d->dev);
    IOObjectRelease(svc);
    if (r) { free(d); return r; }
    IOReturn kr = (*d->dev)->USBDeviceOpen(d->dev);
    if (kr != kIOReturnSuccess && kr != kIOReturnExclusiveAccess) {   // control requests work without exclusive open
        if (verbose) fprintf(stderr, "ftu: USBDeviceOpen: %s\n", ftu_strerror(kr));
        (*d->dev)->Release(d->dev); free(d); return (int)kr;
    }

    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                      kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it;
    if ((kr = (*d->dev)->CreateInterfaceIterator(d->dev, &req, &it)) != kIOReturnSuccess) { ftu_close(d); return (int)kr; }
    io_service_t is;
    while ((is = IOIteratorNext(it))) {
        IntfIf intf = NULL;
        if (plugin_query(is, kIOUSBInterfaceUserClientTypeID, kIOUSBInterfaceInterfaceID650, (void **)&intf) == 0) {
            UInt8 num = 0xff;
            (*intf)->GetInterfaceNumber(intf, &num);
            if (num <= FTU_IFACE_CAPTURE && !d->intf[num]) d->intf[num] = intf;
            else (*intf)->Release(intf);
        }
        IOObjectRelease(is);
    }
    IOObjectRelease(it);

    for (int i = FTU_IFACE_PLAYBACK; i <= FTU_IFACE_CAPTURE; i++) {
        if (!d->intf[i]) { if (verbose) fprintf(stderr, "ftu: interface %d missing\n", i); ftu_close(d); return (int)kIOReturnNotFound; }
        if ((kr = (*d->intf[i])->USBInterfaceOpen(d->intf[i])) != kIOReturnSuccess) {
            if (verbose) fprintf(stderr, "ftu: open interface %d: %s\n", i, ftu_strerror(kr));
            ftu_close(d); return (int)kr;
        }
    }

    d->rl_ready = dispatch_semaphore_create(0);
    pthread_create(&d->rl_thread, NULL, rl_main, d);
    dispatch_semaphore_wait(d->rl_ready, DISPATCH_TIME_FOREVER);
    for (int i = FTU_IFACE_PLAYBACK; i <= FTU_IFACE_CAPTURE; i++) {
        if ((kr = (*d->intf[i])->CreateInterfaceAsyncEventSource(d->intf[i], &d->src[i])) != kIOReturnSuccess) { ftu_close(d); return (int)kr; }
        CFRunLoopAddSource(d->rl, d->src[i], kCFRunLoopDefaultMode);
    }
    *out = d;
    return 0;
}

void ftu_close(ftu_dev *d) {
    if (!d) return;
    ftu_stream_stop(d);
    for (int i = 0; i < 3; i++) {
        if (d->src[i] && d->rl) CFRunLoopRemoveSource(d->rl, d->src[i], kCFRunLoopDefaultMode);
        if (d->intf[i]) { (*d->intf[i])->USBInterfaceClose(d->intf[i]); (*d->intf[i])->Release(d->intf[i]); }
    }
    if (d->rl) { CFRunLoopStop(d->rl); pthread_join(d->rl_thread, NULL); CFRelease(d->rl); }
    if (d->rl_ready) dispatch_release(d->rl_ready);
    if (d->dev) { (*d->dev)->USBDeviceClose(d->dev); (*d->dev)->Release(d->dev); }
    free(d->cap_ring); free(d->play_ring);
    for (int i = 0; i < MAX_XFERS; i++) { free(d->in_x[i].buf); free(d->in_x[i].fl); free(d->out_x[i].buf); free(d->out_x[i].fl); }
    free(d);
}

uint16_t ftu_firmware_bcd(ftu_dev *d) {
    UInt16 rel = 0;
    (*d->dev)->GetDeviceReleaseNumber(d->dev, &rel);
    return rel;
}

int ftu_dump_descriptors(ftu_dev *d, FILE *f) {
    UInt16 vid = 0, pid = 0, rel = 0; UInt8 speed = 0;
    (*d->dev)->GetDeviceVendor(d->dev, &vid);
    (*d->dev)->GetDeviceProduct(d->dev, &pid);
    (*d->dev)->GetDeviceReleaseNumber(d->dev, &rel);
    (*d->dev)->GetDeviceSpeed(d->dev, &speed);
    fprintf(f, "Device %04x:%04x bcdDevice %x speed %d (native backend, raw descriptors)\n", vid, pid, rel, speed);
    IOUSBConfigurationDescriptorPtr cd;
    IOReturn kr = (*d->dev)->GetConfigurationDescriptorPtr(d->dev, 0, &cd);
    if (kr) return (int)kr;
    const uint8_t *p = (const uint8_t *)cd;
    uint16_t total = (uint16_t)(p[2] | p[3] << 8);
    for (uint16_t x = 0; x + 2 <= total; ) {
        uint8_t len = p[x];
        if (len < 2 || x + len > total) break;
        fprintf(f, "%s", p[x + 1] == 4 ? "\n iface:" : (p[x + 1] == 5 ? "   ep:" : "   "));
        for (int k = 0; k < len; k++) fprintf(f, " %02x", p[x + k]);
        fprintf(f, "\n");
        x += len;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// control requests

static int ctl(ftu_dev *d, ftu_setup s, void *data) {
    IOUSBDevRequestTO r = { s.bmRequestType, s.bRequest, s.wValue, s.wIndex, s.wLength, data, 0, 1000, 1000 };
    IOReturn kr = (*d->dev)->DeviceRequestTO(d->dev, &r);
    return kr == kIOReturnSuccess ? 0 : (int)kr;
}

int ftu_set_rate(ftu_dev *d, uint32_t rate) {
    uint8_t b[3];
    ftu_rate_encode(rate, b);
    int r = ctl(d, ftu_setup_rate(0, FTU_EP_PLAYBACK), b);
    if (r) return r;
    return ctl(d, ftu_setup_rate(0, FTU_EP_CAPTURE), b);
}

int ftu_get_rate(ftu_dev *d, uint8_t ep, uint32_t *rate) {
    uint8_t b[3] = {0};
    int r = ctl(d, ftu_setup_rate(1, ep), b);
    if (!r) *rate = ftu_rate_decode(b);
    return r;
}

int ftu_ctl_set(ftu_dev *d, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len) {
    return ctl(d, ftu_setup_unit(UAC_SET_CUR, unit, sel, ch, len), (void *)data);
}
int ftu_ctl_get(ftu_dev *d, uint8_t req, uint8_t unit, uint8_t sel, uint8_t ch, void *data, uint16_t len) {
    return ctl(d, ftu_setup_unit(req, unit, sel, ch, len), data);
}
int ftu_select_clock(ftu_dev *d, int clock, uint32_t rate) {
    if (atomic_load(&d->running)) return (int)kIOReturnBusy;
    IntfIf i = d->intf[FTU_IFACE_CAPTURE];
    d->idle_capture_alt = clock == FTU_CLOCK_SPDIF ? FTU_ALT_CAPTURE_SPDIF : 0;
    IOReturn kr = (*i)->SetAlternateInterface(i, (UInt8)d->idle_capture_alt);
    if (kr || clock == FTU_CLOCK_SPDIF) return (int)kr;
    return ftu_set_rate(d, rate);
}

int ftu_get_mem_status(ftu_dev *d, uint8_t buf[54]) { return ctl(d, ftu_setup_mem_status(), buf); }

// ---------------------------------------------------------------------------
// streaming

void ftu_stream_default_config(ftu_stream_config *c) {
    c->ring_frames = 16384;
    c->transfers = 16;
    c->packets_per_xfer = 8;     // 1 ms per transfer
    c->out_prime = 5;            // 5 ms playback lead (tolerates ~3 ms scheduling stalls)
    c->realtime_thread = 1;
    c->clock_source = FTU_CLOCK_INTERNAL;
    const char *e;
    if ((e = getenv("FTU_XFERS")) && atoi(e) > 0) c->transfers = (uint32_t)atoi(e);
    if ((e = getenv("FTU_PKTS")) && atoi(e) > 0) c->packets_per_xfer = (uint32_t)atoi(e);
    if ((e = getenv("FTU_PRIME")) && atoi(e) > 0) c->out_prime = (uint32_t)atoi(e);
}

static uint32_t nominal_packet_frames(ftu_dev *d) { return ftu_nominal_packet_frames(&d->nominal_acc, d->rate, 8000); }

static UInt64 bus_frame(ftu_dev *d) {
    UInt64 f = 0; AbsoluteTime at;
    (*d->intf[FTU_IFACE_CAPTURE])->GetBusFrameNumber(d->intf[FTU_IFACE_CAPTURE], &f, &at);
    return f;
}

// Picks the start frame for a transfer; if we are too late, resync and count it (that is a gap).
// *gap_ms gets the number of bus frames (ms) skipped. The callers keep the ring indices in step
// with the skip (silence in, discarded out), so a resync is a dropout but never shifts the
// alignment between playback and capture. (Before, every IN resync made the round trip 1 ms
// shorter and every OUT resync 1 ms longer, for the rest of the stream.)
static UInt64 schedule(ftu_dev *d, UInt64 *next, uint64_t *late_counter, uint32_t ms, uint32_t *gap_ms) {
    UInt64 now = bus_frame(d);
    *gap_ms = 0;
    if (*next < now + d->ahead) {
        (*late_counter)++;
        UInt64 to = now + d->ahead + 1;
        *gap_ms = (uint32_t)(to - *next);
        *next = to;
    }
    UInt64 f = *next;
    *next += ms;
    return f;
}

// Frames the device moved in `pkts` microframes we did not transfer (nominal rate).
static uint32_t gap_packet_frames(ftu_dev *d) { return ftu_nominal_packet_frames(&d->gap_acc, d->rate, 8000); }

static void in_cb(void *refcon, IOReturn result, void *arg0);
static void out_cb(void *refcon, IOReturn result, void *arg0);

static int submit_in(ftu_dev *d, xfer *x) {
    for (uint32_t i = 0; i < x->np; i++) { x->fl[i].frReqCount = (UInt16)d->in_maxpkt; x->fl[i].frActCount = 0; x->fl[i].frStatus = 0; }
    uint32_t gap;
    UInt64 f = schedule(d, &d->in_next, &d->st.in_late, x->np / 8, &gap);
    x->gap_pkts = gap * 8;
    IOReturn kr = (*d->intf[FTU_IFACE_CAPTURE])->ReadIsochPipeAsync(d->intf[FTU_IFACE_CAPTURE], d->in_pipe, x->buf, f,
                                                                    x->np, x->fl, in_cb, x);
    if (kr == kIOReturnSuccess) atomic_fetch_add(&d->in_inflight, 1);
    return (int)kr;
}

// Next OUT packet size: mirrors the IN packet the device sent (implicit feedback).
static uint32_t next_out_size(ftu_dev *d) {
    if (d->fb_tail != d->fb_head) { uint32_t n = d->fb[d->fb_tail & (FB_QUEUE - 1)]; d->fb_tail++; return n; }
    d->st.out_fb_underruns++;
    return nominal_packet_frames(d);
}

static int submit_out(ftu_dev *d, xfer *x) {
    uint32_t max_frames = (uint32_t)d->out_maxpkt / FTU_BYTES_PER_FRAME;
    uint8_t *p = x->buf;
    uint32_t gap;
    UInt64 f = schedule(d, &d->out_next, &d->st.out_late, x->np / 8, &gap);
    // Skipped microframes: their frames are never played. Discard them so ring index -> playout
    // time stays the same as before the gap.
    for (uint32_t i = 0; i < gap * 8; i++) {
        uint32_t n = next_out_size(d);
        for (uint32_t k = 0; k < n; k++)
            memset(&d->play_ring[((d->play_cursor + k) & d->ring_mask) * FTU_CHANNELS], 0, sizeof(float) * FTU_CHANNELS);
        d->play_cursor += n;
        d->st.out_gap_frames += n;
    }
    for (uint32_t i = 0; i < x->np; i++) {
        uint32_t n = next_out_size(d);
        if (n < 1) n = 1;                     // never an empty OUT packet
        if (n > max_frames) n = max_frames;
        if (d->render) {
            float tmp[16 * FTU_CHANNELS];
            d->render(d->render_ctx, d->play_cursor, n > 16 ? 16 : n, tmp);
            ftu_playback_write(d, d->play_cursor, n > 16 ? 16 : n, tmp);
        }
        for (uint32_t k = 0; k < n; k++) {
            float *src = &d->play_ring[((d->play_cursor + k) & d->ring_mask) * FTU_CHANNELS];
            for (int c = 0; c < FTU_CHANNELS; c++) { ftu_float_to_s24le(src[c], p); src[c] = 0.0f; p += 3; }
        }
        d->play_cursor += n;
        x->fl[i].frReqCount = (UInt16)(n * FTU_BYTES_PER_FRAME);   // OUT data is packed back to back
        x->fl[i].frActCount = 0; x->fl[i].frStatus = 0;
    }
    atomic_store(&d->play_cursor_pub, d->play_cursor);
    IOReturn kr = (*d->intf[FTU_IFACE_PLAYBACK])->WriteIsochPipeAsync(d->intf[FTU_IFACE_PLAYBACK], d->out_pipe, x->buf, f,
                                                                      x->np, x->fl, out_cb, x);
    if (kr == kIOReturnSuccess) atomic_fetch_add(&d->out_inflight, 1);
    else d->st.out_errors++;
    return (int)kr;
}

// One OUT transfer per IN transfer keeps the playback queue at its start depth (ahead + 1 +
// out_prime ms), which the driver's output safety offset is sized for. After a stall the IN
// completions arrive in a burst; submitting one OUT for each would stack them after the resync
// point and leave the queue deeper for the rest of the stream, so the HAL's writes land behind
// the send cursor and every few cycles a few frames are lost (crackle). Hold OUT back instead
// while the queue is already that deep; the spare feedback sizes just wait in the queue.
static int out_queue_full(ftu_dev *d) {
    UInt64 depth_ms = d->ahead + 1 + d->cfg.out_prime * d->cfg.packets_per_xfer / 8;
    return d->out_next > bus_frame(d) + depth_ms;
}

static void pump_out(ftu_dev *d) {
    uint32_t np = d->cfg.packets_per_xfer;
    if (d->n_out_free > 0 && d->fb_head - d->fb_tail >= np && d->st.in_packets > 8000) {
        uint32_t q = (uint32_t)atomic_load(&d->out_inflight);
        if (q < d->st.out_queue_min) d->st.out_queue_min = q;
    }
    while (d->n_out_free > 0 && d->fb_head - d->fb_tail >= np) {
        if (out_queue_full(d)) { d->st.out_held++; return; }
        xfer *x = d->out_free[--d->n_out_free];
        if (submit_out(d, x) != 0) { d->out_free[d->n_out_free++] = x; return; }
    }
}

static void in_cb(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    xfer *x = refcon; ftu_dev *d = x->d;
    atomic_fetch_sub(&d->in_inflight, 1);
    if (!atomic_load(&d->running) || result == kIOReturnAborted || result == kIOReturnNoDevice) return;
    uint64_t pos = atomic_load(&d->cap_frames);
    // Microframes skipped by a late resync before this transfer: the device sent audio we never
    // received. Fill with silence at the nominal rate (and feed the OUT mirror the same sizes) so
    // capture indices keep matching real time.
    for (uint32_t i = 0; i < x->gap_pkts; i++) {
        uint32_t n = gap_packet_frames(d);
        for (uint32_t f = 0; f < n; f++) memset(&d->cap_ring[((pos + f) & d->ring_mask) * FTU_CHANNELS], 0, sizeof(float) * FTU_CHANNELS);
        pos += n;
        d->st.in_gap_frames += n;
        if (d->fb_head - d->fb_tail < FB_QUEUE) { d->fb[d->fb_head & (FB_QUEUE - 1)] = (uint16_t)n; d->fb_head++; }
    }
    x->gap_pkts = 0;
    for (uint32_t i = 0; i < x->np; i++) {
        uint32_t n = 0;
        d->st.in_packets++;
        if (x->fl[i].frStatus == kIOReturnSuccess || x->fl[i].frStatus == kIOReturnUnderrun) n = x->fl[i].frActCount / FTU_BYTES_PER_FRAME;
        else {
            // The device did send this microframe's audio; we just can't trust it. Keep the
            // timeline: silence of the same length (nominal if unknown), mirrored on OUT too.
            d->st.in_errors++;
            d->st.in_last_err = (uint32_t)x->fl[i].frStatus;
            d->st.in_err_frames += x->fl[i].frActCount / FTU_BYTES_PER_FRAME;
            uint32_t k = x->fl[i].frActCount / FTU_BYTES_PER_FRAME;
            if (!k) k = gap_packet_frames(d);
            for (uint32_t f = 0; f < k; f++) memset(&d->cap_ring[((pos + f) & d->ring_mask) * FTU_CHANNELS], 0, sizeof(float) * FTU_CHANNELS);
            pos += k;
            if (d->fb_head - d->fb_tail < FB_QUEUE) { d->fb[d->fb_head & (FB_QUEUE - 1)] = (uint16_t)k; d->fb_head++; }
            continue;
        }
        if (!n) d->st.in_empty++;
        const uint8_t *src = x->buf + (size_t)i * d->in_maxpkt;    // IN data sits at reqCount offsets
        for (uint32_t f = 0; f < n; f++) {
            float *dst = &d->cap_ring[((pos + f) & d->ring_mask) * FTU_CHANNELS];
            for (int c = 0; c < FTU_CHANNELS; c++) { dst[c] = ftu_s24le_to_float(src); src += 3; }
        }
        pos += n;
        if (n && d->fb_head - d->fb_tail < FB_QUEUE) { d->fb[d->fb_head & (FB_QUEUE - 1)] = (uint16_t)n; d->fb_head++; }
        d->st.last_in_frames = n;
    }
    uint64_t now = ftu_host_time();
    if (d->last_in_host && d->st.in_packets > 8000) {
        uint64_t gap = ftu_host_to_us(now - d->last_in_host);
        if (gap > d->st.in_gap_max_us) d->st.in_gap_max_us = (uint32_t)gap;
    }
    d->last_in_host = now;
    atomic_store(&d->cap_frames, pos);
    atomic_store(&d->anchor_host, now);
    atomic_store(&d->anchor_frames, pos);
    submit_in(d, x);
    pump_out(d);
}

static void out_cb(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    xfer *x = refcon; ftu_dev *d = x->d;
    int left = atomic_fetch_sub(&d->out_inflight, 1) - 1;
    if (!atomic_load(&d->running) || result == kIOReturnAborted || result == kIOReturnNoDevice) return;
    for (uint32_t i = 0; i < x->np; i++) {
        d->st.out_packets++;
        if (x->fl[i].frStatus != kIOReturnSuccess) { d->st.out_errors++; d->st.out_last_err = (uint32_t)x->fl[i].frStatus; }
    }
    if (left == 0) d->st.out_drained++;
    d->out_free[d->n_out_free++] = x;
    pump_out(d);
}

static int find_pipe(IntfIf intf, uint8_t ep, UInt8 *pipe, int *maxpkt) {
    UInt8 n = 0;
    (*intf)->GetNumEndpoints(intf, &n);
    for (UInt8 i = 1; i <= n; i++) {
        UInt8 dir, num, type, interval; UInt16 mps;
        if ((*intf)->GetPipeProperties(intf, i, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess) continue;
        if ((num | (dir == kUSBIn ? 0x80 : 0)) == ep) { *pipe = i; *maxpkt = mps; return 0; }
    }
    return -1;
}

typedef struct { int result; } start_ctx;
static void start_on_rl(ftu_dev *d, void *arg) {
    start_ctx *sc = arg;
    uint32_t nx = d->cfg.transfers;
    atomic_store(&d->running, 1);
    UInt64 now = bus_frame(d);
    d->in_next = d->out_next = now + d->ahead + 1;
    for (uint32_t i = 0; i < nx; i++) {
        int r = submit_in(d, &d->in_x[i]);
        if (r) { sc->result = r; return; }
    }
    d->n_out_free = 0;
    for (uint32_t i = 0; i < nx; i++) {
        if (i < d->cfg.out_prime) {
            int r = submit_out(d, &d->out_x[i]);      // primed with nominal sizes
            if (r) { sc->result = r; return; }
        } else d->out_free[d->n_out_free++] = &d->out_x[i];
    }
    d->st.out_fb_underruns = 0;
    sc->result = 0;
}

int ftu_stream_running(ftu_dev *d) { return atomic_load(&d->running); }

int ftu_stream_start(ftu_dev *d, uint32_t rate, const ftu_stream_config *cfg) {
    if (atomic_load(&d->running)) return (int)kIOReturnBusy;
    if (cfg) d->cfg = *cfg; else ftu_stream_default_config(&d->cfg);
    uint32_t rf = d->cfg.ring_frames;
    if (!rf || (rf & (rf - 1))) return (int)kIOReturnBadArgument;
    if (d->cfg.packets_per_xfer < 8 || d->cfg.packets_per_xfer % 8) d->cfg.packets_per_xfer = 8;   // whole ms frames
    if (d->cfg.transfers > MAX_XFERS) d->cfg.transfers = MAX_XFERS;
    if (d->cfg.out_prime < 1) d->cfg.out_prime = 1;
    if (d->cfg.out_prime > d->cfg.transfers) d->cfg.out_prime = d->cfg.transfers;
    d->rate = rate;
    const char *ea = getenv("FTU_AHEAD");
    d->ahead = (ea && atoi(ea) >= 2) ? (UInt64)atoi(ea) : 2;   // 1 ms ahead was rejected by the controller on hardware
    // OUT is submitted ~1 ms after the IN data it mirrors, so the lead must exceed the minimum schedule-ahead.
    if (d->cfg.out_prime < d->ahead + 2) d->cfg.out_prime = (uint32_t)d->ahead + 2;

    IOReturn kr;
    if ((kr = (*d->intf[FTU_IFACE_PLAYBACK])->SetAlternateInterface(d->intf[FTU_IFACE_PLAYBACK], FTU_ALT_STREAM))) return (int)kr;
    const int spdif = d->cfg.clock_source == FTU_CLOCK_SPDIF;
    if ((kr = (*d->intf[FTU_IFACE_CAPTURE])->SetAlternateInterface(d->intf[FTU_IFACE_CAPTURE], ftu_capture_alt(d->cfg.clock_source)))) return (int)kr;
    int r;
    if (!spdif && (r = ftu_set_rate(d, rate))) return r;    // on S/PDIF the device takes the rate from the input
    if (find_pipe(d->intf[FTU_IFACE_CAPTURE], FTU_EP_CAPTURE, &d->in_pipe, &d->in_maxpkt) ||
        find_pipe(d->intf[FTU_IFACE_PLAYBACK], FTU_EP_PLAYBACK, &d->out_pipe, &d->out_maxpkt)) return (int)kIOReturnNotFound;
    if (d->verbose)
        fprintf(stderr, "ftu: native backend, rate %u (%s clock), maxpkt in %d out %d, %u transfers x %u packets, playback lead %u ms, schedule-ahead %llu ms\n",
                rate, spdif ? "S/PDIF" : "internal", d->in_maxpkt, d->out_maxpkt, d->cfg.transfers, d->cfg.packets_per_xfer, d->cfg.out_prime * d->cfg.packets_per_xfer / 8, (unsigned long long)d->ahead);

    free(d->cap_ring); free(d->play_ring);
    d->cap_ring = calloc((size_t)rf * FTU_CHANNELS, sizeof(float));
    d->play_ring = calloc((size_t)rf * FTU_CHANNELS, sizeof(float));
    if (!d->cap_ring || !d->play_ring) return (int)kIOReturnNoMemory;
    d->ring_mask = rf - 1;
    atomic_store(&d->cap_frames, 0); atomic_store(&d->anchor_frames, 0); atomic_store(&d->anchor_host, ftu_host_time());
    d->play_cursor = 0; atomic_store(&d->play_cursor_pub, 0);
    d->fb_head = d->fb_tail = 0; d->nominal_acc = 0; d->gap_acc = 0;
    memset(&d->st, 0, sizeof(d->st)); d->st.out_queue_min = 1000; d->last_in_host = 0;
    atomic_store(&d->in_inflight, 0); atomic_store(&d->out_inflight, 0);

    uint32_t np = d->cfg.packets_per_xfer;
    for (uint32_t i = 0; i < d->cfg.transfers; i++) {
        xfer *xs[2] = { &d->in_x[i], &d->out_x[i] };
        for (int k = 0; k < 2; k++) {
            xfer *x = xs[k];
            free(x->buf); free(x->fl);
            x->d = d; x->is_in = (k == 0); x->np = np;
            x->buf = calloc(np, (size_t)(k == 0 ? d->in_maxpkt : d->out_maxpkt));
            x->fl = calloc(np, sizeof(IOUSBIsocFrame));
            if (!x->buf || !x->fl) return (int)kIOReturnNoMemory;
        }
    }
    start_ctx sc = { 0 };
    run_on_rl(d, start_on_rl, &sc);
    if (sc.result) { if (d->verbose) fprintf(stderr, "ftu: start failed: %s\n", ftu_strerror(sc.result)); ftu_stream_stop(d); }
    return sc.result;
}

static void stop_on_rl(ftu_dev *d, void *arg) {
    (void)arg;
    atomic_store(&d->running, 0);
    (*d->intf[FTU_IFACE_CAPTURE])->AbortPipe(d->intf[FTU_IFACE_CAPTURE], d->in_pipe);
    (*d->intf[FTU_IFACE_PLAYBACK])->AbortPipe(d->intf[FTU_IFACE_PLAYBACK], d->out_pipe);
}

void ftu_stream_stop(ftu_dev *d) {
    if (!d->rl || !d->in_pipe) return;
    if (atomic_load(&d->running)) {
        run_on_rl(d, stop_on_rl, NULL);
        for (int i = 0; i < 200 && (atomic_load(&d->in_inflight) > 0 || atomic_load(&d->out_inflight) > 0); i++) usleep(5000);
    }
    (*d->intf[FTU_IFACE_PLAYBACK])->SetAlternateInterface(d->intf[FTU_IFACE_PLAYBACK], 0);
    (*d->intf[FTU_IFACE_CAPTURE])->SetAlternateInterface(d->intf[FTU_IFACE_CAPTURE], (UInt8)d->idle_capture_alt);
    d->in_pipe = d->out_pipe = 0;
}

void ftu_get_anchor(ftu_dev *d, uint64_t *frames, uint64_t *host) {
    uint64_t h1, f, h2;
    do { h1 = atomic_load(&d->anchor_host); f = atomic_load(&d->anchor_frames); h2 = atomic_load(&d->anchor_host); } while (h1 != h2);
    *frames = f; *host = h1;
}
uint64_t ftu_capture_frames(ftu_dev *d) { return atomic_load(&d->cap_frames); }
uint64_t ftu_playback_cursor(ftu_dev *d) { return atomic_load(&d->play_cursor_pub); }
uint32_t ftu_ring_frames(ftu_dev *d) { return d->ring_mask + 1; }
void ftu_capture_read(ftu_dev *d, uint64_t frame, uint32_t n, float *dst) {
    for (uint32_t i = 0; i < n; i++)
        memcpy(dst + (size_t)i * FTU_CHANNELS, &d->cap_ring[((frame + i) & d->ring_mask) * FTU_CHANNELS], sizeof(float) * FTU_CHANNELS);
}
void ftu_playback_write(ftu_dev *d, uint64_t frame, uint32_t n, const float *src) {
    for (uint32_t i = 0; i < n; i++)
        memcpy(&d->play_ring[((frame + i) & d->ring_mask) * FTU_CHANNELS], src + (size_t)i * FTU_CHANNELS, sizeof(float) * FTU_CHANNELS);
}
void ftu_get_stats(ftu_dev *d, ftu_stats *s) { *s = d->st; }
void ftu_set_render(ftu_dev *d, ftu_render_fn fn, void *ctx) { d->render = fn; d->render_ctx = ctx; }
