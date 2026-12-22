// FTUltraDriver: Core Audio AudioServerPlugIn (user-space HAL driver) for the
// M-Audio Fast Track Ultra 8R. Runs inside the Core Audio driver service and talks to the
// device with the user-space USB engine (usb/, native IOKit backend by default).
//
// Object tree:
//   kObjectID_PlugIn (1)  -> kObjectID_Device (2) -> input stream (3), output stream (4),
//                                                   volume (5, 6) and mute (7, 8) of outputs 1/2,
//                                                   clock source selector (9)
//
// Clock: the device's capture endpoint is the master. HAL sample time == absolute
// capture frame index; GetZeroTimeStamp is derived from (frames, host time) anchors
// recorded on every completed IN transfer.
//
// STATUS: working on hardware. See docs/DESIGN.md.

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <os/log.h>
#include <IOKit/IOReturn.h>
#include "ftu/usb.h"
#include "ftu/mixer.h"
#include "mixer_plist.h"

#ifndef FTU_LOG_SUBSYSTEM
#define FTU_LOG_SUBSYSTEM "org.openftu.driver"
#endif

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_StreamIn = 3,
    kObjectID_StreamOut = 4,
    kObjectID_VolumeOut1 = 5,     // output scope, element 1
    kObjectID_VolumeOut2 = 6,     // output scope, element 2
    kObjectID_MuteOut1 = 7,
    kObjectID_MuteOut2 = 8,
    kObjectID_ClockSource = 9,    // Internal / S/PDIF
};

#define kDeviceUID   "FTUltra8R_UID"
#define kModelUID    "FTUltra8R_Model"
#define kRingFrames  16384u
#define kZTSPeriod   8192u

static os_log_t gLog;
#define LOG(...) os_log(gLog, __VA_ARGS__)

// ---------------------------------------------------------------------------
// state

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef gHost;
static UInt32 gRefCount = 0;
// Hardware handle. IO callbacks read it once into a local; on unplug it is set to NULL first and
// freed after a grace period, so an IO cycle already running never touches freed memory.
static ftu_dev *_Atomic gDev;
static atomic_bool gDevicePresent;
static char gFirmware[16];                 // "1.5.1", from bcdDevice when the device is opened
static Float64 gSampleRate = 48000.0;
static Float64 gPendingRate = 0.0;
static UInt32 gIOClients = 0;
static UInt64 gTimeStampSeed = 1;
static Float64 gHostTicksPerFrame = 0.0;
static pthread_t gWatchThread;
static atomic_bool gQuit;

// USB buffer: how many ms of playback the driver queues to the device ahead of "now".
// Lower = less latency, higher = more tolerance for scheduling stalls. Persisted through the
// host's plug-in storage and exposed as a custom device property for the mixer app / ftu-ctl.
#define kUsbBufferMin      4u
#define kUsbBufferMax      12u
#define kUsbBufferDefault  5u
#define kUsbBufferKey      CFSTR("usb_buffer_ms")
#define kRateKey           CFSTR("sample_rate")   // last rate chosen, restored at load
static UInt32 gUsbBufferMs = kUsbBufferDefault;
static UInt32 gPendingUsbBufferMs = 0;

// Mixer: cached state of all hardware mixer controls, edited by the FTU Mixer app through the
// 'fmix' custom property, saved to plug-in storage (debounced) and restored on every plug-in.
#define kMixerKey CFSTR("mixer")
static pthread_mutex_t gMixLock = PTHREAD_MUTEX_INITIALIZER;
static ftu_mix gMix;                  // wanted state (what the app set), guarded by gMixLock
// USB control requests never run on a HAL thread or under gLock: a worker thread sends the
// difference between gMix and gMixHW (what the hardware has). gUsbCtlLock serialises the worker,
// the unplug check and ftu_close, so the handle is never freed under an in-flight request.
static pthread_mutex_t gUsbCtlLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gMixCond = PTHREAD_COND_INITIALIZER;
static ftu_mix gMixHW;
static bool gMixHWValid = false;      // false = hardware state unknown, send everything
static bool gMixWake = false;
static pthread_t gMixThread;
static atomic_bool gMixDirty;

// System volume: volume and mute controls on outputs 1 and 2, the device's preferred stereo pair.
// macOS builds its main volume (keyboard keys, menu bar, Sound settings) from them. They are a
// software gain applied to what apps play on outputs 1/2; outputs 3-8, the hardware mixer and
// the inputs are untouched. Saved to plug-in storage.
#define kVolumeKey   CFSTR("system_volume")
#define kVolMinDB    (-64.0f)
static _Atomic uint32_t gVolScalar[2];   // float bits, 0..1
static atomic_bool gVolMute[2];
static atomic_bool gVolDirty;

static float VolLoad(int ch) { uint32_t b = atomic_load(&gVolScalar[ch]); float v; memcpy(&v, &b, 4); return v; }
static void VolStore(int ch, float v) { uint32_t b; memcpy(&b, &v, 4); atomic_store(&gVolScalar[ch], b); }
// Slider taper: gain = slider^2, i.e. 40 * log10(slider) dB, close to how loud the slider feels:
// half way is -12 dB, a quarter -24 dB, 10 % -40 dB; below ~2.5 % it reaches the -64 dB floor.
// (A straight line in dB put half way at -32 dB, which sounded nearly silent.)
static float ScalarToDB(float s) {
    if (s <= 0.0f) return kVolMinDB;
    float db = 40.0f * log10f(s > 1.0f ? 1.0f : s);
    return db < kVolMinDB ? kVolMinDB : db;
}
static float DBToScalar(float db) {
    if (db <= kVolMinDB) return 0.0f;
    if (db >= 0.0f) return 1.0f;
    return powf(10.0f, db / 40.0f);
}
// Whether outs 1/2 follow the system volume at all ('fsvo', a switch in FTU Mixer). When off they
// always play at full level, so a low or muted Mac volume can't silence a DAW; the volume and mute
// keep their values for when it is turned back on. Saved; on by default.
#define kVolEnabledKey CFSTR("system_volume_enabled")
static atomic_bool gVolEnabled = true;

// Linear gain for an output pair channel: scalar 0 or mute is silence.
static float VolGain(int ch) {
    if (!atomic_load(&gVolEnabled)) return 1.0f;
    if (atomic_load(&gVolMute[ch])) return 0.0f;
    float s = VolLoad(ch);
    return s <= 0.0f ? 0.0f : powf(10.0f, ScalarToDB(s) / 20.0f);
}

static void LoadVolume(void) {
    VolStore(0, 1.0f); VolStore(1, 1.0f);
    CFPropertyListRef v = NULL;
    if (gHost && gHost->CopyFromStorage(gHost, kVolEnabledKey, &v) == 0 && v) {
        int e = 1;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberIntType, &e)) atomic_store(&gVolEnabled, e != 0);
        CFRelease(v);
        v = NULL;
    }
    if (!gHost || gHost->CopyFromStorage(gHost, kVolumeKey, &v) != 0 || !v) return;
    if (CFGetTypeID(v) == CFArrayGetTypeID() && CFArrayGetCount(v) == 4) {
        for (int ch = 0; ch < 2; ch++) {
            float f = 1.0f; int m = 0;
            CFNumberRef a = CFArrayGetValueAtIndex(v, ch), b = CFArrayGetValueAtIndex(v, 2 + ch);
            if (CFGetTypeID(a) == CFNumberGetTypeID() && CFNumberGetValue(a, kCFNumberFloatType, &f) && f >= 0.0f && f <= 1.0f)
                VolStore(ch, f);
            if (CFGetTypeID(b) == CFNumberGetTypeID() && CFNumberGetValue(b, kCFNumberIntType, &m)) atomic_store(&gVolMute[ch], m != 0);
        }
    }
    CFRelease(v);
}

static void SaveVolumeIfDirty(void) {
    if (!gHost || !atomic_exchange(&gVolDirty, false)) return;
    CFNumberRef n[4];
    for (int ch = 0; ch < 2; ch++) {
        float f = VolLoad(ch); int m = atomic_load(&gVolMute[ch]);
        n[ch] = CFNumberCreate(NULL, kCFNumberFloatType, &f);
        n[2 + ch] = CFNumberCreate(NULL, kCFNumberIntType, &m);
    }
    CFArrayRef a = CFArrayCreate(NULL, (const void **)n, 4, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 4; i++) CFRelease(n[i]);
    gHost->WriteToStorage(gHost, kVolumeKey, a);
    CFRelease(a);
}

static bool IsVolume(AudioObjectID id) { return id == kObjectID_VolumeOut1 || id == kObjectID_VolumeOut2; }
static bool IsMute(AudioObjectID id) { return id == kObjectID_MuteOut1 || id == kObjectID_MuteOut2; }
static int ControlChannel(AudioObjectID id) { return (id == kObjectID_VolumeOut2 || id == kObjectID_MuteOut2) ? 1 : 0; }

