// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable Synopsys DWC3 USB 2.0/3.x peripheral-mode engine for SM8750 Darwin 24.
#ifndef PAGANI_DWC3_CORE_H
#define PAGANI_DWC3_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Register offsets relative to DWC3 Core base (0x0a60c000) ----
// Note: 0x0a600000 + 0xc000 = 0x0a60c000, so global regs start at +0x100.
#define PAGANI_DWC3_GSBUSCFG0        0x100u
#define PAGANI_DWC3_GCTL             0x110u
#define PAGANI_DWC3_GEVTEN           0x114u
#define PAGANI_DWC3_GSTS             0x118u
#define PAGANI_DWC3_GSNPSID          0x120u
#define PAGANI_DWC3_GUCTL            0x12cu
#define PAGANI_DWC3_GHWPARAMS0       0x140u
#define PAGANI_DWC3_GHWPARAMS1       0x144u
#define PAGANI_DWC3_GHWPARAMS3       0x14cu

#define PAGANI_DWC3_GUSB2PHYCFG(n)   (0x200u + ((n) * 4u))
#define PAGANI_DWC3_GUSB3PIPECTL(n)  (0x2c0u + ((n) * 4u))

#define PAGANI_DWC3_GEVNTADRLO(n)    (0x400u + ((n) * 0x10u))
#define PAGANI_DWC3_GEVNTADRHI(n)    (0x404u + ((n) * 0x10u))
#define PAGANI_DWC3_GEVNTSIZ(n)      (0x408u + ((n) * 0x10u))
#define PAGANI_DWC3_GEVNTCOUNT(n)    (0x40cu + ((n) * 0x10u))

#define PAGANI_DWC3_DCFG             0x700u
#define PAGANI_DWC3_DCTL             0x704u
#define PAGANI_DWC3_DEVTEN           0x708u
#define PAGANI_DWC3_DSTS             0x70cu
#define PAGANI_DWC3_DGCMDPAR         0x710u
#define PAGANI_DWC3_DGCMD            0x714u
#define PAGANI_DWC3_DALEPENA         0x720u
#define PAGANI_DWC3_DEPCMDPAR2(n)    (0x800u + ((n) * 0x10u))
#define PAGANI_DWC3_DEPCMDPAR1(n)    (0x804u + ((n) * 0x10u))
#define PAGANI_DWC3_DEPCMDPAR0(n)    (0x808u + ((n) * 0x10u))
#define PAGANI_DWC3_DEPCMD(n)        (0x80cu + ((n) * 0x10u))

// ---- GEVNTSIZ / GEVNTCOUNT ----
#define PAGANI_DWC3_GEVNTSIZ_INTMASK (1u << 31)
#define PAGANI_DWC3_GEVNTCOUNT_MASK  0x0000fffcu

// ---- DCFG ----
#define PAGANI_DWC3_DCFG_SPEED_MASK  0x7u
#define PAGANI_DWC3_DCFG_HIGHSPEED   0u
#define PAGANI_DWC3_DCFG_FULLSPEED   1u
#define PAGANI_DWC3_DCFG_DEVADDR(a)  (((uint32_t)(a) & 0x7fu) << 3)
#define PAGANI_DWC3_DCFG_DEVADDR_MSK (0x7fu << 3)
#define PAGANI_DWC3_DCFG_NUMP(n)     (((uint32_t)(n) & 0x1fu) << 17)
#define PAGANI_DWC3_DCFG_NUMP_MSK    (0x1fu << 17)

// ---- DCTL ----
#define PAGANI_DWC3_DCTL_TSTCTL_SHFT 1u
#define PAGANI_DWC3_DCTL_TSTCTL_MSK  (0xfu << 1)
#define PAGANI_DWC3_DCTL_ULSTCHNG_SHFT 5u
#define PAGANI_DWC3_DCTL_ULSTCHNG_MSK  (0xfu << 5)
#define PAGANI_DWC3_DCTL_KEEP_CONN   (1u << 19)
#define PAGANI_DWC3_DCTL_CSFTRST     (1u << 30)
#define PAGANI_DWC3_DCTL_RUN_STOP    (1u << 31)

