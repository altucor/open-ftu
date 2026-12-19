#include "ftu/mixer.h"
#include "ftu/requests.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void ftu_mix_defaults(ftu_mix *m) {
    memset(m, 0, sizeof(*m));
    for (int o = 0; o < FTU_MIX_OUTS; o++)
        for (int s = 0; s < FTU_MIX_SRCS; s++) m->matrix[o][s] = (s == o + 8) ? 0 : FTU_DB_MUTE;   // DAW n -> out n
    for (int s = 0; s < FTU_MIX_SRCS; s++) m->fx_send[s] = FTU_DB_MUTE;
    for (int p = 0; p < FTU_MIX_FX_RETURNS; p++) m->fx_return[p] = FTU_DB_MUTE;
    m->fx_program = 0;
    m->fx_volume = 100;
    m->fx_feedback = 64;
    m->fx_duration = 0x4000;
}

int16_t ftu_mix_clamp_gain(int v) { return (int16_t)(v < -32768 ? -32768 : v > 0 ? 0 : v); }
int ftu_mix_clamp_int(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

#define SETV(field, val) do { if ((field) == (val)) return 0; (field) = (val); return 1; } while (0)

int ftu_mix_set_matrix(ftu_mix *m, int out, int src, int raw) {
    if (out < 0 || out >= FTU_MIX_OUTS || src < 0 || src >= FTU_MIX_SRCS) return -1;
    int16_t v = ftu_mix_clamp_gain(raw);
    SETV(m->matrix[out][src], v);
}
int ftu_mix_set_fx_send(ftu_mix *m, int src, int raw) {
    if (src < 0 || src >= FTU_MIX_SRCS) return -1;
    int16_t v = ftu_mix_clamp_gain(raw);
    SETV(m->fx_send[src], v);
}
int ftu_mix_set_fx_return(ftu_mix *m, int out, int raw) {
    if (out < 0 || out >= FTU_MIX_FX_RETURNS) return -1;
    int16_t v = ftu_mix_clamp_gain(raw);
    SETV(m->fx_return[out], v);
}
int ftu_mix_set_fx_program(ftu_mix *m, int v) {
    uint8_t x = (uint8_t)ftu_mix_clamp_int(v, 0, FTU_FX_PROGRAMS - 1);
    SETV(m->fx_program, x);
}
int ftu_mix_set_fx_volume(ftu_mix *m, int v) {
    uint8_t x = (uint8_t)ftu_mix_clamp_int(v, 0, FTU_FX_LEVEL_MAX);
    SETV(m->fx_volume, x);
}
int ftu_mix_set_fx_feedback(ftu_mix *m, int v) {
    uint8_t x = (uint8_t)ftu_mix_clamp_int(v, 0, FTU_FX_LEVEL_MAX);
    SETV(m->fx_feedback, x);
}
int ftu_mix_set_fx_duration(ftu_mix *m, int v) {
    int16_t x = (int16_t)ftu_mix_clamp_int(v, 0, FTU_FX_DURATION_MAX);
    SETV(m->fx_duration, x);
}
#undef SETV

// --- USB writes ---------------------------------------------------------------

static int w16(ftu_ctl_write_fn w, void *ctx, uint8_t unit, uint8_t sel, uint8_t ch, int16_t v) {
    uint8_t b[2];
    ftu_le16_encode(v, b);
    return w(ctx, unit, sel, ch, b, 2);
}
static int w8(ftu_ctl_write_fn w, void *ctx, uint8_t unit, uint8_t sel, uint8_t v) {
    return w(ctx, unit, sel, 0, &v, 1);
}

// Matrix point: unit 5, selector = output 1..8, channel = source 1..16.
static int w_matrix(ftu_ctl_write_fn w, void *ctx, int o, int s, int16_t v) {
    return w16(w, ctx, FTU_UNIT_MATRIX, (uint8_t)(o + 1), (uint8_t)(s + 1), v);
}
static int w_send(ftu_ctl_write_fn w, void *ctx, int s, int16_t v) {
    return w16(w, ctx, FTU_UNIT_MATRIX, FTU_SEL_FX_SEND, (uint8_t)(s + 1), v);
}
static int w_return(ftu_ctl_write_fn w, void *ctx, int o, int16_t v) {
    return w16(w, ctx, FTU_UNIT_FX_RETURN, FTU_SEL_FX_RETURN, (uint8_t)(o + 1), v);
}

int ftu_mix_apply_all(ftu_ctl_write_fn w, void *ctx, const ftu_mix *m) {
    int r = 0, e;
#define KEEP(call) do { if ((e = (call)) && !r) r = e; } while (0)
    for (int o = 0; o < FTU_MIX_OUTS; o++)
        for (int s = 0; s < FTU_MIX_SRCS; s++) KEEP(w_matrix(w, ctx, o, s, m->matrix[o][s]));
    for (int s = 0; s < FTU_MIX_SRCS; s++) KEEP(w_send(w, ctx, s, m->fx_send[s]));
    for (int p = 0; p < FTU_MIX_FX_RETURNS; p++) KEEP(w_return(w, ctx, p, m->fx_return[p]));
    KEEP(w8(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_PROGRAM, m->fx_program));
    KEEP(w8(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_VOLUME, m->fx_volume));
    KEEP(w16(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_DURATION, 0, m->fx_duration));
    KEEP(w8(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_FEEDBACK, m->fx_feedback));
#undef KEEP
    return r;
}

int ftu_mix_send_diff(ftu_ctl_write_fn w, void *ctx, const ftu_mix *want, ftu_mix *have) {
    int r = 0, e;
#define TRY(cond, call, assign) do { if (cond) { if ((e = (call)) && !r) r = e; if (!e) { assign; } } } while (0)
    for (int o = 0; o < FTU_MIX_OUTS; o++)
        for (int s = 0; s < FTU_MIX_SRCS; s++)
            TRY(want->matrix[o][s] != have->matrix[o][s], w_matrix(w, ctx, o, s, want->matrix[o][s]),
                have->matrix[o][s] = want->matrix[o][s]);
    for (int s = 0; s < FTU_MIX_SRCS; s++)
        TRY(want->fx_send[s] != have->fx_send[s], w_send(w, ctx, s, want->fx_send[s]), have->fx_send[s] = want->fx_send[s]);
    for (int i = 0; i < FTU_MIX_FX_RETURNS; i++)
        TRY(want->fx_return[i] != have->fx_return[i], w_return(w, ctx, i, want->fx_return[i]), have->fx_return[i] = want->fx_return[i]);
    int prog = want->fx_program != have->fx_program;
    TRY(prog, w8(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_PROGRAM, want->fx_program), have->fx_program = want->fx_program);
    TRY(prog || want->fx_volume != have->fx_volume, w8(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_VOLUME, want->fx_volume),
        have->fx_volume = want->fx_volume);
    TRY(prog || want->fx_duration != have->fx_duration, w16(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_DURATION, 0, want->fx_duration),
        have->fx_duration = want->fx_duration);
    TRY(prog || want->fx_feedback != have->fx_feedback, w8(w, ctx, FTU_UNIT_EFFECT, FTU_SEL_FX_FEEDBACK, want->fx_feedback),
        have->fx_feedback = want->fx_feedback);
#undef TRY
    return r;
}

int ftu_mix_count_diff(const ftu_mix *a, const ftu_mix *b) {
    int n = 0;
    for (int o = 0; o < FTU_MIX_OUTS; o++)
        for (int s = 0; s < FTU_MIX_SRCS; s++) n += a->matrix[o][s] != b->matrix[o][s];
    for (int s = 0; s < FTU_MIX_SRCS; s++) n += a->fx_send[s] != b->fx_send[s];
    for (int i = 0; i < FTU_MIX_FX_RETURNS; i++) n += a->fx_return[i] != b->fx_return[i];
    n += a->fx_program != b->fx_program;
    n += a->fx_volume != b->fx_volume;
    n += a->fx_duration != b->fx_duration;
    n += a->fx_feedback != b->fx_feedback;
    return n;
}

// --- names and text -----------------------------------------------------------

static const char *const kPrograms[FTU_FX_PROGRAMS] = { "Room 1", "Room 2", "Room 3", "Hall 1", "Hall 2", "Plate", "Delay", "Echo" };

const char *ftu_fx_program_name(int p) { return (p >= 0 && p < FTU_FX_PROGRAMS) ? kPrograms[p] : NULL; }

// Compares ignoring case, spaces, '-' and '_' ("hall2" == "Hall 2").
static int loose_eq(const char *a, const char *b) {
    for (;;) {
        while (*a == ' ' || *a == '-' || *a == '_') a++;
        while (*b == ' ' || *b == '-' || *b == '_') b++;
        if (!*a || !*b) return !*a && !*b;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
}

static int parse_int(const char *s, long *out) {
    if (!s || !*s) return -1;
    char *end;
    long v = strtol(s, &end, 0);
    if (*end) return -1;
    *out = v;
    return 0;
}

int ftu_fx_program_from_name(const char *s) {
    long v;
    if (parse_int(s, &v) == 0) return (v >= 0 && v < FTU_FX_PROGRAMS) ? (int)v : -1;
    for (int i = 0; i < FTU_FX_PROGRAMS; i++) if (loose_eq(s, kPrograms[i])) return i;
    return -1;
}

static int prefix_num(const char *s, const char *prefix, long *n) {
    size_t k = strlen(prefix);
    for (size_t i = 0; i < k; i++) if (tolower((unsigned char)s[i]) != prefix[i]) return 0;
    return parse_int(s + k, n) == 0;
}

int ftu_mix_parse_source(const char *s) {
    long n;
    if (!s) return -1;
    if (prefix_num(s, "in", &n) || prefix_num(s, "ain", &n)) return (n >= 1 && n <= 8) ? (int)n - 1 : -1;
    if (prefix_num(s, "daw", &n) || prefix_num(s, "din", &n)) return (n >= 1 && n <= 8) ? (int)n + 7 : -1;
    if (parse_int(s, &n) == 0) return (n >= 1 && n <= FTU_MIX_SRCS) ? (int)n - 1 : -1;
    return -1;
}

void ftu_mix_source_name(int src, char *buf, size_t n) {
    if (src >= 0 && src < 8) snprintf(buf, n, "in%d", src + 1);
    else if (src >= 8 && src < FTU_MIX_SRCS) snprintf(buf, n, "daw%d", src - 7);
    else snprintf(buf, n, "?");
}

int ftu_parse_gain(const char *s, int16_t *raw) {
    if (!s || !*s) return -1;
    if (loose_eq(s, "mute") || loose_eq(s, "off") || loose_eq(s, "inf") || loose_eq(s, "oo")) { *raw = FTU_DB_MUTE; return 0; }
    char *end;
    double db = strtod(s, &end);
    if (end == s) return -1;
    if (loose_eq(end, "db")) end += strlen(end);
    if (*end) return -1;
    if (db > 0.0) return -1;                   // the hardware cannot boost
    *raw = ftu_db_to_raw(db);
    return 0;
}

void ftu_format_gain(int16_t raw, char *buf, size_t n) {
    if (ftu_raw_is_mute(raw)) snprintf(buf, n, "mute");
    else snprintf(buf, n, "%.4f", ftu_raw_to_db(raw));
}

int ftu_mix_write_text(const ftu_mix *m, FILE *f) {
    char g[24];
    fprintf(f, "# open-ftu mixer preset v1\n");
    fprintf(f, "# gains in dB (0 = unity, mute = off); columns: in1..in8 daw1..daw8\n");
    for (int o = 0; o < FTU_MIX_OUTS; o++) {
        fprintf(f, "out%d =", o + 1);
        for (int s = 0; s < FTU_MIX_SRCS; s++) { ftu_format_gain(m->matrix[o][s], g, sizeof g); fprintf(f, " %s", g); }
        fprintf(f, "\n");
    }
    fprintf(f, "fx_send =");
    for (int s = 0; s < FTU_MIX_SRCS; s++) { ftu_format_gain(m->fx_send[s], g, sizeof g); fprintf(f, " %s", g); }
    fprintf(f, "\nfx_return =");
    for (int i = 0; i < FTU_MIX_FX_RETURNS; i++) { ftu_format_gain(m->fx_return[i], g, sizeof g); fprintf(f, " %s", g); }
    fprintf(f, "\nfx_program = %d   # %s\n", m->fx_program, ftu_fx_program_name(m->fx_program));
    fprintf(f, "fx_volume = %d\n", m->fx_volume);
    fprintf(f, "fx_feedback = %d\n", m->fx_feedback);
    fprintf(f, "fx_duration = %d\n", m->fx_duration);
    return ferror(f) ? -1 : 0;
}

// Splits s (modified in place) on whitespace into at most max tokens. Returns the count, or -1 if more.
static int split(char *s, char **tok, int max) {
    int n = 0;
    for (;;) {
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) return n;
        if (n == max) return -1;
        tok[n++] = s;
        while (*s && !isspace((unsigned char)*s)) s++;
        if (*s) *s++ = 0;
    }
}

static int parse_gains(char *vals, int16_t *dst, int n) {
    char *tok[FTU_MIX_SRCS];
    if (split(vals, tok, n) != n) return -1;
    int16_t tmp[FTU_MIX_SRCS];
    for (int i = 0; i < n; i++) if (ftu_parse_gain(tok[i], &tmp[i])) return -1;
    memcpy(dst, tmp, sizeof(int16_t) * (size_t)n);
    return 0;
}

static int parse_line(ftu_mix *m, char *line) {
    char *hash = strchr(line, '#');
    if (hash) *hash = 0;
    char *eq = strchr(line, '=');
    char *tok[2];
    if (!eq) return split(line, tok, 1) == 0 ? 0 : -1;    // blank / comment-only lines are fine
    *eq = 0;
    if (split(line, tok, 1) != 1) return -1;
    char *key = tok[0], *vals = eq + 1;
    long o, v;
    if (prefix_num(key, "out", &o)) {
        if (o < 1 || o > FTU_MIX_OUTS) return -1;
        return parse_gains(vals, m->matrix[o - 1], FTU_MIX_SRCS);
    }
    if (!strcmp(key, "fx_send")) return parse_gains(vals, m->fx_send, FTU_MIX_SRCS);
    if (!strcmp(key, "fx_return")) return parse_gains(vals, m->fx_return, FTU_MIX_FX_RETURNS);
    if (!strcmp(key, "fx_program")) {          // number or a name with spaces ("Hall 1")
        while (isspace((unsigned char)*vals)) vals++;
        size_t k = strlen(vals);
        while (k && isspace((unsigned char)vals[k - 1])) vals[--k] = 0;
        int p = ftu_fx_program_from_name(vals);
        if (p < 0) return -1;
        m->fx_program = (uint8_t)p;
        return 0;
    }
    if (split(vals, tok, 1) != 1 || parse_int(tok[0], &v)) return -1;
    if (!strcmp(key, "fx_volume") && v >= 0 && v <= FTU_FX_LEVEL_MAX) { m->fx_volume = (uint8_t)v; return 0; }
    if (!strcmp(key, "fx_feedback") && v >= 0 && v <= FTU_FX_LEVEL_MAX) { m->fx_feedback = (uint8_t)v; return 0; }
    if (!strcmp(key, "fx_duration") && v >= 0 && v <= FTU_FX_DURATION_MAX) { m->fx_duration = (int16_t)v; return 0; }
    return -1;
}

int ftu_mix_parse_text(ftu_mix *m, const char *text) {
    ftu_mix tmp = *m;
    int lineno = 0;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char buf[512];
        lineno++;
        const char *q = p;
        while (q < p + len && (*q == ' ' || *q == '\t')) q++;
        if (q < p + len && *q == '#') {        // comments may be long (apps keep their own data there)
            p += len + (nl ? 1 : 0);
            continue;
        }
        if (len >= sizeof buf) return lineno;
        memcpy(buf, p, len);
        buf[len] = 0;
        if (len && buf[len - 1] == '\r') buf[len - 1] = 0;
        if (parse_line(&tmp, buf)) return lineno;
        p += len + (nl ? 1 : 0);
    }
    *m = tmp;
    return 0;
}

int ftu_mix_read_text(ftu_mix *m, FILE *f) {
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);
    if (!buf) return -1;
    size_t k;
    while ((k = fread(buf + n, 1, cap - n - 1, f)) > 0) {
        n += k;
        if (n + 1 >= cap) {
            if (cap > (1u << 20)) { free(buf); return -1; }    // a preset is a few KB
            char *nb = realloc(buf, cap * 2);
            if (!nb) { free(buf); return -1; }
            buf = nb; cap *= 2;
        }
    }
    buf[n] = 0;
    int r = ftu_mix_parse_text(m, buf);
    free(buf);
    return r;
}
