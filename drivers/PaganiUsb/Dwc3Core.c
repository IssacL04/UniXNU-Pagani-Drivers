// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Dwc3Core.h"

#include <string.h>

static uint32_t dwc_rd(const PaganiDwc3 *dwc, uint32_t reg) {
    return dwc->ops.read32(dwc->ops.ctx, reg);
}

static void dwc_wr(const PaganiDwc3 *dwc, uint32_t reg, uint32_t val) {
    dwc->ops.write32(dwc->ops.ctx, reg, val);
}

static void dwc_delay(const PaganiDwc3 *dwc, uint32_t us) {
    if (dwc->ops.delay_us) {
        dwc->ops.delay_us(dwc->ops.ctx, us);
    }
}

static void dwc_clean(const PaganiDwc3 *dwc, const void *va, size_t bytes) {
    if (dwc->ops.cache_clean && va && bytes) {
        dwc->ops.cache_clean(dwc->ops.ctx, va, bytes);
    }
}

static void dwc_inval(const PaganiDwc3 *dwc, void *va, size_t bytes) {
    if (dwc->ops.cache_invalidate && va && bytes) {
        dwc->ops.cache_invalidate(dwc->ops.ctx, va, bytes);
    }
}

static int dwc_ep_cmd(PaganiDwc3 *dwc, uint8_t phys, uint32_t cmd,
                      uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *out_reg) {
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -1;
    }
    dwc_wr(dwc, PAGANI_DWC3_DEPCMDPAR0(phys), p0);
    dwc_wr(dwc, PAGANI_DWC3_DEPCMDPAR1(phys), p1);
    dwc_wr(dwc, PAGANI_DWC3_DEPCMDPAR2(phys), p2);
    dwc_wr(dwc, PAGANI_DWC3_DEPCMD(phys), cmd | PAGANI_DWC3_DEPCMD_CMDACT);
    for (uint32_t i = 0; i < 2000u; ++i) {
        uint32_t v = dwc_rd(dwc, PAGANI_DWC3_DEPCMD(phys));
        if (!(v & PAGANI_DWC3_DEPCMD_CMDACT)) {
            if (out_reg) {
                *out_reg = v;
            }
            return PAGANI_DWC3_DEPCMD_STATUS(v) == 0u ? 0 : -2;
        }
        dwc_delay(dwc, 1u);
    }
    return -3;
}

static int dwc_config_ep(PaganiDwc3 *dwc, uint8_t phys, uint8_t type, uint16_t mps,
                         uint32_t action, bool set_resource) {
    uint32_t p0 = PAGANI_DWC3_DEPCFG_EP_TYPE(type) | PAGANI_DWC3_DEPCFG_MPS(mps) | action;
    if (phys & 1u) {
        p0 |= PAGANI_DWC3_DEPCFG_FIFO_NUM(phys >> 1);
    }
    uint32_t p1 = PAGANI_DWC3_DEPCFG_EP_NUMBER(phys) | PAGANI_DWC3_DEPCFG_XFER_COMPLETE_EN;
    if (phys < 2u) {
        p1 |= PAGANI_DWC3_DEPCFG_XFER_NOT_READY_EN;
    }
    if (dwc_ep_cmd(dwc, phys, PAGANI_DWC3_DEPCMD_SETEPCONFIG, p0, p1, 0u, NULL) != 0) {
        return -1;
    }
    if (set_resource) {
        if (dwc_ep_cmd(dwc, phys, PAGANI_DWC3_DEPCMD_SETTRANSFRESOURCE, 1u, 0u, 0u, NULL) != 0) {
            return -1;
        }
    }
    PaganiDwc3Endpoint *ep = &dwc->eps[phys];
    ep->type = type;
    ep->mps = mps;
    ep->enabled = true;
    return 0;
}

