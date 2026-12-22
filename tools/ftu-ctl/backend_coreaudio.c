// ftu-ctl backend for macOS: the driver's Core Audio device and its custom properties
// ('fusb' USB buffer, 'fmix' mixer state, 'fmtr' meters), plus standard device properties.
#include "backend.h"
#include "mixer_plist.h"
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define kDeviceUID           "FTUltra8R_UID"
#define kPropUsbBufferMs     'fusb'
#define kPropMixer           'fmix'
#define kPropMeters          'fmtr'
#define kPropClock           'fclk'
#define kPropClockStatus     'fcls'

static AudioObjectID gDev = kAudioObjectUnknown;

static AudioObjectPropertyAddress A(AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { s, sc, kAudioObjectPropertyElementMain };
    return a;
}

int ftuctl_be_open(char *err, size_t n) {
    CFStringRef uid = CFSTR(kDeviceUID);
    AudioObjectPropertyAddress a = A(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    UInt32 sz = sizeof(gDev);
    gDev = kAudioObjectUnknown;
    OSStatus st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(uid), &uid, &sz, &gDev);
    if (st || gDev == kAudioObjectUnknown) {
        snprintf(err, n, "Fast Track Ultra 8R not found. Is the interface connected and the open-ftu driver installed?");
        return 1;
    }
    return 0;
}

void ftuctl_be_close(void) { gDev = kAudioObjectUnknown; }
void ftuctl_be_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

static int get_u32(AudioObjectPropertySelector s, AudioObjectPropertyScope sc, unsigned *v) {
    AudioObjectPropertyAddress a = A(s, sc);
    UInt32 x = 0, sz = sizeof(x);
    if (AudioObjectGetPropertyData(gDev, &a, 0, NULL, &sz, &x)) return 1;
    *v = x;
    return 0;
}

// Custom properties are CFPropertyList values; the caller releases the result.
static CFPropertyListRef get_plist(AudioObjectPropertySelector s, OSStatus *st) {
    AudioObjectPropertyAddress a = A(s, kAudioObjectPropertyScopeGlobal);
    CFPropertyListRef v = NULL;
    UInt32 sz = sizeof(v);
    *st = AudioObjectGetPropertyData(gDev, &a, 0, NULL, &sz, &v);
    return *st ? NULL : v;
}
static OSStatus set_plist(AudioObjectPropertySelector s, CFPropertyListRef v) {
    AudioObjectPropertyAddress a = A(s, kAudioObjectPropertyScopeGlobal);
    return AudioObjectSetPropertyData(gDev, &a, 0, NULL, sizeof(v), &v);
}

int ftuctl_be_info(ftuctl_info *i, char *err, size_t n) {
    memset(i, 0, sizeof(*i));
    AudioObjectPropertyAddress a = A(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal);
    CFStringRef name = NULL;
    UInt32 sz = sizeof(name);
    if (AudioObjectGetPropertyData(gDev, &a, 0, NULL, &sz, &name) == 0 && name) {
        CFStringGetCString(name, i->name, sizeof i->name, kCFStringEncodingUTF8);
        CFRelease(name);
    }
    a = A('ffwv', kAudioObjectPropertyScopeGlobal);          // the driver's firmware version
    CFStringRef fw = NULL;
    sz = sizeof(fw);
    if (AudioObjectGetPropertyData(gDev, &a, 0, NULL, &sz, &fw) == 0 && fw) {
        CFStringGetCString(fw, i->firmware, sizeof i->firmware, kCFStringEncodingUTF8);
        CFRelease(fw);
    }
    a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = 0; sz = sizeof(r);
    if (AudioObjectGetPropertyData(gDev, &a, 0, NULL, &sz, &r)) { snprintf(err, n, "cannot read the sample rate"); return 1; }
    i->sample_rate = r;
    unsigned running = 0;
    get_u32(kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, &running);
    i->running = running != 0;
    get_u32(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, &i->latency_out);
    get_u32(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput, &i->safety_out);
    get_u32(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput, &i->latency_in);
    get_u32(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput, &i->safety_in);
    i->usb_buffer_ms = -1;
    OSStatus st;
    CFPropertyListRef v = get_plist(kPropUsbBufferMs, &st);
    if (v) {
        SInt32 ms;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberSInt32Type, &ms)) i->usb_buffer_ms = ms;
        CFRelease(v);
    }
    i->clock = -1;
    if ((v = get_plist(kPropClock, &st))) {
        SInt32 c;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberSInt32Type, &c)) i->clock = c;
        CFRelease(v);
    }
    if ((v = get_plist(kPropClockStatus, &st))) {
        if (CFGetTypeID(v) == CFDictionaryGetTypeID()) {
            CFTypeRef l = CFDictionaryGetValue(v, CFSTR("locked")), r2 = CFDictionaryGetValue(v, CFSTR("rate"));
            i->spdif_locked = l == kCFBooleanTrue;
            SInt32 hz = 0;
            if (r2 && CFGetTypeID(r2) == CFNumberGetTypeID() && CFNumberGetValue(r2, kCFNumberSInt32Type, &hz)) i->spdif_rate = hz;
        }
        CFRelease(v);
    }
    return 0;
}