static const Float64 kRates[] = { 44100.0, 48000.0, 88200.0, 96000.0 };
#define kNumRates (sizeof(kRates) / sizeof(kRates[0]))
static bool RateSupported(Float64 r) { for (UInt32 i = 0; i < kNumRates; i++) if (kRates[i] == r) return true; return false; }

// Clock source (FTU_CLOCK_*), saved to plug-in storage. On S/PDIF the device follows the input,
// so the rate does too: the input's rate while locked, 48 kHz without a signal (as on Windows).
#define kClockKey CFSTR("clock_source")
static UInt32 gClock = FTU_CLOCK_INTERNAL;   // guarded by gLock
static int gPendingClock = -1;               // guarded by gLock, -1 = none
static atomic_bool gExtLocked;               // S/PDIF input state, polled every second
static _Atomic uint32_t gExtRate;
static const UInt32 kClockItems[2] = { 'int ', 'spdf' };    // selector item IDs, index = FTU_CLOCK_*
static Float64 SpdifRate(void) {
    Float64 r = atomic_load(&gExtLocked) ? (Float64)atomic_load(&gExtRate) : 48000.0;
    return RateSupported(r) ? r : 48000.0;
}
// Rates the device can run at now: all of them on the internal clock, only the current one on S/PDIF.
static UInt32 RateList(Float64 out[kNumRates]) {
    if (gClock == FTU_CLOCK_SPDIF) { out[0] = gSampleRate; return 1; }
    memcpy(out, kRates, sizeof(kRates));
    return kNumRates;
}

static void UpdateTicksPerFrame(void) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    Float64 ticksPerSec = 1.0e9 * (Float64)tb.denom / (Float64)tb.numer;
    gHostTicksPerFrame = ticksPerSec / gSampleRate;
}

// Stream config used for IO: library defaults with the user's USB buffer applied.
static void StreamConfig(ftu_stream_config *c) {
    ftu_stream_default_config(c);
    c->ring_frames = kRingFrames;
    UInt32 p = c->packets_per_xfer ? c->packets_per_xfer : 8;
    UInt32 prime = (gUsbBufferMs * 8 + p - 1) / p;        // transfers needed for gUsbBufferMs
    if (prime < 1) prime = 1;
    if (prime > c->transfers - 2) prime = c->transfers - 2;
    c->out_prime = prime;
    c->clock_source = (int)gClock;
}

// Extra frames the OUT path has queued ahead of "now": primed transfers * packets / 8 packets-per-ms.
static UInt32 OutputQueueFrames(void) {
    ftu_stream_config c; StreamConfig(&c);
    return (UInt32)(gSampleRate * (c.out_prime * c.packets_per_xfer) / 8000.0);
}

static void LoadSettings(void) {
    if (!gHost) return;
    CFPropertyListRef v = NULL;
    if (gHost->CopyFromStorage(gHost, kUsbBufferKey, &v) == 0 && v) {
        SInt32 ms = 0;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &ms) &&
            ms >= (SInt32)kUsbBufferMin && ms <= (SInt32)kUsbBufferMax)
            gUsbBufferMs = (UInt32)ms;
        CFRelease(v);
    }
    if (gHost->CopyFromStorage(gHost, kRateKey, &v) == 0 && v) {
        double r = 0;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, &r))
            for (UInt32 i = 0; i < kNumRates; i++) if (kRates[i] == r) gSampleRate = r;
        CFRelease(v);
    }
    if (gHost->CopyFromStorage(gHost, kClockKey, &v) == 0 && v) {
        SInt32 c = 0;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &c) &&
            (c == FTU_CLOCK_INTERNAL || c == FTU_CLOCK_SPDIF))
            gClock = (UInt32)c;
        CFRelease(v);
    }
    if (gClock == FTU_CLOCK_SPDIF) gSampleRate = 48000.0;   // until the input is seen
    LOG("FTUltra: USB buffer %u ms, rate %.0f Hz, %{public}s clock", gUsbBufferMs, gSampleRate,
        gClock == FTU_CLOCK_SPDIF ? "S/PDIF" : "internal");

    ftu_mix_defaults(&gMix);
    v = NULL;
    if (gHost->CopyFromStorage(gHost, kMixerKey, &v) == 0 && v) {
        if (ftu_mix_merge_plist(&gMix, v) < 0) { LOG("FTUltra: stored mixer state invalid, using defaults"); ftu_mix_defaults(&gMix); }
        CFRelease(v);
    }
}

static void SaveMixerIfDirty(void) {
    if (!gHost || !atomic_exchange(&gMixDirty, false)) return;
    pthread_mutex_lock(&gMixLock);
    CFDictionaryRef d = ftu_mix_copy_plist(&gMix);
    pthread_mutex_unlock(&gMixLock);
    gHost->WriteToStorage(gHost, kMixerKey, d);
    CFRelease(d);
}

// Input margin: one IN transfer (data arrives in 1 ms chunks) plus jitter headroom that follows the
// USB buffer setting (USB buffer - 2 ms, so 3 ms at the 5 ms default). IN completions were seen
// arriving up to ~5 ms late; reading before the data is there gives a dropout.
static UInt32 InputChunkFrames(void) {
    ftu_stream_config c; ftu_stream_default_config(&c);
    UInt32 jitterMs = gUsbBufferMs > 2 ? gUsbBufferMs - 2 : 1;
    return (UInt32)(gSampleRate * (c.packets_per_xfer / 8000.0 + jitterMs / 1000.0));
}
static atomic_uint gInUnderruns;
// Output frames the HAL wrote after the USB side had already sent them (too late to play), and
// the smallest lead of a write over the USB send cursor since the last log line (frames).
static atomic_uint gOutLateFrames;
static _Atomic int gOutMinLead = INT32_MAX;

// Level meters: per-channel peak (linear float bits) since the mixer app last read them.
// 0..7 = analog inputs (capture), 8..15 = DAW channels (the HAL's output mix).
static _Atomic uint32_t gPeak[16];
static uint64_t NowUs(void) { return ftu_host_to_us(ftu_host_time()); }
// The analog inputs settle for ~0.4 s after the stream starts (a decaying offset from about
// -40 dBFS). The input meters skip that window so peak readouts aren't stuck on it.
static _Atomic uint64_t gStreamStartUs;
#define kInputSettleUs 600000
static void PeakUpdate(int base, const float *buf, UInt32 frames) {
    if (base == 0 && NowUs() - atomic_load(&gStreamStartUs) < kInputSettleUs) return;
    float pk[FTU_CHANNELS] = {0};
    for (UInt32 f = 0; f < frames; f++)
        for (int c = 0; c < FTU_CHANNELS; c++) { float v = fabsf(buf[f * FTU_CHANNELS + c]); if (v > pk[c]) pk[c] = v; }
    for (int c = 0; c < FTU_CHANNELS; c++) {
        uint32_t cur = atomic_load_explicit(&gPeak[base + c], memory_order_relaxed), nb;
        float cv; memcpy(&cv, &cur, 4);
        if (pk[c] > cv) { memcpy(&nb, &pk[c], 4); atomic_store_explicit(&gPeak[base + c], nb, memory_order_relaxed); }
    }
}

// ---------------------------------------------------------------------------
// hot-plug: poll for the device every 2 s (prototype; a real driver would use IOKit notifications)

