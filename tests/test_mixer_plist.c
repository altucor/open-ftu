// macOS: the driver's property-list mixer format (what the app and ftu-ctl exchange with it).
#include "mixer_plist.h"
#include "test.h"

static CFNumberRef N(int v) { return CFNumberCreate(NULL, kCFNumberIntType, &v); }

static void roundtrip(void) {
    ftu_mix a, b;
    ftu_mix_defaults(&a);
    a.matrix[1][2] = -1234; a.fx_send[15] = -1; a.fx_program = 7; a.fx_duration = 100;
    CFDictionaryRef d = ftu_mix_copy_plist(&a);
    ftu_mix_defaults(&b);
    CHECK_EQ(ftu_mix_merge_plist(&b, d), 4);
    CHECK(memcmp(&a, &b, sizeof a) == 0);
    CHECK_EQ(ftu_mix_merge_plist(&b, d), 0);             // nothing changes the second time
    CFRelease(d);
}

static void partial_and_invalid(void) {
    ftu_mix m, before;
    ftu_mix_defaults(&m);
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef pt[3] = { N(2), N(9), N(500) };            // out 2, daw1, +2 dB -> clamped to 0
    CFArrayRef point = CFArrayCreate(NULL, (const void **)pt, 3, &kCFTypeArrayCallBacks);
    CFDictionarySetValue(d, CFSTR("matrix_point"), point);
    CFNumberRef vol = N(500);
    CFDictionarySetValue(d, CFSTR("fx_volume"), vol);
    CHECK_EQ(ftu_mix_merge_plist(&m, d), 2);
    CHECK_EQ(m.matrix[1][8], 0);
    CHECK_EQ(m.fx_volume, 127);
    // Bad point index: rejected as a whole, state untouched.
    before = m;
    CFNumberRef bad[3] = { N(9), N(1), N(0) };
    CFArrayRef badpt = CFArrayCreate(NULL, (const void **)bad, 3, &kCFTypeArrayCallBacks);
    CFDictionarySetValue(d, CFSTR("fx_volume"), pt[0]);
    CFDictionarySetValue(d, CFSTR("matrix_point"), badpt);
    CHECK_EQ(ftu_mix_merge_plist(&m, d), -1);
    CHECK(memcmp(&m, &before, sizeof m) == 0);
    CHECK_EQ(ftu_mix_merge_plist(&m, vol), -1);           // not a dictionary
    for (int i = 0; i < 3; i++) { CFRelease(pt[i]); CFRelease(bad[i]); }
    CFRelease(point); CFRelease(badpt); CFRelease(vol); CFRelease(d);
}

int main(void) {
    RUN(roundtrip);
    RUN(partial_and_invalid);
    return DONE();
}
