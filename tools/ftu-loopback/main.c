// ftu-loopback: automated hardware test with loopback cables (Out N -> In N).
// See analysis.h for the signal timeline and what each part checks.
#include "analysis.h"
#include "io.h"
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef FTU_VERSION
#define FTU_VERSION "dev"
#endif

#define RING_FRAMES (1u << 20)        // ~10.9 s at 96 kHz
#define RING_MASK (RING_FRAMES - 1)
#define NO_FRAME UINT64_MAX

static const char kUsage[] =
    "usage: ftu-loopback [options]\n"
    "Plays test signals on every output and checks what comes back on the inputs.\n"
    "Wire Out N -> In N (line level), turn the input gain knobs down, phantom power off.\n"
    "\n"
    "  --mode usb|driver      usb (default): direct USB into memory, no microphone permission; the driver\n"
    "                         lends the device for the run. driver: through Core Audio (tests the driver path,\n"
    "                         macOS asks for microphone access)\n"
    "  --rate <hz|all>        44100, 48000 (default), 88200, 96000, or all four\n"
    "  --seconds <n>          length of the dropout test (default 20)\n"
    "  --channels <list>      channels that are cabled, e.g. 1-8 (default), 1-4, 1,3\n"
    "  --wav <file>           save the first 4 s of the recording (32-bit float, 8 ch) for inspection\n"
    "  --resid-db <db>        glitch threshold for the sine residual (default -40)\n"
    "  -v                     verbose\n"
    "\n"
    "Level test (--level): plays a tone on one output at a time (the outputs in --channels) and reports\n"
    "the level that arrives on every input, so it also shows how the cables are wired:\n"
    "  --level                run the level test instead of the full test\n"
    "  --freq <hz>            tone frequency (default 440)\n"
    "  --db <dbfs>            tone level at the output, dBFS peak (default -12, at most 0)\n"
    "  --seconds <n>          tone length per output (default 2 with --level)\n"
    "  e.g. ftu-loopback --level --channels 3,4\n"
    "\n"
    "Direct monitoring and FX are muted while the tool has the interface; the driver puts your mixer back\n"
    "when the tool exits (also on Ctrl-C).\n"
    "\n"
    "Exit code: 0 all checks passed, 1 a check failed, 2 usage or setup error.\n";

typedef struct {
    lb_plan plan;
    uint32_t mask;
    _Atomic uint64_t t0;             // device output frame where the timeline starts
    _Atomic uint64_t rec_end;        // input frames [rec_begin, rec_end) are in the ring
    uint64_t rec_begin, rec_next;
    atomic_uint gaps;                // input discontinuities (frames skipped or repeated by the IO path)
    float *ring;
} state;

static state S;
static volatile sig_atomic_t gStop;
static void on_sigint(int s) { (void)s; gStop = 1; }

static void render_cb(void *ctx, uint64_t f, uint32_t n, float *out) {
    state *s = ctx;
    uint64_t t0 = atomic_load(&s->t0);
    if (t0 == NO_FRAME) { atomic_store(&s->t0, f); t0 = f; }
    if (f < t0) { memset(out, 0, sizeof(float) * LB_CH * n); return; }
    lb_render(&s->plan, s->mask, f - t0, n, out);
}

static void capture_cb(void *ctx, uint64_t f, uint32_t n, const float *in) {
    state *s = ctx;
    if (s->rec_next == NO_FRAME) { s->rec_begin = s->rec_next = f; }
    if (f != s->rec_next) {
        atomic_fetch_add(&s->gaps, 1);
        for (uint64_t k = s->rec_next; k < f; k++) memset(&s->ring[(k & RING_MASK) * LB_CH], 0, sizeof(float) * LB_CH);
    }
    for (uint32_t k = 0; k < n; k++) memcpy(&s->ring[((f + k) & RING_MASK) * LB_CH], in + (size_t)k * LB_CH, sizeof(float) * LB_CH);
    s->rec_next = f + n;
    atomic_store(&s->rec_end, f + n);
}

// Copies input channel ch, absolute frames [a, a+n), into dst (zeros where nothing was recorded).
static void read_in(int ch, int64_t a, size_t n, float *dst) {
    uint64_t end = atomic_load(&S.rec_end);
    for (size_t i = 0; i < n; i++) {
        int64_t f = a + (int64_t)i;
        dst[i] = (f >= (int64_t)S.rec_begin && (uint64_t)f < end && end - (uint64_t)f <= RING_FRAMES) ? S.ring[((uint64_t)f & RING_MASK) * LB_CH + ch] : 0.0f;
    }
}