static int dwc_submit_trb(PaganiDwc3 *dwc, uint8_t phys, uint64_t data_iova,
                          uint32_t length, uint32_t trbctl) {
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -1;
    }
    PaganiDwc3Endpoint *ep = &dwc->eps[phys];
    if (!ep->enabled || !ep->trb_va) {
        return -2;
    }
    PaganiDwc3Trb *trb = ep->trb_va;
    trb->bpl = (uint32_t)(data_iova & 0xffffffffu);
    trb->bph = (uint32_t)(data_iova >> 32);
    trb->size = length & PAGANI_DWC3_TRB_SIZE_MASK;
    trb->ctrl = trbctl | PAGANI_DWC3_TRB_LST | PAGANI_DWC3_TRB_IOC | PAGANI_DWC3_TRB_HWO;
    dwc_clean(dwc, trb, sizeof(*trb));

    uint32_t reg = 0u;
    uint32_t hi = (uint32_t)(ep->trb_iova >> 32);
    uint32_t lo = (uint32_t)(ep->trb_iova & 0xffffffffu);
    if (dwc_ep_cmd(dwc, phys, PAGANI_DWC3_DEPCMD_STARTTRANSFER, hi, lo, 0u, &reg) != 0) {
        return -3;
    }
    ep->xfer_rsc_idx = (uint8_t)PAGANI_DWC3_DEPCMD_GET_RSC_IDX(reg);
    ep->requested_bytes = length;
    ep->active = true;
    return 0;
}

static int dwc_end_transfer(PaganiDwc3 *dwc, uint8_t phys) {
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -1;
    }
    PaganiDwc3Endpoint *ep = &dwc->eps[phys];
    if (!ep->active) {
        return 0;
    }
    uint32_t cmd = PAGANI_DWC3_DEPCMD_ENDTRANSFER |
                   PAGANI_DWC3_DEPCMD_HIPRI_FORCERM |
                   PAGANI_DWC3_DEPCMD_CMDIOC |
                   PAGANI_DWC3_DEPCMD_PARAM(ep->xfer_rsc_idx);
    int rc = dwc_ep_cmd(dwc, phys, cmd, 0u, 0u, 0u, NULL);
    ep->active = false;
    ep->requested_bytes = 0u;
    return rc;
}

static int dwc_arm_setup(PaganiDwc3 *dwc) {
    dwc->ep0_phase = PAGANI_EP0_SETUP;
    dwc->setup_has_data = false;
    dwc->setup_expects_in = false;
    dwc->setup_wlength = 0u;
    dwc->eps[0].stalled = false;
    dwc->eps[1].stalled = false;
    return dwc_submit_trb(dwc, 0u, dwc->setup_buf_iova, 8u, PAGANI_DWC3_TRBCTL_CTRL_SETUP);
}

