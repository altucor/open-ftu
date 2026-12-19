// Shared preset library: the folder FTU Mixer.app and ftu-ctl both keep named presets in.
//   macOS    ~/Library/Application Support/open-ftu/Presets
//   Windows  %APPDATA%\open-ftu\Presets
//   other    $XDG_CONFIG_HOME/open-ftu/presets (or ~/.config/...)
// FTU_PRESET_DIR overrides it. Files are "<name>.ftupreset" in the ftu_mix_write_text format.
#pragma once
#include <stddef.h>
#include <stdio.h>

#define FTU_PRESET_EXT ".ftupreset"

// Writes the folder path to buf. Returns 0, or -1 if no home folder is known.
int ftu_preset_dir(char *buf, size_t n);
// Creates the folder (and its parents) if needed. Returns 0 or -1.
int ftu_preset_dir_create(void);
// A bare name (no path separator, no extension) is a library preset. Returns 1 if `arg` is one.
int ftu_preset_is_name(const char *arg);
// Full path of the library preset `name`. Returns 0 or -1.
int ftu_preset_path(const char *name, char *buf, size_t n);
// Prints the library's preset names, one per line, sorted. Returns the count, or -1.
int ftu_preset_list(FILE *out);
