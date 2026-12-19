#include "io.h"
#include <stdlib.h>
#include <string.h>

struct lb_io { const lb_io_ops *ops; void *impl; };

int lb_io_open(lb_io **io, const char *mode, int verbose, char *err, size_t n) {
    const lb_io_ops *ops = !strcmp(mode, "usb") ? &lb_io_usb_ops : !strcmp(mode, "driver") ? &lb_io_driver_ops : NULL;
    if (!ops) { snprintf(err, n, "unknown mode '%s' (driver or usb)", mode); return 1; }
    lb_io *x = calloc(1, sizeof(*x));
    x->ops = ops;
    if (ops->open(&x->impl, verbose, err, n)) { free(x); return 1; }
    *io = x;
    return 0;
}
int  lb_io_start(lb_io *io, uint32_t rate, lb_render_cb r, lb_capture_cb c, void *ctx, char *err, size_t n) { return io->ops->start(io->impl, rate, r, c, ctx, err, n); }
void lb_io_stop(lb_io *io) { io->ops->stop(io->impl); }
void lb_io_get_info(lb_io *io, lb_io_info *i) { io->ops->info(io->impl, i); }
void lb_io_print_stats(lb_io *io, FILE *f) { io->ops->stats(io->impl, f); }
void lb_io_close(lb_io *io) { if (io) { io->ops->close(io->impl); free(io); } }