int pagani_dwc3_init(PaganiDwc3 *dwc, const PaganiDwc3Ops *ops,
                     uint32_t *event_ring_va, uint64_t event_ring_iova, uint32_t event_ring_bytes,
                     uint8_t *setup_buf_va, uint64_t setup_buf_iova,
                     PaganiDwc3Trb *trb_pool_va, uint64_t trb_pool_iova) {
    if (!dwc || !ops || !ops->read32 || !ops->write32 ||
        !event_ring_va || event_ring_bytes < 64u || (event_ring_bytes & 3u) ||
        !setup_buf_va || !trb_pool_va) {
        return -1;
    }
    memset(dwc, 0, sizeof(*dwc));
    dwc->ops = *ops;
    dwc->event_ring_va = event_ring_va;
    dwc->event_ring_iova = event_ring_iova;
    dwc->event_ring_bytes = event_ring_bytes;
    dwc->setup_buf_va = setup_buf_va;
    dwc->setup_buf_iova = setup_buf_iova;
    dwc->speed = PAGANI_USB_SPEED_DISCONNECTED;

    uint32_t id = dwc_rd(dwc, PAGANI_DWC3_GSNPSID);
    uint32_t hi = id & 0xffff0000u;
    if (hi != 0x55330000u && hi != 0x33310000u && hi != 0x33320000u && hi != 0x55340000u) {
        return -2;
    }
    dwc->gsnpsid = id;

    for (uint8_t phys = 0u; phys < PAGANI_DWC3_MAX_PHYS_EPS; ++phys) {
        dwc->eps[phys].trb_va = &trb_pool_va[phys];
        dwc->eps[phys].trb_iova = trb_pool_iova + (uint64_t)phys * sizeof(PaganiDwc3Trb);
    }

    // Clear and register event ring 0.
    memset(event_ring_va, 0, event_ring_bytes);
    dwc_clean(dwc, event_ring_va, event_ring_bytes);
    dwc_wr(dwc, PAGANI_DWC3_GEVNTADRLO(0u), (uint32_t)(event_ring_iova & 0xffffffffu));
    dwc_wr(dwc, PAGANI_DWC3_GEVNTADRHI(0u), (uint32_t)(event_ring_iova >> 32));
    dwc_wr(dwc, PAGANI_DWC3_GEVNTSIZ(0u), event_ring_bytes); // bit 31 = 0 (unmasked)
    dwc_wr(dwc, PAGANI_DWC3_GEVNTCOUNT(0u), 0u);

    // High-speed USB 2.0 device configuration (matches PKX110 maximum-speed = "high-speed").
    uint32_t dcfg = dwc_rd(dwc, PAGANI_DWC3_DCFG);
    dcfg &= ~(PAGANI_DWC3_DCFG_SPEED_MASK | PAGANI_DWC3_DCFG_DEVADDR_MSK | PAGANI_DWC3_DCFG_NUMP_MSK);
    dcfg |= PAGANI_DWC3_DCFG_HIGHSPEED | PAGANI_DWC3_DCFG_NUMP(4u);
    dwc_wr(dwc, PAGANI_DWC3_DCFG, dcfg);

    // Enable peripheral device events.
    dwc_wr(dwc, PAGANI_DWC3_DEVTEN,
           PAGANI_DWC3_DEVTEN_DISCONN | PAGANI_DWC3_DEVTEN_USBRST |
           PAGANI_DWC3_DEVTEN_CONNECT | PAGANI_DWC3_DEVTEN_ULSTCNG);

    dwc->initialized = true;
    return 0;
}

int pagani_dwc3_go_on_bus(PaganiDwc3 *dwc, bool on) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    if (!on) {
        uint32_t dctl = dwc_rd(dwc, PAGANI_DWC3_DCTL);
        dctl &= ~(PAGANI_DWC3_DCTL_RUN_STOP | PAGANI_DWC3_DCTL_TSTCTL_MSK);
        dwc_wr(dwc, PAGANI_DWC3_DCTL, dctl);
        for (uint32_t i = 0u; i < 1000u; ++i) {
            if (dwc_rd(dwc, PAGANI_DWC3_DSTS) & PAGANI_DWC3_DSTS_DEVCTRLHLT) {
                break;
            }
            dwc_delay(dwc, 10u);
        }
        for (uint8_t phys = 0u; phys < PAGANI_DWC3_MAX_PHYS_EPS; ++phys) {
            if (dwc->eps[phys].active) {
                dwc_end_transfer(dwc, phys);
            }
            dwc->eps[phys].enabled = false;
            dwc->eps[phys].stalled = false;
        }
        dwc_wr(dwc, PAGANI_DWC3_DALEPENA, 0u);
        dwc->on_bus = false;
        dwc->config_started = false;
        dwc->speed = PAGANI_USB_SPEED_DISCONNECTED;
        return 0;
    }

    // Bring up physical EP0 (Control OUT) and EP1 (Control IN).
    dwc_wr(dwc, PAGANI_DWC3_DALEPENA, 0u);
    if (dwc_ep_cmd(dwc, 0u, PAGANI_DWC3_DEPCMD_DEPSTARTCFG, 0u, 0u, 0u, NULL) != 0) {
        return -2;
    }
    if (dwc_config_ep(dwc, 0u, 0u, 64u, PAGANI_DWC3_DEPCFG_ACTION_INIT, true) != 0 ||
        dwc_config_ep(dwc, 1u, 0u, 64u, PAGANI_DWC3_DEPCFG_ACTION_INIT, true) != 0) {
        return -3;
    }
    dwc_wr(dwc, PAGANI_DWC3_DALEPENA, 0x3u);
    dwc->config_started = false;
    if (dwc_arm_setup(dwc) != 0) {
        return -4;
    }
    uint32_t dctl = dwc_rd(dwc, PAGANI_DWC3_DCTL);
    dctl |= PAGANI_DWC3_DCTL_RUN_STOP;
    dwc_wr(dwc, PAGANI_DWC3_DCTL, dctl);
    dwc->on_bus = true;
    return 0;
}

