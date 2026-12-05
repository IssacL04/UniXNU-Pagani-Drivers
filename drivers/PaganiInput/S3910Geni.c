// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "S3910Geni.h"
#include "TouchGeniIdle.h"
#include <string.h>

static int transfer(struct s3910_geni *link, const uint8_t *tx, uint8_t *rx, size_t length) {
    struct geni_spi *spi = link->spi;
    if (spi->use_dma && spi->snap_valid) {
        if (!pagani_spi_drained(spi)) return GENI_ERR_TIMEOUT;
        spi->snap_valid = 0;
    }
    return geni_spi_transfer(spi, tx, rx, length, 0);
}

static int read_bytes(void *ctx, uint8_t *bytes, size_t length) {
    struct s3910_geni *link = ctx;
    uint8_t dummy[S3910_PAYLOAD_MAX + 7];
    if (!bytes || !length) return GENI_ERR_PARAM;
    if (length > sizeof dummy) return -90;
    // The S3910 samples MOSI during reads. Clock ones for the entire CS assertion.
    memset(dummy, 0xff, length);
    return transfer(link, dummy, bytes, length);
}

static int write_bytes(void *ctx, const uint8_t *bytes, size_t length) {
    struct s3910_geni *link = ctx;
    if (!bytes || !length) return GENI_ERR_PARAM;
    if (length > S3910_PAYLOAD_MAX + 7) return -90;
    return transfer(link, bytes, 0, length);
}

static void wait_ms(void *ctx, unsigned ms) {
    ((struct s3910_geni *)ctx)->sleep_ms(ms);
}

int s3910_geni_start(struct s3910_geni *link, struct geni_spi *spi, void *context,
                     void (*sleep_ms)(unsigned), int (*submit)(void *, const uint8_t *, size_t)) {
    if (!link || !spi || !sleep_ms || !submit || !spi->se.rd || !spi->se.wr) return GENI_ERR_PARAM;
    if (spi->info.protocol != GENI_PROTO_SPI || spi->last_mode != 0 || spi->last_cs != 0 ||
        !spi->cur_speed_hz) return GENI_ERR_PROTO;
    if (spi->info.fifo_disabled && !spi->use_dma) return GENI_ERR_NOTSUP;
    if (spi->use_dma && (!spi->dma.tx_virt || !spi->dma.rx_virt || !spi->dma.tx_phys ||
                         !spi->dma.rx_phys || spi->dma.size < S3910_PAYLOAD_MAX + 7)) return GENI_ERR_PARAM;
    memset(link, 0, sizeof *link);
    link->spi = spi;
    link->context = context;
    link->sleep_ms = sleep_ms;
    link->submit = submit;
    link->controller.bus = (struct s3910_bus){link, read_bytes, write_bytes, wait_ms};
    return s3910_start(&link->controller);
}

static int deliver(struct s3910_geni *link) {
    if (!link->has_pending) return 0;
    uint8_t report[62];
    s3910_hid_report(&link->pending, &link->delivered, report);
    int rc = link->submit(link->context, report, sizeof report);
    if (!rc) {
        link->delivered = link->pending;
        link->has_pending = 0;
    }
    return rc;
}

int s3910_geni_release(struct s3910_geni *link) {
    int rc = deliver(link);
    if (rc) return rc;
    for (unsigned i = 0; i < S3910_CONTACTS; ++i) {
        if (link->delivered.contact[i].active) {
            memset(&link->pending, 0, sizeof link->pending);
            link->has_pending = 1;
            return deliver(link);
        }
    }
    return 0;
}

int s3910_geni_poll(struct s3910_geni *link, int attention) {
    if (link->has_pending) return deliver(link);
    if (!link->controller.ready) return s3910_geni_release(link);
    if (!attention) return 0;
    int rc = s3910_poll(&link->controller, &link->pending);
    if (rc < 0) {
        if (!link->controller.ready || ++link->read_errors >= 3) {
            link->controller.ready = 0;
            // A failed release remains queued for the following poll.
            s3910_geni_release(link);
        }
        return rc;
    }
    link->read_errors = 0;
    if (rc != 1) return 0;
    link->has_pending = 1;
    return deliver(link);
}