static void NotifyDeviceList(void) {
    AudioObjectPropertyAddress a = { kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (gHost) gHost->PropertiesChanged(gHost, kObjectID_PlugIn, 1, &a);
    AudioObjectPropertyAddress b = { kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (gHost) gHost->PropertiesChanged(gHost, kObjectID_PlugIn, 1, &b);
}

static void NotifyAlive(void) {
    AudioObjectPropertyAddress a = { kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (gHost) gHost->PropertiesChanged(gHost, kObjectID_Device, 1, &a);
}

static void KickMixer(bool full) {
    pthread_mutex_lock(&gMixLock);
    if (full) gMixHWValid = false;
    gMixWake = true;
    pthread_cond_signal(&gMixCond);
    pthread_mutex_unlock(&gMixLock);
}

static void *MixerThread(void *arg) {
    (void)arg;
    while (!atomic_load(&gQuit)) {
        pthread_mutex_lock(&gMixLock);
        while (!gMixWake && !atomic_load(&gQuit)) pthread_cond_wait(&gMixCond, &gMixLock);
        gMixWake = false;
        ftu_mix want = gMix;
        bool full = !gMixHWValid;
        gMixHWValid = true;
        pthread_mutex_unlock(&gMixLock);

        pthread_mutex_lock(&gUsbCtlLock);
        ftu_dev *d = gDev;
        int r = 0;
        if (d) {
            if (full) { r = ftu_mix_apply_all(ftu_ctl_write, d, &want); gMixHW = want; }
            else r = ftu_mix_send_diff(ftu_ctl_write, d, &want, &gMixHW);
        }
        pthread_mutex_unlock(&gUsbCtlLock);
        if (r) {
            LOG("FTUltra: mixer USB request failed (%d)", r);
            pthread_mutex_lock(&gMixLock); gMixHWValid = false; pthread_mutex_unlock(&gMixLock);
            usleep(200 * 1000);                              // retry later, not in a tight loop
        }
    }
    return NULL;
}

// Starts the USB stream (called with gLock held). The stream runs only while some client does IO.
// Keeping it running while idle was tried to avoid the click at start/stop, but the driver
// service process is not scheduled reliably without IO: transfers came back 40+ ms late, every
// resync shifted the playback/capture alignment (round trip +7..11 ms), and the stream stalled.
static int StartStreamLocked(ftu_dev *d) {
    if (ftu_stream_running(d)) return 0;
    ftu_stream_config c; StreamConfig(&c);
    int r = ftu_stream_start(d, (uint32_t)gSampleRate, &c);
    if (r) LOG("FTUltra: stream start failed %{public}s", ftu_strerror(r));
    else atomic_store(&gStreamStartUs, NowUs());
    return r;
}

// On the S/PDIF clock the stream keeps running while no app uses the device (silent output,
// capture unused): the interface passes S/PDIF in to its hardware mixer (inputs 7/8, direct
// monitoring) only while audio streams over USB. The HAL still sees the device as idle.
// Called with gLock held.
static void UpdateIdleStreamLocked(ftu_dev *d) {
    if (!d || gIOClients > 0) return;
    if (gClock == FTU_CLOCK_SPDIF) {
        if (!ftu_stream_running(d) && StartStreamLocked(d) == 0) LOG("FTUltra: S/PDIF clock, idle stream running");
    } else if (ftu_stream_running(d)) {
        ftu_stream_stop(d);
        LOG("FTUltra: idle stream stopped");
    }
}

static void ArmSpdif(ftu_dev *d);
static void FollowExtClock(void);

static void DeviceArrived(ftu_dev *d) {
    if (gClock == FTU_CLOCK_INTERNAL) ftu_set_rate(d, (uint32_t)gSampleRate);   // device boots at its own rate; keep ours
    pthread_mutex_lock(&gLock);
    gDev = d;
    gIOClients = 0;
    ftu_firmware_string(ftu_firmware_bcd(d), gFirmware, sizeof gFirmware);
    gTimeStampSeed++;
    pthread_mutex_unlock(&gLock);
    atomic_store(&gDevicePresent, true);
    LOG("FTUltra: device opened, firmware %{public}s", gFirmware);
    KickMixer(true);                                        // restore the saved mixer state
    if (gClock == FTU_CLOCK_SPDIF) {
        ArmSpdif(d);
        pthread_mutex_lock(&gLock);
        if (gDev == d) UpdateIdleStreamLocked(d);
        pthread_mutex_unlock(&gLock);
        FollowExtClock();
    }
    NotifyDeviceList();
}

static void DeviceGone(void) {
    pthread_mutex_lock(&gLock);
    ftu_dev *d = gDev;
    gDev = NULL;
    gIOClients = 0;
    pthread_mutex_unlock(&gLock);
    NotifyAlive();
    atomic_store(&gDevicePresent, false);
    NotifyDeviceList();
    LOG("FTUltra: device removed");
    usleep(200 * 1000);                                     // let in-flight IO cycles finish with their copy
    pthread_mutex_lock(&gUsbCtlLock);                       // and any mixer request
    if (d) ftu_close(d);
    pthread_mutex_unlock(&gUsbCtlLock);
}

// Custom device properties for the clock (see the property section): 'fclk' source, 'fcls' S/PDIF status.
#define kFTUPropertyClock       'fclk'
#define kFTUPropertyClockStatus 'fcls'

static void NotifyClock(bool rates) {
    if (!gHost) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        AudioObjectPropertyAddress dev[4] = {
            { kFTUPropertyClock, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kFTUPropertyClockStatus, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain } };
        gHost->PropertiesChanged(gHost, kObjectID_Device, rates ? 4 : 2, dev);
        AudioObjectPropertyAddress sel = { kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        gHost->PropertiesChanged(gHost, kObjectID_ClockSource, 1, &sel);
        if (rates) {
            AudioObjectPropertyAddress f[2] = {
                { kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain } };
            gHost->PropertiesChanged(gHost, kObjectID_StreamIn, 2, f);
            gHost->PropertiesChanged(gHost, kObjectID_StreamOut, 2, f);
        }
    });
}

// On S/PDIF, ask the HAL for a rate change when the input's rate (or lock) changes.
static void FollowExtClock(void) {
    bool request = false;
    pthread_mutex_lock(&gLock);
    if (gClock == FTU_CLOCK_SPDIF && gPendingClock < 0) {
        Float64 want = SpdifRate();
        if (want != gSampleRate && want != gPendingRate) { gPendingRate = want; request = true; }
    }
    pthread_mutex_unlock(&gLock);
    if (request && gHost) {
        LOG("FTUltra: S/PDIF clock, following the input to %.0f Hz", SpdifRate());
        gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, 0, NULL);
    }
}

// The status block's rate is the rate the device runs at, and the device only follows the input
// while the S/PDIF capture alt setting is selected. So while no stream runs on S/PDIF, select it
// (ftu_select_clock leaves it selected, which also keeps S/PDIF in on the hardware mixer's
// inputs 7/8) before reading. Called with gUsbCtlLock held.
static int ReadExtClockLocked(ftu_dev *d, ftu_ext_clock *c) {
    if (gClock == FTU_CLOCK_SPDIF && !ftu_stream_running(d)) {
        int r = ftu_select_clock(d, FTU_CLOCK_SPDIF, 0);
        if (r) return r;
        usleep(100 * 1000);
    }
    return ftu_get_ext_clock(d, c);
}

// Right after switching to S/PDIF: learn the input's rate now, not at the next poll.
static void ArmSpdif(ftu_dev *d) {
    ftu_ext_clock c;
    pthread_mutex_lock(&gUsbCtlLock);
    int r = ReadExtClockLocked(d, &c);
    pthread_mutex_unlock(&gUsbCtlLock);
    if (!r) { atomic_store(&gExtLocked, c.locked != 0); atomic_store(&gExtRate, c.rate); }
}

// Reads the S/PDIF input state (every second, from the watch thread). The lock bit is valid on
// either clock; the rate is the input's only while on S/PDIF. It only reads: selecting the clock
// re-clocks the device, which glitches the hardware mixer (direct monitoring).
static void PollExtClock(void) {
    pthread_mutex_lock(&gUsbCtlLock);
    ftu_dev *d = gDev;
    ftu_ext_clock c = { 0, 0 };
    int r = d ? ftu_get_ext_clock(d, &c) : -1;
    pthread_mutex_unlock(&gUsbCtlLock);
    if (r) return;
    bool lockChanged = atomic_exchange(&gExtLocked, c.locked != 0) != (c.locked != 0);
    bool rateChanged = atomic_exchange(&gExtRate, c.rate) != c.rate;
    if (lockChanged || (c.locked && rateChanged)) {
        LOG("FTUltra: S/PDIF input %{public}s, %u Hz", c.locked ? "locked" : "no signal", c.rate);
        NotifyClock(false);
    }
    FollowExtClock();
}

// Release lease: a test tool (ftu-loopback --mode usb) can ask the driver to let go of the USB
// device for a while, so it can stream directly without the driver. Monotonic microseconds.
static _Atomic uint64_t gReleaseUntilUs;
static bool Released(void) { return NowUs() < atomic_load(&gReleaseUntilUs); }

static void *WatchThread(void *arg) {
    (void)arg;
    int failures = 0;
    while (!atomic_load(&gQuit)) {
        if (Released()) {
            if (atomic_load(&gDevicePresent)) { LOG("FTUltra: releasing the device on request"); DeviceGone(); }
        } else if (!atomic_load(&gDevicePresent)) {
            ftu_dev *d = NULL;
            if (ftu_open(&d, 0) == 0) { DeviceArrived(d); failures = 0; }
        } else {
            // Unplug check: a cheap control request. Three failures in a row = gone.
            uint32_t rate = 0;
            pthread_mutex_lock(&gUsbCtlLock);
            ftu_dev *d = gDev;
            int r = d ? ftu_get_rate(d, FTU_EP_CAPTURE, &rate) : 0;
            pthread_mutex_unlock(&gUsbCtlLock);
            // Only errors that mean "not there" count; a stalled or refused request (the device
            // may not answer this query while streaming) must not make the device flap away.
            bool gone = r == (int)kIOReturnNoDevice || r == (int)kIOReturnNotResponding || r == (int)kIOReturnNotAttached ||
                        r == (int)kIOReturnNotOpen || r == (int)kIOReturnOffline;
            if (r) LOG("FTUltra: device check returned 0x%x%{public}s", (unsigned)r, gone ? " (gone?)" : " (ignored)");
            if (gone) {
                if (++failures >= 3) { DeviceGone(); failures = 0; }
            } else failures = 0;
        }
        PollExtClock();
        SaveMixerIfDirty();
        SaveVolumeIfDirty();
        {   // USB health: log whenever an error or late-transfer counter moves (each one is an audible glitch)
            static ftu_stats last;
            ftu_stats st = {0};
            pthread_mutex_lock(&gUsbCtlLock);
            ftu_dev *d = gDev;
            int run = d && ftu_stream_running(d);
            if (run) ftu_get_stats(d, &st);
            pthread_mutex_unlock(&gUsbCtlLock);
            if (run && st.out_held != last.out_held)
                LOG("FTUltra: playback queue held at its depth %llu times (after a USB stall)", (unsigned long long)st.out_held);
            if (run && (st.in_errors != last.in_errors || st.out_errors != last.out_errors ||
                        st.in_late != last.in_late || st.out_late != last.out_late || st.in_empty > last.in_empty + 1))
                LOG("FTUltra: usb in err %llu (last 0x%x, %llu frames) empty %llu late %llu | out err %llu (last 0x%x) late %llu | in gap max %u us | gap frames in %llu out %llu",
                    (unsigned long long)st.in_errors, st.in_last_err, (unsigned long long)st.in_err_frames,
                    (unsigned long long)st.in_empty, (unsigned long long)st.in_late, (unsigned long long)st.out_errors,
                    st.out_last_err, (unsigned long long)st.out_late, st.in_gap_max_us,
                    (unsigned long long)st.in_gap_frames, (unsigned long long)st.out_gap_frames);
            last = st;
        }
        static unsigned lastUnder;
        unsigned u = atomic_load(&gInUnderruns);
        if (u != lastUnder) { LOG("FTUltra: input underruns %u (+%u)", u, u - lastUnder); lastUnder = u; }
        static unsigned lastLate, tick;
        static int windowLead = INT32_MAX;
        unsigned lf = atomic_load(&gOutLateFrames);
        int minLead = atomic_exchange(&gOutMinLead, INT32_MAX);
        if (minLead < windowLead) windowLead = minLead;
        if (lf != lastLate) {
            LOG("FTUltra: output written too late: %u frames (+%u), smallest lead %d frames", lf, lf - lastLate, minLead);
            lastLate = lf;
        }
        if (++tick % 30 == 0) {             // margin report while playing, every 30 s
            if (windowLead != INT32_MAX) LOG("FTUltra: output lead over the send cursor: at least %d frames", windowLead);
            windowLead = INT32_MAX;
        }
        sleep(1);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// COM boilerplate

static HRESULT FTU_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG   FTU_AddRef(void *inDriver);
static ULONG   FTU_Release(void *inDriver);
static OSStatus FTU_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus FTU_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
static OSStatus FTU_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID);
static OSStatus FTU_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus FTU_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus FTU_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static OSStatus FTU_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static Boolean  FTU_HasProperty(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
static OSStatus FTU_IsPropertySettable(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
static OSStatus FTU_GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *);
static OSStatus FTU_GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, UInt32 *, void *);
static OSStatus FTU_SetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, const void *);
static OSStatus FTU_StartIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus FTU_StopIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus FTU_GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
static OSStatus FTU_WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
static OSStatus FTU_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);
static OSStatus FTU_DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *, void *, void *);
static OSStatus FTU_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);

