#ifndef _R11_USB_DWC3_H
#define _R11_USB_DWC3_H

#include <stdint.h>

struct R11UsbTelemetry {
  uint32_t magic;            /* 'WUSB' 0x42535557 */
  uint32_t state;            /* stage reached */
  uint32_t gsnpsid;          /* DWC3_GSNPSID */
  uint32_t ghwparams0;
  uint32_t ghwparams1;
  uint32_t gdsc_before;
  uint32_t gdsc_after;
  uint32_t cbcr_master;
  uint32_t cbcr_sleep;
  uint32_t cbcr_utmi;
  uint32_t cbcr_ahb2phy;
  uint32_t cbcr_aggre2;
  uint32_t cbcr_cfgnoc;
  uint32_t qscratch_gcfg;
  uint32_t qscratch_hsphy;
  uint32_t gctl;
  uint32_t gusb2phycfg;
  uint32_t dcfg;
  uint32_t dctl;
  uint32_t dsts;
  uint32_t dma_phys_lo;
  uint32_t dma_phys_hi;
  uint32_t events_total;
  uint32_t resets;
  uint32_t connect_dones;
  uint32_t disconnects;
  uint32_t setups;
  uint32_t last_setup_lo;
  uint32_t last_setup_hi;
  uint32_t configured;
  uint32_t dtr;
  uint32_t tx_packets;
  uint32_t tx_bytes;
  uint32_t rx_packets;
  uint32_t rx_bytes;
  uint32_t cmd_timeouts;
  uint32_t last_evt;
  uint32_t poll_loops;
  uint32_t ep0_phase;
  uint32_t cmd_errors;
  uint32_t stalls;
  uint32_t set_line_coding_cnt;
  uint32_t set_ctrl_line_cnt;
  uint32_t setup_hist_lo[8];
  uint32_t setup_hist_hi[8];
  uint32_t evt_hist[8];
  /* Phase 2: Apple USBMux telemetry */
  uint32_t mux_version;
  uint32_t mux_rx_pkts;
  uint32_t mux_tx_pkts;
  uint32_t mux_syns;
  uint32_t mux_connects;
  uint32_t mux_rsts;
  uint32_t mux_rx_bytes;
  uint32_t mux_tx_bytes;
  uint32_t mux_last_dport;
  uint32_t mux_last_err;
  uint32_t mux_data_pkts;
  uint32_t mux_last_send_err;
  uint32_t mux_last_recv_err;
  uint32_t mux_last_flags;
  uint32_t mux_last_paylen;
  uint32_t mux_last_conn;
};

#ifdef __cplusplus
extern "C" {
#endif

extern volatile struct R11UsbTelemetry gR11UsbTelemetry;

void r11_usb_console_putc(int ch);
void r11_usb_start(void);
void r11_usb_quiesce(void);
void r11_usb_get_telemetry(struct R11UsbTelemetry *out);

#ifdef __cplusplus
}
#endif

#endif /* _R11_USB_DWC3_H */
