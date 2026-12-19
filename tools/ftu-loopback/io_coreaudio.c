// ftu-loopback I/O through the installed driver, as a Core Audio device.
#include "io.h"
#include "mixer_plist.h"
#include <CoreAudio/CoreAudio.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define kDeviceUID "FTUltra8R_UID"
#define kPropMixer 'fmix'
#define CH 8

typedef struct {
    AudioObjectID dev;
    AudioDeviceIOProcID proc;
    CFPropertyListRef saved_mix;
    int hogged;
    lb_render_cb render;
    lb_capture_cb capture;
    void *ctx;
    atomic_uint overloads;
    float tmp[8192 * CH];
} ca_io;

static AudioObjectPropertyAddress A(AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { s, sc, kAudioObjectPropertyElementMain };
    return a;
}

static OSStatus set_mix(ca_io *c, CFPropertyListRef v) {
    AudioObjectPropertyAddress a = A(kPropMixer, kAudioObjectPropertyScopeGlobal);
    return AudioObjectSetPropertyData(c->dev, &a, 0, NULL, sizeof(v), &v);
}

static OSStatus overload_cb(AudioObjectID id, UInt32 n, const AudioObjectPropertyAddress *a, void *ctx) {
    (void)id; (void)n; (void)a;
    atomic_fetch_add(&((ca_io *)ctx)->overloads, 1);
    return 0;
}

static int ca_open(void **impl, int verbose, char *err, size_t n) {
    (void)verbose;
    ca_io *c = calloc(1, sizeof(*c));
    CFStringRef uid = CFSTR(kDeviceUID);
    AudioObjectPropertyAddress a = A(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    UInt32 sz = sizeof(c->dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(uid), &uid, &sz, &c->dev) || c->dev == kAudioObjectUnknown) {
        snprintf(err, n, "Fast Track Ultra 8R not found as a Core Audio device. Is it connected and the open-ftu driver installed? (or use --mode usb)");
        free(c);
        return 1;
    }
    a = A(kPropMixer, kAudioObjectPropertyScopeGlobal);
    sz = sizeof(c->saved_mix);
    if (AudioObjectGetPropertyData(c->dev, &a, 0, NULL, &sz, &c->saved_mix) || !c->saved_mix) {
        snprintf(err, n, "the driver has no mixer property; install the open-ftu driver");
        free(c);
        return 1;
    }
    a = A(kAudioDeviceProcessorOverload, kAudioObjectPropertyScopeGlobal);
    AudioObjectAddPropertyListener(c->dev, &a, overload_cb, c);
    *impl = c;
    return 0;
}

// Copies an IO buffer list (one or more interleaved buffers) to/from 8-channel interleaved frames.
static UInt32 frames_of(const AudioBufferList *l) {
    if (!l || !l->mNumberBuffers || !l->mBuffers[0].mNumberChannels) return 0;
    return l->mBuffers[0].mDataByteSize / (sizeof(float) * l->mBuffers[0].mNumberChannels);
}

static OSStatus io_proc(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *inTime,
                        AudioBufferList *out, const AudioTimeStamp *outTime, void *ctx) {
    (void)dev; (void)now;
    ca_io *c = ctx;
    UInt32 nf = frames_of(in);
    if (nf && nf <= 8192 && (inTime->mFlags & kAudioTimeStampSampleTimeValid)) {
        UInt32 ch0 = 0;
        memset(c->tmp, 0, sizeof(float) * CH * nf);
        for (UInt32 b = 0; b < in->mNumberBuffers; b++) {
            const AudioBuffer *ab = &in->mBuffers[b];
            const float *src = ab->mData;
            for (UInt32 f = 0; f < nf; f++)
                for (UInt32 k = 0; k < ab->mNumberChannels && ch0 + k < CH; k++) c->tmp[f * CH + ch0 + k] = src[f * ab->mNumberChannels + k];
            ch0 += ab->mNumberChannels;
        }
        c->capture(c->ctx, (uint64_t)llround(inTime->mSampleTime), nf, c->tmp);
    }
    nf = frames_of(out);
    if (nf && nf <= 8192 && (outTime->mFlags & kAudioTimeStampSampleTimeValid)) {
        c->render(c->ctx, (uint64_t)llround(outTime->mSampleTime), nf, c->tmp);
        UInt32 ch0 = 0;
        for (UInt32 b = 0; b < out->mNumberBuffers; b++) {
            AudioBuffer *ab = &out->mBuffers[b];
            float *dst = ab->mData;
            for (UInt32 f = 0; f < nf; f++)
                for (UInt32 k = 0; k < ab->mNumberChannels; k++) dst[f * ab->mNumberChannels + k] = ch0 + k < CH ? c->tmp[f * CH + ch0 + k] : 0.0f;
            ch0 += ab->mNumberChannels;
        }
    }
    return 0;
}

