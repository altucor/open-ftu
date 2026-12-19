#include "analysis.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

double lb_db(double lin) { return lin > 1e-12 ? 20.0 * log10(lin) : -240.0; }

// Not harmonically related, all below 2 kHz so they suit every rate and the analog path.
static const double kFreq[LB_CH] = { 331, 467, 613, 787, 947, 1109, 1291, 1453 };

void lb_plan_init(lb_plan *p, uint32_t rate, double sine_seconds) {
    memset(p, 0, sizeof(*p));
    p->rate = rate;
    for (int c = 0; c < LB_CH; c++) p->freq[c] = kFreq[c];
    double r = rate;
    p->burst_len = 1024;
    for (int b = 0; b < LB_BURSTS; b++) p->burst_at[b] = (uint64_t)(r * (0.5 + 0.25 * b));
    p->silence_a = (uint64_t)(r * 1.5);
    p->silence_b = (uint64_t)(r * 2.0);
    p->level_len = (uint64_t)(r * 0.5);
    static const double lv[LB_LEVELS] = { -6, -12, -24 };
    for (int i = 0; i < LB_LEVELS; i++) { p->level_at[i] = (uint64_t)(r * (2.0 + 0.5 * i)); p->level_db[i] = lv[i]; }
    p->sine_db = -12;
    p->sine_a = (uint64_t)(r * 3.5);
    if (sine_seconds < 1) sine_seconds = 1;
    p->sine_b = p->sine_a + (uint64_t)(r * sine_seconds);
    p->end = p->sine_b;
}

static uint32_t lcg(uint32_t x) { return x * 1664525u + 1013904223u; }

float lb_burst_sample(int ch, uint32_t i, uint32_t len) {
    // A fresh hash per sample index keeps this random-access (no state between calls).
    uint32_t x = (uint32_t)(ch + 1) * 0x9E3779B9u ^ (i * 0x85EBCA6Bu);
    x = lcg(lcg(lcg(x)));
    double u = ((x >> 8) / 8388608.0) - 1.0;                       // -1 .. 1
    double w = 0.5 - 0.5 * cos(2.0 * M_PI * (i + 0.5) / len);       // Hann
    return (float)(0.5 * u * w);
}

void lb_render(const lb_plan *p, uint32_t mask, uint64_t t, uint32_t n, float *out) {
    memset(out, 0, sizeof(float) * LB_CH * n);
    for (uint32_t k = 0; k < n; k++) {
        uint64_t f = t + k;
        float *o = out + (size_t)k * LB_CH;
        double amp = 0;
        for (int b = 0; b < LB_BURSTS; b++)
            if (f >= p->burst_at[b] && f < p->burst_at[b] + p->burst_len) {
                for (int c = 0; c < LB_CH; c++)
                    if (mask & (1u << c)) o[c] = lb_burst_sample(c, (uint32_t)(f - p->burst_at[b]), p->burst_len);
            }
        for (int i = 0; i < LB_LEVELS; i++)
            if (f >= p->level_at[i] && f < p->level_at[i] + p->level_len) amp = pow(10.0, p->level_db[i] / 20.0);
        if (f >= p->sine_a && f < p->sine_b) amp = pow(10.0, p->sine_db / 20.0);
        if (amp > 0)
            for (int c = 0; c < LB_CH; c++)
                if (mask & (1u << c)) o[c] = (float)(amp * sin(2.0 * M_PI * p->freq[c] * (double)f / p->rate));
    }
}

double lb_tone_amp(const float *x, size_t n, size_t stride, double freq, double rate) {
    if (n < 2) return 0;
    double re = 0, im = 0, wsum = 0, w0 = 2.0 * M_PI * freq / rate;
    for (size_t i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2.0 * M_PI * (i + 0.5) / n);
        double v = x[i * stride] * w;
        re += v * cos(w0 * i);
        im -= v * sin(w0 * i);
        wsum += w;
    }
    return 2.0 * sqrt(re * re + im * im) / wsum;
}

long lb_find_burst(const float *x, size_t n, size_t stride, int ch, uint32_t len, double *score) {
    *score = 0;
    if (n < len) return -1;
    static float b[8192];
    if (len > 8192) return -1;
    double be = 0;
    for (uint32_t i = 0; i < len; i++) { b[i] = lb_burst_sample(ch, i, len); be += (double)b[i] * b[i]; }
    double xe = 0;
    for (uint32_t i = 0; i < len; i++) xe += (double)x[i * stride] * x[i * stride];
    long best = -1;
    for (size_t l = 0; l + len <= n; l++) {
        if (l) {   // slide the window energy
            double o = x[(l - 1) * stride], a = x[(l + len - 1) * stride];
            xe += a * a - o * o;
            if (xe < 0) xe = 0;
        }
        if (xe <= 1e-12) continue;
        double s = 0;
        for (uint32_t i = 0; i < len; i++) s += (double)x[(l + i) * stride] * b[i];
        double c = s / sqrt(xe * be);
        if (c > *score) { *score = c; best = (long)l; }
    }
    return best;
}

