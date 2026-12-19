// ftu-loopback analysis on a simulated loopback cable (delay, gain, noise, faults).
#include "analysis.h"
#include "test.h"
#include <stdlib.h>

#define RATE 48000

// Simulated cable: in[i] = gain * out[i - delay] + noise, optionally dropping one output sample.
static float *simulate(const lb_plan *p, int ch, long delay, double gain, long drop_at, long click_at, size_t *n_out) {
    size_t n = (size_t)p->end + RATE;
    float *out = malloc(sizeof(float) * LB_CH * 1024), *in = calloc(n, sizeof(float));
    uint32_t seed = 1;
    for (size_t i = 0; i < n; i++) {
        long o = (long)i - delay;
        if (drop_at >= 0 && (long)i >= drop_at + delay) o++;                    // one sample lost
        float v = 0;
        if (o >= 0 && (uint64_t)o < p->end) { lb_render(p, 0xff, (uint64_t)o, 1, out); v = out[ch]; }
        seed = seed * 1664525u + 1013904223u;
        in[i] = (float)(gain * v + 1e-5 * ((seed >> 8) / 8388608.0 - 1.0));
        if (click_at >= 0 && (long)i == click_at) in[i] += 0.05f;
    }
    free(out);
    *n_out = n;
    return in;
}

static void burst_latency(void) {
    lb_plan p; lb_plan_init(&p, RATE, 2);
    size_t n;
    for (int ch = 0; ch < LB_CH; ch += 3) {
        float *in = simulate(&p, ch, 389, 0.7, -1, -1, &n);
        for (int b = 0; b < LB_BURSTS; b++) {
            double sc;
            long pre = 100;
            long l = lb_find_burst(in + p.burst_at[b] - pre, RATE / 4, 1, ch, p.burst_len, &sc) - pre;
            CHECK_EQ(l, 389);
            CHECK(sc > 0.99);
            // Another channel's burst does not match well.
            lb_find_burst(in + p.burst_at[b] - pre, RATE / 4, 1, (ch + 1) % LB_CH, p.burst_len, &sc);
            CHECK(sc < 0.3);
        }
        free(in);
    }
}

static void levels_and_mapping(void) {
    lb_plan p; lb_plan_init(&p, RATE, 2);
    size_t n;
    float *in = simulate(&p, 2, 100, 0.5, -1, -1, &n);
    size_t skip = RATE / 20, len = p.level_len - 2 * skip;
    for (int i = 0; i < LB_LEVELS; i++) {
        double a = lb_tone_amp(in + p.level_at[i] + 100 + skip, len, 1, p.freq[2], RATE);
        CHECK_NEAR(lb_db(a), p.level_db[i] + lb_db(0.5), 0.05);
    }
    double own = lb_tone_amp(in + p.level_at[1] + 100 + skip, len, 1, p.freq[2], RATE);
    for (int k = 0; k < LB_CH; k++) {
        if (k == 2) continue;
        double x = lb_tone_amp(in + p.level_at[1] + 100 + skip, len, 1, p.freq[k], RATE);
        CHECK(lb_db(x / own) < -80);                   // other outputs' tones are absent
    }
    free(in);
}

static int count_glitches(const lb_plan *p, const float *in, long delay, int ch, lb_glitch *g) {
    lb_limits lim; lb_limits_default(&lim);
    lb_glitch_init(g, &lim);
    uint64_t blk = RATE / 100;
    for (uint64_t pos = p->sine_a + RATE / 20; pos + blk <= p->sine_b; pos += blk) {
        lb_fit f = lb_fit_sine(in + pos + delay, blk, 1, p->freq[ch], RATE, pos);
        lb_glitch_feed(g, f, pos);
    }
    return (int)g->glitches;
}

static void fit_and_glitches(void) {
    lb_plan p; lb_plan_init(&p, RATE, 3);
    size_t n;
    lb_glitch g;
    // Clean loop: no glitches, small residual.
    float *in = simulate(&p, 5, 250, 0.8, -1, -1, &n);
    CHECK_EQ(count_glitches(&p, in, 250, 5, &g), 0);
    CHECK(g.blocks > 200);
    CHECK(g.worst_resid_db < -70);
    lb_fit f = lb_fit_sine(in + p.sine_a + 250, RATE / 100, 1, p.freq[5], RATE, p.sine_a);
    CHECK_NEAR(f.amp, 0.8 * pow(10, -12 / 20.0), 1e-3);
    free(in);
    // One dropped sample: exactly one event.
    in = simulate(&p, 5, 250, 0.8, (long)(p.sine_a + RATE), -1, &n);
    CHECK_EQ(count_glitches(&p, in, 250, 5, &g), 1);
    CHECK(g.first_glitch >= p.sine_a + RATE - RATE / 100 && g.first_glitch <= p.sine_a + RATE + RATE / 100);
    free(in);
    // A click: one event.
    in = simulate(&p, 1, 250, 0.8, -1, (long)(p.sine_a + 2 * RATE + 250), &n);
    CHECK_EQ(count_glitches(&p, in, 250, 1, &g), 1);
    free(in);
}

int main(void) {
    RUN(burst_latency);
    RUN(levels_and_mapping);
    RUN(fit_and_glitches);
    return DONE();
}