static AudioServerPlugInDriverInterface gInterface = {
    NULL, FTU_QueryInterface, FTU_AddRef, FTU_Release, FTU_Initialize, FTU_CreateDevice, FTU_DestroyDevice,
    FTU_AddDeviceClient, FTU_RemoveDeviceClient, FTU_PerformDeviceConfigurationChange,
    FTU_AbortDeviceConfigurationChange, FTU_HasProperty, FTU_IsPropertySettable, FTU_GetPropertyDataSize,
    FTU_GetPropertyData, FTU_SetPropertyData, FTU_StartIO, FTU_StopIO, FTU_GetZeroTimeStamp,
    FTU_WillDoIOOperation, FTU_BeginIOOperation, FTU_DoIOOperation, FTU_EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

// Factory named in Info.plist (CFPlugInFactories).
void *FTUltra_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) return gDriverRef;
    return NULL;
}

static HRESULT FTU_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (inDriver != gDriverRef || !outInterface) return kAudioHardwareBadObjectError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        pthread_mutex_lock(&gLock); gRefCount++; pthread_mutex_unlock(&gLock);
        *outInterface = gDriverRef;
        r = S_OK;
    }
    CFRelease(req);
    return r;
}
static ULONG FTU_AddRef(void *inDriver) {
    if (inDriver != gDriverRef) return 0;
    pthread_mutex_lock(&gLock); ULONG r = ++gRefCount; pthread_mutex_unlock(&gLock);
    return r;
}
static ULONG FTU_Release(void *inDriver) {
    if (inDriver != gDriverRef) return 0;
    pthread_mutex_lock(&gLock); ULONG r = gRefCount ? --gRefCount : 0; pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus FTU_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    gLog = os_log_create(FTU_LOG_SUBSYSTEM, "driver");
    gHost = inHost;
#ifdef FTU_VERSION
    LOG("FTUltra: open-ftu driver %{public}s", FTU_VERSION);
#endif
    LoadSettings();
    LoadVolume();
    UpdateTicksPerFrame();               // after LoadSettings: the saved rate may differ
    atomic_store(&gQuit, false);
    pthread_create(&gMixThread, NULL, MixerThread, NULL);
    pthread_create(&gWatchThread, NULL, WatchThread, NULL);
    LOG("FTUltra: initialized");
    return 0;
}

static OSStatus FTU_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *out) {
    (void)d; (void)desc; (void)ci; (void)out; return kAudioHardwareUnsupportedOperationError;
}
static OSStatus FTU_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id) {
    (void)d; (void)id; return kAudioHardwareUnsupportedOperationError;
}
static OSStatus FTU_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci) {
    (void)d; (void)ci; return id == kObjectID_Device ? 0 : kAudioHardwareBadObjectError;
}
static OSStatus FTU_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci) {
    (void)d; (void)ci; return id == kObjectID_Device ? 0 : kAudioHardwareBadObjectError;
}

static OSStatus FTU_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 action, void *info) {
    (void)d; (void)action; (void)info;
    if (id != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    ftu_dev *dev = gDev;
    bool change = gPendingRate > 0 || gPendingUsbBufferMs || gPendingClock >= 0;
    // Stop a running stream, apply the changes, then restart it, so a rate or USB buffer change
    // works while apps are playing. The HAL re-reads latency/safety offsets afterwards.
    bool restart = change && dev && ftu_stream_running(dev);
    if (restart) ftu_stream_stop(dev);
    bool clockChanged = false;
    if (gPendingClock >= 0) {
        clockChanged = (UInt32)gPendingClock != gClock;
        gClock = (UInt32)gPendingClock;
        gPendingClock = -1;
        if (gClock == FTU_CLOCK_SPDIF) {
            if (dev && !ftu_stream_running(dev)) ArmSpdif(dev);
            Float64 r = SpdifRate();
            if (r != gSampleRate) gPendingRate = r;
        } else if (dev && gPendingRate <= 0) {
            int r = ftu_select_clock(dev, FTU_CLOCK_INTERNAL, (uint32_t)gSampleRate);   // back from following the input
            if (r) LOG("FTUltra: set rate failed %{public}s", ftu_strerror(r));
        }
        LOG("FTUltra: clock source now %{public}s", gClock == FTU_CLOCK_SPDIF ? "S/PDIF" : "internal");
    }
    bool rateChanged = false;
    if (gPendingRate > 0) {
        rateChanged = gPendingRate != gSampleRate;
        gSampleRate = gPendingRate;
        gPendingRate = 0;
        UpdateTicksPerFrame();
        if (dev && gClock == FTU_CLOCK_INTERNAL) {
            int r = ftu_set_rate(dev, (uint32_t)gSampleRate);
            if (r) LOG("FTUltra: set rate failed %{public}s", ftu_strerror(r));
        }
        LOG("FTUltra: sample rate now %u", (unsigned)gSampleRate);
    }
    if (gPendingUsbBufferMs) {
        gUsbBufferMs = gPendingUsbBufferMs;
        gPendingUsbBufferMs = 0;
        LOG("FTUltra: USB buffer now %u ms", gUsbBufferMs);
    }
    if (restart && gIOClients > 0) StartStreamLocked(dev);
    UpdateIdleStreamLocked(dev);                              // the idle stream (S/PDIF clock) restarts here
    if (change) gTimeStampSeed++;
    pthread_mutex_unlock(&gLock);
    // A rate change the driver started itself (following the S/PDIF input) must be announced:
    // the HAL otherwise keeps running its clients at the old rate and the output goes silent.
    if (clockChanged || rateChanged) NotifyClock(true);
    return 0;
}
static OSStatus FTU_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *i) {
    (void)d; (void)id; (void)a; (void)i;
    pthread_mutex_lock(&gLock); gPendingRate = 0; gPendingUsbBufferMs = 0; gPendingClock = -1; pthread_mutex_unlock(&gLock);
    return 0;
}