static int ca_start(void *impl, uint32_t rate, lb_render_cb render, lb_capture_cb capture, void *ctx, char *err, size_t n) {
    ca_io *c = impl;
    c->render = render; c->capture = capture; c->ctx = ctx;
    atomic_store(&c->overloads, 0);

    AudioObjectPropertyAddress a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 r = rate, cur = 0;
    UInt32 sz = sizeof(cur);
    AudioObjectGetPropertyData(c->dev, &a, 0, NULL, &sz, &cur);
    if (cur != r) {
        if (AudioObjectSetPropertyData(c->dev, &a, 0, NULL, sizeof(r), &r)) { snprintf(err, n, "cannot set %u Hz", rate); return 1; }
        for (int k = 0; k < 80 && cur != r; k++) { usleep(25000); sz = sizeof(cur); AudioObjectGetPropertyData(c->dev, &a, 0, NULL, &sz, &cur); }
        if (cur != r) { snprintf(err, n, "the device did not switch to %u Hz", rate); return 1; }
    }

    // Loopback mixer: DAW n -> Out n at 0 dB, no direct monitoring (it would feed back), no FX.
    ftu_mix m;
    ftu_mix_defaults(&m);
    ftu_mix_merge_plist(&m, c->saved_mix);                   // keep the FX program settings
    ftu_mix d;
    ftu_mix_defaults(&d);
    memcpy(m.matrix, d.matrix, sizeof m.matrix);
    memcpy(m.fx_send, d.fx_send, sizeof m.fx_send);
    memcpy(m.fx_return, d.fx_return, sizeof m.fx_return);
    CFDictionaryRef pl = ftu_mix_copy_plist(&m);
    OSStatus st = set_mix(c, pl);
    CFRelease(pl);
    if (st) { snprintf(err, n, "mixer setup failed (%d)", (int)st); return 1; }
    usleep(300000);                                          // the driver sends mixer changes from a worker thread

    // Exclusive access, so no other app (or system sound) mixes into the test signal.
    a = A(kAudioDevicePropertyHogMode, kAudioObjectPropertyScopeGlobal);
    pid_t pid = getpid();
    c->hogged = AudioObjectSetPropertyData(c->dev, &a, 0, NULL, sizeof(pid), &pid) == 0;

    if ((st = AudioDeviceCreateIOProcID(c->dev, io_proc, c, &c->proc))) { snprintf(err, n, "IOProc failed (%d)", (int)st); return 1; }
    if ((st = AudioDeviceStart(c->dev, c->proc))) { snprintf(err, n, "device start failed (%d)", (int)st); return 1; }
    return 0;
}

static void ca_stop(void *impl) {
    ca_io *c = impl;
    if (c->proc) {
        AudioDeviceStop(c->dev, c->proc);
        AudioDeviceDestroyIOProcID(c->dev, c->proc);
        c->proc = NULL;
    }
    if (c->hogged) {
        AudioObjectPropertyAddress a = A(kAudioDevicePropertyHogMode, kAudioObjectPropertyScopeGlobal);
        pid_t none = -1;
        AudioObjectSetPropertyData(c->dev, &a, 0, NULL, sizeof(none), &none);
        c->hogged = 0;
    }
}

static unsigned u32(AudioObjectID dev, AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = A(s, sc);
    UInt32 v = 0, sz = sizeof(v);
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &v);
    return v;
}

static void ca_info(void *impl, lb_io_info *i) {
    ca_io *c = impl;
    memset(i, 0, sizeof(*i));
    i->mode = "driver";
    i->lat_in = u32(c->dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput);
    i->lat_out = u32(c->dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
    i->safety_in = u32(c->dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput);
    i->safety_out = u32(c->dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
    i->buffer_frames = u32(c->dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
}

static void ca_stats(void *impl, FILE *f) {
    ca_io *c = impl;
    fprintf(f, "  core audio: IO overloads %u%s\n", atomic_load(&c->overloads), c->hogged ? "" : " (could not get exclusive access: other apps may mix in)");
}

static void ca_close(void *impl) {
    ca_io *c = impl;
    AudioObjectPropertyAddress a = A(kAudioDeviceProcessorOverload, kAudioObjectPropertyScopeGlobal);
    AudioObjectRemovePropertyListener(c->dev, &a, overload_cb, c);
    if (c->saved_mix) { set_mix(c, c->saved_mix); CFRelease(c->saved_mix); }
    free(c);
}

const lb_io_ops lb_io_driver_ops = { "driver", ca_open, ca_start, ca_stop, ca_info, ca_stats, ca_close };