int pagani_dwc3_set_address(PaganiDwc3 *dwc, uint8_t address) {
    if (!dwc || !dwc->initialized || address > 127u) {
        return -1;
    }
    uint32_t dcfg = dwc_rd(dwc, PAGANI_DWC3_DCFG);
    dcfg &= ~PAGANI_DWC3_DCFG_DEVADDR_MSK;
    dcfg |= PAGANI_DWC3_DCFG_DEVADDR(address);
    dwc_wr(dwc, PAGANI_DWC3_DCFG, dcfg);
    dwc->device_address = address;
    return 0;
}

int pagani_dwc3_prepare_configuration(PaganiDwc3 *dwc) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    for (uint8_t phys = 2u; phys < PAGANI_DWC3_MAX_PHYS_EPS; ++phys) {
        if (dwc->eps[phys].active) {
            dwc_end_transfer(dwc, phys);
        }
        dwc->eps[phys].enabled = false;
        dwc->eps[phys].stalled = false;
    }
    dwc_wr(dwc, PAGANI_DWC3_DALEPENA, dwc_rd(dwc, PAGANI_DWC3_DALEPENA) & 0x3u);
    dwc->config_started = false;
    return 0;
}

int pagani_dwc3_activate_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr, uint8_t type,
                                  uint16_t mps, uint8_t interval) {
    (void)interval;
    if (!dwc || !dwc->initialized || mps == 0u || mps > 1024u) {
        return -1;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys < 2u || phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -2;
    }
    if (!dwc->config_started) {
        uint32_t cmd = PAGANI_DWC3_DEPCMD_DEPSTARTCFG | PAGANI_DWC3_DEPCMD_PARAM(2u);
        if (dwc_ep_cmd(dwc, 0u, cmd, 0u, 0u, 0u, NULL) != 0) {
            return -3;
        }
        dwc->config_started = true;
    }
    if (dwc_config_ep(dwc, phys, type & 3u, mps, PAGANI_DWC3_DEPCFG_ACTION_INIT, true) != 0) {
        return -4;
    }
    dwc->eps[phys].stalled = false;
    dwc_wr(dwc, PAGANI_DWC3_DALEPENA, dwc_rd(dwc, PAGANI_DWC3_DALEPENA) | (1u << phys));
    return 0;
}

int pagani_dwc3_deactivate_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys < 2u || phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -2;
    }
    if (dwc->eps[phys].active) {
        dwc_end_transfer(dwc, phys);
    }
    dwc->eps[phys].enabled = false;
    dwc->eps[phys].stalled = false;
    dwc_wr(dwc, PAGANI_DWC3_DALEPENA, dwc_rd(dwc, PAGANI_DWC3_DALEPENA) & ~(1u << phys));
    return 0;
}

int pagani_dwc3_stall_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr, bool stall) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -2;
    }
    // DWC3 always stalls the control pipe on physical EP0 and re-arms SETUP.
    if (phys < 2u) {
        if (!stall) {
            dwc->eps[0].stalled = false;
            dwc->eps[1].stalled = false;
            return 0;
        }
        if (dwc->eps[1].active) {
            dwc_end_transfer(dwc, 1u);
        }
        if (dwc->eps[0].active) {
            dwc_end_transfer(dwc, 0u);
        }
        int rc = dwc_ep_cmd(dwc, 0u, PAGANI_DWC3_DEPCMD_SETSTALL, 0u, 0u, 0u, NULL);
        dwc->eps[0].stalled = (rc == 0);
        if (rc == 0 && dwc->on_bus) {
            dwc_arm_setup(dwc);
        }
        return rc;
    }
    if (!dwc->eps[phys].enabled) {
        return -3;
    }
    uint32_t cmd = stall ? PAGANI_DWC3_DEPCMD_SETSTALL : PAGANI_DWC3_DEPCMD_CLEARSTALL;
    int rc = dwc_ep_cmd(dwc, phys, cmd, 0u, 0u, 0u, NULL);
    if (rc == 0) {
        dwc->eps[phys].stalled = stall;
    }
    return rc;
}

