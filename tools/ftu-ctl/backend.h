// ftu-ctl talks to the installed driver through a small backend interface, so the command
// layer (commands.c) is portable and unit tested with a mock. macOS: backend_coreaudio.c
// (Core Audio custom properties). A Windows backend would implement the same functions.
#pragma once
#include <stddef.h>
#include <stdio.h>
#include "ftu/mixer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char   name[128];
    char   firmware[16];           // e.g. "1.5.1", empty if the driver does not report it
    double sample_rate;
    int    usb_buffer_ms;          // -1 if the driver does not expose it
    int    running;                // IO running (some app is using the device)
    unsigned latency_out, safety_out, latency_in, safety_in;   // frames, as reported to apps
    int    clock;                  // 0 internal, 1 S/PDIF, -1 if the driver does not expose it
    int    spdif_locked;           // S/PDIF input has a valid signal
    int    spdif_rate;             // its rate in Hz
} ftuctl_info;

#define FTUCTL_USB_BUFFER_MIN 4
#define FTUCTL_USB_BUFFER_MAX 12

// All return 0 on success. On failure they return nonzero and write a message to err.
int  ftuctl_be_open(char *err, size_t n);
void ftuctl_be_close(void);
int  ftuctl_be_info(ftuctl_info *i, char *err, size_t n);
int  ftuctl_be_set_rate(double rate, char *err, size_t n);
int  ftuctl_be_set_usb_buffer(int ms, char *err, size_t n);
int  ftuctl_be_set_clock(int clock, char *err, size_t n);          // 0 internal, 1 S/PDIF
int  ftuctl_be_get_mix(ftu_mix *m, char *err, size_t n);
int  ftuctl_be_set_mix(const ftu_mix *m, char *err, size_t n);
int  ftuctl_be_get_meters(float peaks[16], char *err, size_t n);   // linear peaks since last read
void ftuctl_be_sleep_ms(int ms);

// Runs one ftu-ctl command line (argv[0] is the program name). Returns the process exit code.
int ftuctl_run(int argc, char **argv, FILE *out, FILE *err);

#ifdef __cplusplus
}
#endif
