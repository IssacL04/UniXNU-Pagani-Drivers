// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "S3910.h"
#ifdef __cplusplus
extern "C" {
#endif
struct geni_spi;

// All calls are serialized by the owner, which retains the configured SPI engine
// and its DMA buffers until the last transfer completes.
struct s3910_geni {
    struct s3910 controller;
    struct geni_spi *spi;
    void *context;
    void (*sleep_ms)(unsigned);
    int (*submit)(void *, const uint8_t *, size_t);  // zero once HID accepted the report
    struct s3910_frame delivered, pending;
    unsigned read_errors;
    uint8_t has_pending;
};
int s3910_geni_start(struct s3910_geni *, struct geni_spi *, void *, void (*)(unsigned),
                     int (*)(void *, const uint8_t *, size_t));
// Service the active-low ATTN line. Pending reports are retried even with ATTN high.
int s3910_geni_poll(struct s3910_geni *, int attention);
// Drain a pending report before releasing delivered contacts. Retry if HID is busy.
int s3910_geni_release(struct s3910_geni *);
#ifdef __cplusplus
}
#endif
