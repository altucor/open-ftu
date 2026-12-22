#include "ftu/pcm.h"
#include "ftu/protocol.h"
#include "ftu/requests.h"
#include "test.h"

static void db_conversion(void) {
    CHECK_EQ(ftu_db_to_raw(0), 0);
    CHECK_EQ(ftu_db_to_raw(-6), -6 * 256);
    CHECK_EQ(ftu_db_to_raw(-0.5), -128);
    CHECK_EQ(ftu_db_to_raw(-0.001), 0);              // rounds to nearest step
    CHECK_EQ(ftu_db_to_raw(3), 0);                   // no boost: clamped to 0 dB
    CHECK_EQ(ftu_db_to_raw(-128), FTU_DB_MUTE);
    CHECK_EQ(ftu_db_to_raw(-1000), FTU_DB_MUTE);
    CHECK_EQ(ftu_db_to_raw(-127.99), -32765);
    CHECK_EQ(ftu_db_to_raw(-HUGE_VAL), FTU_DB_MUTE);
    CHECK_EQ(ftu_db_to_raw(NAN), FTU_DB_MUTE);
    CHECK_NEAR(ftu_raw_to_db(-3072), -12.0, 1e-9);
    CHECK(ftu_raw_is_mute(FTU_DB_MUTE));
}

static void rates(void) {
    CHECK(ftu_rate_supported(44100) && ftu_rate_supported(48000) && ftu_rate_supported(88200) && ftu_rate_supported(96000));
    CHECK(!ftu_rate_supported(32000) && !ftu_rate_supported(192000));
    CHECK_EQ(ftu_latency_frames(48000), 96);
    CHECK_EQ(ftu_safety_offset_frames(96000), 61);
    const uint32_t r[4] = { 44100, 48000, 88200, 96000 };
    for (int i = 0; i < 4; i++)
        CHECK_EQ(ftu_input_latency_frames(r[i]) + ftu_output_latency_frames(r[i]), ftu_roundtrip_frames(r[i]));
}

static void setup_packets(void) {
    // Matrix point out 3, source 9: SET_CUR to unit 5, selector 3, channel 9 on interface 0.
    ftu_setup s = ftu_setup_unit(UAC_SET_CUR, FTU_UNIT_MATRIX, 3, 9, 2);
    CHECK_EQ(s.bmRequestType, 0x21);
    CHECK_EQ(s.bRequest, 0x01);
    CHECK_EQ(s.wValue, 0x0309);
    CHECK_EQ(s.wIndex, 0x0500);
    CHECK_EQ(s.wLength, 2);
    s = ftu_setup_unit(UAC_GET_MAX, FTU_UNIT_EFFECT, FTU_SEL_FX_VOLUME, 0, 1);
    CHECK_EQ(s.bmRequestType, 0xA1);
    CHECK_EQ(s.bRequest, 0x83);
    CHECK_EQ(s.wValue, 0x0200);
    CHECK_EQ(s.wIndex, 0x0600);
    s = ftu_setup_rate(0, FTU_EP_CAPTURE);
    CHECK_EQ(s.bmRequestType, 0x22);
    CHECK_EQ(s.bRequest, UAC_SET_CUR);
    CHECK_EQ(s.wValue, 0x0100);
    CHECK_EQ(s.wIndex, 0x81);
    CHECK_EQ(s.wLength, 3);
    s = ftu_setup_rate(1, FTU_EP_PLAYBACK);
    CHECK_EQ(s.bmRequestType, 0xA2);
    CHECK_EQ(s.bRequest, UAC_GET_CUR);
    s = ftu_setup_mem_status();
    CHECK_EQ(s.wIndex, 0x0504);
    CHECK_EQ(s.wLength, 54);
}

static void payloads(void) {
    uint8_t b[3];
    ftu_rate_encode(96000, b);
    CHECK(b[0] == 0x00 && b[1] == 0x77 && b[2] == 0x01);
    CHECK_EQ(ftu_rate_decode(b), 96000);
    ftu_rate_encode(44100, b);
    CHECK_EQ(ftu_rate_decode(b), 44100);
    uint8_t w[2];
    ftu_le16_encode(FTU_DB_MUTE, w);
    CHECK(w[0] == 0x00 && w[1] == 0x80);
    ftu_le16_encode(-1536, w);
    CHECK_EQ(ftu_le16_decode(w), -1536);
}