lb_fit lb_fit_sine(const float *x, size_t n, size_t stride, double freq, double rate, uint64_t t0) {
    // Normal equations for basis (cos, sin, 1).
    double w = 2.0 * M_PI * freq / rate;
    double cc = 0, ss = 0, cs = 0, c1 = 0, s1 = 0, xc = 0, xs = 0, x1 = 0, xx = 0;
    // Phase at t0 reduced first so large frame numbers keep full precision.
    double ph0 = fmod(w * (double)t0, 2.0 * M_PI);
    for (size_t i = 0; i < n; i++) {
        double a = ph0 + w * (double)i, c = cos(a), s = sin(a), v = x[i * stride];
        cc += c * c; ss += s * s; cs += c * s; c1 += c; s1 += s;
        xc += v * c; xs += v * s; x1 += v; xx += v * v;
    }
    double N = (double)n;
    // Solve [cc cs c1; cs ss s1; c1 s1 N] [A B C]' = [xc xs x1]'
    double m[3][4] = { { cc, cs, c1, xc }, { cs, ss, s1, xs }, { c1, s1, N, x1 } };
    for (int col = 0; col < 3; col++) {
        int piv = col;
        for (int r = col + 1; r < 3; r++) if (fabs(m[r][col]) > fabs(m[piv][col])) piv = r;
        if (piv != col) for (int k = 0; k < 4; k++) { double t = m[col][k]; m[col][k] = m[piv][k]; m[piv][k] = t; }
        if (fabs(m[col][col]) < 1e-12) { lb_fit z = { 0, 0, sqrt(xx / (N > 0 ? N : 1)) }; return z; }
        for (int r = 0; r < 3; r++) {
            if (r == col) continue;
            double f = m[r][col] / m[col][col];
            for (int k = col; k < 4; k++) m[r][k] -= f * m[col][k];
        }
    }
    double A = m[0][3] / m[0][0], B = m[1][3] / m[1][1], C = m[2][3] / m[2][2];
    // Residual energy = |x|^2 - p'X'x for least squares.
    double re = xx - (A * xc + B * xs + C * x1);
    if (re < 0) re = 0;
    lb_fit f = { sqrt(A * A + B * B), atan2(-B, A), sqrt(re / N) };   // x = amp cos(w t + phase) + C
    return f;
}

void lb_limits_default(lb_limits *l) {
    // A dropped or repeated sample moves the phase by 2 pi f / rate (>= 0.04 rad here) and a click
    // leaves a large residual; analog noise on a noisy input stays well inside these.
    l->max_resid_db = -40.0;
    l->max_phase_rad = 0.02;
    l->max_amp_db = 1.0;
}

void lb_glitch_init(lb_glitch *g, const lb_limits *lim) {
    memset(g, 0, sizeof(*g));
    g->lim = *lim;
    g->worst_resid_db = -240;
}

#define LB_WARM 8

int lb_glitch_feed(lb_glitch *g, lb_fit f, uint64_t t) {
    double c = cos(f.phase), s = sin(f.phase);
    if (g->warm < LB_WARM) {
        g->acc_c += c; g->acc_s += s; g->acc_amp += f.amp;
        if (++g->warm == LB_WARM) {
            double m = sqrt(g->acc_c * g->acc_c + g->acc_s * g->acc_s);
            g->ref_c = m > 0 ? g->acc_c / m : 1;
            g->ref_s = m > 0 ? g->acc_s / m : 0;
            g->ref_amp = g->acc_amp / LB_WARM;
        }
        return 0;
    }
    g->blocks++;
    double dphase = fabs(atan2(s * g->ref_c - c * g->ref_s, c * g->ref_c + s * g->ref_s));
    double damp = fabs(lb_db(f.amp / (g->ref_amp > 0 ? g->ref_amp : 1)));
    double rdb = lb_db(f.resid / (g->ref_amp > 0 ? g->ref_amp / sqrt(2.0) : 1));
    if (dphase > g->worst_phase) g->worst_phase = dphase;
    if (damp > g->worst_amp_db) g->worst_amp_db = damp;
    if (rdb > g->worst_resid_db) g->worst_resid_db = rdb;
    int bad = dphase > g->lim.max_phase_rad || damp > g->lim.max_amp_db || rdb > g->lim.max_resid_db;
    if (bad) {
        if (!g->glitches) g->first_glitch = t;
        g->last_glitch = t;
        g->glitches++;
        // Re-acquire the reference: a dropped or repeated sample shifts the phase for good,
        // and that should count as one event, not as every block after it.
        g->warm = 0; g->acc_c = g->acc_s = g->acc_amp = 0;
    }
    return bad;
}