bool pagani_dwc3_is_endpoint_stalled(const PaganiDwc3 *dwc, uint8_t ep_addr) {
    if (!dwc) {
        return false;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return false;
    }
    return dwc->eps[phys].stalled;
}

int pagani_dwc3_reset_data_toggle(PaganiDwc3 *dwc, uint8_t ep_addr) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys < 2u || phys >= PAGANI_DWC3_MAX_PHYS_EPS || !dwc->eps[phys].enabled) {
        return -2;
    }
    int rc = dwc_ep_cmd(dwc, phys, PAGANI_DWC3_DEPCMD_CLEARSTALL, 0u, 0u, 0u, NULL);
    if (rc == 0) {
        dwc->eps[phys].stalled = false;
    }
    return rc;
}

int pagani_dwc3_abort_endpoint(PaganiDwc3 *dwc, uint8_t ep_addr) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return -2;
    }
    return dwc_end_transfer(dwc, phys);
}

int pagani_dwc3_queue_transfer(PaganiDwc3 *dwc, uint8_t ep_addr, uint64_t data_iova, uint32_t length) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    uint8_t phys = pagani_dwc3_addr_to_phys(ep_addr);
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS || !dwc->eps[phys].enabled) {
        return -2;
    }
    if (phys < 2u) {
        if (length == 0u && !dwc->setup_has_data) {
            // 2-stage control status IN on EP1.
            dwc->ep0_phase = PAGANI_EP0_STATUS_2;
            return dwc_submit_trb(dwc, 1u, dwc->setup_buf_iova, 0u, PAGANI_DWC3_TRBCTL_CTRL_STATUS2);
        }
        if (length == 0u && (dwc->ep0_phase == PAGANI_EP0_DATA_IN || dwc->ep0_phase == PAGANI_EP0_DATA_OUT)) {
            // 3-stage control status phase on the opposite EP0 direction.
            dwc->ep0_phase = PAGANI_EP0_STATUS_3;
            return dwc_submit_trb(dwc, phys, dwc->setup_buf_iova, 0u, PAGANI_DWC3_TRBCTL_CTRL_STATUS3);
        }
        dwc->ep0_phase = (phys == 1u) ? PAGANI_EP0_DATA_IN : PAGANI_EP0_DATA_OUT;
        return dwc_submit_trb(dwc, phys, data_iova, length, PAGANI_DWC3_TRBCTL_CTRL_DATA);
    }
    return dwc_submit_trb(dwc, phys, data_iova, length, PAGANI_DWC3_TRBCTL_NORMAL);
}

int pagani_dwc3_start_ep0_status(PaganiDwc3 *dwc) {
    if (!dwc || !dwc->initialized) {
        return -1;
    }
    if (!dwc->setup_has_data) {
        dwc->ep0_phase = PAGANI_EP0_STATUS_2;
        return dwc_submit_trb(dwc, 1u, dwc->setup_buf_iova, 0u, PAGANI_DWC3_TRBCTL_CTRL_STATUS2);
    }
    uint8_t status_phys = dwc->setup_expects_in ? 0u : 1u;
    dwc->ep0_phase = PAGANI_EP0_STATUS_3;
    return dwc_submit_trb(dwc, status_phys, dwc->setup_buf_iova, 0u, PAGANI_DWC3_TRBCTL_CTRL_STATUS3);
}

int pagani_dwc3_set_test_mode(PaganiDwc3 *dwc, uint8_t mode) {
    if (!dwc || !dwc->initialized || mode > 5u) {
        return -1;
    }
    uint32_t dctl = dwc_rd(dwc, PAGANI_DWC3_DCTL);
    dctl &= ~PAGANI_DWC3_DCTL_TSTCTL_MSK;
    dctl |= ((uint32_t)mode << PAGANI_DWC3_DCTL_TSTCTL_SHFT) & PAGANI_DWC3_DCTL_TSTCTL_MSK;
    dwc_wr(dwc, PAGANI_DWC3_DCTL, dctl);
    return 0;
}

