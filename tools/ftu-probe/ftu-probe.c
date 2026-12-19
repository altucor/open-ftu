// ftu-probe: low-level test tool for the M-Audio Fast Track Ultra (8R).
// Talks to the device directly over USB, without the driver. Quit apps using the device (or
// uninstall the driver) first: only one process can own the streaming interfaces.
//
//   ftu-probe info                       descriptors, current rates, matrix snapshot
//   ftu-probe rate <hz>                  set sample rate on both endpoints
//   ftu-probe mixer-default              DAW n -> Out n at 0 dB, everything else muted
//   ftu-probe matrix <out> <in> <dB|mute> set one matrix point (in 1..8 analog, 9..16 DAW)
//   ftu-probe fx <program 0-7> <volume 0-127>
//   ftu-probe status                     GET_MEM status block, with the S/PDIF lock state
//   ftu-probe capture <sec> <out.wav> [rate]   record all 8 inputs (24-bit WAV)
//   ftu-probe sine <sec> [rate] [channel 1-8|0=all] [freq]  play a -12 dBFS sine
//   ftu-probe duplex <sec> [rate]        sine on all outs + capture, print packet stats
//
// FTU_CLOCK=spdif makes capture/sine/duplex stream on the S/PDIF clock (the rate then follows the input).

#include "ftu/usb.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void die(const char *what, int r) {
    fprintf(stderr, "%s: %s\n", what, ftu_strerror(r));
    exit(1);
}

static void put32(FILE *f, uint32_t v) { fputc(v, f); fputc(v >> 8, f); fputc(v >> 16, f); fputc(v >> 24, f); }
static void put16(FILE *f, uint16_t v) { fputc(v, f); fputc(v >> 8, f); }

static void wav_header(FILE *f, uint32_t rate, uint32_t frames) {
    uint32_t data = frames * FTU_BYTES_PER_FRAME;
    fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16); put16(f, 1); put16(f, FTU_CHANNELS); put32(f, rate);
    put32(f, rate * FTU_BYTES_PER_FRAME); put16(f, FTU_BYTES_PER_FRAME); put16(f, 24);
    fwrite("data", 1, 4, f); put32(f, data);
}

// Keeps the playback ring filled `lead` frames ahead of the OUT cursor.
typedef struct { double phase, inc; int channel; uint64_t written; uint64_t skips; } sine_gen;
static sine_gen *g_sine;

static void sine_render(void *ctx, uint64_t frame, uint32_t n, float *dst) {
    sine_gen *g = ctx; (void)frame;
    for (uint32_t i = 0; i < n; i++) {
        float v = 0.25f * (float)sin(g->phase);
        g->phase += g->inc;
        if (g->phase > 2.0 * M_PI) g->phase -= 2.0 * M_PI;
        for (int c = 0; c < FTU_CHANNELS; c++) dst[i * FTU_CHANNELS + c] = (g->channel == 0 || g->channel == c + 1) ? v : 0.0f;
    }
}

static void print_stats(ftu_dev *d) {
    ftu_stats s; ftu_get_stats(d, &s);
    uint64_t f, h; ftu_get_anchor(d, &f, &h);
    fprintf(stderr, "in pkts %llu err %llu empty %llu | out pkts %llu err %llu fb-underrun %llu drained %llu | captured %llu frames, last pkt %u\n",
            (unsigned long long)s.in_packets, (unsigned long long)s.in_errors, (unsigned long long)s.in_empty,
            (unsigned long long)s.out_packets, (unsigned long long)s.out_errors, (unsigned long long)s.out_fb_underruns, (unsigned long long)s.out_drained,
            (unsigned long long)f, s.last_in_frames);
    fprintf(stderr, "  lag in-out %lld pkts | longest IN gap %u us | min OUT queue %u | late in %llu out %llu\n",
            (long long)(s.in_packets - s.out_packets), s.in_gap_max_us, s.out_queue_min,
            (unsigned long long)s.in_late, (unsigned long long)s.out_late);
    if (g_sine) fprintf(stderr, "  sine generator fell behind %llu times\n", (unsigned long long)g_sine->skips);
}

// Keeps the playback ring filled `lead` frames ahead of the OUT cursor.