static int wait_for(uint64_t frame, double timeout_s) {
    for (int i = 0; i < (int)(timeout_s * 200) && !gStop; i++) {
        uint64_t e = atomic_load(&S.rec_end);
        if (e != NO_FRAME && e >= frame && atomic_load(&S.t0) != NO_FRAME) return 0;
        usleep(5000);
    }
    return -1;
}

static void put32(FILE *f, uint32_t v) { fputc(v & 255, f); fputc((v >> 8) & 255, f); fputc((v >> 16) & 255, f); fputc(v >> 24, f); }
static void put16(FILE *f, uint16_t v) { fputc(v & 255, f); fputc(v >> 8, f); }

static void save_wav(const char *path, int64_t a, size_t n, uint32_t rate) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    uint32_t data = (uint32_t)(n * LB_CH * 4);
    fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16); put16(f, 3); put16(f, LB_CH); put32(f, rate); put32(f, rate * LB_CH * 4); put16(f, LB_CH * 4); put16(f, 32);
    fwrite("data", 1, 4, f); put32(f, data);
    float *buf = malloc(sizeof(float) * n), *all = malloc(sizeof(float) * n * LB_CH);
    for (int c = 0; c < LB_CH; c++) { read_in(c, a, n, buf); for (size_t i = 0; i < n; i++) all[i * LB_CH + c] = buf[i]; }
    fwrite(all, sizeof(float), n * LB_CH, f);
    fclose(f);
    free(buf); free(all);
    printf("  saved %s\n", path);
}

