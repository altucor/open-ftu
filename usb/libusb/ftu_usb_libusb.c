// User-space USB engine for the M-Audio Fast Track Ultra (8R). See ftu_usb.h.
//
// Streaming model (mirrors Linux snd-usb-audio with QUIRK_FLAG_GENERIC_IMPLICIT_FB):
//   * capture EP 0x81 is asynchronous: the device is the clock master;
//   * every completed IN packet's frame count is queued, and the next OUT packets
//     use exactly those counts (implicit feedback);
//   * OUT packets are never empty: a 0-byte OUT packet stops the device for good.

#include "ftu/usb.h"
#include "ftu/pcm.h"
#include "ftu/requests.h"
#include <libusb.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#endif

#define CTL_TIMEOUT_MS 1000
#define FB_QUEUE 1024             // power of two

struct ftu_dev {
    libusb_context *ctx;
    libusb_device_handle *h;
    int verbose;
    int claimed[4];
    int idle_capture_alt;          // capture alt setting while not streaming (the clock, see ftu_select_clock)

    // streaming
    ftu_stream_config cfg;
    uint32_t rate;
    int in_maxpkt, out_maxpkt;
    int pkts_per_ms;              // ISO packets per millisecond (8 at bInterval 1, high speed)
    struct libusb_transfer **in_x, **out_x;
    struct libusb_transfer *out_free[64];  // idle OUT transfers, waiting for IN packet sizes
    int n_out_free;
    atomic_int out_inflight;           // OUT transfers queued at the host controller
    uint8_t *in_buf, *out_buf;
    pthread_t thread;
    atomic_int running;
    atomic_int in_flight;

    // rings (absolute-frame indexed, interleaved float)
    float *cap_ring, *play_ring;
    uint32_t ring_mask;
    _Atomic uint64_t cap_frames;      // frames captured so far
    _Atomic uint64_t anchor_frames;   // == cap_frames at anchor_host
    _Atomic uint64_t anchor_host;
    uint64_t play_cursor;             // touched by USB thread only
    _Atomic uint64_t play_cursor_pub;

    // implicit feedback queue (IN -> OUT packet sizes), SPSC on the USB thread
    uint16_t fb[FB_QUEUE];
    uint32_t fb_head, fb_tail;
    uint32_t nominal_acc;             // fractional accumulator for nominal packet sizes

    ftu_stats st;
    uint64_t last_in_host;
    ftu_render_fn render; void *render_ctx;   // optional: generate playback on the USB thread
};

const char *ftu_strerror(int err) { return libusb_error_name(err); }

uint64_t ftu_host_to_us(uint64_t t) {
#ifdef __APPLE__
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return t * tb.numer / tb.denom / 1000;
#else
    return t / 1000;
#endif
}

