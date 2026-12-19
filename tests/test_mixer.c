#include "ftu/mixer.h"
#include "ftu/requests.h"
#include "test.h"
#include <stdlib.h>

// Records every control write, like a device would see it.
typedef struct { uint8_t unit, sel, ch; uint8_t data[2]; uint16_t len; } req;
typedef struct { req r[512]; int n; int fail_at; } recorder;

static int rec_write(void *ctx, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len) {
    recorder *r = ctx;
    if (r->fail_at >= 0 && r->n == r->fail_at) { r->n++; return -7; }
    req *q = &r->r[r->n++];
    q->unit = unit; q->sel = sel; q->ch = ch; q->len = len;
    memcpy(q->data, data, len > 2 ? 2 : len);
    return 0;
}
static recorder *rec_new(void) { recorder *r = calloc(1, sizeof(recorder)); r->fail_at = -1; return r; }

static void defaults(void) {
    ftu_mix m;
    ftu_mix_defaults(&m);
    for (int o = 0; o < 8; o++)
        for (int s = 0; s < 16; s++) CHECK_EQ(m.matrix[o][s], s == o + 8 ? 0 : FTU_DB_MUTE);
    for (int s = 0; s < 16; s++) CHECK_EQ(m.fx_send[s], FTU_DB_MUTE);
    CHECK_EQ(m.fx_volume, 100);
}

static void setters_clamp(void) {
    ftu_mix m;
    ftu_mix_defaults(&m);
    CHECK_EQ(ftu_mix_set_matrix(&m, 0, 0, -1536), 1);
    CHECK_EQ(ftu_mix_set_matrix(&m, 0, 0, -1536), 0);   // unchanged
    CHECK_EQ(ftu_mix_set_matrix(&m, 0, 0, 500), 1);     // boost clamped to 0 dB
    CHECK_EQ(m.matrix[0][0], 0);
    CHECK_EQ(ftu_mix_set_matrix(&m, 8, 0, 0), -1);
    CHECK_EQ(ftu_mix_set_matrix(&m, 0, 16, 0), -1);
    CHECK_EQ(ftu_mix_set_fx_return(&m, 4, 0), -1);      // only out 1..4
    ftu_mix_set_fx_program(&m, 99);
    CHECK_EQ(m.fx_program, 7);
    ftu_mix_set_fx_volume(&m, -5);
    CHECK_EQ(m.fx_volume, 0);
    ftu_mix_set_fx_duration(&m, 0x7fff);
    CHECK_EQ(m.fx_duration, 0x7f00);
}

static void apply_all_requests(void) {
    ftu_mix m;
    ftu_mix_defaults(&m);
    m.matrix[2][8] = -1536;
    recorder *r = rec_new();
    CHECK_EQ(ftu_mix_apply_all(rec_write, r, &m), 0);
    CHECK_EQ(r->n, 8 * 16 + 16 + 4 + 4);
    // matrix point out 3 src 9 = unit 5, selector 3, channel 9, -6 dB LE
    int found = 0;
    for (int i = 0; i < r->n; i++)
        if (r->r[i].unit == FTU_UNIT_MATRIX && r->r[i].sel == 3 && r->r[i].ch == 9) {
            found++;
            CHECK_EQ(ftu_le16_decode(r->r[i].data), -1536);
            CHECK_EQ(r->r[i].len, 2);
        }
    CHECK_EQ(found, 1);
    // FX program is one byte on unit 6 selector 1
    const req *last4 = &r->r[r->n - 4];
    CHECK_EQ(last4->unit, FTU_UNIT_EFFECT);
    CHECK_EQ(last4->sel, FTU_SEL_FX_PROGRAM);
    CHECK_EQ(last4->len, 1);
    // An error does not stop the rest, and the first error is returned.
    recorder *e = rec_new(); e->fail_at = 3;
    CHECK_EQ(ftu_mix_apply_all(rec_write, e, &m), -7);
    CHECK_EQ(e->n, 8 * 16 + 16 + 4 + 4);
    free(r); free(e);
}

static void send_diff(void) {
    ftu_mix have, want;
    ftu_mix_defaults(&have);
    want = have;
    recorder *r = rec_new();
    CHECK_EQ(ftu_mix_send_diff(rec_write, r, &want, &have), 0);
    CHECK_EQ(r->n, 0);                                   // nothing changed
    want.matrix[0][0] = -768;
    want.fx_send[3] = 0;
    CHECK_EQ(ftu_mix_count_diff(&want, &have), 2);
    CHECK_EQ(ftu_mix_send_diff(rec_write, r, &want, &have), 0);
    CHECK_EQ(r->n, 2);
    CHECK_EQ(ftu_mix_count_diff(&want, &have), 0);
    // A program change re-sends volume, duration and feedback (the DSP loads presets).
    r->n = 0;
    want.fx_program = 4;
    CHECK_EQ(ftu_mix_send_diff(rec_write, r, &want, &have), 0);
    CHECK_EQ(r->n, 4);
    // A failed write leaves `have` stale so it is retried next time.
    recorder *e = rec_new(); e->fail_at = 0;
    want.matrix[7][0] = -256;
    CHECK(ftu_mix_send_diff(rec_write, e, &want, &have) != 0);
    CHECK_EQ(have.matrix[7][0], FTU_DB_MUTE);
    r->n = 0;
    CHECK_EQ(ftu_mix_send_diff(rec_write, r, &want, &have), 0);
    CHECK_EQ(r->n, 1);
    free(r); free(e);
}