int ftuctl_be_set_clock(int clock, char *err, size_t n) {
    SInt32 v = clock;
    CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    OSStatus st = set_plist(kPropClock, num);
    CFRelease(num);
    if (st) { snprintf(err, n, "setting the clock source failed (%d). Is the open-ftu driver up to date?", (int)st); return 1; }
    usleep(300000);   // applied through a configuration change
    return 0;
}

int ftuctl_be_set_rate(double rate, char *err, size_t n) {
    AudioObjectPropertyAddress a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = rate;
    OSStatus st = AudioObjectSetPropertyData(gDev, &a, 0, NULL, sizeof(r), &r);
    if (st) { snprintf(err, n, "setting the sample rate failed (%d)", (int)st); return 1; }
    // The driver applies it through a configuration change; wait for it to show up.
    for (int k = 0; k < 40; k++) {
        UInt32 sz = sizeof(r);
        if (AudioObjectGetPropertyData(gDev, &a, 0, NULL, &sz, &r) == 0 && r == rate) return 0;
        usleep(25000);
    }
    snprintf(err, n, "the device did not switch to %.0f Hz", rate);
    return 1;
}

int ftuctl_be_set_usb_buffer(int ms, char *err, size_t n) {
    SInt32 v = ms;
    CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
    OSStatus st = set_plist(kPropUsbBufferMs, num);
    CFRelease(num);
    if (st) { snprintf(err, n, "setting the USB buffer failed (%d). Is the open-ftu driver installed?", (int)st); return 1; }
    return 0;
}

int ftuctl_be_get_mix(ftu_mix *m, char *err, size_t n) {
    OSStatus st;
    CFPropertyListRef v = get_plist(kPropMixer, &st);
    if (!v) { snprintf(err, n, "reading the mixer failed (%d). Is the open-ftu driver installed?", (int)st); return 1; }
    ftu_mix_defaults(m);
    int r = ftu_mix_merge_plist(m, v);
    CFRelease(v);
    if (r < 0) { snprintf(err, n, "the driver returned an unexpected mixer format"); return 1; }
    return 0;
}

int ftuctl_be_set_mix(const ftu_mix *m, char *err, size_t n) {
    CFDictionaryRef d = ftu_mix_copy_plist(m);
    OSStatus st = set_plist(kPropMixer, d);
    CFRelease(d);
    if (st) { snprintf(err, n, "writing the mixer failed (%d)", (int)st); return 1; }
    return 0;
}

int ftuctl_be_get_meters(float peaks[16], char *err, size_t n) {
    OSStatus st;
    CFPropertyListRef v = get_plist(kPropMeters, &st);
    if (!v) { snprintf(err, n, "reading the meters failed (%d)", (int)st); return 1; }
    int ok = CFGetTypeID(v) == CFArrayGetTypeID() && CFArrayGetCount(v) == 16;
    for (CFIndex i = 0; ok && i < 16; i++) {
        CFTypeRef x = CFArrayGetValueAtIndex(v, i);
        ok = CFGetTypeID(x) == CFNumberGetTypeID() && CFNumberGetValue(x, kCFNumberFloatType, &peaks[i]);
    }
    CFRelease(v);
    if (!ok) { snprintf(err, n, "the driver returned an unexpected meter format"); return 1; }
    return 0;
}