int pagani_dwc3_remote_wakeup(PaganiDwc3 *dwc) {
    if (!dwc || !dwc->initialized || !dwc->on_bus) {
        return -1;
    }
    uint32_t dctl = dwc_rd(dwc, PAGANI_DWC3_DCTL);
    dctl &= ~PAGANI_DWC3_DCTL_ULSTCHNG_MSK;
    dctl |= (8u << PAGANI_DWC3_DCTL_ULSTCHNG_SHFT); // Recovery
    dwc_wr(dwc, PAGANI_DWC3_DCTL, dctl);
    return 0;
}

static void dwc_handle_dev_event(PaganiDwc3 *dwc, uint32_t ev) {
    uint32_t type = PAGANI_DWC3_DEVT_TYPE(ev);
    if (type == PAGANI_DWC3_DEVT_DISCONN) {
        dwc->speed = PAGANI_USB_SPEED_DISCONNECTED;
        if (dwc->ops.on_disconnect) {
            dwc->ops.on_disconnect(dwc->ops.ctx);
        }
    } else if (type == PAGANI_DWC3_DEVT_USBRST) {
        pagani_dwc3_set_address(dwc, 0u);
        for (uint8_t phys = 2u; phys < PAGANI_DWC3_MAX_PHYS_EPS; ++phys) {
            if (dwc->eps[phys].active) {
                dwc_end_transfer(dwc, phys);
            }
            dwc->eps[phys].enabled = false;
            dwc->eps[phys].stalled = false;
        }
        dwc_wr(dwc, PAGANI_DWC3_DALEPENA, dwc_rd(dwc, PAGANI_DWC3_DALEPENA) & 0x3u);
        dwc->config_started = false;
        if (dwc->eps[1].active) {
            dwc_end_transfer(dwc, 1u);
        }
        if (dwc->eps[0].active) {
            dwc_end_transfer(dwc, 0u);
        }
        if (dwc->on_bus) {
            dwc_arm_setup(dwc);
        }
        if (dwc->ops.on_reset) {
            dwc->ops.on_reset(dwc->ops.ctx);
        }
    } else if (type == PAGANI_DWC3_DEVT_CONNECTDONE) {
        uint32_t dsts = dwc_rd(dwc, PAGANI_DWC3_DSTS);
        uint32_t spd = dsts & PAGANI_DWC3_DSTS_SPEED_MASK;
        dwc->speed = (spd == PAGANI_DWC3_DSTS_HIGHSPEED) ? PAGANI_USB_SPEED_HIGH : PAGANI_USB_SPEED_FULL;
        dwc_config_ep(dwc, 0u, 0u, 64u, PAGANI_DWC3_DEPCFG_ACTION_MODIFY, false);
        dwc_config_ep(dwc, 1u, 0u, 64u, PAGANI_DWC3_DEPCFG_ACTION_MODIFY, false);
        if (dwc->ops.on_connect_done) {
            dwc->ops.on_connect_done(dwc->ops.ctx, dwc->speed);
        }
    } else if (type == PAGANI_DWC3_DEVT_ULSTCHNG) {
        uint32_t state = PAGANI_DWC3_DEVT_INFO(ev);
        if (state == 3u && dwc->ops.on_suspend) { // U3 suspend
            dwc->ops.on_suspend(dwc->ops.ctx);
        }
    }
}