uint64_t ftu_host_time(void) {
#ifdef __APPLE__
    return mach_absolute_time();
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

// ---------------------------------------------------------------------------
// open / close

int ftu_open(ftu_dev **out, int verbose) {
    ftu_dev *d = calloc(1, sizeof(*d));
    if (!d) return LIBUSB_ERROR_NO_MEM;
    d->verbose = verbose;
    int r = libusb_init(&d->ctx);
    if (r < 0) { free(d); return r; }
    d->h = libusb_open_device_with_vid_pid(d->ctx, FTU_VID, FTU_PID_8R);
    if (!d->h) d->h = libusb_open_device_with_vid_pid(d->ctx, FTU_VID, FTU_PID_ULTRA);
    if (!d->h) { libusb_exit(d->ctx); free(d); return LIBUSB_ERROR_NO_DEVICE; }

    libusb_set_auto_detach_kernel_driver(d->h, 1);   // no-op on macOS, handy on Linux
    // We need interfaces 0..2. Interface 3 (MIDI) is left to the OS class driver.
    for (int i = 0; i <= FTU_IFACE_CAPTURE; i++) {
        r = libusb_claim_interface(d->h, i);
        if (r < 0) {
            if (verbose) fprintf(stderr, "ftu: claim interface %d failed: %s\n", i, libusb_error_name(r));
            ftu_close(d);
            return r;
        }
        d->claimed[i] = 1;
    }
    *out = d;
    return 0;
}

void ftu_close(ftu_dev *d) {
    if (!d) return;
    ftu_stream_stop(d);
    if (d->h) {
        for (int i = 0; i < 4; i++) if (d->claimed[i]) libusb_release_interface(d->h, i);
        libusb_close(d->h);
    }
    if (d->ctx) libusb_exit(d->ctx);
    free(d->cap_ring); free(d->play_ring);
    free(d);
}

// ---------------------------------------------------------------------------
// descriptors

uint16_t ftu_firmware_bcd(ftu_dev *d) {
    struct libusb_device_descriptor dd;
    return libusb_get_device_descriptor(libusb_get_device(d->h), &dd) < 0 ? 0 : dd.bcdDevice;
}

int ftu_dump_descriptors(ftu_dev *d, FILE *f) {
    libusb_device *dev = libusb_get_device(d->h);
    struct libusb_device_descriptor dd;
    int r = libusb_get_device_descriptor(dev, &dd);
    if (r < 0) return r;
    fprintf(f, "Device %04x:%04x bcdUSB %x bcdDevice %x speed %d configs %d\n",
            dd.idVendor, dd.idProduct, dd.bcdUSB, dd.bcdDevice, libusb_get_device_speed(dev),
            dd.bNumConfigurations);
    struct libusb_config_descriptor *cd;
    r = libusb_get_active_config_descriptor(dev, &cd);
    if (r < 0) return r;
    for (int i = 0; i < cd->bNumInterfaces; i++) {
        const struct libusb_interface *it = &cd->interface[i];
        for (int a = 0; a < it->num_altsetting; a++) {
            const struct libusb_interface_descriptor *id = &it->altsetting[a];
            fprintf(f, " iface %d alt %d class %02x/%02x/%02x eps %d extra %d bytes\n",
                    id->bInterfaceNumber, id->bAlternateSetting, id->bInterfaceClass,
                    id->bInterfaceSubClass, id->bInterfaceProtocol, id->bNumEndpoints, id->extra_length);
            for (int x = 0; x < id->extra_length; ) {         // class-specific descriptors (UAC1-style)
                int len = id->extra[x];
                if (len < 2 || x + len > id->extra_length) break;
                fprintf(f, "   cs:");
                for (int k = 0; k < len; k++) fprintf(f, " %02x", id->extra[x + k]);
                fprintf(f, "\n");
                x += len;
            }
            for (int e = 0; e < id->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ed = &id->endpoint[e];
                fprintf(f, "   ep %02x attr %02x maxpkt %d (%d x %d) interval %d\n",
                        ed->bEndpointAddress, ed->bmAttributes, ed->wMaxPacketSize,
                        ((ed->wMaxPacketSize >> 11) & 3) + 1, ed->wMaxPacketSize & 0x7ff, ed->bInterval);
            }
        }
    }
    libusb_free_config_descriptor(cd);
    return 0;
}

// ---------------------------------------------------------------------------
// control requests

static int ctl(ftu_dev *d, ftu_setup s, void *data) {
    int r = libusb_control_transfer(d->h, s.bmRequestType, s.bRequest, s.wValue, s.wIndex, data, s.wLength, CTL_TIMEOUT_MS);
    return r < 0 ? r : 0;
}

int ftu_set_rate(ftu_dev *d, uint32_t rate) {
    uint8_t b[3];
    ftu_rate_encode(rate, b);
    const uint8_t eps[2] = { FTU_EP_PLAYBACK, FTU_EP_CAPTURE };
    for (int i = 0; i < 2; i++) {
        int r = ctl(d, ftu_setup_rate(0, eps[i]), b);
        if (r < 0) return r;
    }
    return 0;
}

int ftu_get_rate(ftu_dev *d, uint8_t ep, uint32_t *rate) {
    uint8_t b[3] = {0};
    int r = ctl(d, ftu_setup_rate(1, ep), b);
    if (r < 0) return r;
    *rate = ftu_rate_decode(b);
    return 0;
}

int ftu_ctl_set(ftu_dev *d, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len) {
    return ctl(d, ftu_setup_unit(UAC_SET_CUR, unit, sel, ch, len), (void *)data);
}

int ftu_ctl_get(ftu_dev *d, uint8_t req, uint8_t unit, uint8_t sel, uint8_t ch, void *data, uint16_t len) {
    return ctl(d, ftu_setup_unit(req, unit, sel, ch, len), data);
}

int ftu_select_clock(ftu_dev *d, int clock, uint32_t rate) {
    if (atomic_load(&d->running)) return LIBUSB_ERROR_BUSY;
    d->idle_capture_alt = clock == FTU_CLOCK_SPDIF ? FTU_ALT_CAPTURE_SPDIF : 0;
    int r = libusb_set_interface_alt_setting(d->h, FTU_IFACE_CAPTURE, d->idle_capture_alt);
    if (r < 0 || clock == FTU_CLOCK_SPDIF) return r < 0 ? r : 0;
    return ftu_set_rate(d, rate);
}

int ftu_get_mem_status(ftu_dev *d, uint8_t buf[54]) { return ctl(d, ftu_setup_mem_status(), buf); }

// ---------------------------------------------------------------------------
// streaming

void ftu_stream_default_config(ftu_stream_config *c) {
    c->ring_frames = 16384;
    c->transfers = 16;
    c->packets_per_xfer = 8;
    c->out_prime = 8;   // must stay well above 4 ms: libusb-darwin schedules a late transfer at now+4 frames, which leaves a gap
    c->realtime_thread = 1;
    c->clock_source = FTU_CLOCK_INTERNAL;
    // Tuning knobs for experiments: FTU_XFERS, FTU_PKTS, FTU_PRIME
    const char *e;
    if ((e = getenv("FTU_XFERS")) && atoi(e) > 0) c->transfers = (uint32_t)atoi(e);
    if ((e = getenv("FTU_PKTS")) && atoi(e) > 0) c->packets_per_xfer = (uint32_t)atoi(e);
    if ((e = getenv("FTU_PRIME")) && atoi(e) > 0) c->out_prime = (uint32_t)atoi(e);
}

static uint32_t nominal_packet_frames(ftu_dev *d) {
    return ftu_nominal_packet_frames(&d->nominal_acc, d->rate, 1000u * (uint32_t)d->pkts_per_ms);
}

void ftu_playback_write(ftu_dev *d, uint64_t frame, uint32_t n, const float *src);
static void fill_out_transfer(ftu_dev *d, struct libusb_transfer *x) {
    uint32_t max_frames = (uint32_t)d->out_maxpkt / FTU_BYTES_PER_FRAME;
    uint8_t *p = x->buffer;
    for (int i = 0; i < x->num_iso_packets; i++) {
        uint32_t n;
        if (d->fb_tail != d->fb_head) { n = d->fb[d->fb_tail & (FB_QUEUE - 1)]; d->fb_tail++; }
        else { n = nominal_packet_frames(d); d->st.out_fb_underruns++; }
        if (n < 1) n = 1;                           // never send an empty OUT packet
        if (n > max_frames) n = max_frames;
        if (d->render) {
            float tmp[16 * FTU_CHANNELS];
            d->render(d->render_ctx, d->play_cursor, n > 16 ? 16 : n, tmp);
            ftu_playback_write(d, d->play_cursor, n > 16 ? 16 : n, tmp);
        }
        for (uint32_t f = 0; f < n; f++) {
            float *src = &d->play_ring[((d->play_cursor + f) & d->ring_mask) * FTU_CHANNELS];
            for (int c = 0; c < FTU_CHANNELS; c++) { ftu_float_to_s24le(src[c], p); src[c] = 0.0f; p += 3; }
        }
        d->play_cursor += n;
        x->iso_packet_desc[i].length = n * FTU_BYTES_PER_FRAME;
    }
    atomic_store(&d->play_cursor_pub, d->play_cursor);
}

// Implicit feedback: an OUT transfer is only sent once enough IN packets have arrived to
// size every one of its packets. The OUT stream then carries exactly as many frames as the
// device clock produced. This mirrors Linux snd-usb-audio.
static void pump_out(ftu_dev *d) {
    uint32_t np = d->cfg.packets_per_xfer;
    if (d->n_out_free > 0 && d->fb_head - d->fb_tail >= np && d->st.in_packets > 8000) {
        uint32_t q = (uint32_t)atomic_load(&d->out_inflight);
        if (q < d->st.out_queue_min) d->st.out_queue_min = q;
    }
    while (d->n_out_free > 0 && d->fb_head - d->fb_tail >= np) {
        struct libusb_transfer *x = d->out_free[--d->n_out_free];
        fill_out_transfer(d, x);
        if (libusb_submit_transfer(x) < 0) { d->out_free[d->n_out_free++] = x; d->st.out_errors++; return; }
        atomic_fetch_add(&d->in_flight, 1);
        atomic_fetch_add(&d->out_inflight, 1);
    }
}

static void LIBUSB_CALL in_cb(struct libusb_transfer *x) {
    ftu_dev *d = x->user_data;
    if (x->status == LIBUSB_TRANSFER_CANCELLED || x->status == LIBUSB_TRANSFER_NO_DEVICE || !atomic_load(&d->running)) {
        atomic_fetch_sub(&d->in_flight, 1);
        return;
    }
    uint64_t pos = atomic_load(&d->cap_frames);
    for (int i = 0; i < x->num_iso_packets; i++) {
        struct libusb_iso_packet_descriptor *pd = &x->iso_packet_desc[i];
        uint32_t n = 0;
        d->st.in_packets++;
        if (pd->status == LIBUSB_TRANSFER_COMPLETED) n = pd->actual_length / FTU_BYTES_PER_FRAME;
        else d->st.in_errors++;
        if (n == 0) d->st.in_empty++;
        const uint8_t *src = libusb_get_iso_packet_buffer_simple(x, (unsigned)i);
        for (uint32_t f = 0; f < n; f++) {
            float *dst = &d->cap_ring[((pos + f) & d->ring_mask) * FTU_CHANNELS];
            for (int c = 0; c < FTU_CHANNELS; c++) { dst[c] = ftu_s24le_to_float(src); src += 3; }
        }
        pos += n;
        // implicit feedback: OUT mirrors IN packet sizes (errored packets fall back to nominal)
        if (n && d->fb_head - d->fb_tail < FB_QUEUE) { d->fb[d->fb_head & (FB_QUEUE - 1)] = (uint16_t)n; d->fb_head++; }
        d->st.last_in_frames = n;
    }
    atomic_store(&d->cap_frames, pos);
    uint64_t now = ftu_host_time();
    if (d->last_in_host && d->st.in_packets > 8000) {
        uint64_t gap = ftu_host_to_us(now - d->last_in_host);
        if (gap > d->st.in_gap_max_us) d->st.in_gap_max_us = (uint32_t)gap;
    }
    d->last_in_host = now;
    atomic_store(&d->anchor_host, now);
    atomic_store(&d->anchor_frames, pos);
    if (libusb_submit_transfer(x) < 0) atomic_fetch_sub(&d->in_flight, 1);
    pump_out(d);
}

static void LIBUSB_CALL out_cb(struct libusb_transfer *x) {
    ftu_dev *d = x->user_data;
    if (x->status == LIBUSB_TRANSFER_CANCELLED || x->status == LIBUSB_TRANSFER_NO_DEVICE || !atomic_load(&d->running)) {
        atomic_fetch_sub(&d->in_flight, 1);
        return;
    }
    for (int i = 0; i < x->num_iso_packets; i++) {
        d->st.out_packets++;
        if (x->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED) d->st.out_errors++;
    }
    atomic_fetch_sub(&d->in_flight, 1);
    if (atomic_fetch_sub(&d->out_inflight, 1) == 1) d->st.out_drained++;   // queue ran dry: audible gap
    d->out_free[d->n_out_free++] = x;   // wait for the next IN packet sizes
    pump_out(d);
}

#ifdef __APPLE__
static kern_return_t set_time_constraint(thread_act_t th) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double ms = 1000000.0 * tb.denom / tb.numer;   // host ticks per ms
    thread_time_constraint_policy_data_t pol = {
        .period = (uint32_t)(ms * 1.0), .computation = (uint32_t)(ms * 0.5),
        .constraint = (uint32_t)(ms * 1.0), .preemptible = 1 };
    return thread_policy_set(th, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

// libusb on macOS receives every USB completion on its own CFRunLoop thread
// ("org.libusb.device-hotplug") and only then hands it to our event thread. That thread runs at
// normal priority, so a busy system can delay completions by 10+ ms (seen on hardware: 13 ms),
// which makes playback slip. Give that one thread real-time priority as well.
static void boost_libusb_runloop_thread(ftu_dev *d) {
    thread_act_array_t list; mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) return;
    int found = 0;
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        pthread_t pt = pthread_from_mach_thread_np(list[i]);
        char name[64] = {0};
        if (pt && pthread_getname_np(pt, name, sizeof(name)) == 0 && !strcmp(name, "org.libusb.device-hotplug")) {
            kern_return_t kr = set_time_constraint(list[i]);
            found = 1;
            if (d->verbose) fprintf(stderr, "ftu: libusb runloop thread realtime: %s\n", kr == KERN_SUCCESS ? "ok" : "failed");
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof(thread_act_t));
    if (!found && d->verbose) fprintf(stderr, "ftu: libusb runloop thread not found\n");
}
#endif

static void make_realtime(ftu_dev *d) {
#ifdef __APPLE__
    kern_return_t kr = set_time_constraint(pthread_mach_thread_np(pthread_self()));
    if (d->verbose) fprintf(stderr, "ftu: event thread realtime: %s\n", kr == KERN_SUCCESS ? "ok" : "failed");
    boost_libusb_runloop_thread(d);
#else
    (void)d;
#endif
}

static void *event_thread(void *arg) {
    ftu_dev *d = arg;
    if (d->cfg.realtime_thread) make_realtime(d);
    struct timeval tv = { 0, 100000 };
    while (atomic_load(&d->running) || atomic_load(&d->in_flight) > 0)
        libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
    return NULL;
}

static int ep_info(ftu_dev *d, int iface, int alt, uint8_t ep, int *interval) {
    struct libusb_config_descriptor *cd;
    if (libusb_get_active_config_descriptor(libusb_get_device(d->h), &cd) < 0) return -1;
    int found = -1;
    if (iface < cd->bNumInterfaces) {
        const struct libusb_interface *it = &cd->interface[iface];
        for (int a = 0; a < it->num_altsetting; a++) {
            if (it->altsetting[a].bAlternateSetting != alt) continue;
            for (int e = 0; e < it->altsetting[a].bNumEndpoints; e++)
                if (it->altsetting[a].endpoint[e].bEndpointAddress == ep) {
                    *interval = it->altsetting[a].endpoint[e].bInterval; found = 0;
                }
        }
    }
    libusb_free_config_descriptor(cd);
    return found;
}

int ftu_stream_running(ftu_dev *d) { return atomic_load(&d->running); }

int ftu_stream_start(ftu_dev *d, uint32_t rate, const ftu_stream_config *cfg) {
    if (atomic_load(&d->running)) return LIBUSB_ERROR_BUSY;
    if (cfg) d->cfg = *cfg; else ftu_stream_default_config(&d->cfg);
    uint32_t rf = d->cfg.ring_frames;
    if (rf == 0 || (rf & (rf - 1))) return LIBUSB_ERROR_INVALID_PARAM;
    d->rate = rate;

    int r;
    if ((r = libusb_set_interface_alt_setting(d->h, FTU_IFACE_PLAYBACK, FTU_ALT_STREAM)) < 0) return r;
    const uint8_t cap_alt = ftu_capture_alt(d->cfg.clock_source);
    if ((r = libusb_set_interface_alt_setting(d->h, FTU_IFACE_CAPTURE, cap_alt)) < 0) return r;
    // On S/PDIF the device takes the rate from the input, so it is not set.
    if (d->cfg.clock_source != FTU_CLOCK_SPDIF && (r = ftu_set_rate(d, rate)) < 0) return r;

    int interval = 1;
    ep_info(d, FTU_IFACE_CAPTURE, cap_alt, FTU_EP_CAPTURE, &interval);
    if (interval < 1) interval = 1;
    if (interval > 4) interval = 4;
    d->pkts_per_ms = 8 >> (interval - 1);   // high speed: 2^(bInterval-1) microframes per packet
    d->in_maxpkt = libusb_get_max_iso_packet_size(libusb_get_device(d->h), FTU_EP_CAPTURE);
    d->out_maxpkt = libusb_get_max_iso_packet_size(libusb_get_device(d->h), FTU_EP_PLAYBACK);
    if (d->in_maxpkt <= 0 || d->out_maxpkt <= 0) return LIBUSB_ERROR_OTHER;
    if (d->verbose)
        fprintf(stderr, "ftu: rate %u, %d pkts/ms, maxpkt in %d out %d, %u transfers x %u packets, out prime %u\n",
                rate, d->pkts_per_ms, d->in_maxpkt, d->out_maxpkt, d->cfg.transfers, d->cfg.packets_per_xfer, d->cfg.out_prime);

    free(d->cap_ring); free(d->play_ring);
    d->cap_ring = calloc((size_t)rf * FTU_CHANNELS, sizeof(float));
    d->play_ring = calloc((size_t)rf * FTU_CHANNELS, sizeof(float));
    if (!d->cap_ring || !d->play_ring) return LIBUSB_ERROR_NO_MEM;
    d->ring_mask = rf - 1;
    atomic_store(&d->cap_frames, 0); atomic_store(&d->anchor_frames, 0); atomic_store(&d->anchor_host, ftu_host_time());
    d->play_cursor = 0; atomic_store(&d->play_cursor_pub, 0);
    d->fb_head = d->fb_tail = 0; d->nominal_acc = 0;
    memset(&d->st, 0, sizeof(d->st));
    d->st.out_queue_min = 1000; d->last_in_host = 0;

    uint32_t nx = d->cfg.transfers, np = d->cfg.packets_per_xfer;
    if (nx > 64) nx = d->cfg.transfers = 64;
    if (d->cfg.out_prime < 1) d->cfg.out_prime = 1;
    if (d->cfg.out_prime > nx) d->cfg.out_prime = nx;
    atomic_store(&d->out_inflight, 0);
    d->n_out_free = 0;
    d->in_x = calloc(nx, sizeof(*d->in_x));
    d->out_x = calloc(nx, sizeof(*d->out_x));
    d->in_buf = calloc((size_t)nx * np, (size_t)d->in_maxpkt);
    d->out_buf = calloc((size_t)nx * np, (size_t)d->out_maxpkt);
    if (!d->in_x || !d->out_x || !d->in_buf || !d->out_buf) return LIBUSB_ERROR_NO_MEM;

    atomic_store(&d->running, 1);
    atomic_store(&d->in_flight, 0);
    if (pthread_create(&d->thread, NULL, event_thread, d) != 0) { atomic_store(&d->running, 0); return LIBUSB_ERROR_OTHER; }

    // Capture first: it is the clock master and drives the OUT packet sizes.
    for (uint32_t i = 0; i < nx; i++) {
        struct libusb_transfer *x = libusb_alloc_transfer((int)np);
        libusb_fill_iso_transfer(x, d->h, FTU_EP_CAPTURE, d->in_buf + (size_t)i * np * d->in_maxpkt,
                                 (int)(np * d->in_maxpkt), (int)np, in_cb, d, 0);
        libusb_set_iso_packet_lengths(x, (unsigned)d->in_maxpkt);
        d->in_x[i] = x;
        if ((r = libusb_submit_transfer(x)) < 0) goto fail;
        atomic_fetch_add(&d->in_flight, 1);
    }
    for (uint32_t i = 0; i < nx; i++) {
        struct libusb_transfer *x = libusb_alloc_transfer((int)np);
        libusb_fill_iso_transfer(x, d->h, FTU_EP_PLAYBACK, d->out_buf + (size_t)i * np * d->out_maxpkt,
                                 (int)(np * d->out_maxpkt), (int)np, out_cb, d, 0);
        d->out_x[i] = x;
        if (i < d->cfg.out_prime) {
            // Prime out_prime transfers with nominal sizes so the OUT queue has some lead;
            // every later transfer is sized from real IN packets.
            fill_out_transfer(d, x);
            if ((r = libusb_submit_transfer(x)) < 0) goto fail;
            atomic_fetch_add(&d->in_flight, 1);
            atomic_fetch_add(&d->out_inflight, 1);
        } else {
            d->out_free[d->n_out_free++] = x;
        }
    }
    d->st.out_fb_underruns = 0;   // priming used nominal sizes on purpose
    return 0;
fail:
    if (d->verbose) fprintf(stderr, "ftu: submit failed: %s\n", libusb_error_name(r));
    ftu_stream_stop(d);
    return r;
}

void ftu_stream_stop(ftu_dev *d) {
    if (!d->in_x) return;
    atomic_store(&d->running, 0);
    for (uint32_t i = 0; i < d->cfg.transfers; i++) {
        if (d->in_x[i]) libusb_cancel_transfer(d->in_x[i]);
        if (d->out_x && d->out_x[i]) libusb_cancel_transfer(d->out_x[i]);
    }
    pthread_join(d->thread, NULL);
    for (uint32_t i = 0; i < d->cfg.transfers; i++) {
        if (d->in_x[i]) libusb_free_transfer(d->in_x[i]);
        if (d->out_x && d->out_x[i]) libusb_free_transfer(d->out_x[i]);
    }
    free(d->in_x); free(d->out_x); free(d->in_buf); free(d->out_buf);
    d->in_x = d->out_x = NULL; d->in_buf = d->out_buf = NULL;
    libusb_set_interface_alt_setting(d->h, FTU_IFACE_PLAYBACK, 0);
    libusb_set_interface_alt_setting(d->h, FTU_IFACE_CAPTURE, d->idle_capture_alt);
}

void ftu_get_anchor(ftu_dev *d, uint64_t *frames, uint64_t *host) {
    // Read host, frames, host again until both stores come from the same callback.
    uint64_t h1, f, h2;
    do { h1 = atomic_load(&d->anchor_host); f = atomic_load(&d->anchor_frames); h2 = atomic_load(&d->anchor_host); } while (h1 != h2);
    *frames = f; *host = h1;
}
uint64_t ftu_capture_frames(ftu_dev *d) { return atomic_load(&d->cap_frames); }
uint64_t ftu_playback_cursor(ftu_dev *d) { return atomic_load(&d->play_cursor_pub); }
uint32_t ftu_ring_frames(ftu_dev *d) { return d->ring_mask + 1; }

void ftu_capture_read(ftu_dev *d, uint64_t frame, uint32_t n, float *dst) {
    for (uint32_t i = 0; i < n; i++)
        memcpy(dst + (size_t)i * FTU_CHANNELS, &d->cap_ring[((frame + i) & d->ring_mask) * FTU_CHANNELS],
               sizeof(float) * FTU_CHANNELS);
}

void ftu_playback_write(ftu_dev *d, uint64_t frame, uint32_t n, const float *src) {
    for (uint32_t i = 0; i < n; i++)
        memcpy(&d->play_ring[((frame + i) & d->ring_mask) * FTU_CHANNELS], src + (size_t)i * FTU_CHANNELS,
               sizeof(float) * FTU_CHANNELS);
}

void ftu_get_stats(ftu_dev *d, ftu_stats *s) { *s = d->st; }
void ftu_set_render(ftu_dev *d, ftu_render_fn fn, void *ctx) { d->render = fn; d->render_ctx = ctx; }