// ---- DEVTEN ----
#define PAGANI_DWC3_DEVTEN_DISCONN   (1u << 0)
#define PAGANI_DWC3_DEVTEN_USBRST    (1u << 1)
#define PAGANI_DWC3_DEVTEN_CONNECT   (1u << 2)
#define PAGANI_DWC3_DEVTEN_ULSTCNG   (1u << 3)

// ---- DSTS ----
#define PAGANI_DWC3_DSTS_SPEED_MASK  0x7u
#define PAGANI_DWC3_DSTS_HIGHSPEED   0u
#define PAGANI_DWC3_DSTS_FULLSPEED   1u
#define PAGANI_DWC3_DSTS_DEVCTRLHLT  (1u << 22)

// ---- DEPCMD ----
#define PAGANI_DWC3_DEPCMD_SETEPCONFIG       0x01u
#define PAGANI_DWC3_DEPCMD_SETTRANSFRESOURCE 0x02u
#define PAGANI_DWC3_DEPCMD_SETSTALL          0x04u
#define PAGANI_DWC3_DEPCMD_CLEARSTALL        0x05u
#define PAGANI_DWC3_DEPCMD_STARTTRANSFER     0x06u
#define PAGANI_DWC3_DEPCMD_UPDATETRANSFER    0x07u
#define PAGANI_DWC3_DEPCMD_ENDTRANSFER       0x08u
#define PAGANI_DWC3_DEPCMD_DEPSTARTCFG       0x09u

#define PAGANI_DWC3_DEPCMD_CMDIOC            (1u << 8)
#define PAGANI_DWC3_DEPCMD_CMDACT            (1u << 10)
#define PAGANI_DWC3_DEPCMD_HIPRI_FORCERM     (1u << 11)
#define PAGANI_DWC3_DEPCMD_STATUS(v)         (((v) >> 12) & 0xfu)
#define PAGANI_DWC3_DEPCMD_PARAM(v)          (((uint32_t)(v)) << 16)
#define PAGANI_DWC3_DEPCMD_GET_RSC_IDX(v)    (((v) >> 16) & 0x7fu)

// ---- DEPCFG parameter 0 / 1 ----
#define PAGANI_DWC3_DEPCFG_EP_TYPE(t)        (((uint32_t)(t) & 3u) << 1)
#define PAGANI_DWC3_DEPCFG_MPS(m)            (((uint32_t)(m) & 0x7ffu) << 3)
#define PAGANI_DWC3_DEPCFG_FIFO_NUM(f)       (((uint32_t)(f) & 0x1fu) << 17)
#define PAGANI_DWC3_DEPCFG_ACTION_INIT       (0u << 30)
#define PAGANI_DWC3_DEPCFG_ACTION_MODIFY     (2u << 30)

#define PAGANI_DWC3_DEPCFG_XFER_COMPLETE_EN  (1u << 8)
#define PAGANI_DWC3_DEPCFG_XFER_IN_PROG_EN   (1u << 9)
#define PAGANI_DWC3_DEPCFG_XFER_NOT_READY_EN (1u << 10)
#define PAGANI_DWC3_DEPCFG_EP_NUMBER(n)      (((uint32_t)(n) & 0x1fu) << 25)

// ---- TRB layout & flags ----
typedef struct {
    uint32_t bpl;
    uint32_t bph;
    uint32_t size;
    uint32_t ctrl;
} PaganiDwc3Trb;

