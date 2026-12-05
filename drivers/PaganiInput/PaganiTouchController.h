// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
struct geni_spi;

// The PKX110 SPI owner provides these resources while its HID client has it open.
// The engine must be clocked, in mode 0 on CS0, with the S3910 powered and reset.
// On DMA-only hardware it owns the translated TX/RX buffers for the entire open.
class PaganiTouchController : public IOService {
    OSDeclareAbstractStructors(PaganiTouchController)
public:
    virtual geni_spi *touchEngine() = 0;
    virtual bool touchAttentionAsserted() = 0;
};
