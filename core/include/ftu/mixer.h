// Hardware mixer model of the Fast Track Ultra 8R, independent of any OS or USB stack.
//
// The device mixer is an 8 x 16 gain matrix (8 outputs x [8 analog inputs + 8 DAW channels]) plus
// an FX (reverb/delay) DSP with per-source sends and per-output returns. ftu_mix caches every
// control; the functions here clamp values to the hardware range and turn a state (or the
// difference between two states) into the exact USB control writes, through a callback, so the
// same code serves every platform's driver and is unit tested without hardware.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "ftu/protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FTU_MIX_OUTS        8
#define FTU_MIX_SRCS        16   // 0..7 analog inputs, 8..15 DAW channels
#define FTU_MIX_FX_RETURNS  4    // Out 1..4 only; the hardware has no FX return on Out 5..8
#define FTU_FX_PROGRAMS     8
#define FTU_FX_LEVEL_MAX    127
#define FTU_FX_DURATION_MAX 0x7f00

typedef struct {
    int16_t matrix[FTU_MIX_OUTS][FTU_MIX_SRCS];   // 1/256 dB, FTU_DB_MUTE = mute
    int16_t fx_send[FTU_MIX_SRCS];                // per source, 1/256 dB
    int16_t fx_return[FTU_MIX_FX_RETURNS];        // per output 1..4, 1/256 dB
    int16_t fx_duration;                          // 0..0x7f00
    uint8_t fx_program;                           // 0..7, see ftu_fx_program_name
    uint8_t fx_volume;                            // 0..127
    uint8_t fx_feedback;                          // 0..127
} ftu_mix;

// One USB control write: SET_CUR to (unit, selector, channel) with a little-endian payload.
// Returns 0 or a backend error. Implemented by the platform (e.g. a thunk to ftu_ctl_set).
typedef int (*ftu_ctl_write_fn)(void *ctx, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len);

// Defaults: DAW n -> Out n at 0 dB, analog monitoring, FX sends and returns muted.
void ftu_mix_defaults(ftu_mix *m);

// Value clamping to what the hardware accepts.
int16_t ftu_mix_clamp_gain(int v);                 // mute .. 0 dB
int     ftu_mix_clamp_int(int v, int lo, int hi);

// Setters: clamp, store, and return 1 if the value changed (0 if not, -1 if an index is out of range).
// Indices are 0-based.
int ftu_mix_set_matrix(ftu_mix *m, int out, int src, int raw);
int ftu_mix_set_fx_send(ftu_mix *m, int src, int raw);
int ftu_mix_set_fx_return(ftu_mix *m, int out, int raw);
int ftu_mix_set_fx_program(ftu_mix *m, int v);
int ftu_mix_set_fx_volume(ftu_mix *m, int v);
int ftu_mix_set_fx_feedback(ftu_mix *m, int v);
int ftu_mix_set_fx_duration(ftu_mix *m, int v);

// Sends every control. Returns 0, or the first error (keeps going after an error).
int ftu_mix_apply_all(ftu_ctl_write_fn w, void *ctx, const ftu_mix *m);

// Sends every control where *want differs from *have (the last state sent), updating *have for
// each write that succeeded. A program change loads that program's preset parameters in the DSP,
// so volume, duration and feedback are always re-sent after one. Returns 0 or the first error.
int ftu_mix_send_diff(ftu_ctl_write_fn w, void *ctx, const ftu_mix *want, ftu_mix *have);

// Number of controls that differ between a and b.
int ftu_mix_count_diff(const ftu_mix *a, const ftu_mix *b);

const char *ftu_fx_program_name(int program);      // "Room 1" .. "Echo", or NULL
int         ftu_fx_program_from_name(const char *s); // case-insensitive name or number, -1 if unknown

// Source names: "in1".."in8" (analog) and "daw1".."daw8", or a plain number 1..16.
// Returns the 0-based source index, or -1.
int  ftu_mix_parse_source(const char *s);
void ftu_mix_source_name(int src, char *buf, size_t n);

// Gain text: a number in dB ("-6", "-3.5", "0") or "mute"/"-inf". Returns 0 and the raw value, or -1.
int  ftu_parse_gain(const char *s, int16_t *raw);
void ftu_format_gain(int16_t raw, char *buf, size_t n);   // "-6.0000" or "mute"

// Plain-text preset format (portable, diff friendly):
//   # open-ftu mixer preset v1
//   out1 = <16 gains: in1..in8 daw1..daw8>
//   ...
//   fx_send = <16 gains>
//   fx_return = <4 gains>
//   fx_program = 3
//   fx_volume = 100
//   fx_feedback = 64
//   fx_duration = 16384
// Missing keys keep their current value, so a preset can be partial.
// Lines starting with '#' are comments of any length. FTU Mixer.app stores its own layout (pan,
// stereo links, master section) in "#@ui" comment lines, so this tool and the app share presets.
int ftu_mix_write_text(const ftu_mix *m, FILE *f);
// Parses into *m. Returns 0, or the 1-based line number of the first error (*m is left untouched then).
int ftu_mix_read_text(ftu_mix *m, FILE *f);
int ftu_mix_parse_text(ftu_mix *m, const char *text);

#ifdef __cplusplus
}
#endif
