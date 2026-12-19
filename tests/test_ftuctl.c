// ftu-ctl command layer against a mock driver backend.
#include "backend.h"
#include "test.h"
#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>

static ftu_mix g_mix;
static double g_rate = 48000;
static int g_usb = 5, g_present = 1, g_sets, g_clock;

int ftuctl_be_open(char *err, size_t n) { if (!g_present) { snprintf(err, n, "not found"); return 1; } return 0; }
void ftuctl_be_close(void) {}
void ftuctl_be_sleep_ms(int ms) { (void)ms; }
int ftuctl_be_info(ftuctl_info *i, char *err, size_t n) {
    (void)err; (void)n;
    memset(i, 0, sizeof(*i));
    snprintf(i->name, sizeof i->name, "Mock FTU");
    i->sample_rate = g_rate; i->usb_buffer_ms = g_usb; i->latency_out = 96; i->safety_out = 281;
    i->clock = g_clock; i->spdif_locked = 1; i->spdif_rate = 44100;
    return 0;
}
int ftuctl_be_set_rate(double r, char *err, size_t n) { (void)err; (void)n; g_rate = r; return 0; }
int ftuctl_be_set_usb_buffer(int ms, char *err, size_t n) { (void)err; (void)n; g_usb = ms; return 0; }
int ftuctl_be_set_clock(int k, char *err, size_t n) { (void)err; (void)n; g_clock = k; return 0; }
int ftuctl_be_get_mix(ftu_mix *m, char *err, size_t n) { (void)err; (void)n; *m = g_mix; return 0; }
int ftuctl_be_set_mix(const ftu_mix *m, char *err, size_t n) { (void)err; (void)n; g_mix = *m; g_sets++; return 0; }
int ftuctl_be_get_meters(float p[16], char *err, size_t n) { (void)err; (void)n; for (int i = 0; i < 16; i++) p[i] = i ? 0.5f : 0.0f; return 0; }

static char out[16384];

// Runs a command line given as a string; output goes to `out`.
static int run(const char *line) {
    char buf[512], *argv[32];
    int argc = 0;
    snprintf(buf, sizeof buf, "ftu-ctl %s", line);
    for (char *p = strtok(buf, " "); p && argc < 31; p = strtok(NULL, " ")) argv[argc++] = p;
    argv[argc] = NULL;
    FILE *o = tmpfile(), *e = tmpfile();
    int r = ftuctl_run(argc, argv, o, e);
    rewind(o);
    size_t k = fread(out, 1, sizeof out - 1, o);
    out[k] = 0;
    fclose(o); fclose(e);
    return r;
}

static void basics(void) {
    CHECK_EQ(run("--help"), 0);
    CHECK(strstr(out, "usage: ftu-ctl") != NULL);
    CHECK_EQ(run("version"), 0);
    CHECK(strstr(out, "ftu-ctl ") != NULL);
    CHECK_EQ(run("frobnicate"), 2);
    CHECK_EQ(run("status"), 0);
    CHECK(strstr(out, "Mock FTU") && strstr(out, "48000 Hz") && strstr(out, "5 ms"));
    g_present = 0;
    CHECK_EQ(run("status"), 1);
    g_present = 1;
}

static void rate_and_buffer(void) {
    CHECK_EQ(run("rate 96000"), 0);
    CHECK_NEAR(g_rate, 96000, 0);
    CHECK_EQ(run("rate 22050"), 2);
    CHECK_NEAR(g_rate, 96000, 0);
    CHECK_EQ(run("rate"), 0);
    CHECK(strstr(out, "96000") != NULL);
    CHECK_EQ(run("usb-buffer 8"), 0);
    CHECK_EQ(g_usb, 8);
    CHECK_EQ(run("usb-buffer 3"), 2);
    CHECK_EQ(run("usb-buffer 13"), 2);
    CHECK_EQ(g_usb, 8);
    CHECK_EQ(run("clock spdif"), 0);
    CHECK_EQ(g_clock, 1);
    CHECK(strstr(out, "S/PDIF") && strstr(out, "locked, 44100 Hz"));
    CHECK_EQ(run("rate 48000"), 2);                  // S/PDIF sets the rate
    CHECK_EQ(run("clock word"), 2);
    CHECK_EQ(run("clock internal"), 0);
    CHECK_EQ(g_clock, 0);
}

