// ftu-ctl command layer: parses the command line and drives the backend. Platform independent.
#include "backend.h"
#include "presets.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef FTU_VERSION
#define FTU_VERSION "dev"
#endif

static const char kUsage[] =
    "usage: ftu-ctl <command> [args]\n"
    "Controls the installed Fast Track Ultra 8R driver (works while apps are playing).\n"
    "\n"
    "  status                         device, sample rate, USB buffer, latency\n"
    "  rate [44100|48000|88200|96000] show or set the sample rate\n"
    "  usb-buffer [4..12]             show or set the USB buffer in ms (latency vs. robustness)\n"
    "  clock [internal|spdif]         show or set the clock source (on S/PDIF the rate follows the input)\n"
    "\n"
    "  mix show                       the 8 x 16 hardware mixer matrix, in dB\n"
    "  mix set <out> <src> <gain>     set one point: out 1..8 (or 1-2, all), src in1..in8 / daw1..daw8\n"
    "  mix mute <out> <src>           same as: mix set <out> <src> mute\n"
    "  mix reset                      defaults: daw N -> out N at 0 dB, everything else muted\n"
    "  mix save <name|file|->         write the mixer and FX state as a text preset\n"
    "  mix load <name|file|->         load a (possibly partial) text preset\n"
    "  mix presets                    list the presets saved by name (shared with FTU Mixer)\n"
    "\n"
    "  fx show                        FX (reverb/delay) settings\n"
    "  fx program <0-7|name>          Room 1, Room 2, Room 3, Hall 1, Hall 2, Plate, Delay, Echo\n"
    "  fx volume|feedback <0-127>\n"
    "  fx duration <0-32512>\n"
    "  fx send <src> <gain>           FX send from a source\n"
    "  fx return <out 1-4> <gain>     FX return into an output\n"
    "\n"
    "  meters [--watch]               peak levels of the 8 inputs and 8 DAW channels\n"
    "  version\n"
    "\n"
    "Gains are in dB, 0 or below (e.g. -6, -3.5, 0), or 'mute'.\n";

typedef struct { FILE *out, *err; char msg[256]; } ctx;

static int fail(ctx *c, const char *fmt, const char *arg) {
    fprintf(c->err, "ftu-ctl: ");
    fprintf(c->err, fmt, arg ? arg : "");
    fprintf(c->err, "\n");
    return 2;
}
static int be_fail(ctx *c) { fprintf(c->err, "ftu-ctl: %s\n", c->msg); return 1; }

static int parse_long(const char *s, long lo, long hi, long *v) {
    if (!s || !*s) return -1;
    char *end;
    long x = strtol(s, &end, 10);
    if (*end || x < lo || x > hi) return -1;
    *v = x;
    return 0;
}