typedef struct { int fails; } verdict;
static void check(verdict *v, int ok, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#include <stdarg.h>
static void check(verdict *v, int ok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("  [%s] ", ok ? "PASS" : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (!ok) v->fails++;
}

static int cmp_long(const void *a, const void *b) { long x = *(const long *)a, y = *(const long *)b; return (x > y) - (x < y); }

static int run_rate(const char *mode, uint32_t rate, double secs, uint32_t mask, const char *wav, double resid_db, int verbose) {
    char err[256];
    lb_io *io;
    if (lb_io_open(&io, mode, verbose, err, sizeof err)) { fprintf(stderr, "ftu-loopback: %s\n", err); return 2; }

    lb_plan_init(&S.plan, rate, secs);
    S.mask = mask;
    atomic_store(&S.t0, NO_FRAME);
    atomic_store(&S.rec_end, NO_FRAME);
    S.rec_begin = S.rec_next = NO_FRAME;
    atomic_store(&S.gaps, 0);
    memset(S.ring, 0, sizeof(float) * RING_FRAMES * LB_CH);

    printf("== %u Hz, mode %s, channels 0x%02x, dropout test %.0f s\n", rate, mode, mask, secs);
    if (lb_io_start(io, rate, render_cb, capture_cb, &S, err, sizeof err)) {
        fprintf(stderr, "ftu-loopback: %s\n", err);
        lb_io_stop(io); lb_io_close(io);
        return 2;
    }
    lb_io_info info;
    lb_io_get_info(io, &info);

    const lb_plan *p = &S.plan;
    const int64_t maxlag = rate / 4, pre = rate / 20;
    verdict v = { 0 };
    int rc = 0;
    if (wait_for(0, 5.0) || (wait_for(atomic_load(&S.t0) + p->sine_a + (uint64_t)maxlag, 15.0))) {
        fprintf(stderr, "ftu-loopback: no audio is flowing (timeout)\n");
        rc = 2;
        goto out;
    }
    const int64_t t0 = (int64_t)atomic_load(&S.t0);

    // --- latency, per channel and burst -------------------------------------------
    long lat[LB_CH] = { 0 };
    int have_lat[LB_CH] = { 0 };
    float *buf = malloc(sizeof(float) * (size_t)rate * 4);
    printf("  round-trip latency (frames, per burst):\n");
    long all_med[LB_CH]; int nmed = 0;
    for (int c = 0; c < LB_CH; c++) {
        if (!(mask & (1u << c))) continue;
        long l[LB_BURSTS]; double sc[LB_BURSTS], minsc = 1;
        for (int b = 0; b < LB_BURSTS; b++) {
            int64_t a = t0 + (int64_t)p->burst_at[b] - pre;
            size_t n = (size_t)(pre + maxlag + p->burst_len);
            read_in(c, a, n, buf);
            l[b] = lb_find_burst(buf, n, 1, c, p->burst_len, &sc[b]) - pre;
            if (sc[b] < minsc) minsc = sc[b];
        }
        long sorted[LB_BURSTS]; memcpy(sorted, l, sizeof l); qsort(sorted, LB_BURSTS, sizeof(long), cmp_long);
        long spread = sorted[LB_BURSTS - 1] - sorted[0];
        lat[c] = sorted[LB_BURSTS / 2];
        printf("    in%d: %ld %ld %ld %ld (match %.3f)\n", c + 1, l[0], l[1], l[2], l[3], minsc);
        if (minsc < 0.5) {
            // Not its own output's burst: find which output it hears, if any (crossed cables).
            int who = -1; double best = 0; long wl = 0;
            int64_t a = t0 + (int64_t)p->burst_at[LB_BURSTS - 1] - pre;
            size_t n = (size_t)(pre + maxlag + p->burst_len);
            read_in(c, a, n, buf);
            for (int k = 0; k < LB_CH; k++) {
                if (!(mask & (1u << k))) continue;
                double sk; long lk = lb_find_burst(buf, n, 1, k, p->burst_len, &sk) - pre;
                if (sk > best) { best = sk; who = k; wl = lk; }
            }
            if (who >= 0 && who != c && best >= 0.5)
                check(&v, 0, "in%d: hears out%d, not out%d (crossed cables?), latency %ld", c + 1, who + 1, c + 1, wl);
            else
                check(&v, 0, "in%d: no test signal from out%d (cable? input gain knob? Hi-Z/line switch?)", c + 1, c + 1);
            continue;
        }
        have_lat[c] = 1;
        all_med[nmed++] = lat[c];
        check(&v, spread <= 1, "in%d: latency repeatable: %ld frames (%.3f ms), spread %ld", c + 1, lat[c], 1000.0 * lat[c] / rate, spread);
    }
    if (nmed > 1) {
        long mn = all_med[0], mx = all_med[0];
        for (int i = 1; i < nmed; i++) { if (all_med[i] < mn) mn = all_med[i]; if (all_med[i] > mx) mx = all_med[i]; }
        check(&v, mx - mn <= 1, "all channels aligned: latency %ld..%ld frames", mn, mx);
    }
    if (nmed && !strcmp(info.mode, "driver")) {
        unsigned rep = info.lat_in + info.lat_out;
        printf("  reported to apps: latency in %u + out %u = %u frames, safety offsets in %u out %u, IO buffer %u\n",
               info.lat_in, info.lat_out, rep, info.safety_in, info.safety_out, info.buffer_frames);
        printf("  measured - reported latency = %ld frames (what a DAW would mis-align recordings by)\n", all_med[0] - (long)rep);
    }

    // --- noise floor, levels, mapping -------------------------------------------
    if (wav) save_wav(wav, t0 - pre, (size_t)(p->sine_a + (uint64_t)pre + (uint64_t)maxlag), rate);
    const size_t skip = rate / 20;
    for (int c = 0; c < LB_CH; c++) {
        if (!(mask & (1u << c)) || !have_lat[c]) continue;
        size_t n = (size_t)(p->silence_b - p->silence_a) - 2 * skip;
        read_in(c, t0 + (int64_t)p->silence_a + lat[c] + (int64_t)skip, n, buf);
        double e = 0;
        for (size_t i = 0; i < n; i++) e += (double)buf[i] * buf[i];
        double nf = lb_db(sqrt(e / n));

        double amp[LB_LEVELS];
        size_t ln = (size_t)p->level_len - 2 * skip;
        for (int i = 0; i < LB_LEVELS; i++) {
            read_in(c, t0 + (int64_t)p->level_at[i] + lat[c] + (int64_t)skip, ln, buf);
            amp[i] = lb_tone_amp(buf, ln, 1, p->freq[c], rate);
        }
        double g = lb_db(amp[1]) - p->level_db[1];
        printf("  in%d: gain %+.2f dB (out -> in), noise floor %.1f dBFS\n", c + 1, g, nf);
        check(&v, amp[0] < 0.98, "in%d: no clipping at -6 dBFS out (peak %.3f)", c + 1, amp[0]);
        double d0 = lb_db(amp[0]) - lb_db(amp[1]), d2 = lb_db(amp[1]) - lb_db(amp[2]);
        check(&v, fabs(d0 - 6) < 0.2 && fabs(d2 - 12) < 0.2, "in%d: level steps %.2f dB (6 expected), %.2f dB (12 expected)", c + 1, d0, d2);

        // Mapping and crosstalk at the -12 dBFS step: which outputs' frequencies arrive here?
        read_in(c, t0 + (int64_t)p->level_at[1] + lat[c] + (int64_t)skip, ln, buf);
        int best = -1; double bestv = 0, worst_x = -240;
        for (int k = 0; k < LB_CH; k++) {
            if (!(mask & (1u << k))) continue;
            double a = lb_tone_amp(buf, ln, 1, p->freq[k], rate);
            if (a > bestv) { bestv = a; best = k; }
        }
        for (int k = 0; k < LB_CH; k++) {
            if (!(mask & (1u << k)) || k == best) continue;
            double x = lb_db(lb_tone_amp(buf, ln, 1, p->freq[k], rate) / (bestv > 0 ? bestv : 1));
            if (x > worst_x) worst_x = x;
        }
        if (best != c) check(&v, 0, "in%d: receives out%d's signal: check the cabling or channel order", c + 1, best + 1);
        else check(&v, worst_x < -60, "in%d: mapped to out%d, crosstalk %.1f dB", c + 1, c + 1, worst_x);
    }

    // --- dropouts and clicks (streaming, as the recording comes in) ---------------
    {
        lb_limits lim; lb_limits_default(&lim); lim.max_resid_db = resid_db;
        lb_glitch g[LB_CH];
        for (int c = 0; c < LB_CH; c++) lb_glitch_init(&g[c], &lim);
        const uint64_t blk = rate / 100;
        uint64_t pos = p->sine_a + skip;                 // timeline frame of the next block (output side)
        long lmax = 0;
        for (int c = 0; c < LB_CH; c++) if (have_lat[c] && lat[c] > lmax) lmax = lat[c];
        double next_print = 5;
        while (pos + blk + skip <= p->sine_b && !gStop) {
            if (wait_for((uint64_t)(t0 + (int64_t)(pos + blk) + lmax + 1), 5.0)) { check(&v, 0, "audio stopped flowing during the dropout test"); break; }
            for (int c = 0; c < LB_CH; c++) {
                if (!(mask & (1u << c)) || !have_lat[c]) continue;
                read_in(c, t0 + (int64_t)pos + lat[c], blk, buf);
                lb_fit f = lb_fit_sine(buf, blk, 1, p->freq[c], rate, pos);
                if (lb_glitch_feed(&g[c], f, pos) && verbose)
                    printf("    in%d: glitch at %.3f s (amp %.4f resid %.1f dB)\n", c + 1, (double)(pos - p->sine_a) / rate, f.amp, lb_db(f.resid / (f.amp / sqrt(2) + 1e-12)));
            }
            pos += blk;
            double el = (double)(pos - p->sine_a) / rate;
            if (el >= next_print) { printf("    ... %.0f / %.0f s\n", el, secs); fflush(stdout); next_print += 5; }
        }
        for (int c = 0; c < LB_CH; c++) {
            if (!(mask & (1u << c)) || !have_lat[c]) continue;
            if (g[c].glitches)
                check(&v, 0, "in%d: %llu glitch(es) in %.0f s, first at %.2f s (worst: resid %.1f dB, phase %.3f rad, level %.2f dB)", c + 1,
                      (unsigned long long)g[c].glitches, secs, (double)(g[c].first_glitch - p->sine_a) / rate,
                      g[c].worst_resid_db, g[c].worst_phase, g[c].worst_amp_db);
            else
                check(&v, 1, "in%d: no dropouts or clicks in %.0f s (worst resid %.1f dB, phase %.4f rad)", c + 1, secs, g[c].worst_resid_db, g[c].worst_phase);
        }
    }
    check(&v, atomic_load(&S.gaps) == 0, "input stream continuous (%u discontinuities)", atomic_load(&S.gaps));
    free(buf);
out:
    lb_io_print_stats(io, stdout);
    lb_io_stop(io);
    lb_io_close(io);
    if (rc) return rc;
    printf("== %u Hz: %s (%d failed)\n\n", rate, v.fails ? "FAIL" : "PASS", v.fails);
    return v.fails ? 1 : 0;
}

// --- level test --------------------------------------------------------------
// Output k (in order of the mask) plays the tone during [k * seg, (k + 1) * seg) of the timeline.
typedef struct { int outs[LB_CH], n; uint64_t seg; double amp, w; } level_plan;
static level_plan L;

static void level_render_cb(void *ctx, uint64_t f, uint32_t n, float *out) {
    state *s = ctx;
    uint64_t t0 = atomic_load(&s->t0);
    if (t0 == NO_FRAME) { atomic_store(&s->t0, f); t0 = f; }
    memset(out, 0, sizeof(float) * LB_CH * n);
    if (gStop) return;
    for (uint32_t i = 0; i < n; i++) {
        if (f + i < t0) continue;
        uint64_t t = f + i - t0, k = t / L.seg;
        if (k >= (uint64_t)L.n) continue;
        uint64_t u = t - k * L.seg;
        double fade = u < 480 ? u / 480.0 : (L.seg - u < 480 ? (L.seg - u) / 480.0 : 1.0);   // no clicks at the edges
        out[(size_t)i * LB_CH + L.outs[k]] = (float)(L.amp * fade * sin(L.w * (double)u));
    }
}

static int run_level(const char *mode, uint32_t rate, double secs, uint32_t mask, double freq, double db, int verbose) {
    char err[256];
    lb_io *io;
    L.n = 0;
    for (int c = 0; c < LB_CH; c++) if (mask & (1u << c)) L.outs[L.n++] = c;
    L.seg = (uint64_t)(secs * rate);
    if ((uint64_t)L.n * L.seg + rate > RING_FRAMES) { fprintf(stderr, "ftu-loopback: too long, use fewer channels or --seconds\n"); return 2; }
    L.amp = pow(10.0, db / 20.0);
    L.w = 2.0 * M_PI * freq / rate;
    if (lb_io_open(&io, mode, verbose, err, sizeof err)) { fprintf(stderr, "ftu-loopback: %s\n", err); return 2; }
    atomic_store(&S.t0, NO_FRAME);
    atomic_store(&S.rec_end, NO_FRAME);
    S.rec_begin = S.rec_next = NO_FRAME;
    atomic_store(&S.gaps, 0);
    memset(S.ring, 0, sizeof(float) * RING_FRAMES * LB_CH);

    printf("== level test: %.0f Hz at %.1f dBFS, %.1f s per output, %u Hz, mode %s\n", freq, db, secs, rate, mode);
    if (lb_io_start(io, rate, level_render_cb, capture_cb, &S, err, sizeof err)) {
        fprintf(stderr, "ftu-loopback: %s\n", err);
        lb_io_stop(io); lb_io_close(io);
        return 2;
    }
    if (wait_for(0, 5)) { fprintf(stderr, "ftu-loopback: no audio from the interface\n"); lb_io_stop(io); lb_io_close(io); return 2; }
    uint64_t t0 = atomic_load(&S.t0);
    // Measure the middle of each segment: skip the first 0.3 s (round trip and fade) and the last 0.1 s.
    size_t skip = (size_t)(0.3 * rate), tail = (size_t)(0.1 * rate);
    size_t len = L.seg > skip + tail + rate / 10 ? (size_t)L.seg - skip - tail : 0;
    if (!len) { fprintf(stderr, "ftu-loopback: --seconds is too short\n"); lb_io_stop(io); lb_io_close(io); return 2; }
    float *buf = malloc(sizeof(float) * len);
    printf("  tone level and peak (dBFS) on each input while one output plays; '.' = below -90 dBFS\n");
    printf("          ");
    for (int c = 0; c < LB_CH; c++) printf("     in%d    ", c + 1);
    printf("\n");
    verdict v = {0};
    double best_db[LB_CH]; int best_in[LB_CH];
    for (int k = 0; k < L.n && !gStop; k++) {
        if (wait_for(t0 + (uint64_t)(k + 1) * L.seg + tail, secs + 5)) break;
        printf("  out%d -> ", L.outs[k] + 1);
        best_in[k] = -1; best_db[k] = -240;
        for (int c = 0; c < LB_CH; c++) {
            read_in(c, (int64_t)(t0 + (uint64_t)k * L.seg + skip), len, buf);
            double a = lb_tone_amp(buf, len, 1, freq, rate), pk = 0;
            for (size_t i = 0; i < len; i++) if (fabs(buf[i]) > pk) pk = fabs(buf[i]);
            double ad = lb_db(a);
            if (ad > best_db[k]) { best_db[k] = ad; best_in[k] = c; }
            if (ad < -90) printf("      .     ");
            else printf(" %5.1f/%5.1f", ad, lb_db(pk));
        }
        printf("\n");
    }
    lb_io_stop(io);
    lb_io_print_stats(io, stdout);
    lb_io_close(io);
    free(buf);
    if (gStop) { printf("  stopped\n"); return 2; }
    for (int k = 0; k < L.n; k++) {
        int o = L.outs[k];
        if (best_in[k] < 0 || best_db[k] < -90) { check(&v, 0, "out%d: no tone on any input (cable? output muted?)", o + 1); continue; }
        printf("  out%d -> in%d: %.2f dBFS, gain %+.2f dB (output to input)%s\n", o + 1, best_in[k] + 1, best_db[k], best_db[k] - db,
               best_in[k] == o ? "" : "  <- wired to a different input");
        check(&v, best_db[k] < -0.1, "out%d -> in%d: no clipping", o + 1, best_in[k] + 1);
    }
    if (S.gaps) check(&v, 0, "input stream had %u gap(s)", (unsigned)S.gaps);
    return v.fails ? 1 : 0;
}

static int parse_mask(const char *s, uint32_t *m) {
    *m = 0;
    while (*s) {
        char *e;
        long a = strtol(s, &e, 10), b = a;
        if (e == s) return -1;
        if (*e == '-') { s = e + 1; b = strtol(s, &e, 10); if (e == s) return -1; }
        if (a < 1 || b > 8 || a > b) return -1;
        for (long i = a; i <= b; i++) *m |= 1u << (i - 1);
        s = e;
        if (*s == ',') s++; else if (*s) return -1;
    }
    return *m ? 0 : -1;
}

int main(int argc, char **argv) {
    const char *mode = "usb", *wav = NULL, *rate_s = "48000";
    double secs = -1, resid = -40, freq = 440, level_db = -12;
    uint32_t mask = 0xff;
    int verbose = 0, level = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *val = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { fputs(kUsage, stdout); return 0; }
        else if (!strcmp(a, "--version")) { printf("ftu-loopback %s\n", FTU_VERSION); return 0; }
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (!strcmp(a, "--level")) level = 1;
        else if (!val) { fprintf(stderr, "ftu-loopback: %s needs a value\n", a); return 2; }
        else if (!strcmp(a, "--mode")) { mode = val; i++; }
        else if (!strcmp(a, "--rate")) { rate_s = val; i++; }
        else if (!strcmp(a, "--seconds")) { secs = atof(val); i++; }
        else if (!strcmp(a, "--wav")) { wav = val; i++; }
        else if (!strcmp(a, "--resid-db")) { resid = atof(val); i++; }
        else if (!strcmp(a, "--freq")) { freq = atof(val); i++; }
        else if (!strcmp(a, "--db")) { level_db = atof(val); i++; }
        else if (!strcmp(a, "--channels")) { if (parse_mask(val, &mask)) { fprintf(stderr, "ftu-loopback: bad channel list '%s'\n", val); return 2; } i++; }
        else { fprintf(stderr, "ftu-loopback: unknown option %s\n%s", a, kUsage); return 2; }
    }
    uint32_t rates[4]; int nr = 0;
    if (!strcmp(rate_s, "all")) { rates[0] = 44100; rates[1] = 48000; rates[2] = 88200; rates[3] = 96000; nr = 4; }
    else {
        long r = atol(rate_s);
        if (r != 44100 && r != 48000 && r != 88200 && r != 96000) { fprintf(stderr, "ftu-loopback: unsupported rate %s\n", rate_s); return 2; }
        rates[0] = (uint32_t)r; nr = 1;
    }
    S.ring = calloc((size_t)RING_FRAMES * LB_CH, sizeof(float));
    if (!S.ring) return 2;
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);
    if (level) {
        if (secs < 0) secs = 2;
        if (!(freq >= 20 && freq <= 20000) || !(level_db <= 0 && level_db >= -90) || !(secs >= 0.5 && secs <= 10)) {
            fprintf(stderr, "ftu-loopback: --freq 20..20000, --db -90..0, --seconds 0.5..10 for the level test\n");
            return 2;
        }
        int r = run_level(mode, rates[0], secs, mask, freq, level_db, verbose);
        printf("%s\n", r == 0 ? "LEVEL TEST DONE" : r == 1 ? "SOME CHECKS FAILED" : "TEST COULD NOT RUN");
        return r;
    }
    if (secs < 0) secs = 20;
    int worst = 0;
    for (int i = 0; i < nr && !gStop; i++) {
        int r = run_rate(mode, rates[i], secs, mask, wav, resid, verbose);
        if (r > worst) worst = r;
        if (r == 2) break;
    }
    printf("%s\n", worst == 0 ? "ALL PASSED" : worst == 1 ? "SOME CHECKS FAILED" : "TEST COULD NOT RUN");
    return worst;
}