static void names(void) {
    CHECK_EQ(ftu_mix_parse_source("in1"), 0);
    CHECK_EQ(ftu_mix_parse_source("IN8"), 7);
    CHECK_EQ(ftu_mix_parse_source("daw1"), 8);
    CHECK_EQ(ftu_mix_parse_source("daw8"), 15);
    CHECK_EQ(ftu_mix_parse_source("16"), 15);
    CHECK_EQ(ftu_mix_parse_source("in9"), -1);
    CHECK_EQ(ftu_mix_parse_source("daw0"), -1);
    CHECK_EQ(ftu_mix_parse_source("x"), -1);
    char b[8];
    ftu_mix_source_name(9, b, sizeof b);
    CHECK_STR(b, "daw2");
    CHECK_EQ(ftu_fx_program_from_name("hall2"), 4);
    CHECK_EQ(ftu_fx_program_from_name("Room 1"), 0);
    CHECK_EQ(ftu_fx_program_from_name("7"), 7);
    CHECK_EQ(ftu_fx_program_from_name("8"), -1);
    CHECK_EQ(ftu_fx_program_from_name("cathedral"), -1);
    CHECK_STR(ftu_fx_program_name(5), "Plate");
}

static void gains(void) {
    int16_t g;
    CHECK(ftu_parse_gain("-6", &g) == 0 && g == -1536);
    CHECK(ftu_parse_gain("-6dB", &g) == 0 && g == -1536);
    CHECK(ftu_parse_gain("0", &g) == 0 && g == 0);
    CHECK(ftu_parse_gain("mute", &g) == 0 && g == FTU_DB_MUTE);
    CHECK(ftu_parse_gain("-inf", &g) == 0 && g == FTU_DB_MUTE);
    CHECK(ftu_parse_gain("3", &g) == -1);          // no boost
    CHECK(ftu_parse_gain("loud", &g) == -1);
    CHECK(ftu_parse_gain("-6x", &g) == -1);
    char b[24];
    ftu_format_gain(-1536, b, sizeof b);
    CHECK_STR(b, "-6.0000");
    ftu_format_gain(FTU_DB_MUTE, b, sizeof b);
    CHECK_STR(b, "mute");
}

static void text_roundtrip(void) {
    ftu_mix a, b;
    ftu_mix_defaults(&a);
    for (int o = 0; o < 8; o++) for (int s = 0; s < 16; s++) a.matrix[o][s] = (int16_t)(-(o * 16 + s) * 37 - 1);
    a.matrix[3][3] = FTU_DB_MUTE;
    a.matrix[4][4] = -32767;
    a.fx_send[2] = -1;
    a.fx_return[3] = 0;
    a.fx_program = 6; a.fx_volume = 1; a.fx_feedback = 127; a.fx_duration = 0x7f00;
    FILE *f = tmpfile();
    CHECK(f != NULL);
    if (!f) return;
    CHECK_EQ(ftu_mix_write_text(&a, f), 0);
    rewind(f);
    ftu_mix_defaults(&b);
    CHECK_EQ(ftu_mix_read_text(&b, f), 0);
    fclose(f);
    CHECK_EQ(ftu_mix_count_diff(&a, &b), 0);           // exact, every 1/256 dB step survives
    CHECK(memcmp(&a, &b, sizeof a) == 0);
}

static void text_partial_and_errors(void) {
    ftu_mix m, before;
    ftu_mix_defaults(&m);
    CHECK_EQ(ftu_mix_parse_text(&m, "# just FX\nfx_program = Hall 1\r\nfx_volume = 90  # comment\n\n"), 0);
    CHECK_EQ(m.fx_program, 3);
    CHECK_EQ(m.fx_volume, 90);
    CHECK_EQ(m.matrix[0][8], 0);                       // untouched
    before = m;
    CHECK_EQ(ftu_mix_parse_text(&m, "fx_volume = 10\nout1 = 0 0\n"), 2);          // too few values
    CHECK(memcmp(&m, &before, sizeof m) == 0);         // all or nothing
    CHECK_EQ(ftu_mix_parse_text(&m, "fx_volume = 200\n"), 1);
    CHECK_EQ(ftu_mix_parse_text(&m, "out9 = 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"), 1);
    CHECK_EQ(ftu_mix_parse_text(&m, "bogus = 1\n"), 1);
    {   // long app comment lines ("#@ui ...") are skipped, long data lines are errors
        char big[2048], txt[2200];
        memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = 0;
        snprintf(txt, sizeof txt, "#@ui mix1 = %s\nfx_volume = 33\n", big);
        CHECK_EQ(ftu_mix_parse_text(&m, txt), 0);
        CHECK_EQ(m.fx_volume, 33);
        snprintf(txt, sizeof txt, "fx_volume = 1 %s\n", big);
        CHECK_EQ(ftu_mix_parse_text(&m, txt), 1);
    }
    CHECK_EQ(ftu_mix_parse_text(&m, "no equals sign\n"), 1);
    CHECK_EQ(ftu_mix_parse_text(&m, "fx_return = 0 0 0 +3\n"), 1);
    CHECK_EQ(ftu_mix_parse_text(&m, "out2 = mute mute -6 mute mute mute mute mute 0 0 mute mute mute mute mute mute\n"), 0);
    CHECK_EQ(m.matrix[1][2], -1536);
    CHECK_EQ(m.matrix[1][9], 0);
}

int main(void) {
    RUN(defaults);
    RUN(setters_clamp);
    RUN(apply_all_requests);
    RUN(send_diff);
    RUN(names);
    RUN(gains);
    RUN(text_roundtrip);
    RUN(text_partial_and_errors);
    return DONE();
}