#define PAGANI_DWC3_TRB_SIZE_MASK        0x00ffffffu
#define PAGANI_DWC3_TRB_STS(s)           (((s) >> 28) & 0xfu)
#define PAGANI_DWC3_TRB_HWO              (1u << 0)
#define PAGANI_DWC3_TRB_LST              (1u << 1)
#define PAGANI_DWC3_TRB_CHN              (1u << 2)
#define PAGANI_DWC3_TRB_CSP              (1u << 3)
#define PAGANI_DWC3_TRB_TRBCTL(t)        (((uint32_t)(t) & 0x3fu) << 4)
#define PAGANI_DWC3_TRB_ISP_IMI          (1u << 10)
#define PAGANI_DWC3_TRB_IOC              (1u << 11)

#define PAGANI_DWC3_TRBCTL_NORMAL        PAGANI_DWC3_TRB_TRBCTL(1u)
#define PAGANI_DWC3_TRBCTL_CTRL_SETUP    PAGANI_DWC3_TRB_TRBCTL(2u)
#define PAGANI_DWC3_TRBCTL_CTRL_STATUS2  PAGANI_DWC3_TRB_TRBCTL(3u)
#define PAGANI_DWC3_TRBCTL_CTRL_STATUS3  PAGANI_DWC3_TRB_TRBCTL(4u)
#define PAGANI_DWC3_TRBCTL_CTRL_DATA     PAGANI_DWC3_TRB_TRBCTL(5u)

// ---- Event decoding ----
#define PAGANI_DWC3_EVENT_TYPE_DEV       (1u << 0)
#define PAGANI_DWC3_DEPEVT_EPNUM(e)      (((e) >> 1) & 0x1fu)
#define PAGANI_DWC3_DEPEVT_TYPE(e)       (((e) >> 6) & 0xfu)
#define PAGANI_DWC3_DEPEVT_STATUS(e)     (((e) >> 12) & 0xfu)
#define PAGANI_DWC3_DEPEVT_XFERCOMPLETE  1u
#define PAGANI_DWC3_DEPEVT_XFERINPROG    2u
#define PAGANI_DWC3_DEPEVT_XFERNOTREADY  3u
#define PAGANI_DWC3_DEPEVT_EPCMDCMPLT    7u

#define PAGANI_DWC3_DEPEVT_STATUS_CTRL_DATA   1u
#define PAGANI_DWC3_DEPEVT_STATUS_CTRL_STATUS 2u

#define PAGANI_DWC3_DEVT_TYPE(e)         (((e) >> 8) & 0xfu)
#define PAGANI_DWC3_DEVT_INFO(e)         (((e) >> 16) & 0xfu)
#define PAGANI_DWC3_DEVT_DISCONN         0u
#define PAGANI_DWC3_DEVT_USBRST          1u
#define PAGANI_DWC3_DEVT_CONNECTDONE     2u
#define PAGANI_DWC3_DEVT_ULSTCHNG        3u

// ---- Apple IOUSBDeviceController speed enum (verified in 22H384 IOUSBDeviceFamily) ----
#define PAGANI_USB_SPEED_DISCONNECTED    (-1)
#define PAGANI_USB_SPEED_LOW             0
#define PAGANI_USB_SPEED_FULL            1
#define PAGANI_USB_SPEED_HIGH            2
#define PAGANI_USB_SPEED_SUPER           3

#define PAGANI_DWC3_MAX_PHYS_EPS         16u
#define PAGANI_DWC3_EVENT_RING_BYTES     4096u

typedef enum {
    PAGANI_EP0_SETUP = 0,
    PAGANI_EP0_DATA_IN = 1,
    PAGANI_EP0_DATA_OUT = 2,
    PAGANI_EP0_STATUS_2 = 3,
    PAGANI_EP0_STATUS_3 = 4,
} PaganiEp0Phase;

typedef struct {
    bool     enabled;
    bool     active;
    bool     stalled;
    uint8_t  type;
    uint8_t  xfer_rsc_idx;
    uint16_t mps;
    uint32_t requested_bytes;
    uint64_t trb_iova;
    PaganiDwc3Trb *trb_va;
} PaganiDwc3Endpoint;

