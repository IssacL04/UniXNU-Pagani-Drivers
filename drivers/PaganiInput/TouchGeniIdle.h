// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <GeniSpi.h>

// SE_DMA_DEBUG_REG0's active bits and GENI_STATUS are documented in
// include/linux/soc/qcom/geni-se.h. The owner excludes new transfers during a drain.
enum { PaganiDmaDebug = 0xe40, PaganiDmaActive = 3, PaganiSecondaryActive = 1u << 12 };
static inline int pagani_spi_idle(const struct geni_spi *spi) {
    const struct geni_io *se = &spi->se;
    return !(se->rd(se->ctx, SE_GENI_STATUS) & (GENI_STATUS_M_ACTIVE | PaganiSecondaryActive)) &&
           !(se->rd(se->ctx, PaganiDmaDebug) & PaganiDmaActive);
}

static inline int pagani_spi_drained(const struct geni_spi *spi) {
    const struct geni_io *se = &spi->se;
    for (unsigned i = 0; i < 10000; ++i) {
        // GeniSpi resets both DMA state machines on a failed command.
        if (pagani_spi_idle(spi) && (!spi->snap_valid || !spi->use_dma ||
            ((se->rd(se->ctx, SE_DMA_TX_IRQ_STAT) & GENI_DMA_RESET_DONE) &&
             (se->rd(se->ctx, SE_DMA_RX_IRQ_STAT) & GENI_DMA_RESET_DONE)))) return 1;
        if (se->delay_us) se->delay_us(se->ctx, 10);
    }
    return 0;
}
#ifdef __cplusplus
}
#endif
