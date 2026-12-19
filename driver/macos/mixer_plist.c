#include "mixer_plist.h"

static CFNumberRef num(int v) { return CFNumberCreate(NULL, kCFNumberIntType, &v); }

static CFArrayRef arr16(const int16_t *v, int n) {
    CFNumberRef items[FTU_MIX_SRCS];
    for (int i = 0; i < n; i++) items[i] = num(v[i]);
    CFArrayRef a = CFArrayCreate(NULL, (const void **)items, n, &kCFTypeArrayCallBacks);
    for (int i = 0; i < n; i++) CFRelease(items[i]);
    return a;
}

static void put(CFMutableDictionaryRef d, CFStringRef k, CFTypeRef v) { CFDictionarySetValue(d, k, v); CFRelease(v); }

CFDictionaryRef ftu_mix_copy_plist(const ftu_mix *m) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef rows[FTU_MIX_OUTS];
    for (int o = 0; o < FTU_MIX_OUTS; o++) rows[o] = arr16(m->matrix[o], FTU_MIX_SRCS);
    put(d, CFSTR("matrix"), CFArrayCreate(NULL, (const void **)rows, FTU_MIX_OUTS, &kCFTypeArrayCallBacks));
    for (int o = 0; o < FTU_MIX_OUTS; o++) CFRelease(rows[o]);
    put(d, CFSTR("fx_send"), arr16(m->fx_send, FTU_MIX_SRCS));
    put(d, CFSTR("fx_return"), arr16(m->fx_return, FTU_MIX_FX_RETURNS));
    put(d, CFSTR("fx_program"), num(m->fx_program));
    put(d, CFSTR("fx_volume"), num(m->fx_volume));
    put(d, CFSTR("fx_duration"), num(m->fx_duration));
    put(d, CFSTR("fx_feedback"), num(m->fx_feedback));
    return d;
}

static int getint(CFTypeRef v, int *out) {
    return v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, out);
}

// Reads an array of exactly n ints into tmp; 0 if malformed.
static int getarr(CFTypeRef v, int n, int *tmp) {
    if (!v || CFGetTypeID(v) != CFArrayGetTypeID() || CFArrayGetCount((CFArrayRef)v) != n) return 0;
    for (int i = 0; i < n; i++) if (!getint(CFArrayGetValueAtIndex((CFArrayRef)v, i), &tmp[i])) return 0;
    return 1;
}

static int point(ftu_mix *m, CFTypeRef v) {
    int t[3];
    if (!getarr(v, 3, t) || t[0] < 1 || t[0] > FTU_MIX_OUTS || t[1] < 1 || t[1] > FTU_MIX_SRCS) return -1;
    return ftu_mix_set_matrix(m, t[0] - 1, t[1] - 1, t[2]);
}

static int merge(ftu_mix *m, CFDictionaryRef p) {
    int changed = 0, tmp[FTU_MIX_SRCS], v, r;
    CFTypeRef x;
    if ((x = CFDictionaryGetValue(p, CFSTR("matrix")))) {
        if (CFGetTypeID(x) != CFArrayGetTypeID() || CFArrayGetCount(x) != FTU_MIX_OUTS) return -1;
        for (int o = 0; o < FTU_MIX_OUTS; o++) {
            if (!getarr(CFArrayGetValueAtIndex(x, o), FTU_MIX_SRCS, tmp)) return -1;
            for (int s = 0; s < FTU_MIX_SRCS; s++) changed += ftu_mix_set_matrix(m, o, s, tmp[s]);
        }
    }
    // Single point, cheap for live fader moves: [out 1..8, src 1..16, value]
    if ((x = CFDictionaryGetValue(p, CFSTR("matrix_point")))) {
        if ((r = point(m, x)) < 0) return -1;
        changed += r;
    }
    // Several points in one call: [[out, src, value], ...]
    if ((x = CFDictionaryGetValue(p, CFSTR("matrix_points")))) {
        if (CFGetTypeID(x) != CFArrayGetTypeID()) return -1;
        CFIndex n = CFArrayGetCount(x);
        for (CFIndex i = 0; i < n; i++) {
            if ((r = point(m, CFArrayGetValueAtIndex(x, i))) < 0) return -1;
            changed += r;
        }
    }
    if ((x = CFDictionaryGetValue(p, CFSTR("fx_send")))) {
        if (!getarr(x, FTU_MIX_SRCS, tmp)) return -1;
        for (int s = 0; s < FTU_MIX_SRCS; s++) changed += ftu_mix_set_fx_send(m, s, tmp[s]);
    }
    if ((x = CFDictionaryGetValue(p, CFSTR("fx_return")))) {
        if (!getarr(x, FTU_MIX_FX_RETURNS, tmp)) return -1;
        for (int i = 0; i < FTU_MIX_FX_RETURNS; i++) changed += ftu_mix_set_fx_return(m, i, tmp[i]);
    }
    if (getint(CFDictionaryGetValue(p, CFSTR("fx_program")), &v)) changed += ftu_mix_set_fx_program(m, v);
    if (getint(CFDictionaryGetValue(p, CFSTR("fx_volume")), &v)) changed += ftu_mix_set_fx_volume(m, v);
    if (getint(CFDictionaryGetValue(p, CFSTR("fx_feedback")), &v)) changed += ftu_mix_set_fx_feedback(m, v);
    if (getint(CFDictionaryGetValue(p, CFSTR("fx_duration")), &v)) changed += ftu_mix_set_fx_duration(m, v);
    return changed;
}

int ftu_mix_merge_plist(ftu_mix *m, CFPropertyListRef plist) {
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) return -1;
    ftu_mix next = *m;
    int n = merge(&next, (CFDictionaryRef)plist);
    if (n >= 0) *m = next;
    return n;
}
