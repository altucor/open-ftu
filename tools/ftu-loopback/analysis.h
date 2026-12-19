// ftu-loopback signal plan and analysis. Platform independent and unit tested.
//
// Test rig: every output N is cabled to input N. The tool plays a fixed timeline and checks what
// comes back:
//
//   0.0 s  silence             warm-up
//   0.5 s  4 noise bursts      round-trip latency per channel, and its repeatability (jitter)
//   1.5 s  silence             input noise floor
//   2.0 s  sines at -6, -12, -24 dBFS, 0.5 s each
//                              level per channel, level linearity, channel mapping and crosstalk
//   3.5 s  sines at -12 dBFS for the requested duration
//                              dropouts and clicks: every 10 ms block is fitted to the expected
//                              sine; a jump in amplitude or phase, or a large residual, is a glitch
//
// Output N always plays its own frequency, so each input can be checked for the right source.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LB_CH 8
#define LB_BURSTS 4
#define LB_LEVELS 3

typedef struct {
    uint32_t rate;
    double   freq[LB_CH];            // Hz, one per channel
    uint32_t burst_len;              // frames
    uint64_t burst_at[LB_BURSTS];    // frames from the start of the timeline
    uint64_t silence_a, silence_b;
    uint64_t level_at[LB_LEVELS], level_len;
    double   level_db[LB_LEVELS];
    uint64_t sine_a, sine_b;         // glitch test span
    double   sine_db;
    uint64_t end;                    // total output length
} lb_plan;

void lb_plan_init(lb_plan *p, uint32_t rate, double sine_seconds);

// Output samples for timeline frames [t, t+n), interleaved LB_CH channels. Channels not in mask
// (bit k = output k+1) stay silent. Frames past the end are silent.
void lb_render(const lb_plan *p, uint32_t mask, uint64_t t, uint32_t n, float *out);

// Deterministic windowed noise burst sample i of channel ch (peak about 0.5).
float lb_burst_sample(int ch, uint32_t i, uint32_t len);

// Hann-windowed single-frequency amplitude (peak) of x[0..n) taken every stride floats.
double lb_tone_amp(const float *x, size_t n, size_t stride, double freq, double rate);

// Cross-correlates x (n frames, stride) with channel ch's burst. Returns the lag (0..n-len) with
// the highest normalised correlation, and that correlation (0..1) in *score.
long lb_find_burst(const float *x, size_t n, size_t stride, int ch, uint32_t len, double *score);

// Least-squares fit of x[i] = a cos(w(t0+i)) + b sin(w(t0+i)) + c.
typedef struct { double amp, phase, resid; } lb_fit;   // resid = RMS of what the sine does not explain
lb_fit lb_fit_sine(const float *x, size_t n, size_t stride, double freq, double rate, uint64_t t0);

typedef struct {
    double max_resid_db;     // residual relative to the amplitude, e.g. -50 dB
    double max_phase_rad;    // e.g. 0.02
    double max_amp_db;       // e.g. 0.5
} lb_limits;
void lb_limits_default(lb_limits *l);

typedef struct {
    lb_limits lim;
    int      warm;           // blocks seen while building the reference
    double   ref_amp, ref_c, ref_s;      // reference amplitude and unit phasor
    double   acc_c, acc_s, acc_amp;
    uint64_t blocks, glitches;
    uint64_t first_glitch, last_glitch;  // timeline frames
    double   worst_resid_db, worst_phase, worst_amp_db;
} lb_glitch;

void lb_glitch_init(lb_glitch *g, const lb_limits *lim);
// Feeds one block's fit, starting at timeline frame t. The first 8 blocks set the reference.
// Returns 1 if the block is a glitch; the reference is then re-acquired, so `glitches` counts events.
int  lb_glitch_feed(lb_glitch *g, lb_fit f, uint64_t t);

double lb_db(double lin);   // 20 log10, floored at -240 dB

#ifdef __cplusplus
}
#endif