typedef struct {
    void     *ctx;
    uint32_t (*read32)(void *ctx, uint32_t reg);
    void     (*write32)(void *ctx, uint32_t reg, uint32_t val);
    void     (*delay_us)(void *ctx, uint32_t us);
    void     (*cache_clean)(void *ctx, const void *va, size_t bytes);
    void     (*cache_invalidate)(void *ctx, void *va, size_t bytes);
    void     (*on_disconnect)(void *ctx);
    void     (*on_reset)(void *ctx);
    void     (*on_connect_done)(void *ctx, int speed);
    void     (*on_suspend)(void *ctx);
    void     (*on_setup)(void *ctx, const uint8_t setup_packet[8]);
    void     (*on_transfer_complete)(void *ctx, uint8_t ep_addr, int status, uint32_t actual_bytes);
} PaganiDwc3Ops;

typedef struct {
    PaganiDwc3Ops ops;
    uint32_t  gsnpsid;
    uint32_t *event_ring_va;
    uint64_t  event_ring_iova;
    uint32_t  event_ring_bytes;
    uint32_t  event_offset;

    uint8_t  *setup_buf_va;
    uint64_t  setup_buf_iova;

    bool      initialized;
    bool      on_bus;
    bool      config_started;
    bool      setup_expects_in;
    bool      setup_has_data;
    uint16_t  setup_wlength;
    PaganiEp0Phase ep0_phase;
    int       speed;
    uint8_t   device_address;
    uint32_t  events_processed;

    PaganiDwc3Endpoint eps[PAGANI_DWC3_MAX_PHYS_EPS];
} PaganiDwc3;

static inline uint8_t pagani_dwc3_addr_to_phys(uint8_t ep_addr) {
    uint8_t num = ep_addr & 0x0fu;
    uint8_t dir = (ep_addr & 0x80u) ? 1u : 0u;
    return (uint8_t)((num << 1) | dir);
}

static inline uint8_t pagani_dwc3_phys_to_addr(uint8_t phys) {
    uint8_t num = (uint8_t)(phys >> 1);
    return (phys & 1u) ? (uint8_t)(num | 0x80u) : num;
}

int  pagani_dwc3_init(PaganiDwc3 *dwc, const PaganiDwc3Ops *ops,
                      uint32_t *event_ring_va, uint64_t event_ring_iova, uint32_t event_ring_bytes,
                      uint8_t *setup_buf_va, uint64_t setup_buf_iova,
                      PaganiDwc3Trb *trb_pool_va, uint64_t trb_pool_iova);
int  pagani_dwc3_go_on_bus(PaganiDwc3 *dwc, bool on);
int  pagani_dwc3_set_address(PaganiDwc3 *dwc, uint8_t address);
int  pagani_dwc3_prepare_configuration(PaganiDwc3 *dwc);
int  pagani_dwc3_activate_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr, uint8_t type, uint16_t mps, uint8_t interval);
int  pagani_dwc3_deactivate_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr);
int  pagani_dwc3_stall_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr, bool stall);
bool pagani_dwc3_is_endpoint_stalled(const PaganiDwc3 *dwc, uint8_t ep_addr);
int  pagani_dwc3_reset_data_toggle(PaganiDwc3 *dwc, uint8_t ep_addr);
int  pagani_dwc3_abort_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr);
int  pagani_dwc3_queue_transfer(PaganiDwc3 *dwc, uint8_t ep_addr, uint64_t data_iova, uint32_t length);
int  pagani_dwc3_start_ep0_status(PaganiDwc3 *dwc);
int  pagani_dwc3_set_test_mode(PaganiDwc3 *dwc, uint8_t mode);
int  pagani_dwc3_remote_wakeup(PaganiDwc3 *dwc);
uint32_t pagani_dwc3_poll_events(PaganiDwc3 *dwc);

#ifdef __cplusplus
}
#endif

#endif // PAGANI_DWC3_CORE_H