// ---------------------------------------------------------------------------
// properties

static AudioStreamBasicDescription StreamFormat(Float64 rate) {
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = f.mBytesPerFrame = sizeof(Float32) * FTU_CHANNELS;
    f.mFramesPerPacket = 1;
    f.mChannelsPerFrame = FTU_CHANNELS;
    f.mBitsPerChannel = 32;
    return f;
}

// Custom device property: USB buffer in ms, as a CFNumber (custom properties must be CF types).
// Selector 'fusb', global scope. Read/write with ftu-ctl or any Core Audio client.
#define kFTUPropertyUsbBufferMs 'fusb'
// Custom device property: whole mixer state as a dictionary (see ftu_mixer_state.h). Setting
// accepts a partial dictionary, e.g. { matrix_point = (out, src, value) } for one fader.
#define kFTUPropertyMixer 'fmix'
// Custom device property (read-only): 16 peak levels (linear 0..1) since the last read; reading resets.
#define kFTUPropertyMeters 'fmtr'
// Custom device property: 1 if outs 1/2 follow the system volume, 0 if they ignore it (CFNumber).
#define kFTUPropertySysVolume 'fsvo'
// Custom device property: firmware version as a CFString, e.g. "1.5.1" (read only).
#define kFTUPropertyFirmware 'ffwv'

// 'fclk' (read/write): clock source as a CFNumber, 0 = internal, 1 = S/PDIF. The standard clock
// source selector (object 9) does the same for Audio MIDI Setup.
// 'fcls' (read-only): S/PDIF input state, { locked = bool, rate = Hz }.

// Custom plug-in property: seconds the driver keeps the USB device released (0 = take it back now).
#define kFTUPropertyRelease 'frel'
#define kFTUReleaseMaxSec   3600

static int IsStream(AudioObjectID id) { return id == kObjectID_StreamIn || id == kObjectID_StreamOut; }

static Boolean FTU_HasProperty(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a) {
    UInt32 size;
    return FTU_GetPropertyDataSize(drv, id, pid, a, 0, NULL, &size) == 0;
}