static void dwc_handle_ep_event(PaganiDwc3 *dwc, uint32_t ev) {
    uint8_t phys = (uint8_t)PAGANI_DWC3_DEPEVT_EPNUM(ev);
    uint32_t type = PAGANI_DWC3_DEPEVT_TYPE(ev);
    uint32_t status = PAGANI_DWC3_DEPEVT_STATUS(ev);
    if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
        return;
    }
    PaganiDwc3Endpoint *ep = &dwc->eps[phys];
    if (type == PAGANI_DWC3_DEPEVT_XFERCOMPLETE) {
        ep->active = false;
        dwc_inval(dwc, ep->trb_va, sizeof(*ep->trb_va));
        uint32_t rem = ep->trb_va->size & PAGANI_DWC3_TRB_SIZE_MASK;
        uint32_t trbsts = PAGANI_DWC3_TRB_STS(ep->trb_va->size);
        uint32_t actual = (ep->requested_bytes >= rem) ? (ep->requested_bytes - rem) : 0u;
        ep->requested_bytes = 0u;

        if (phys < 2u) {
            if (dwc->ep0_phase == PAGANI_EP0_SETUP) {
                dwc_inval(dwc, dwc->setup_buf_va, 8u);
                uint8_t pkt[8];
                memcpy(pkt, dwc->setup_buf_va, 8u);
                dwc->setup_expects_in = (pkt[0] & 0x80u) != 0u;
                dwc->setup_wlength = (uint16_t)((uint32_t)pkt[6] | ((uint32_t)pkt[7] << 8));
                dwc->setup_has_data = (dwc->setup_wlength != 0u);
                if (dwc->ops.on_setup) {
                    dwc->ops.on_setup(dwc->ops.ctx, pkt);
                }
            } else if (dwc->ep0_phase == PAGANI_EP0_DATA_IN || dwc->ep0_phase == PAGANI_EP0_DATA_OUT) {
                uint8_t ep_addr = pagani_dwc3_phys_to_addr(phys);
                if (dwc->ops.on_transfer_complete) {
                    dwc->ops.on_transfer_complete(dwc->ops.ctx, ep_addr, trbsts ? -1 : 0, actual);
                }
            } else if (dwc->ep0_phase == PAGANI_EP0_STATUS_2 || dwc->ep0_phase == PAGANI_EP0_STATUS_3) {
                uint8_t ep_addr = pagani_dwc3_phys_to_addr(phys);
                if (dwc->ops.on_transfer_complete) {
                    dwc->ops.on_transfer_complete(dwc->ops.ctx, ep_addr, trbsts ? -1 : 0, 0u);
                }
                if (dwc->on_bus) {
                    dwc_arm_setup(dwc);
                }
            }
            return;
        }
        uint8_t ep_addr = pagani_dwc3_phys_to_addr(phys);
        if (dwc->ops.on_transfer_complete) {
            dwc->ops.on_transfer_complete(dwc->ops.ctx, ep_addr, trbsts ? -1 : 0, actual);
        }
    } else if (type == PAGANI_DWC3_DEPEVT_XFERNOTREADY && phys < 2u) {
        // When the host advances directly to the EP0 status stage before the driver
        // explicitly queued status, complete the status phase if idle.
        if (status == PAGANI_DWC3_DEPEVT_STATUS_CTRL_STATUS && !ep->active &&
            dwc->ep0_phase != PAGANI_EP0_SETUP &&
            dwc->ep0_phase != PAGANI_EP0_STATUS_2 &&
            dwc->ep0_phase != PAGANI_EP0_STATUS_3) {
            pagani_dwc3_start_ep0_status(dwc);
        }
    }
}

uint32_t pagani_dwc3_poll_events(PaganiDwc3 *dwc) {
    if (!dwc || !dwc->initialized) {
        return 0u;
    }
    uint32_t count = dwc_rd(dwc, PAGANI_DWC3_GEVNTCOUNT(0u)) & PAGANI_DWC3_GEVNTCOUNT_MASK;
    if (count == 0u) {
        return 0u;
    }
    if (count > dwc->event_ring_bytes) {
        count = dwc->event_ring_bytes;
    }
    uint32_t processed = 0u;
    uint32_t remaining = count;
    while (remaining >= 4u) {
        uint32_t word_index = dwc->event_offset / 4u;
        dwc_inval(dwc, &dwc->event_ring_va[word_index], 4u);
        uint32_t ev = dwc->event_ring_va[word_index];
        dwc->event_offset = (dwc->event_offset + 4u) % dwc->event_ring_bytes;
        remaining -= 4u;
        processed++;
        dwc->events_processed++;
        if (ev & PAGANI_DWC3_EVENT_TYPE_DEV) {
            dwc_handle_dev_event(dwc, ev);
        } else {
            dwc_handle_ep_event(dwc, ev);
        }
    }
    dwc_wr(dwc, PAGANI_DWC3_GEVNTCOUNT(0u), processed * 4u);
    return processed;
}
