// Backend-independent helpers built on ftu_ctl_set / ftu_ctl_get.
#include "ftu/usb.h"
#include "ftu/mixer.h"
#include "ftu/requests.h"

int ftu_ctl_write(void *dev, uint8_t unit, uint8_t sel, uint8_t ch, const void *data, uint16_t len) {
    return ftu_ctl_set((ftu_dev *)dev, unit, sel, ch, data, len);
}

int ftu_get_ext_clock(ftu_dev *d, ftu_ext_clock *c) {
    uint8_t b[FTU_MEM_STATUS_LEN];
    int r = ftu_get_mem_status(d, b);
    if (!r) *c = ftu_ext_clock_decode(b);
    return r;
}

int ftu_matrix_set(ftu_dev *d, int out, int in, int16_t raw) {
    uint8_t b[2];
    ftu_le16_encode(raw, b);
    return ftu_ctl_set(d, FTU_UNIT_MATRIX, (uint8_t)out, (uint8_t)in, b, 2);
}

int ftu_matrix_get(ftu_dev *d, int out, int in, int16_t *raw) {
    uint8_t b[2];
    int r = ftu_ctl_get(d, UAC_GET_CUR, FTU_UNIT_MATRIX, (uint8_t)out, (uint8_t)in, b, 2);
    if (!r) *raw = ftu_le16_decode(b);
    return r;
}

// DAW n -> Out n at 0 dB, direct monitoring and FX sends muted (FX program and returns untouched).
int ftu_mixer_init_default(ftu_dev *d) {
    ftu_mix m;
    ftu_mix_defaults(&m);
    for (int o = 0; o < FTU_MIX_OUTS; o++)
        for (int s = 0; s < FTU_MIX_SRCS; s++) {
            int r = ftu_matrix_set(d, o + 1, s + 1, m.matrix[o][s]);
            if (r) return r;
        }
    uint8_t b[2];
    ftu_le16_encode(FTU_DB_MUTE, b);
    for (int s = 0; s < FTU_MIX_SRCS; s++) {
        int r = ftu_ctl_set(d, FTU_UNIT_MATRIX, FTU_SEL_FX_SEND, (uint8_t)(s + 1), b, 2);
        if (r) return r;
    }
    return 0;
}