static void pcm(void) {
    uint8_t p[3];
    ftu_float_to_s24le(0.0f, p);
    CHECK(p[0] == 0 && p[1] == 0 && p[2] == 0);
    ftu_float_to_s24le(1.0f, p);
    CHECK(p[0] == 0xff && p[1] == 0xff && p[2] == 0x7f);
    ftu_float_to_s24le(2.0f, p);                     // clipped
    CHECK(p[0] == 0xff && p[1] == 0xff && p[2] == 0x7f);
    ftu_float_to_s24le(-1.0f, p);
    CHECK(p[0] == 0x01 && p[1] == 0x00 && p[2] == 0x80);
    for (float v = -1.0f; v <= 1.0f; v += 0.0625f) {
        ftu_float_to_s24le(v, p);
        CHECK_NEAR(ftu_s24le_to_float(p), v, 1.0 / 8388607.0 * 2);
    }
    const uint8_t neg[3] = { 0x00, 0x00, 0x80 };      // most negative sample
    CHECK_NEAR(ftu_s24le_to_float(neg), -1.0, 1e-9);
}

static void packet_sizes(void) {
    // Over one second the nominal packets carry exactly `rate` frames, and never 0.
    const uint32_t r[4] = { 44100, 48000, 88200, 96000 };
    for (int i = 0; i < 4; i++) {
        uint32_t acc = 0, sum = 0, mn = 1000, mx = 0;
        for (int k = 0; k < 8000; k++) {
            uint32_t n = ftu_nominal_packet_frames(&acc, r[i], 8000);
            sum += n; if (n < mn) mn = n; if (n > mx) mx = n;
        }
        CHECK_EQ(sum, r[i]);
        CHECK(mn >= 1 && mx - mn <= 1);
    }
    uint32_t acc = 0;
    CHECK_EQ(ftu_nominal_packet_frames(&acc, 1000, 8000), 1);   // would be 0: never an empty packet
}

static void firmware_string(void) {
    char b[16];
    ftu_firmware_string(0x0151, b, sizeof b); CHECK(!strcmp(b, "1.5.1"));
    ftu_firmware_string(0x1203, b, sizeof b); CHECK(!strcmp(b, "12.0.3"));
}

static void ext_clock(void) {
    uint8_t b[FTU_MEM_STATUS_LEN] = {0};
    CHECK_EQ(ftu_capture_alt(FTU_CLOCK_INTERNAL), 1);
    CHECK_EQ(ftu_capture_alt(FTU_CLOCK_SPDIF), 2);
    b[52] = 0x00; b[53] = 0x01;                      // locked, 48 kHz
    ftu_ext_clock c = ftu_ext_clock_decode(b);
    CHECK(c.locked); CHECK_EQ(c.rate, 48000);
    b[53] = 0x13;                                    // bit 12 set = no signal
    c = ftu_ext_clock_decode(b);
    CHECK(!c.locked); CHECK_EQ(c.rate, 96000);
    b[53] = 0x21;                                    // bit 13 set = no signal (cable pulled while streaming)
    c = ftu_ext_clock_decode(b);
    CHECK(!c.locked); CHECK_EQ(c.rate, 48000);
    b[53] = 0x02; c = ftu_ext_clock_decode(b);
    CHECK(c.locked); CHECK_EQ(c.rate, 88200);
    b[53] = 0x00; c = ftu_ext_clock_decode(b);
    CHECK_EQ(c.rate, 44100);
    memset(b, 0xff, sizeof b);                       // failed read pattern: not locked
    CHECK(!ftu_ext_clock_decode(b).locked);
}

int main(void) {
    RUN(db_conversion);
    RUN(firmware_string);
    RUN(rates);
    RUN(setup_packets);
    RUN(ext_clock);
    RUN(payloads);
    RUN(pcm);
    RUN(packet_sizes);
    return DONE();
}