static void sine_pump(ftu_dev *d, sine_gen *g, uint32_t lead) {
    float buf[256 * FTU_CHANNELS];
    uint64_t cur = ftu_playback_cursor(d);
    if (g->written < cur) { g->written = cur; g->skips++; }   // fell behind: skip ahead (audible click)
    while (g->written < cur + lead) {
        uint32_t n = 256;
        for (uint32_t i = 0; i < n; i++) {
            float v = 0.25f * (float)sin(g->phase);
            g->phase += g->inc;
            for (int c = 0; c < FTU_CHANNELS; c++)
                buf[i * FTU_CHANNELS + c] = (g->channel == 0 || g->channel == c + 1) ? v : 0.0f;
        }
        ftu_playback_write(d, g->written, n, buf);
        g->written += n;
    }
}

static void usage(void) {
    fprintf(stderr,
        "usage: ftu-probe <command> [args]   (direct USB access, no driver needed)\n"
        "  info                                 descriptors, current rates, matrix snapshot\n"
        "  rate <hz>                            set sample rate on both endpoints\n"
        "  mixer-default                        DAW n -> Out n at 0 dB, everything else muted\n"
        "  matrix <out> <in> <dB|mute>          set one matrix point (in 1..8 analog, 9..16 DAW)\n"
        "  fx <program 0-7> <volume 0-127>\n"
        "  status                               GET_MEM status block, with the S/PDIF lock state\n"
        "  capture <sec> <out.wav> [rate]       record all 8 inputs (24-bit WAV)\n"
        "  sine <sec> [rate] [channel 1-8|0=all] [freq]  play a -12 dBFS sine\n"
        "  duplex <sec> [rate]                  sine on all outs + capture, print packet stats\n"
        "env FTU_CLOCK=spdif: stream on the S/PDIF clock (rate follows the input)\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) { usage(); return argc < 2 ? 2 : 0; }
    const char *cmd = argv[1];
    ftu_dev *d;
    int r = ftu_open(&d, 1);
    if (r < 0) die("open (is the interface connected and powered?)", r);

    if (!strcmp(cmd, "info")) {
        ftu_dump_descriptors(d, stdout);
        uint32_t ro = 0, ri = 0;
        int a = ftu_get_rate(d, FTU_EP_PLAYBACK, &ro), b = ftu_get_rate(d, FTU_EP_CAPTURE, &ri);
        printf("rate: playback %u (%s), capture %u (%s)\n", ro, a ? ftu_strerror(a) : "ok", ri, b ? ftu_strerror(b) : "ok");
        printf("matrix (dB, rows = out 1..8, cols = AIn1..8 | DIn1..8):\n");
        for (int out = 1; out <= 8; out++) {
            printf(" out%d:", out);
            for (int in = 1; in <= 16; in++) {
                int16_t v = 0;
                if (ftu_matrix_get(d, out, in, &v) < 0) printf("   ? ");
                else if (v == FTU_DB_MUTE) printf("  -oo");
                else printf(" %4.0f", v / 256.0);
                if (in == 8) printf(" |");
            }
            printf("\n");
        }
        uint8_t mn[2], mx[2], rs[2];
        if (!ftu_ctl_get(d, UAC_GET_MIN, FTU_UNIT_MATRIX, 1, 9, mn, 2) &&
            !ftu_ctl_get(d, UAC_GET_MAX, FTU_UNIT_MATRIX, 1, 9, mx, 2) &&
            !ftu_ctl_get(d, UAC_GET_RES, FTU_UNIT_MATRIX, 1, 9, rs, 2))
            printf("matrix range: min %04x max %04x res %04x\n", mn[0] | mn[1] << 8, mx[0] | mx[1] << 8, rs[0] | rs[1] << 8);
    } else if (!strcmp(cmd, "rate") && argc > 2) {
        if ((r = ftu_set_rate(d, (uint32_t)atoi(argv[2]))) < 0) die("set rate", r);
        printf("ok\n");
    } else if (!strcmp(cmd, "mixer-default")) {
        if ((r = ftu_mixer_init_default(d)) < 0) die("mixer init", r);
        printf("ok\n");
    } else if (!strcmp(cmd, "matrix") && argc > 4) {
        int16_t v = !strcmp(argv[4], "mute") ? FTU_DB_MUTE : ftu_db_to_raw(atof(argv[4]));
        if ((r = ftu_matrix_set(d, atoi(argv[2]), atoi(argv[3]), v)) < 0) die("matrix", r);
        printf("ok\n");
    } else if (!strcmp(cmd, "fx") && argc > 3) {
        uint8_t p[2] = { (uint8_t)atoi(argv[2]), 0 }, v[2] = { (uint8_t)atoi(argv[3]), 0 };
        if ((r = ftu_ctl_set(d, FTU_UNIT_EFFECT, FTU_SEL_FX_PROGRAM, 0, p, 2)) < 0) die("fx program", r);
        if ((r = ftu_ctl_set(d, FTU_UNIT_EFFECT, FTU_SEL_FX_VOLUME, 0, v, 1)) < 0) die("fx volume", r);
        printf("ok\n");
    } else if (!strcmp(cmd, "status")) {
        uint8_t b[54];
        if ((r = ftu_get_mem_status(d, b)) < 0) die("GET_MEM", r);
        for (int i = 0; i < 54; i++) printf("%02x%s", b[i], (i % 16 == 15) ? "\n" : " ");
        static const char *rates[] = { "44.1k", "48k", "88.2k", "96k" };
        printf("\nhardware rate code: %s\n", rates[(b[53] & 3)]);
        ftu_ext_clock c = ftu_ext_clock_decode(b);
        printf("S/PDIF input: %s\n", c.locked ? "locked" : "no signal");
    } else if ((!strcmp(cmd, "capture") && argc > 3) || (!strcmp(cmd, "sine") && argc > 2) ||
               (!strcmp(cmd, "duplex") && argc > 2)) {
        double secs = atof(argv[2]);
        int is_cap = !strcmp(cmd, "capture"), is_sine = !strcmp(cmd, "sine");
        int ai = is_cap ? 4 : 3;
        uint32_t rate = argc > ai ? (uint32_t)atoi(argv[ai]) : 48000;
        sine_gen g = { 0, 0, 0, 0, 0 }; g_sine = &g;
        g.channel = (is_sine && argc > 4) ? atoi(argv[4]) : 0;
        double freq = (is_sine && argc > 5) ? atof(argv[5]) : 440.0;
        g.inc = 2.0 * M_PI * freq / rate;

        // The sine is generated on the USB thread itself (FTU_PUMP=1 restores the old main-thread
        // generator), so any click left is the USB path, not this test program.
        int use_pump = getenv("FTU_PUMP") != NULL;
        if (!is_cap && !use_pump) { ftu_set_render(d, sine_render, &g); g_sine = NULL; }
        ftu_stream_config cfg; ftu_stream_default_config(&cfg);
        const char *ck = getenv("FTU_CLOCK");
        if (ck && !strcmp(ck, "spdif")) cfg.clock_source = FTU_CLOCK_SPDIF;
        if ((r = ftu_stream_start(d, rate, &cfg)) < 0) die("stream start", r);
        FILE *wav = NULL;
        if (is_cap) { wav = fopen(argv[3], "wb"); if (!wav) { perror("wav"); return 1; } wav_header(wav, rate, 0); }
        uint64_t target = (uint64_t)(secs * rate), rd = 0, frames_written = 0;
        float buf[512 * FTU_CHANNELS];
        uint64_t last_print = 0;
        while (rd < target) {
            usleep(2000);
            if (!is_cap && use_pump) sine_pump(d, &g, rate / 50);      // 20 ms lead
            uint64_t avail = ftu_capture_frames(d);
            if (avail - rd > ftu_ring_frames(d)) { fprintf(stderr, "capture overrun\n"); rd = avail - 512; }
            while (avail > rd && rd < target) {
                uint32_t n = (uint32_t)((avail - rd) > 512 ? 512 : (avail - rd));
                ftu_capture_read(d, rd, n, buf);
                if (wav) {
                    for (uint32_t i = 0; i < n * FTU_CHANNELS; i++) {
                        int32_t v = (int32_t)(buf[i] * 8388607.0f);
                        fputc(v & 0xff, wav); fputc((v >> 8) & 0xff, wav); fputc((v >> 16) & 0xff, wav);
                    }
                    frames_written += n;
                }
                rd += n;
            }
            if (rd - last_print >= rate) { print_stats(d); last_print = rd; }
        }
        print_stats(d);
        ftu_stream_stop(d);
        if (wav) { fseek(wav, 0, SEEK_SET); wav_header(wav, rate, (uint32_t)frames_written); fclose(wav); }
        printf("done\n");
    } else {
        fprintf(stderr, "unknown command or missing arguments\n");
        ftu_close(d);
        return 2;
    }
    ftu_close(d);
    return 0;
}
