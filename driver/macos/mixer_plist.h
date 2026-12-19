// Property-list form of the mixer state (ftu/mixer.h), exchanged with the FTU Mixer app and
// ftu-ctl through the driver's 'fmix' custom property and persisted in plug-in storage.
// macOS only (CoreFoundation); the model itself lives in core/.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include "ftu/mixer.h"

#ifdef __cplusplus
extern "C" {
#endif

CFDictionaryRef ftu_mix_copy_plist(const ftu_mix *m);        // caller releases
// Merges a (possibly partial) dictionary into *m. Accepted keys: matrix (8 x 16), matrix_point
// [out 1..8, src 1..16, value], matrix_points [[out, src, value], ...], fx_send (16), fx_return (4),
// fx_program, fx_volume, fx_feedback, fx_duration. Values are clamped to the hardware range.
// Returns the number of controls changed, or -1 if the dictionary is malformed (*m is then untouched).
int ftu_mix_merge_plist(ftu_mix *m, CFPropertyListRef plist);

#ifdef __cplusplus
}
#endif