static void mix(void) {
    ftu_mix_defaults(&g_mix);
    CHECK_EQ(run("mix show"), 0);
    CHECK(strstr(out, "out8:") != NULL);
    CHECK_EQ(run("mix set 1 in1 -6"), 0);
    CHECK_EQ(g_mix.matrix[0][0], -1536);
    CHECK_EQ(run("mix set 1-2 daw3 -12"), 0);
    CHECK_EQ(g_mix.matrix[0][10], -3072);
    CHECK_EQ(g_mix.matrix[1][10], -3072);
    CHECK_EQ(g_mix.matrix[2][10], 0);                  // out 3 untouched (default daw3 -> out3)
    CHECK_EQ(g_mix.matrix[0][11], FTU_DB_MUTE);
    CHECK_EQ(run("mix set all in2 0"), 0);
    for (int o = 0; o < 8; o++) CHECK_EQ(g_mix.matrix[o][1], 0);
    CHECK_EQ(run("mix mute 1 in1"), 0);
    CHECK_EQ(g_mix.matrix[0][0], FTU_DB_MUTE);
    int sets = g_sets;
    CHECK_EQ(run("mix set 9 in1 0"), 2);
    CHECK_EQ(run("mix set 1 in9 0"), 2);
    CHECK_EQ(run("mix set 1 in1 +3"), 2);
    CHECK_EQ(run("mix set 1 in1"), 2);
    CHECK_EQ(g_sets, sets);                            // nothing sent on bad input
    g_mix.fx_program = 5;
    CHECK_EQ(run("mix reset"), 0);
    ftu_mix d; ftu_mix_defaults(&d);
    CHECK(memcmp(g_mix.matrix, d.matrix, sizeof d.matrix) == 0);
    CHECK_EQ(g_mix.fx_program, 5);                     // reset keeps FX program settings
}

static void presets(void) {
    ftu_mix_defaults(&g_mix);
    g_mix.matrix[4][2] = -2000;
    g_mix.fx_volume = 33;
    char path[] = "ftuctl_test_preset.txt";
    char cmd[128];
    snprintf(cmd, sizeof cmd, "mix save %s", path);
    CHECK_EQ(run(cmd), 0);
    ftu_mix saved = g_mix;
    ftu_mix_defaults(&g_mix);
    snprintf(cmd, sizeof cmd, "mix load %s", path);
    CHECK_EQ(run(cmd), 0);
    CHECK(memcmp(&g_mix, &saved, sizeof saved) == 0);
    remove(path);
    CHECK_EQ(run("mix load /nonexistent/file"), 2);
}

// Named presets go into the shared library folder (FTU_PRESET_DIR here, so the test is hermetic).
static void named_presets(void) {
#ifdef _WIN32
    _putenv("FTU_PRESET_DIR=ftuctl_test_lib\\sub");
#else
    setenv("FTU_PRESET_DIR", "ftuctl_test_lib/sub", 1);
#endif
    ftu_mix_defaults(&g_mix);
    g_mix.fx_feedback = 77;
    CHECK_EQ(run("mix save Live"), 0);                 // creates the folder
    FILE *f = fopen("ftuctl_test_lib/sub/Live.ftupreset", "r");
    CHECK(f != NULL);
    if (f) fclose(f);
    ftu_mix_defaults(&g_mix);
    CHECK_EQ(run("mix load Live"), 0);
    CHECK_EQ(g_mix.fx_feedback, 77);
    CHECK_EQ(run("mix presets"), 0);
    CHECK_EQ(run("mix load Missing"), 2);
    remove("ftuctl_test_lib/sub/Live.ftupreset");
#ifdef _WIN32
    _rmdir("ftuctl_test_lib\\sub"); _rmdir("ftuctl_test_lib");
#else
    rmdir("ftuctl_test_lib/sub"); rmdir("ftuctl_test_lib");
#endif
}

static void fx(void) {
    ftu_mix_defaults(&g_mix);
    CHECK_EQ(run("fx program plate"), 0);
    CHECK_EQ(g_mix.fx_program, 5);
    CHECK_EQ(run("fx program 9"), 2);
    CHECK_EQ(run("fx volume 127"), 0);
    CHECK_EQ(g_mix.fx_volume, 127);
    CHECK_EQ(run("fx volume 128"), 2);
    CHECK_EQ(run("fx feedback 0"), 0);
    CHECK_EQ(g_mix.fx_feedback, 0);
    CHECK_EQ(run("fx duration 32512"), 0);
    CHECK_EQ(g_mix.fx_duration, 32512);
    CHECK_EQ(run("fx send daw1 -10"), 0);
    CHECK_EQ(g_mix.fx_send[8], -2560);
    CHECK_EQ(run("fx return 4 0"), 0);
    CHECK_EQ(g_mix.fx_return[3], 0);
    CHECK_EQ(run("fx return 5 0"), 2);
    CHECK_EQ(run("fx show"), 0);
    CHECK(strstr(out, "Plate") != NULL);
}

static void meters(void) {
    CHECK_EQ(run("meters"), 0);
    CHECK(strstr(out, "daw8") && strstr(out, "-6.0 dBFS") && strstr(out, "-120.0 dBFS"));
}

int main(void) {
    ftu_mix_defaults(&g_mix);
    RUN(basics);
    RUN(rate_and_buffer);
    RUN(mix);
    RUN(presets);
    RUN(named_presets);
    RUN(fx);
    RUN(meters);
    return DONE();
}