// Output selection: "3", "1-2", "1,3,5", "all". Sets bits 0..7. Returns 0 or -1.
static int parse_outs(const char *s, unsigned *mask) {
    *mask = 0;
    if (!strcmp(s, "all")) { *mask = 0xff; return 0; }
    const char *p = s;
    while (*p) {
        char *end;
        long a = strtol(p, &end, 10), b = a;
        if (end == p) return -1;
        if (*end == '-') { p = end + 1; b = strtol(p, &end, 10); if (end == p) return -1; }
        if (a < 1 || b > 8 || a > b) return -1;
        for (long i = a; i <= b; i++) *mask |= 1u << (i - 1);
        p = end;
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return *mask ? 0 : -1;
}

// --- status / rate / usb-buffer ---------------------------------------------------

static int cmd_status(ctx *c) {
    ftuctl_info i;
    if (ftuctl_be_info(&i, c->msg, sizeof c->msg)) return be_fail(c);
    double r = i.sample_rate > 0 ? i.sample_rate : 1;
    fprintf(c->out, "device:      %s\n", i.name);
    if (i.firmware[0]) fprintf(c->out, "firmware:    %s\n", i.firmware);
    fprintf(c->out, "sample rate: %.0f Hz\n", i.sample_rate);
    if (i.usb_buffer_ms >= 0) fprintf(c->out, "USB buffer:  %d ms\n", i.usb_buffer_ms);
    if (i.clock >= 0) fprintf(c->out, "clock:       %s (S/PDIF input: %s)\n", i.clock ? "S/PDIF" : "internal",
                              i.spdif_locked ? "locked" : "no signal");
    fprintf(c->out, "IO running:  %s\n", i.running ? "yes" : "no");
    fprintf(c->out, "output:      latency %u + safety offset %u frames (%.2f ms + app buffer)\n",
            i.latency_out, i.safety_out, 1000.0 * (i.latency_out + i.safety_out) / r);
    fprintf(c->out, "input:       latency %u + safety offset %u frames (%.2f ms + app buffer)\n",
            i.latency_in, i.safety_in, 1000.0 * (i.latency_in + i.safety_in) / r);
    return 0;
}

static int cmd_rate(ctx *c, int argc, char **argv) {
    if (argc >= 1) {
        long r;
        if (parse_long(argv[0], 0, 1000000, &r) || !ftu_rate_supported((uint32_t)r))
            return fail(c, "unsupported rate '%s' (44100, 48000, 88200 or 96000)", argv[0]);
        ftuctl_info i;
        if (ftuctl_be_info(&i, c->msg, sizeof c->msg)) return be_fail(c);
        if (i.clock == 1 && i.sample_rate != (double)r) {
            char hz[32];
            snprintf(hz, sizeof hz, "%.0f", i.sample_rate);
            return fail(c, "the clock is S/PDIF, so the rate follows the input (%s Hz). Run 'ftu-ctl clock internal' first.", hz);
        }
        if (ftuctl_be_set_rate((double)r, c->msg, sizeof c->msg)) return be_fail(c);
    }
    ftuctl_info i;
    if (ftuctl_be_info(&i, c->msg, sizeof c->msg)) return be_fail(c);
    fprintf(c->out, "sample rate: %.0f Hz\n", i.sample_rate);
    return 0;
}

static int cmd_usb_buffer(ctx *c, int argc, char **argv) {
    if (argc >= 1) {
        long ms;
        if (parse_long(argv[0], FTUCTL_USB_BUFFER_MIN, FTUCTL_USB_BUFFER_MAX, &ms))
            return fail(c, "USB buffer must be 4..12 ms, got '%s'", argv[0]);
        if (ftuctl_be_set_usb_buffer((int)ms, c->msg, sizeof c->msg)) return be_fail(c);
    }
    ftuctl_info i;
    if (ftuctl_be_info(&i, c->msg, sizeof c->msg)) return be_fail(c);
    if (i.usb_buffer_ms < 0) return fail(c, "the installed driver has no USB buffer setting%s", "");
    fprintf(c->out, "USB buffer: %d ms (output latency %u + safety offset %u frames, as reported to apps)\n",
            i.usb_buffer_ms, i.latency_out, i.safety_out);
    return 0;
}

static int cmd_clock(ctx *c, int argc, char **argv) {
    if (argc >= 1) {
        int k = !strcmp(argv[0], "internal") ? 0 : !strcmp(argv[0], "spdif") ? 1 : -1;
        if (k < 0) return fail(c, "clock must be 'internal' or 'spdif', got '%s'", argv[0]);
        if (ftuctl_be_set_clock(k, c->msg, sizeof c->msg)) return be_fail(c);
    }
    ftuctl_info i;
    if (ftuctl_be_info(&i, c->msg, sizeof c->msg)) return be_fail(c);
    if (i.clock < 0) return fail(c, "the installed driver has no clock source setting%s", "");
    fprintf(c->out, "clock: %s, sample rate %.0f Hz\n", i.clock ? "S/PDIF" : "internal", i.sample_rate);
    // The device reports the input's rate only while it runs on the S/PDIF clock.
    if (!i.spdif_locked) fprintf(c->out, "S/PDIF input: no signal\n");
    else if (i.clock == 1) fprintf(c->out, "S/PDIF input: locked, %d Hz\n", i.spdif_rate);
    else fprintf(c->out, "S/PDIF input: signal present\n");
    return 0;
}

// --- mix ---------------------------------------------------------------------

static void print_matrix(ctx *c, const ftu_mix *m) {
    fprintf(c->out, "      ");
    for (int s = 0; s < FTU_MIX_SRCS; s++) {
        char n[8]; ftu_mix_source_name(s, n, sizeof n);
        fprintf(c->out, "%6s", n);
        if (s == 7) fprintf(c->out, " |");
    }
    fprintf(c->out, "\n");
    for (int o = 0; o < FTU_MIX_OUTS; o++) {
        fprintf(c->out, "out%d: ", o + 1);
        for (int s = 0; s < FTU_MIX_SRCS; s++) {
            int16_t v = m->matrix[o][s];
            if (ftu_raw_is_mute(v)) fprintf(c->out, "%6s", "-");
            else fprintf(c->out, "%6.1f", ftu_raw_to_db(v));
            if (s == 7) fprintf(c->out, " |");
        }
        fprintf(c->out, "\n");
    }
    fprintf(c->out, "(dB; '-' = muted; in = analog inputs, daw = playback channels)\n");
}

static int load_mix(ctx *c, ftu_mix *m) {
    return ftuctl_be_get_mix(m, c->msg, sizeof c->msg) ? be_fail(c) : 0;
}
static int store_mix(ctx *c, const ftu_mix *m) {
    return ftuctl_be_set_mix(m, c->msg, sizeof c->msg) ? be_fail(c) : 0;
}

static int cmd_mix(ctx *c, int argc, char **argv) {
    const char *sub = argc >= 1 ? argv[0] : "show";
    ftu_mix m;
    if (!strcmp(sub, "show")) {
        int r = load_mix(c, &m);
        if (!r) print_matrix(c, &m);
        return r;
    }
    if (!strcmp(sub, "set") || !strcmp(sub, "mute")) {
        int need = !strcmp(sub, "set") ? 4 : 3;
        if (argc < need) return fail(c, "usage: mix %s", need == 4 ? "set <out> <src> <gain>" : "mute <out> <src>");
        unsigned outs;
        if (parse_outs(argv[1], &outs)) return fail(c, "bad output '%s' (1..8, 1-2, 1,3 or all)", argv[1]);
        int src = ftu_mix_parse_source(argv[2]);
        if (src < 0) return fail(c, "bad source '%s' (in1..in8, daw1..daw8)", argv[2]);
        int16_t g = FTU_DB_MUTE;
        if (need == 4 && ftu_parse_gain(argv[3], &g)) return fail(c, "bad gain '%s' (dB <= 0 or mute)", argv[3]);
        int r = load_mix(c, &m);
        if (r) return r;
        for (int o = 0; o < FTU_MIX_OUTS; o++) if (outs & (1u << o)) ftu_mix_set_matrix(&m, o, src, g);
        return store_mix(c, &m);
    }
    if (!strcmp(sub, "reset")) {
        ftu_mix cur, def;
        int r = load_mix(c, &cur);      // keep the FX program settings, reset routing and levels
        if (r) return r;
        ftu_mix_defaults(&def);
        memcpy(cur.matrix, def.matrix, sizeof cur.matrix);
        memcpy(cur.fx_send, def.fx_send, sizeof cur.fx_send);
        memcpy(cur.fx_return, def.fx_return, sizeof cur.fx_return);
        return store_mix(c, &cur);
    }
    if (!strcmp(sub, "presets")) {
        char d[1024];
        if (ftu_preset_dir(d, sizeof d)) return fail(c, "no preset folder (HOME not set)%s", "");
        int n = ftu_preset_list(c->out);
        if (n < 0) return fail(c, "cannot read '%s'", d);
        if (n == 0) fprintf(c->err, "no presets in %s\n", d);
        return 0;
    }
    if (!strcmp(sub, "save")) {
        if (argc < 2) return fail(c, "usage: mix save <name|file|->%s", "");
        int r = load_mix(c, &m);
        if (r) return r;
        const char *path = argv[1];
        char lib[1200];
        if (ftu_preset_is_name(path)) {            // a bare name goes into the shared library
            if (ftu_preset_dir_create() || ftu_preset_path(path, lib, sizeof lib))
                return fail(c, "cannot create the preset folder for '%s'", path);
            path = lib;
        }
        FILE *f = strcmp(path, "-") ? fopen(path, "w") : c->out;
        if (!f) return fail(c, "cannot write '%s'", argv[1]);
        int e = ftu_mix_write_text(&m, f);
        if (f != c->out) e |= fclose(f);
        return e ? fail(c, "write to '%s' failed", argv[1]) : 0;
    }
    if (!strcmp(sub, "load")) {
        if (argc < 2) return fail(c, "usage: mix load <name|file|->%s", "");
        int r = load_mix(c, &m);
        if (r) return r;
        FILE *f = strcmp(argv[1], "-") ? fopen(argv[1], "r") : stdin;
        char lib[1200];
        if (!f && ftu_preset_is_name(argv[1]) && !ftu_preset_path(argv[1], lib, sizeof lib))
            f = fopen(lib, "r");                   // not a file here: try the shared library
        if (!f) return fail(c, "cannot read '%s'", argv[1]);
        int line = ftu_mix_read_text(&m, f);
        if (f != stdin) fclose(f);
        if (line) {
            fprintf(c->err, "ftu-ctl: %s: invalid preset at line %d\n", argv[1], line);
            return 2;
        }
        return store_mix(c, &m);
    }
    return fail(c, "unknown mix command '%s'", sub);
}

// --- fx ----------------------------------------------------------------------

static int cmd_fx(ctx *c, int argc, char **argv) {
    const char *sub = argc >= 1 ? argv[0] : "show";
    ftu_mix m;
    int r = load_mix(c, &m);
    if (r) return r;
    if (!strcmp(sub, "show")) {
        char g[24];
        fprintf(c->out, "program:  %d (%s)\n", m.fx_program, ftu_fx_program_name(m.fx_program));
        fprintf(c->out, "volume:   %d\nfeedback: %d\nduration: %d\n", m.fx_volume, m.fx_feedback, m.fx_duration);
        fprintf(c->out, "sends:   ");
        for (int s = 0; s < FTU_MIX_SRCS; s++) {
            char n[8]; ftu_mix_source_name(s, n, sizeof n);
            ftu_format_gain(m.fx_send[s], g, sizeof g);
            fprintf(c->out, " %s=%s", n, g);
        }
        fprintf(c->out, "\nreturns: ");
        for (int i = 0; i < FTU_MIX_FX_RETURNS; i++) { ftu_format_gain(m.fx_return[i], g, sizeof g); fprintf(c->out, " out%d=%s", i + 1, g); }
        fprintf(c->out, "\n");
        return 0;
    }
    if (argc < 2) return fail(c, "usage: fx %s <value>", sub);
    long v;
    if (!strcmp(sub, "program")) {
        int p = ftu_fx_program_from_name(argv[1]);
        if (p < 0) return fail(c, "unknown FX program '%s'", argv[1]);
        ftu_mix_set_fx_program(&m, p);
    } else if (!strcmp(sub, "volume") || !strcmp(sub, "feedback")) {
        if (parse_long(argv[1], 0, FTU_FX_LEVEL_MAX, &v)) return fail(c, "value must be 0..127, got '%s'", argv[1]);
        if (!strcmp(sub, "volume")) ftu_mix_set_fx_volume(&m, (int)v); else ftu_mix_set_fx_feedback(&m, (int)v);
    } else if (!strcmp(sub, "duration")) {
        if (parse_long(argv[1], 0, FTU_FX_DURATION_MAX, &v)) return fail(c, "duration must be 0..32512, got '%s'", argv[1]);
        ftu_mix_set_fx_duration(&m, (int)v);
    } else if (!strcmp(sub, "send") || !strcmp(sub, "return")) {
        if (argc < 3) return fail(c, "usage: fx %s <which> <gain>", sub);
        int16_t g;
        if (ftu_parse_gain(argv[2], &g)) return fail(c, "bad gain '%s' (dB <= 0 or mute)", argv[2]);
        if (!strcmp(sub, "send")) {
            int src = ftu_mix_parse_source(argv[1]);
            if (src < 0) return fail(c, "bad source '%s' (in1..in8, daw1..daw8)", argv[1]);
            ftu_mix_set_fx_send(&m, src, g);
        } else {
            if (parse_long(argv[1], 1, FTU_MIX_FX_RETURNS, &v)) return fail(c, "FX return exists on out 1..4 only, got '%s'", argv[1]);
            ftu_mix_set_fx_return(&m, (int)v - 1, g);
        }
    } else return fail(c, "unknown fx command '%s'", sub);
    return store_mix(c, &m);
}

// --- meters ------------------------------------------------------------------

static void print_meters(ctx *c, const float *pk) {
    for (int i = 0; i < 16; i++) {
        char n[8]; ftu_mix_source_name(i, n, sizeof n);
        double db = pk[i] > 1e-6f ? 20.0 * log10(pk[i]) : -120.0;
        int bars = db <= -60 ? 0 : (int)((db + 60) / 2);
        fprintf(c->out, "%-5s %7.1f dBFS |", n, db);
        for (int k = 0; k < 30; k++) fputc(k < bars ? '#' : ' ', c->out);
        fprintf(c->out, "|\n");
    }
}

static int cmd_meters(ctx *c, int argc, char **argv) {
    int watch = argc >= 1 && (!strcmp(argv[0], "--watch") || !strcmp(argv[0], "-w"));
    float pk[16];
    if (ftuctl_be_get_meters(pk, c->msg, sizeof c->msg)) return be_fail(c);   // resets the peaks
    do {
        ftuctl_be_sleep_ms(watch ? 100 : 300);
        if (ftuctl_be_get_meters(pk, c->msg, sizeof c->msg)) return be_fail(c);
        if (watch) fprintf(c->out, "\033[H\033[2J");
        print_meters(c, pk);
        fflush(c->out);
    } while (watch);
    return 0;
}

int ftuctl_run(int argc, char **argv, FILE *out, FILE *err) {
    ctx c = { out, err, { 0 } };
    if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "help")) {
        fputs(kUsage, argc < 2 ? err : out);
        return argc < 2 ? 2 : 0;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "version") || !strcmp(cmd, "--version")) { fprintf(out, "ftu-ctl %s\n", FTU_VERSION); return 0; }

    static const char *const known[] = { "status", "rate", "usb-buffer", "clock", "mix", "fx", "meters" };
    int ok = 0;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) ok |= !strcmp(cmd, known[i]);
    if (!ok) { fprintf(err, "ftu-ctl: unknown command '%s' (see ftu-ctl --help)\n", cmd); return 2; }

    if (ftuctl_be_open(c.msg, sizeof c.msg)) return be_fail(&c);
    int sub_argc = argc - 2;
    char **sub_argv = argv + 2;
    int r;
    if (!strcmp(cmd, "status")) r = cmd_status(&c);
    else if (!strcmp(cmd, "rate")) r = cmd_rate(&c, sub_argc, sub_argv);
    else if (!strcmp(cmd, "usb-buffer")) r = cmd_usb_buffer(&c, sub_argc, sub_argv);
    else if (!strcmp(cmd, "clock")) r = cmd_clock(&c, sub_argc, sub_argv);
    else if (!strcmp(cmd, "mix")) r = cmd_mix(&c, sub_argc, sub_argv);
    else if (!strcmp(cmd, "fx")) r = cmd_fx(&c, sub_argc, sub_argv);
    else r = cmd_meters(&c, sub_argc, sub_argv);
    ftuctl_be_close();
    return r;
}