static OSStatus FTU_IsPropertySettable(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out) {
    if (!FTU_HasProperty(drv, id, pid, a)) return kAudioHardwareUnknownPropertyError;
    *out = (id == kObjectID_PlugIn && a->mSelector == kFTUPropertyRelease) ||
           (id == kObjectID_Device && (a->mSelector == kAudioDevicePropertyNominalSampleRate ||
                                       a->mSelector == kFTUPropertyUsbBufferMs || a->mSelector == kFTUPropertyMixer ||
                                       a->mSelector == kFTUPropertySysVolume)) ||
           (IsStream(id) && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) ||
           (IsVolume(id) && (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           (IsMute(id) && a->mSelector == kAudioBooleanControlPropertyValue) ||
           (id == kObjectID_Device && a->mSelector == kFTUPropertyClock) ||
           (id == kObjectID_ClockSource && a->mSelector == kAudioSelectorControlPropertyCurrentItem);
    return 0;
}

// Computes size and (if out != NULL) data. Shared by GetPropertyDataSize/GetPropertyData.
static OSStatus Prop(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
                     UInt32 cap, UInt32 *outSize, void *out) {
    const bool present = atomic_load(&gDevicePresent);
#define RET_SCALAR(T, v) do { *outSize = sizeof(T); if (out) { if (cap < sizeof(T)) return kAudioHardwareBadPropertySizeError; *(T *)out = (v); } return 0; } while (0)
#define RET_STR(s) RET_SCALAR(CFStringRef, CFSTR(s))

    if (id == kObjectID_PlugIn) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: RET_SCALAR(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:     RET_SCALAR(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner:     RET_SCALAR(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: RET_STR("FTUltra open driver");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outSize = present ? sizeof(AudioObjectID) : 0;
            if (out && present) { if (cap < sizeof(AudioObjectID)) { *outSize = 0; return 0; } *(AudioObjectID *)out = kObjectID_Device; }
            return 0;
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID r = kAudioObjectUnknown;
            if (out && qsize == sizeof(CFStringRef) && present && CFEqual(*(CFStringRef *)qdata, CFSTR(kDeviceUID))) r = kObjectID_Device;
            RET_SCALAR(AudioObjectID, r);
        }
        case kAudioPlugInPropertyResourceBundle: RET_STR("");
        case kAudioObjectPropertyCustomPropertyInfoList: {
            static const AudioServerPlugInCustomPropertyInfo info[1] = {
                { kFTUPropertyRelease, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
            };
            *outSize = sizeof(info);
            if (out) {
                if (cap < sizeof(info)) { *outSize = 0; return 0; }
                memcpy(out, info, sizeof(info));
            }
            return 0;
        }
        case kFTUPropertyRelease: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                uint64_t until = atomic_load(&gReleaseUntilUs), now = NowUs();
                SInt32 left = until > now ? (SInt32)((until - now + 999999) / 1000000) : 0;
                *(CFPropertyListRef *)out = CFNumberCreate(NULL, kCFNumberSInt32Type, &left);   // caller releases
            }
            return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (id == kObjectID_Device) {
        if (!present) return kAudioHardwareBadObjectError;
        const bool in = a->mScope == kAudioObjectPropertyScopeInput, outScope = a->mScope == kAudioObjectPropertyScopeOutput;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: RET_SCALAR(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:     RET_SCALAR(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner:     RET_SCALAR(AudioObjectID, kObjectID_PlugIn);
        case kAudioObjectPropertyName:      RET_STR("Fast Track Ultra 8R");
        case kAudioObjectPropertyManufacturer: RET_STR("M-Audio");
        case kAudioObjectPropertyFirmwareVersion:     // standard property (the HAL does not pass it on)
        case kFTUPropertyFirmware: {                  // CFString, e.g. "1.5.1"
            *outSize = sizeof(CFStringRef);
            if (out) {
                if (cap < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                *(CFStringRef *)out = CFStringCreateWithCString(NULL, gFirmware, kCFStringEncodingUTF8);   // caller releases
            }
            return 0;
        }
        case kAudioDevicePropertyDeviceUID: RET_STR(kDeviceUID);
        case kAudioDevicePropertyModelUID:  RET_STR(kModelUID);
        case kAudioDevicePropertyTransportType: RET_SCALAR(UInt32, kAudioDeviceTransportTypeUSB);
        case kAudioDevicePropertyClockDomain: RET_SCALAR(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: RET_SCALAR(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: RET_SCALAR(UInt32, gIOClients > 0);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: RET_SCALAR(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: RET_SCALAR(UInt32, 1);
        case kAudioDevicePropertyIsHidden: RET_SCALAR(UInt32, 0);
        case kAudioDevicePropertyLatency:   // split of the measured round trip, see ftu_roundtrip_frames
            RET_SCALAR(UInt32, in ? ftu_input_latency_frames((uint32_t)gSampleRate) : ftu_output_latency_frames((uint32_t)gSampleRate));
        case kAudioDevicePropertySafetyOffset: {
            uint32_t base = ftu_safety_offset_frames((uint32_t)gSampleRate);
            RET_SCALAR(UInt32, in ? base + InputChunkFrames() : base + OutputQueueFrames());
        }
        case kAudioDevicePropertyZeroTimeStampPeriod: RET_SCALAR(UInt32, kZTSPeriod);
        case kAudioDevicePropertyNominalSampleRate: RET_SCALAR(Float64, gSampleRate);
        case kAudioDevicePropertyRelatedDevices: RET_SCALAR(AudioObjectID, kObjectID_Device);
        case kAudioObjectPropertyControlList: {
            static const AudioObjectID ids[5] = { kObjectID_VolumeOut1, kObjectID_VolumeOut2, kObjectID_MuteOut1, kObjectID_MuteOut2,
                                                  kObjectID_ClockSource };
            UInt32 n = 5;
            *outSize = n * sizeof(AudioObjectID);
            if (out) { UInt32 m = cap / sizeof(AudioObjectID); if (m < n) n = m; memcpy(out, ids, n * sizeof(AudioObjectID)); *outSize = n * sizeof(AudioObjectID); }
            return 0;
        }
        case kAudioObjectPropertyCustomPropertyInfoList: {
            static const AudioServerPlugInCustomPropertyInfo info[7] = {
                { kFTUPropertyUsbBufferMs, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
                { kFTUPropertyMixer, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
                { kFTUPropertyMeters, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
                { kFTUPropertyClock, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
                { kFTUPropertyClockStatus, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
                { kFTUPropertySysVolume, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone },
                { kFTUPropertyFirmware, kAudioServerPlugInCustomPropertyDataTypeCFString, kAudioServerPlugInCustomPropertyDataTypeNone },
            };
            *outSize = sizeof(info);
            if (out) {
                UInt32 n = cap / sizeof(info[0]); if (n > 7) n = 7;
                memcpy(out, info, n * sizeof(info[0]));
                *outSize = n * sizeof(info[0]);
            }
            return 0;
        }
        case kFTUPropertyMeters: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                CFNumberRef n[16];
                for (int i = 0; i < 16; i++) {
                    uint32_t b = atomic_exchange_explicit(&gPeak[i], 0, memory_order_relaxed);
                    float v; memcpy(&v, &b, 4);
                    n[i] = CFNumberCreate(NULL, kCFNumberFloatType, &v);
                }
                *(CFPropertyListRef *)out = CFArrayCreate(NULL, (const void **)n, 16, &kCFTypeArrayCallBacks);   // caller releases
                for (int i = 0; i < 16; i++) CFRelease(n[i]);
            }
            return 0;
        }
        case kFTUPropertyMixer: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                pthread_mutex_lock(&gMixLock);
                *(CFPropertyListRef *)out = ftu_mix_copy_plist(&gMix);   // caller releases
                pthread_mutex_unlock(&gMixLock);
            }
            return 0;
        }
        case kFTUPropertySysVolume: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                SInt32 v = atomic_load(&gVolEnabled) ? 1 : 0;
                *(CFPropertyListRef *)out = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);   // caller releases
            }
            return 0;
        }
        case kFTUPropertyClock: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                pthread_mutex_lock(&gLock);
                SInt32 c = gPendingClock >= 0 ? gPendingClock : (SInt32)gClock;
                pthread_mutex_unlock(&gLock);
                *(CFPropertyListRef *)out = CFNumberCreate(NULL, kCFNumberSInt32Type, &c);   // caller releases
            }
            return 0;
        }
        case kFTUPropertyClockStatus: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                SInt32 r = (SInt32)atomic_load(&gExtRate);
                CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &r);
                const void *k[2] = { CFSTR("locked"), CFSTR("rate") };
                const void *v[2] = { atomic_load(&gExtLocked) ? kCFBooleanTrue : kCFBooleanFalse, n };
                *(CFPropertyListRef *)out = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFRelease(n);
            }
            return 0;
        }
        case kFTUPropertyUsbBufferMs: {
            *outSize = sizeof(CFPropertyListRef);
            if (out) {
                if (cap < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                SInt32 ms = (SInt32)(gPendingUsbBufferMs ? gPendingUsbBufferMs : gUsbBufferMs);
                *(CFPropertyListRef *)out = CFNumberCreate(NULL, kCFNumberSInt32Type, &ms);   // caller releases
            }
            return 0;
        }
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            Float64 rates[kNumRates]; UInt32 nr = RateList(rates);
            *outSize = (UInt32)(nr * sizeof(AudioValueRange));
            if (out) {
                UInt32 n = cap / sizeof(AudioValueRange); if (n > nr) n = nr;
                for (UInt32 i = 0; i < n; i++) ((AudioValueRange *)out)[i] = (AudioValueRange){ rates[i], rates[i] };
                *outSize = n * sizeof(AudioValueRange);
            }
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            AudioObjectID ids[7]; UInt32 n = 0;
            if (!outScope) ids[n++] = kObjectID_StreamIn;    // global or input scope
            if (!in) ids[n++] = kObjectID_StreamOut;         // global or output scope
            if (a->mSelector == kAudioObjectPropertyOwnedObjects && !in) {
                ids[n++] = kObjectID_VolumeOut1; ids[n++] = kObjectID_VolumeOut2;
                ids[n++] = kObjectID_MuteOut1;   ids[n++] = kObjectID_MuteOut2;
            }
            if (a->mSelector == kAudioObjectPropertyOwnedObjects && !in && !outScope) ids[n++] = kObjectID_ClockSource;
            *outSize = n * sizeof(AudioObjectID);
            if (out) { UInt32 m = cap / sizeof(AudioObjectID); if (m < n) n = m; memcpy(out, ids, n * sizeof(AudioObjectID)); *outSize = n * sizeof(AudioObjectID); }
            return 0;
        }
        case kAudioObjectPropertyElementName: {   // channel names; 7/8 double as S/PDIF
            if (!in && !outScope) return kAudioHardwareUnknownPropertyError;
            UInt32 e = a->mElement;
            if (e < 1 || e > FTU_CHANNELS) return kAudioHardwareUnknownPropertyError;
            *outSize = sizeof(CFStringRef);
            if (out) {
                if (cap < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                const char *dir = in ? "Input" : "Output";
                *(CFStringRef *)out = e >= 7
                    ? CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %u / S/PDIF %s"), dir, (unsigned)e, e == 7 ? "L" : "R")
                    : CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %u"), dir, (unsigned)e);   // caller releases
            }
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            *outSize = 2 * sizeof(UInt32);
            if (out) { if (cap < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError; ((UInt32 *)out)[0] = 1; ((UInt32 *)out)[1] = 2; }
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            UInt32 sz = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + FTU_CHANNELS * sizeof(AudioChannelDescription));
            *outSize = sz;
            if (out) {
                if (cap < sz) return kAudioHardwareBadPropertySizeError;
                AudioChannelLayout *l = out; memset(l, 0, sz);
                l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                l->mNumberChannelDescriptions = FTU_CHANNELS;
                for (UInt32 i = 0; i < FTU_CHANNELS; i++) l->mChannelDescriptions[i].mChannelLabel = kAudioChannelLabel_Discrete_0 + i;
            }
            return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (IsStream(id)) {
        if (!present) return kAudioHardwareBadObjectError;
        const bool isIn = id == kObjectID_StreamIn;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: RET_SCALAR(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:     RET_SCALAR(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:     RET_SCALAR(AudioObjectID, kObjectID_Device);
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return 0;
        case kAudioObjectPropertyName: if (isIn) RET_STR("Inputs 1-8"); else RET_STR("Outputs 1-8");
        case kAudioStreamPropertyIsActive: RET_SCALAR(UInt32, 1);
        case kAudioStreamPropertyDirection: RET_SCALAR(UInt32, isIn ? 1 : 0);
        case kAudioStreamPropertyTerminalType: RET_SCALAR(UInt32, isIn ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeLine);
        case kAudioStreamPropertyStartingChannel: RET_SCALAR(UInt32, 1);
        case kAudioStreamPropertyLatency: RET_SCALAR(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: RET_SCALAR(AudioStreamBasicDescription, StreamFormat(gSampleRate));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            Float64 rates[kNumRates]; UInt32 nr = RateList(rates);
            *outSize = (UInt32)(nr * sizeof(AudioStreamRangedDescription));
            if (out) {
                UInt32 n = cap / sizeof(AudioStreamRangedDescription); if (n > nr) n = nr;
                for (UInt32 i = 0; i < n; i++) {
                    AudioStreamRangedDescription *r = &((AudioStreamRangedDescription *)out)[i];
                    r->mFormat = StreamFormat(rates[i]);
                    r->mSampleRateRange = (AudioValueRange){ rates[i], rates[i] };
                }
                *outSize = n * sizeof(AudioStreamRangedDescription);
            }
            return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }
    if (IsVolume(id) || IsMute(id)) {
        if (!present) return kAudioHardwareBadObjectError;
        const int ch = ControlChannel(id);
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: RET_SCALAR(AudioClassID, IsVolume(id) ? kAudioLevelControlClassID : kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:     RET_SCALAR(AudioClassID, IsVolume(id) ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner:     RET_SCALAR(AudioObjectID, kObjectID_Device);
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return 0;
        case kAudioControlPropertyScope:    RET_SCALAR(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:  RET_SCALAR(AudioObjectPropertyElement, (AudioObjectPropertyElement)(ch + 1));
        }
        if (IsMute(id)) {
            if (a->mSelector == kAudioBooleanControlPropertyValue) RET_SCALAR(UInt32, atomic_load(&gVolMute[ch]) ? 1 : 0);
            return kAudioHardwareUnknownPropertyError;
        }
        switch (a->mSelector) {
        case kAudioLevelControlPropertyScalarValue:  RET_SCALAR(Float32, VolLoad(ch));
        case kAudioLevelControlPropertyDecibelValue: RET_SCALAR(Float32, ScalarToDB(VolLoad(ch)));
        case kAudioLevelControlPropertyDecibelRange: RET_SCALAR(AudioValueRange, ((AudioValueRange){ kVolMinDB, 0.0 }));
        // The conversions read the value to convert from the output buffer.
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            *outSize = sizeof(Float32);
            if (out) { if (cap < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
                       Float32 v = *(Float32 *)out; *(Float32 *)out = ScalarToDB(v < 0 ? 0 : v > 1 ? 1 : v); }
            return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *outSize = sizeof(Float32);
            if (out) { if (cap < sizeof(Float32)) return kAudioHardwareBadPropertySizeError; *(Float32 *)out = DBToScalar(*(Float32 *)out); }
            return 0;
        }
        return kAudioHardwareUnknownPropertyError;
    }
    if (id == kObjectID_ClockSource) {
        if (!present) return kAudioHardwareBadObjectError;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: RET_SCALAR(AudioClassID, kAudioSelectorControlClassID);
        case kAudioObjectPropertyClass:     RET_SCALAR(AudioClassID, kAudioClockSourceControlClassID);
        case kAudioObjectPropertyOwner:     RET_SCALAR(AudioObjectID, kObjectID_Device);
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return 0;
        case kAudioObjectPropertyName:      RET_STR("Clock Source");
        case kAudioControlPropertyScope:    RET_SCALAR(AudioObjectPropertyScope, kAudioObjectPropertyScopeGlobal);
        case kAudioControlPropertyElement:  RET_SCALAR(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioSelectorControlPropertyCurrentItem: {
            pthread_mutex_lock(&gLock);
            UInt32 c = gPendingClock >= 0 ? (UInt32)gPendingClock : gClock;
            pthread_mutex_unlock(&gLock);
            RET_SCALAR(UInt32, kClockItems[c]);
        }
        case kAudioSelectorControlPropertyAvailableItems:
            *outSize = sizeof(kClockItems);
            if (out) { UInt32 n = cap / sizeof(UInt32); if (n > 2) n = 2; memcpy(out, kClockItems, n * sizeof(UInt32)); *outSize = n * sizeof(UInt32); }
            return 0;
        case kAudioSelectorControlPropertyItemName:
        case kAudioSelectorControlPropertyItemKind: {
            if (out && (qsize < sizeof(UInt32) || !qdata)) return kAudioHardwareIllegalOperationError;
            UInt32 item = out ? *(const UInt32 *)qdata : kClockItems[0];
            if (item != kClockItems[0] && item != kClockItems[1]) return kAudioHardwareIllegalOperationError;
            if (a->mSelector == kAudioSelectorControlPropertyItemKind) RET_SCALAR(UInt32, item == kClockItems[0] ? kAudioClockSourceItemKindInternal : 0);
            if (item == kClockItems[0]) RET_STR("Internal");
            RET_STR("S/PDIF");
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }
    return kAudioHardwareBadObjectError;
#undef RET_SCALAR
#undef RET_STR
}

static OSStatus FTU_GetPropertyDataSize(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a,
                                        UInt32 qs, const void *qd, UInt32 *outSize) {
    (void)drv; (void)pid;
    return Prop(id, a, qs, qd, 0, outSize, NULL);
}

static OSStatus FTU_GetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *qd, UInt32 inSize, UInt32 *outSize, void *out) {
    (void)drv; (void)pid;
    return Prop(id, a, qs, qd, inSize, outSize, out);
}

static OSStatus RequestRate(Float64 rate) {
    if (!RateSupported(rate)) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&gLock);
    bool same = rate == gSampleRate;
    if (!same && gClock == FTU_CLOCK_SPDIF) { pthread_mutex_unlock(&gLock); return kAudioHardwareIllegalOperationError; }   // the input sets it
    if (!same) gPendingRate = rate;
    pthread_mutex_unlock(&gLock);
    if (!same) {
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &rate);
        gHost->WriteToStorage(gHost, kRateKey, n); CFRelease(n);
        gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, 0, NULL);
    }
    return 0;
}

static OSStatus RequestClock(UInt32 c) {
    if (c != FTU_CLOCK_INTERNAL && c != FTU_CLOCK_SPDIF) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&gLock);
    bool same = gPendingClock >= 0 ? (UInt32)gPendingClock == c : gClock == c;
    if (!same) gPendingClock = (int)c;
    pthread_mutex_unlock(&gLock);
    if (!same) {
        SInt32 save = (SInt32)c; CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &save);
        gHost->WriteToStorage(gHost, kClockKey, n); CFRelease(n);
        gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, 2, NULL);
    }
    return 0;
}

static OSStatus FTU_SetPropertyData(AudioServerPlugInDriverRef drv, AudioObjectID id, pid_t pid, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *qd, UInt32 inSize, const void *data) {
    (void)drv; (void)pid; (void)qs; (void)qd;
    if (id == kObjectID_PlugIn && a->mSelector == kFTUPropertyRelease) {
        if (inSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
        CFPropertyListRef v = *(const CFPropertyListRef *)data;
        SInt32 sec = 0;
        if (!v || CFGetTypeID(v) != CFNumberGetTypeID() || !CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &sec))
            return kAudioHardwareIllegalOperationError;
        if (sec < 0) sec = 0;
        if (sec > kFTUReleaseMaxSec) sec = kFTUReleaseMaxSec;
        atomic_store(&gReleaseUntilUs, sec ? NowUs() + (uint64_t)sec * 1000000u : 0);
        LOG("FTUltra: USB release lease %d s", (int)sec);
        return 0;
    }
    if (id == kObjectID_Device && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return RequestRate(*(const Float64 *)data);
    }
    if (id == kObjectID_Device && a->mSelector == kFTUPropertySysVolume) {
        if (inSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
        CFPropertyListRef v = *(const CFPropertyListRef *)data;
        SInt32 e = 0;
        if (!v || CFGetTypeID(v) != CFNumberGetTypeID() || !CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &e))
            return kAudioHardwareIllegalOperationError;
        if (atomic_exchange(&gVolEnabled, e != 0) != (e != 0)) {
            LOG("FTUltra: system volume on outs 1/2 %{public}s", e ? "applies" : "ignored");
            SInt32 save = e != 0;
            CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &save);
            gHost->WriteToStorage(gHost, kVolEnabledKey, n); CFRelease(n);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                AudioObjectPropertyAddress ch = { kFTUPropertySysVolume, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                gHost->PropertiesChanged(gHost, kObjectID_Device, 1, &ch);
            });
        }
        return 0;
    }
    if (id == kObjectID_Device && a->mSelector == kFTUPropertyClock) {
        if (inSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
        CFPropertyListRef v = *(const CFPropertyListRef *)data;
        SInt32 c = 0;
        if (!v || CFGetTypeID(v) != CFNumberGetTypeID() || !CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &c) || c < 0)
            return kAudioHardwareIllegalOperationError;
        return RequestClock((UInt32)c);
    }
    if (id == kObjectID_ClockSource && a->mSelector == kAudioSelectorControlPropertyCurrentItem) {
        if (inSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        UInt32 item = *(const UInt32 *)data;
        if (item == kClockItems[0]) return RequestClock(FTU_CLOCK_INTERNAL);
        if (item == kClockItems[1]) return RequestClock(FTU_CLOCK_SPDIF);
        return kAudioHardwareIllegalOperationError;
    }
    if (id == kObjectID_Device && a->mSelector == kFTUPropertyMixer) {
        if (inSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
        CFPropertyListRef v = *(const CFPropertyListRef *)data;
        // Only update the cache here; the mixer thread does the (slow) USB requests.
        pthread_mutex_lock(&gMixLock);
        ftu_mix next = gMix;
        int n = ftu_mix_merge_plist(&next, v);
        if (n > 0) { gMix = next; gMixWake = true; pthread_cond_signal(&gMixCond); }
        pthread_mutex_unlock(&gMixLock);
        if (n < 0) return kAudioHardwareIllegalOperationError;
        if (n > 0) {
            atomic_store(&gMixDirty, true);
            // Tell other clients, but not from inside this call.
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                AudioObjectPropertyAddress ch = { kFTUPropertyMixer, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
                gHost->PropertiesChanged(gHost, kObjectID_Device, 1, &ch);
            });
        }
        return 0;
    }
    if (id == kObjectID_Device && a->mSelector == kFTUPropertyUsbBufferMs) {
        if (inSize < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
        CFPropertyListRef v = *(const CFPropertyListRef *)data;
        SInt32 ms = 0;
        if (!v || CFGetTypeID(v) != CFNumberGetTypeID() || !CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &ms))
            return kAudioHardwareIllegalOperationError;
        if (ms < (SInt32)kUsbBufferMin || ms > (SInt32)kUsbBufferMax) return kAudioHardwareIllegalOperationError;
        pthread_mutex_lock(&gLock);
        bool same = (UInt32)ms == gUsbBufferMs;
        if (!same) gPendingUsbBufferMs = (UInt32)ms;
        pthread_mutex_unlock(&gLock);
        if (!same) {
            SInt32 save = ms; CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &save);
            gHost->WriteToStorage(gHost, kUsbBufferKey, n); CFRelease(n);
            gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, 1, NULL);
        }
        return 0;
    }
    if ((IsVolume(id) && (a->mSelector == kAudioLevelControlPropertyScalarValue || a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
        (IsMute(id) && a->mSelector == kAudioBooleanControlPropertyValue)) {
        const int ch = ControlChannel(id);
        AudioObjectPropertyAddress ch1[2] = {
            { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain } };
        UInt32 nAddr = 2;
        bool changed;
        if (IsMute(id)) {
            if (inSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            bool m = *(const UInt32 *)data != 0;
            changed = atomic_exchange(&gVolMute[ch], m) != m;
            ch1[0].mSelector = kAudioBooleanControlPropertyValue; nAddr = 1;
        } else {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            Float32 v = *(const Float32 *)data;
            if (!(v == v)) return kAudioHardwareIllegalOperationError;   // NaN
            if (a->mSelector == kAudioLevelControlPropertyDecibelValue) v = DBToScalar(v);
            v = v < 0 ? 0 : v > 1 ? 1 : v;
            changed = VolLoad(ch) != v;
            VolStore(ch, v);
        }
        if (changed) {
            atomic_store(&gVolDirty, true);
            AudioObjectPropertyAddress a0 = ch1[0], a1 = ch1[1];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                AudioObjectPropertyAddress addr[2] = { a0, a1 };
                gHost->PropertiesChanged(gHost, id, nAddr, addr);
            });
        }
        return 0;
    }
    if (IsStream(id) && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription *f = data;
        if (f->mChannelsPerFrame != FTU_CHANNELS || f->mFormatID != kAudioFormatLinearPCM) return kAudioDeviceUnsupportedFormatError;
        return RequestRate(f->mSampleRate);
    }
    return kAudioHardwareUnknownPropertyError;
}

// ---------------------------------------------------------------------------
// IO

static OSStatus FTU_StartIO(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client) {
    (void)drv; (void)client;
    if (id != kObjectID_Device) return kAudioHardwareBadObjectError;
    OSStatus st = 0;
    pthread_mutex_lock(&gLock);
    ftu_dev *dev = gDev;
    if (!dev) st = kAudioHardwareNotRunningError;
    else if (gIOClients == 0) {
        // The idle stream (S/PDIF clock) is restarted for the first app: its output position has
        // moved on from where the HAL's timeline puts the app's audio, which then went unheard.
        if (ftu_stream_running(dev)) ftu_stream_stop(dev);
        if (StartStreamLocked(dev)) st = kAudioHardwareUnspecifiedError;
        else { gIOClients = 1; gTimeStampSeed++; }
    } else gIOClients++;
    pthread_mutex_unlock(&gLock);
    return st;
}

static OSStatus FTU_StopIO(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client) {
    (void)drv; (void)client;
    if (id != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    ftu_dev *dev = gDev;
    if (gIOClients > 0 && --gIOClients == 0 && dev) {
        if (gClock == FTU_CLOCK_SPDIF) UpdateIdleStreamLocked(dev);   // keeps it running
        else ftu_stream_stop(dev);
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus FTU_GetZeroTimeStamp(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client,
                                     Float64 *outSample, UInt64 *outHost, UInt64 *outSeed) {
    (void)drv; (void)client;
    ftu_dev *dev = gDev;
    if (id != kObjectID_Device || !dev) return kAudioHardwareBadObjectError;
    uint64_t frames, host;
    ftu_get_anchor(dev, &frames, &host);
    uint64_t zero = (frames / kZTSPeriod) * kZTSPeriod;
    *outSample = (Float64)zero;
    *outHost = host - (uint64_t)((Float64)(frames - zero) * gHostTicksPerFrame);
    *outSeed = gTimeStampSeed;
    return 0;
}

static OSStatus FTU_WillDoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID id, UInt32 client, UInt32 op,
                                      Boolean *willDo, Boolean *inPlace) {
    (void)drv; (void)id; (void)client;
    *willDo = (op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationWriteMix);
    *inPlace = true;
    return 0;
}

static OSStatus FTU_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci) {
    (void)d; (void)id; (void)c; (void)op; (void)n; (void)ci; return 0;
}
static OSStatus FTU_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci) {
    (void)d; (void)id; (void)c; (void)op; (void)n; (void)ci; return 0;
}

// System volume on outputs 1/2, ramped over the buffer so changes don't click. IO thread only.
static void ApplyVolume(float *buf, UInt32 frames) {
    static float cur[2] = { -1.0f, -1.0f };
    for (int ch = 0; ch < 2; ch++) {
        float target = VolGain(ch), g = cur[ch] < 0 ? target : cur[ch];
        if (g == 1.0f && target == 1.0f) { cur[ch] = 1.0f; continue; }
        float step = frames ? (target - g) / (float)frames : 0.0f;
        for (UInt32 i = 0; i < frames; i++) { g += step; buf[(size_t)i * FTU_CHANNELS + ch] *= g; }
        cur[ch] = target;
    }
}

static OSStatus FTU_DoIOOperation(AudioServerPlugInDriverRef drv, AudioObjectID dev, AudioObjectID stream, UInt32 client,
                                  UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *main, void *secondary) {
    (void)drv; (void)client; (void)secondary;
    ftu_dev *d = gDev;
    if (dev != kObjectID_Device || !d) return kAudioHardwareBadObjectError;
    if (op == kAudioServerPlugInIOOperationReadInput && stream == kObjectID_StreamIn) {
        uint64_t t = (uint64_t)ci->mInputTime.mSampleTime;
        uint64_t have = ftu_capture_frames(d);
        if (t >= have || have - t > ftu_ring_frames(d)) {
            memset(main, 0, (size_t)frames * FTU_CHANNELS * sizeof(float));   // not captured yet / already overwritten
            atomic_fetch_add(&gInUnderruns, 1);
        } else if (t + frames > have) {                                       // partly there: keep what we have
            UInt32 ok = (UInt32)(have - t);
            ftu_capture_read(d, t, ok, main);
            memset((float *)main + (size_t)ok * FTU_CHANNELS, 0, (size_t)(frames - ok) * FTU_CHANNELS * sizeof(float));
            atomic_fetch_add(&gInUnderruns, 1);
        } else
            ftu_capture_read(d, t, frames, main);
    } else if (op == kAudioServerPlugInIOOperationWriteMix && stream == kObjectID_StreamOut) {
        uint64_t t = (uint64_t)ci->mOutputTime.mSampleTime;
        ApplyVolume(main, frames);
        PeakUpdate(8, main, frames);
        // Input meters come from the newest captured block, so they work whenever the stream runs
        // (e.g. the mixer app's silent output keep-alive), not only when an app records.
        static float meterBuf[1024 * FTU_CHANNELS];          // IO thread only
        uint64_t have = ftu_capture_frames(d);
        UInt32 n = frames < 1024 ? frames : 1024;
        if (have >= n) { ftu_capture_read(d, have - n, n, meterBuf); PeakUpdate(0, meterBuf, n); }
        // Frames the OUT path already sent are dropped: writing them would put them in ring slots
        // that are only played a whole ring later, as noise. The HAL output safety offset should
        // prevent this; the count and the smallest lead go to the log.
        uint64_t cur = ftu_playback_cursor(d);
        int64_t lead = (int64_t)t - (int64_t)cur;
        int l32 = lead < INT32_MIN ? INT32_MIN : lead > INT32_MAX ? INT32_MAX : (int)lead;
        int m = atomic_load(&gOutMinLead);
        while (l32 < m && !atomic_compare_exchange_weak(&gOutMinLead, &m, l32)) {}
        if (t >= cur) ftu_playback_write(d, t, frames, main);
        else if (t + frames > cur) {
            UInt32 skip = (UInt32)(cur - t);
            atomic_fetch_add(&gOutLateFrames, skip);
            ftu_playback_write(d, cur, frames - skip, (const float *)main + (size_t)skip * FTU_CHANNELS);
        } else atomic_fetch_add(&gOutLateFrames, frames);
    }
    return 0;
}
