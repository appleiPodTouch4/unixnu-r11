/*
 * WayneUsbDwc3.cpp: Native XNU Synopsys DWC3 USB 2.0 High-Speed Peripheral Driver
 * for Xiaomi Mi 6X (wayne, Qualcomm SDM660, ssusb@0x0a800000, QSCRATCH@0x0a8f8800,
 * direct physical DMA, no SMMU).
 *
 * Mode 1 (default, r11-usb-mode=1): Apple iPad (VID 0x05AC / PID 0x12AB) with 3 configurations:
 *   - Config 1 (bConfigurationValue=1): MI_00 PTP placeholder (0x06/0x01/0x01)
 *   - Config 2 (bConfigurationValue=2): MI_00 PTP placeholder (0x06/0x01/0x01)
 *   - Config 3 (bConfigurationValue=3): MI_00 PTP + MI_01 Apple USBMux (0xFF/0xFE/0x02,
 *     Bulk OUT 0x02 / Bulk IN 0x83), bridging Apple usbmux v1/v2 frames directly to
 *     XNU BSD loopback 127.0.0.1:<port> (lockdownd:62078, syslog_relay, etc.)
 *   (macOS sets kCDCDoNotMatchThisDevice=Yes on 0x05AC:0x12AB, so Config 3 omits CDC-ACM.)
 *
 * Mode 0 (r11-usb-mode=0): Standalone CDC-ACM Serial (VID 0x0525 / PID 0xA4A7).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/kpi_socket.h>
#include <netinet/in.h>
}

#include "R11UsbDwc3.h"
#include "../R11Touch/R11TouchTelemetry.h"
#include "../R11Battery/R11Battery.h"

#define gUsbTel gR11UsbTelemetry
#define wayne_usb_console_putc r11_usb_console_putc

extern "C" {
extern volatile struct R11TouchTelemetry gR11TouchTelemetry __attribute__((weak_import));
extern volatile struct R11BatteryTelemetry gR11BatteryTelemetry __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_transfer_calls __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_validation_calls __attribute__((weak_import));
extern int boot_reset_bootloader(char *, unsigned) __attribute__((weak_import));
extern size_t boot_progress_spawn_rows(char *out, size_t cap) __attribute__((weak_import));
extern unsigned long boot_diag_proc_threads(const char *target, char *out, unsigned long cap) __attribute__((weak_import));
extern volatile int sheng_watchdog_policy_status __attribute__((weak_import));
extern volatile uint32_t native_keyevents_stage __attribute__((weak_import));
extern volatile uint32_t native_aks_opens __attribute__((weak_import));
extern volatile uint32_t native_aks_calls __attribute__((weak_import));
extern size_t r11_aks_diag(char *out, size_t cap) __attribute__((weak_import));
extern void r11_gpu_cmd(char ch) __attribute__((weak_import));
extern size_t r11_gpu_diag(char *out, size_t cap) __attribute__((weak_import));
extern size_t r11_read_file_tail(const char *path, uint32_t page, char *out, size_t cap) __attribute__((weak_import));
extern size_t r11_stat_paths(char *out, size_t cap) __attribute__((weak_import));
extern size_t r11_dump_prefs_and_crashes(char *out, size_t cap) __attribute__((weak_import));
extern volatile uint32_t r11_emmc_mode __attribute__((weak_import));
extern volatile uint32_t r11_emmc_tune_mask __attribute__((weak_import));
extern volatile int32_t  r11_emmc_tune_phase __attribute__((weak_import));
extern volatile uint32_t r11_emmc_dll_cfg __attribute__((weak_import));
extern volatile uint32_t r11_emmc_dll_st __attribute__((weak_import));
extern volatile uint32_t r11_emmc_vspec __attribute__((weak_import));
extern volatile uint32_t r11_emmc_vspec3 __attribute__((weak_import));
extern volatile uint32_t r11_emmc_hc2_cur __attribute__((weak_import));
extern volatile uint32_t r11_emmc_gpll4_mode __attribute__((weak_import));
extern volatile uint32_t r11_emmc_gcc_cfg __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_hc1 __attribute__((weak_import));
extern volatile unsigned int sirius_emmc_clock __attribute__((weak_import));
extern volatile uint32_t r11_emmc_adma_rd_ok __attribute__((weak_import));
extern volatile uint32_t r11_emmc_adma_rd_fb __attribute__((weak_import));
extern volatile uint32_t r11_emmc_adma_wr_ok __attribute__((weak_import));
extern volatile uint32_t r11_emmc_adma_wr_fb __attribute__((weak_import));
extern volatile uint32_t r11_emmc_c18_ok __attribute__((weak_import));
extern volatile uint32_t r11_emmc_c25_ok __attribute__((weak_import));
extern volatile uint32_t r11_emmc_native_err __attribute__((weak_import));
extern volatile uint32_t r11_emmc_last_adma_err __attribute__((weak_import));
extern volatile uint32_t r11_rw_ok __attribute__((weak_import));
extern volatile uint64_t r11_emmc_rd_bytes __attribute__((weak_import));
extern volatile uint64_t r11_emmc_rd_ticks __attribute__((weak_import));
extern volatile uint64_t r11_emmc_wr_bytes __attribute__((weak_import));
extern volatile uint64_t r11_emmc_wr_ticks __attribute__((weak_import));
extern volatile uint64_t r11_emmc_bench_bytes __attribute__((weak_import));
extern volatile uint64_t r11_emmc_bench_ticks __attribute__((weak_import));
extern volatile uint32_t r11_emmc_bench_err __attribute__((weak_import));
extern volatile uint32_t r11_emmc_in_flight __attribute__((weak_import));
extern volatile uint32_t r11_emmc_last_lba __attribute__((weak_import));
extern volatile uint32_t r11_emmc_last_n __attribute__((weak_import));
extern volatile uint32_t r11_emmc_adma_256k __attribute__((weak_import));
extern volatile uint32_t r11_emmc_max_blks __attribute__((weak_import));
extern volatile uint32_t r11_emmc_ltag __attribute__((weak_import));
extern volatile uint32_t r11_emmc_lsub __attribute__((weak_import));
extern volatile uint32_t r11_emmc_lcnt __attribute__((weak_import));
extern volatile uint32_t r11_emmc_ucnt __attribute__((weak_import));
extern volatile uint64_t r11_emmc_l0 __attribute__((weak_import));
extern volatile uint64_t r11_emmc_l1 __attribute__((weak_import));
extern char r11_vol_info[64] __attribute__((weak_import));
extern char r11_sysos_info[64] __attribute__((weak_import));
extern int qcom_emmc_bench_read_16m(void) __attribute__((weak_import));
}

namespace {

/* SDM660 physical register windows (verified from live wayne DT & Linux gcc-sdm660.c) */
static constexpr uint64_t kGccBasePhys        = 0x00100000ULL;
static constexpr uint32_t kGccCfgNocOff       = 0x00005018u;
static constexpr uint32_t kGccUsbGdscOff      = 0x0000f004u;
static constexpr uint32_t kGccUsbMasterOff    = 0x0000f008u;
static constexpr uint32_t kGccUsbSleepOff     = 0x0000f00cu;
static constexpr uint32_t kGccUsbUtmiOff      = 0x0000f010u;
static constexpr uint32_t kGccUsbAggre2Off    = 0x0000f03cu;
static constexpr uint32_t kGccAhb2PhyOff      = 0x0006a004u;
static constexpr uint32_t kGccUsbClkRefOff    = 0x0008800cu;

static constexpr uint64_t kDwc3BasePhys       = 0x0a800000ULL;
static constexpr uint32_t kDwc3CoreSize       = 0x0000d000u;
static constexpr uint64_t kQscratchBasePhys   = 0x0a8f8000ULL;
static constexpr uint32_t kQscratchSize       = 0x00001000u;
static constexpr uint32_t kQscratchOff        = 0x00000800u;

/* QSCRATCH registers (offset from 0x0a8f8800) */
static constexpr uint32_t kQscratchGenCfg     = kQscratchOff + 0x08u;
static constexpr uint32_t kQscratchHsPhyCtrl  = kQscratchOff + 0x10u;

/* Synopsys DWC3 Global registers */
static constexpr uint32_t DWC3_GCTL           = 0xc110u;
static constexpr uint32_t DWC3_GSNPSID        = 0xc120u;
static constexpr uint32_t DWC3_GHWPARAMS0     = 0xc140u;
static constexpr uint32_t DWC3_GHWPARAMS1     = 0xc144u;
static constexpr uint32_t DWC3_GUSB2PHYCFG0   = 0xc200u;
static constexpr uint32_t DWC3_GUSB3PIPECTL0  = 0xc2c0u;
static constexpr uint32_t DWC3_GEVNTADRLO0    = 0xc400u;
static constexpr uint32_t DWC3_GEVNTADRHI0    = 0xc404u;
static constexpr uint32_t DWC3_GEVNTSIZ0      = 0xc408u;
static constexpr uint32_t DWC3_GEVNTCOUNT0    = 0xc40cu;

/* Synopsys DWC3 Device registers */
static constexpr uint32_t DWC3_DCFG           = 0xc700u;
static constexpr uint32_t DWC3_DCTL           = 0xc704u;
static constexpr uint32_t DWC3_DEVTEN         = 0xc708u;
static constexpr uint32_t DWC3_DSTS           = 0xc70cu;
static constexpr uint32_t DWC3_DALEPENA       = 0xc720u;
static constexpr uint32_t DWC3_DEPCMDPAR2(uint32_t ep) { return 0xc800u + ep * 0x10u; }
static constexpr uint32_t DWC3_DEPCMDPAR1(uint32_t ep) { return 0xc804u + ep * 0x10u; }
static constexpr uint32_t DWC3_DEPCMDPAR0(uint32_t ep) { return 0xc808u + ep * 0x10u; }
static constexpr uint32_t DWC3_DEPCMD(uint32_t ep)     { return 0xc80cu + ep * 0x10u; }

/* DWC3 DEPCMD command codes */
static constexpr uint32_t DEPCMD_SETEPCONFIG     = 0x01u;
static constexpr uint32_t DEPCMD_SETTRANSFRES    = 0x02u;
static constexpr uint32_t DEPCMD_SETSTALL        = 0x04u;
static constexpr uint32_t DEPCMD_STARTTRANSFER   = 0x06u;
static constexpr uint32_t DEPCMD_ENDTRANSFER     = 0x08u;
static constexpr uint32_t DEPCMD_DEPSTARTCFG     = 0x09u;
static constexpr uint32_t DEPCMD_CMDACT          = (1u << 10);
static constexpr uint32_t DEPCMD_HIPRI_FORCERM   = (1u << 11);

/* DWC3 TRB */
struct Dwc3Trb {
  uint32_t bpl;
  uint32_t bph;
  uint32_t size;
  uint32_t ctrl;
} __attribute__((packed, aligned(16)));

static constexpr uint32_t TRB_CTRL_HWO             = (1u << 0);
static constexpr uint32_t TRB_CTRL_LST             = (1u << 1);
static constexpr uint32_t TRB_CTRL_ISP_IMI         = (1u << 10);
static constexpr uint32_t TRB_CTRL_IOC             = (1u << 11);
static constexpr uint32_t TRB_CTRL_NORMAL          = (1u << 4);
static constexpr uint32_t TRB_CTRL_CONTROL_SETUP   = (2u << 4);
static constexpr uint32_t TRB_CTRL_CONTROL_STATUS2 = (3u << 4);
static constexpr uint32_t TRB_CTRL_CONTROL_STATUS3 = (4u << 4);
static constexpr uint32_t TRB_CTRL_CONTROL_DATA    = (5u << 4);

/* Physical endpoint numbering */
static constexpr uint32_t kEp0Out = 0u; /* USB 0x00 Control OUT */
static constexpr uint32_t kEp0In  = 1u; /* USB 0x80 Control IN */
static constexpr uint32_t kEp1Out = 2u; /* USB 0x01 CDC Bulk OUT */
static constexpr uint32_t kEp1In  = 3u; /* USB 0x81 CDC Bulk IN (FIFO 1) */
static constexpr uint32_t kEp2Out = 4u; /* USB 0x02 USBMux Bulk OUT */
static constexpr uint32_t kEp2In  = 5u; /* USB 0x82 CDC Intr IN (FIFO 2) */
static constexpr uint32_t kEp3In  = 7u; /* USB 0x83 USBMux Bulk IN (FIFO 3) */

/* DMA buffer layout inside one 64 KiB physically contiguous region (all 64-byte aligned) */
static constexpr uint32_t kDmaBufSize      = 65536u;
static constexpr uint32_t kEvBufOff        = 0x0000u; /* 1024 B */
static constexpr uint32_t kEvBufSize       = 1024u;
static constexpr uint32_t kTrbEp0OutOff    = 0x0400u;
static constexpr uint32_t kTrbEp0InOff     = 0x0440u;
static constexpr uint32_t kTrbEp1OutOff    = 0x0480u;
static constexpr uint32_t kTrbEp1InOff     = 0x04c0u;
static constexpr uint32_t kTrbEp2OutOff    = 0x0500u;
static constexpr uint32_t kTrbEp3InOff     = 0x0540u;
static constexpr uint32_t kSetupBufOff     = 0x0580u; /* 64 B */
static constexpr uint32_t kEp0DataOff      = 0x0600u; /* 2560 B */
static constexpr uint32_t kCdcRxOff        = 0x1000u; /* 512 B */
static constexpr uint32_t kCdcTxOff        = 0x1400u; /* 2048 B */
static constexpr uint32_t kMuxRxOff        = 0x2000u; /* 16384 B */
static constexpr uint32_t kMuxRxMax        = 16384u;
static constexpr uint32_t kMuxTxOff        = 0x6000u; /* 16384 B */
static constexpr uint32_t kMuxTxMax        = 16384u;

/* Lock-free console ring buffer (64 KiB) */
static constexpr uint32_t kLogRingSize     = 65536u;
static constexpr uint32_t kLogRingMask     = kLogRingSize - 1u;
static uint8_t  gLogRing[kLogRingSize];
static uint32_t gLogWritePos = 0u;
static uint32_t gLogReadPos  = 0u;

extern "C" size_t r11_armcpu_ipi_probe(char *out, size_t cap) __attribute__((weak_import));
extern "C" {
extern volatile uint32_t armcpu_smp_requested __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_running __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_conduit __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_step[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_fail[8] __attribute__((weak_import));
extern volatile int32_t  armcpu_smp_psci_rc[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_core_timer[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_core_sgi[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_gic_boot[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_irq_stray __attribute__((weak_import));
extern volatile uint32_t armcpu_irq_stray_id __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_sent __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_interrupts __attribute__((weak_import));
}

struct Window {
  IOMemoryMap *map = nullptr;
  uintptr_t base = 0;
};

static Window gGccLow;      /* 0x00105000 (4K) */
static Window gGccUsb;      /* 0x0010f000 (4K) */
static Window gGccAhb2Phy;  /* 0x0016a000 (4K) */
static Window gGccClkRef;   /* 0x00188000 (4K) */
static Window gDwc3;        /* 0x0a800000 (52K) */
static Window gQscratch;    /* 0x0a8f8000 (4K) */

static IOBufferMemoryDescriptor *gDmaDesc = nullptr;
static uint8_t  *gDmaVirt = nullptr;
static uint64_t  gDmaPhys = 0ULL;

static volatile uint32_t gQuiesceRequested = 0u;
static volatile uint32_t gQuiesced         = 0u;
static volatile uint32_t gRebootRequested  = 0u;
static volatile int32_t  gPendingKey       = -1;
static uint32_t gUsbMode = 1u; /* 1 = Apple iPad USBMux (0x05AC:0x12AB), 0 = 独立 CDC-ACM 串口 (0x0525:0xA4A7) */

/* Control transfer state */
enum Ep0Phase {
  kEp0Setup = 0,
  kEp0DataIn,
  kEp0DataOut,
  kEp0WaitStatusIn,
  kEp0WaitStatusOut,
  kEp0StatusIn,
  kEp0StatusOut,
};

static Ep0Phase gEp0Phase      = kEp0Setup;
static uint8_t  gEp0OutRsc     = 0u;
static uint8_t  gEp0InRsc      = 0u;
static uint8_t  gEp1OutRsc     = 0u;
static uint8_t  gEp1InRsc      = 0u;
static uint8_t  gEp2OutRsc     = 0u;
static uint8_t  gEp3InRsc      = 0u;
static bool     gEp1OutActive  = false;
static bool     gEp1InActive   = false;
static bool     gEp2OutActive  = false;
static bool     gEp3InActive   = false;
static bool     gMuxNeedZlp    = false;
static bool     gConfigured    = false;
static uint8_t  gConfigValue   = 0u;
static uint32_t gDtr           = 0u;
static uint32_t gEvPos         = 0u;
static bool     gEp0ThreeStage = false;
static bool     gPendingSetLineCoding = false;
static uint8_t  gLineCoding[7] = { 0x00, 0xc2, 0x01, 0x00, 0x00, 0x00, 0x08 }; /* 115200 8N1 */

/* ============================================================================
 * USB Descriptors
 * ============================================================================ */

/* Mode 1: Apple iPad (0x05AC:0x12AB) — 3 configurations matching macOS usbmuxd */
static const uint8_t kAppleDevDesc[18] = {
  18, 0x01,                   /* bLength, DEVICE */
  0x00, 0x02,                 /* bcdUSB 2.00 */
  0x00, 0x00, 0x00,           /* per-interface composite */
  64,                         /* bMaxPacketSize0 */
  0xAC, 0x05,                 /* idVendor 0x05AC (Apple Inc.) */
  0xAB, 0x12,                 /* idProduct 0x12AB (iPad) */
  0x00, 0x01,                 /* bcdDevice 1.00 */
  1, 2, 3,                    /* iManufacturer, iProduct, iSerialNumber */
  3                           /* bNumConfigurations */
};

static const uint8_t kAppleDevQualDesc[10] = {
  10, 0x06,
  0x00, 0x02,
  0x00, 0x00, 0x00,
  64,
  3, 0
};

/* Config 1 (bConfigurationValue=1): PTP placeholder (18 bytes) */
static const uint8_t kAppleCfg1Desc[18] = {
  9, 0x02, 18, 0, 1, 1, 0, 0xC0, 250,
  9, 0x04, 0, 0, 0, 0x06, 0x01, 0x01, 0,
};

/* Config 2 (bConfigurationValue=2): PTP placeholder (18 bytes) */
static const uint8_t kAppleCfg2Desc[18] = {
  9, 0x02, 18, 0, 1, 2, 0, 0xC0, 250,
  9, 0x04, 0, 0, 0, 0x06, 0x01, 0x01, 0,
};

/* Config 3 (bConfigurationValue=3): IF0 PTP + IF1 Apple USBMux (41 bytes) */
static const uint8_t kAppleCfg3DescHS[41] = {
  /* Configuration Descriptor (9) */
  9, 0x02, 41, 0, 2, 3, 0, 0xC0, 250,
  /* Interface 0: PTP placeholder (9) */
  9, 0x04, 0, 0, 0, 0x06, 0x01, 0x01, 0,
  /* Interface 1: Apple USBMux (9 + 7 + 7 = 23) */
  9, 0x04, 1, 0, 2, 0xFF, 0xFE, 0x02, 4,
  7, 0x05, 0x02, 0x02, 0x00, 0x02, 0,  /* EP 0x02 Bulk OUT 512 */
  7, 0x05, 0x83, 0x02, 0x00, 0x02, 0,  /* EP 0x83 Bulk IN  512 */
};

static const uint8_t kAppleCfg3DescFS[41] = {
  9, 0x07, 41, 0, 2, 3, 0, 0xC0, 250,
  9, 0x04, 0, 0, 0, 0x06, 0x01, 0x01, 0,
  9, 0x04, 1, 0, 2, 0xFF, 0xFE, 0x02, 4,
  7, 0x05, 0x02, 0x02, 64, 0, 0,
  7, 0x05, 0x83, 0x02, 64, 0, 0,
};

/* Mode 0: Standalone CDC-ACM (0x0525:0xA4A7) fallback */
static const uint8_t kCdcDevDesc[18] = {
  18, 0x01, 0x00, 0x02, 0x02, 0x00, 0x00, 64,
  0x25, 0x05, 0xA7, 0xA4, 0x00, 0x01, 1, 2, 3, 1
};

static const uint8_t kCdcDevQualDesc[10] = {
  10, 0x06, 0x00, 0x02, 0x02, 0x00, 0x00, 64, 1, 0
};

static const uint8_t kCdcCfgDescHS[67] = {
  9, 0x02, 67, 0, 2, 1, 0, 0xC0, 250,
  9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
  5, 0x24, 0x00, 0x10, 0x01,
  5, 0x24, 0x01, 0x00, 1,
  4, 0x24, 0x02, 0x02,
  5, 0x24, 0x06, 0, 1,
  7, 0x05, 0x82, 0x03, 16, 0, 9,
  9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
  7, 0x05, 0x81, 0x02, 0x00, 0x02, 0,
  7, 0x05, 0x01, 0x02, 0x00, 0x02, 0,
};

static const uint8_t kCdcCfgDescFS[67] = {
  9, 0x07, 67, 0, 2, 1, 0, 0xC0, 250,
  9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
  5, 0x24, 0x00, 0x10, 0x01,
  5, 0x24, 0x01, 0x00, 1,
  4, 0x24, 0x02, 0x02,
  5, 0x24, 0x06, 0, 1,
  7, 0x05, 0x82, 0x03, 16, 0, 9,
  9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
  7, 0x05, 0x81, 0x02, 64, 0, 0,
  7, 0x05, 0x01, 0x02, 64, 0, 0,
};

/* ============================================================================
 * Apple USBMux v1/v2 + In-Kernel BSD Loopback Bridge
 * ============================================================================ */

static constexpr uint32_t MUX_PROTO_VERSION = 0u;
static constexpr uint32_t MUX_PROTO_CONTROL = 1u;
static constexpr uint32_t MUX_PROTO_SETUP   = 2u;
static constexpr uint32_t MUX_PROTO_TCP     = 6u;
static constexpr uint32_t MUX_V2_MAGIC      = 0xfeedfaceu;

static constexpr uint8_t  kTcpFin = 0x01u;
static constexpr uint8_t  kTcpSyn = 0x02u;
static constexpr uint8_t  kTcpRst = 0x04u;
static constexpr uint8_t  kTcpPsh = 0x08u;
static constexpr uint8_t  kTcpAck = 0x10u;

static constexpr uint16_t kMuxDiagPort    = 62099u;

static constexpr uint32_t kMaxMuxConns    = 8u;
static constexpr uint32_t kMuxTxQSlots    = 16u;
static constexpr uint32_t kMuxTxQSlotMax  = 4096u;
static constexpr uint32_t kMuxRxReasmMax  = 24576u;

struct MuxConn {
  bool     active     = false;
  bool     connecting = false;
  bool     is_diag    = false;
  uint16_t sport      = 0u; /* host ephemeral port */
  uint16_t dport      = 0u; /* device loopback port (e.g. 62078) */
  uint32_t tx_seq     = 0u; /* device -> host byte seq */
  uint32_t rx_seq     = 0u; /* next expected byte seq from host */
  uint32_t tx_ack     = 0u; /* last ack received from host */
  uint32_t tx_win     = 65536u;
  uint32_t connect_ticks = 0u;
  socket_t so         = nullptr;
};

static MuxConn  gMuxConns[kMaxMuxConns];
static uint32_t gMuxVersion   = 0u;
static uint16_t gMuxTxSeq     = 0u;
static uint16_t gMuxRxSeq     = 0u;
static uint8_t  gMuxRxBuf[kMuxRxReasmMax];
static uint32_t gMuxRxLen     = 0u;

struct MuxTxPacket {
  uint32_t len;
  uint8_t  data[kMuxTxQSlotMax];
};
static MuxTxPacket gMuxTxQ[kMuxTxQSlots];
static uint32_t gMuxTxHead = 0u;
static uint32_t gMuxTxTail = 0u;

static inline uint16_t rdBe16(const uint8_t *p)
{
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
static inline uint32_t rdBe32(const uint8_t *p)
{
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8)  |
         static_cast<uint32_t>(p[3]);
}
static inline void wrBe16(uint8_t *p, uint16_t v)
{
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v & 0xffu);
}
static inline void wrBe32(uint8_t *p, uint32_t v)
{
  p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
  p[2] = static_cast<uint8_t>((v >> 8)  & 0xffu);
  p[3] = static_cast<uint8_t>(v & 0xffu);
}

static bool muxEnqueueRaw(const void *buf, uint32_t len)
{
  if (len == 0u || len > kMuxTxQSlotMax) return false;
  uint32_t next = (gMuxTxHead + 1u) % kMuxTxQSlots;
  if (next == gMuxTxTail) return false; /* queue full */
  gMuxTxQ[gMuxTxHead].len = len;
  memcpy(gMuxTxQ[gMuxTxHead].data, buf, len);
  gMuxTxHead = next;
  return true;
}

static bool muxSendTcp(uint16_t devSport, uint16_t hostDport,
                       uint32_t seq, uint32_t ack, uint8_t flags,
                       const uint8_t *payload, uint32_t payloadLen)
{
  const uint32_t muxHdrLen = (gMuxVersion >= 2u) ? 16u : 8u;
  const uint32_t total = muxHdrLen + 20u + payloadLen;
  if (total > kMuxTxQSlotMax) return false;
  uint32_t next = (gMuxTxHead + 1u) % kMuxTxQSlots;
  if (next == gMuxTxTail) return false;

  uint8_t *p = gMuxTxQ[gMuxTxHead].data;
  bzero(p, muxHdrLen + 20u);
  wrBe32(p + 0, MUX_PROTO_TCP);
  wrBe32(p + 4, total);
  if (gMuxVersion >= 2u) {
    wrBe32(p + 8, MUX_V2_MAGIC);
    wrBe16(p + 12, gMuxTxSeq++);
    wrBe16(p + 14, gMuxRxSeq);
  }
  uint8_t *tcp = p + muxHdrLen;
  wrBe16(tcp + 0, devSport);
  wrBe16(tcp + 2, hostDport);
  wrBe32(tcp + 4, seq);
  wrBe32(tcp + 8, ack);
  tcp[12] = 0x50u; /* data offset = 5 (20 bytes) */
  tcp[13] = flags;
  wrBe16(tcp + 14, 256u); /* 256 * 256 = 65536 B window */
  if (payloadLen > 0u && payload) {
    memcpy(tcp + 20u, payload, payloadLen);
  }
  gMuxTxQ[gMuxTxHead].len = total;
  gMuxTxHead = next;
  return true;
}

static void muxCloseConn(MuxConn &c)
{
  if (c.so != nullptr) {
    sock_close(c.so);
    c.so = nullptr;
  }
  c.active = false;
  c.connecting = false;
  c.is_diag = false;
}

static uint32_t gDiagLogLen = 0u;
static uint8_t  gDiagBuf[16384];

static void muxDiagSendSlice(const MuxConn &c, const uint8_t *data, uint32_t len)
{
  const uint32_t chunkMax = 3500u;
  uint32_t sendLen = (len > chunkMax) ? chunkMax : len;
  if (sendLen > 0u) {
    muxSendTcp(c.dport, c.sport, c.tx_seq, c.rx_seq, kTcpAck, data, sendLen);
  }
}

static uint32_t formatDiagSnapshot(char *msg, uint32_t cap)
{
  uint64_t cnt = 0, frq = 1;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
  uint32_t upSec = frq ? static_cast<uint32_t>(cnt / frq) : 0u;
  const uint32_t txy = (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_last_xy : 0u;
  int n = snprintf(msg, cap,
      "usb t=%us st=%x cfg=%u ev=%u s=%u ce=%u/%u sl=%x "
      "mx=v%u rxp=%u txp=%u syn=%u conn=%u rst=%u dp=%u err=%u "
      "dpkt=%u rxb=%u txb=%u se=%u re=%u fl=%x pl=%u cn=%u\n"
      "swaps=%u/%u touch(st=%x pc=%u irq=%u ev=%u dn=%u up=%u xy=%u,%u)\n"
      "hidbtn op=%u ev=%u aks=%u/%u/%u\n"
      "smp req=%u run=%u cond=%u ipi_s=%llu ipi_r=%llu wd=%d\n",
      upSec, gUsbTel.state, gUsbTel.configured, gUsbTel.events_total, gUsbTel.setups,
      gUsbTel.cmd_errors, gUsbTel.stalls, gUsbTel.last_setup_lo,
      gUsbTel.mux_version, gUsbTel.mux_rx_pkts, gUsbTel.mux_tx_pkts,
      gUsbTel.mux_syns, gUsbTel.mux_connects, gUsbTel.mux_rsts,
      gUsbTel.mux_last_dport, gUsbTel.mux_last_err,
      gUsbTel.mux_data_pkts, gUsbTel.mux_rx_bytes, gUsbTel.mux_tx_bytes,
      gUsbTel.mux_last_send_err, gUsbTel.mux_last_recv_err,
      gUsbTel.mux_last_flags, gUsbTel.mux_last_paylen, gUsbTel.mux_last_conn,
      (&native_legacy_transfer_calls) ? native_legacy_transfer_calls : 0u,
      (&native_legacy_frame_count) ? native_legacy_frame_count : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.touch_state : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.touch_polls : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.irq_asserts : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_touch_events : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_touch_downs : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_touch_ups : 0u,
      (txy >> 16u), (txy & 0xffffu),
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_btn_opens : 0u,
      (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_btn_events : 0u,
      (&native_keyevents_stage) ? native_keyevents_stage : 0u,
      (&native_aks_opens) ? native_aks_opens : 0u,
      (&native_aks_calls) ? native_aks_calls : 0u,
      (&armcpu_smp_requested) ? armcpu_smp_requested : 0u,
      (&armcpu_smp_running) ? armcpu_smp_running : 0u,
      (&armcpu_smp_conduit) ? armcpu_smp_conduit : 0u,
      static_cast<unsigned long long>((&armcpu_ipi_sent) ? armcpu_ipi_sent : 0ULL),
      static_cast<unsigned long long>((&armcpu_ipi_interrupts) ? armcpu_ipi_interrupts : 0ULL),
      (&sheng_watchdog_policy_status) ? sheng_watchdog_policy_status : -99);
  if (n < 0) n = 0;
  if (static_cast<uint32_t>(n) >= cap) n = static_cast<int>(cap) - 1;
  if ((&armcpu_gic_boot[0] != nullptr) && static_cast<uint32_t>(n) + 16u < cap) {
    int gn = snprintf(msg + n, cap - static_cast<uint32_t>(n),
        "gic_b %x,%x,%x,%x,%x,%x,%x,%x stray=%u/%x\n",
        armcpu_gic_boot[0], armcpu_gic_boot[1], armcpu_gic_boot[2], armcpu_gic_boot[3],
        armcpu_gic_boot[4], armcpu_gic_boot[5], armcpu_gic_boot[6], armcpu_gic_boot[7],
        (&armcpu_irq_stray) ? armcpu_irq_stray : 0u,
        (&armcpu_irq_stray_id) ? armcpu_irq_stray_id : 0u);
    if (gn > 0) {
      n += gn;
      if (static_cast<uint32_t>(n) >= cap) n = static_cast<int>(cap) - 1;
    }
  }
  if ((&armcpu_smp_step[0] != nullptr) && static_cast<uint32_t>(n) + 16u < cap) {
    int sn = snprintf(msg + n, cap - static_cast<uint32_t>(n),
        "smp_c 1:%u/%u/%d 2:%u/%u/%d 3:%u/%u/%d 4:%u/%u/%d 5:%u/%u/%d 6:%u/%u/%d 7:%u/%u/%d\n",
        armcpu_smp_step[1], armcpu_smp_fail[1], armcpu_smp_psci_rc[1],
        armcpu_smp_step[2], armcpu_smp_fail[2], armcpu_smp_psci_rc[2],
        armcpu_smp_step[3], armcpu_smp_fail[3], armcpu_smp_psci_rc[3],
        armcpu_smp_step[4], armcpu_smp_fail[4], armcpu_smp_psci_rc[4],
        armcpu_smp_step[5], armcpu_smp_fail[5], armcpu_smp_psci_rc[5],
        armcpu_smp_step[6], armcpu_smp_fail[6], armcpu_smp_psci_rc[6],
        armcpu_smp_step[7], armcpu_smp_fail[7], armcpu_smp_psci_rc[7]);
    if (sn > 0) {
      n += sn;
      if (static_cast<uint32_t>(n) >= cap) n = static_cast<int>(cap) - 1;
    }
  }
  if ((&armcpu_core_timer[0] != nullptr) && (&armcpu_core_sgi[0] != nullptr) && static_cast<uint32_t>(n) + 16u < cap) {
    int tn = snprintf(msg + n, cap - static_cast<uint32_t>(n),
        "irq_t %u,%u,%u,%u,%u,%u,%u,%u irq_s %u,%u,%u,%u,%u,%u,%u,%u\n",
        armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3],
        armcpu_core_timer[4], armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7],
        armcpu_core_sgi[0], armcpu_core_sgi[1], armcpu_core_sgi[2], armcpu_core_sgi[3],
        armcpu_core_sgi[4], armcpu_core_sgi[5], armcpu_core_sgi[6], armcpu_core_sgi[7]);
    if (tn > 0) {
      n += tn;
      if (static_cast<uint32_t>(n) >= cap) n = static_cast<int>(cap) - 1;
    }
  }
  if (&gR11BatteryTelemetry && static_cast<uint32_t>(n) + 16u < cap) {
    const volatile struct R11BatteryTelemetry *bt = &gR11BatteryTelemetry;
    int bn = snprintf(msg + n, cap - static_cast<uint32_t>(n),
        "bat st=%x ok=%u err=%u id=%04x soc=%u%% mv=%u ma=%d t=%d.%dC "
        "spmi(st=%x chgr=%u/o%u usb=%u/o%u cs1=%02x ce=%02x urt=%02x uil=%02x) "
        "on=%u chg=%u ps(m=%x pub=%u upd=%u)\n"
        "btn p=%x/%02x g5=%x/%02x g8=%x/%02x st=%x ev=%u l=%06x c=%08x/%08x\n",
        bt->state, bt->i2c_ok, bt->i2c_err, bt->dev_type,
        bt->soc_pct, bt->voltage_mv, bt->current_ma,
        bt->temp_c_x10 / 10, (bt->temp_c_x10 < 0 ? -bt->temp_c_x10 : bt->temp_c_x10) % 10,
        bt->spmi_state, bt->spmi_apid_chgr, bt->spmi_owner_chgr,
        bt->spmi_apid_usb, bt->spmi_owner_usb,
        bt->chgr_status1, bt->chgr_enable_cmd, bt->usb_rt_sts, bt->usb_cmd_il,
        bt->usb_online, bt->is_charging,
        bt->ps_meta_status, bt->ps_published, bt->ps_updates,
        bt->btn_apid_pon, bt->btn_raw_pon,
        bt->btn_apid_g5, bt->btn_raw_g5,
        bt->btn_apid_g8, bt->btn_raw_g8,
        bt->btn_state, bt->btn_events,
        bt->btn_latch, bt->btn_cfg_g5, bt->btn_cfg_g8);
    if (bn > 0) {
      n += bn;
      if (static_cast<uint32_t>(n) >= cap) n = static_cast<int>(cap) - 1;
    }
  }
  return static_cast<uint32_t>(n);
}

static void muxResetAll()
{
  for (uint32_t i = 0; i < kMaxMuxConns; i++) {
    muxCloseConn(gMuxConns[i]);
  }
  gMuxRxLen = 0u;
  gMuxTxHead = 0u;
  gMuxTxTail = 0u;
  gMuxVersion = 0u;
  gMuxTxSeq = 0u;
  gMuxRxSeq = 0u;
  __atomic_store_n(&gUsbTel.mux_version, 0u, __ATOMIC_RELAXED);
}

static MuxConn *muxFindConn(uint16_t sport, uint16_t dport)
{
  for (uint32_t i = 0; i < kMaxMuxConns; i++) {
    if (gMuxConns[i].active && gMuxConns[i].sport == sport && gMuxConns[i].dport == dport) {
      return &gMuxConns[i];
    }
  }
  return nullptr;
}

static MuxConn *muxAllocConn()
{
  for (uint32_t i = 0; i < kMaxMuxConns; i++) {
    if (!gMuxConns[i].active) return &gMuxConns[i];
  }
  return nullptr;
}

static void muxHandleTcp(const uint8_t *tcp, uint32_t len)
{
  if (len < 20u) return;
  const uint16_t sport   = rdBe16(tcp + 0);
  const uint16_t dport   = rdBe16(tcp + 2);
  const uint32_t seq     = rdBe32(tcp + 4);
  const uint32_t ack     = rdBe32(tcp + 8);
  const uint32_t dataOff = static_cast<uint32_t>((tcp[12] >> 4) & 0xfu) * 4u;
  const uint8_t  flags   = tcp[13];
  const uint32_t win     = static_cast<uint32_t>(rdBe16(tcp + 14)) << 8;
  if (dataOff < 20u || dataOff > len) return;
  const uint8_t *payload = tcp + dataOff;
  const uint32_t payLen  = len - dataOff;

  MuxConn *c = muxFindConn(sport, dport);

  if (flags & kTcpRst) {
    if (c) muxCloseConn(*c);
    return;
  }

  if (flags & kTcpSyn) {
    __atomic_add_fetch(&gUsbTel.mux_syns, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.mux_last_dport, dport, __ATOMIC_RELAXED);
    if (c) muxCloseConn(*c);
    c = muxAllocConn();
    if (!c) {
      __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
      muxSendTcp(dport, sport, 0u, seq + 1u, kTcpRst, nullptr, 0u);
      return;
    }
    if (dport == kMuxDiagPort) {
      /* 内置诊断虚拟端口：返回实时遥测快照，收到 'R' 触发重启回 recovery */
      c->active = true;
      c->connecting = false;
      c->is_diag = true;
      c->so = nullptr;
      c->sport = sport;
      c->dport = dport;
      c->rx_seq = seq + 1u;
      c->tx_seq = 0u;
      c->tx_ack = 0u;
      c->tx_win = win ? win : 65536u;
      c->connect_ticks = 0u;
      __atomic_add_fetch(&gUsbTel.mux_connects, 1u, __ATOMIC_RELAXED);
      muxSendTcp(dport, sport, c->tx_seq, c->rx_seq, kTcpSyn | kTcpAck, nullptr, 0u);
      c->tx_seq += 1u;
      return;
    }
    socket_t so = nullptr;
    errno_t err = sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, nullptr, &so);
    if (err != 0 || so == nullptr) {
      __atomic_store_n(&gUsbTel.mux_last_err, static_cast<uint32_t>(err), __ATOMIC_RELAXED);
      __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
      muxSendTcp(dport, sport, 0u, seq + 1u, kTcpRst, nullptr, 0u);
      return;
    }
    struct sockaddr_in sin;
    bzero(&sin, sizeof(sin));
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    sin.sin_port = static_cast<in_port_t>(((dport & 0xffu) << 8) | ((dport >> 8) & 0xffu));
    sin.sin_addr.s_addr = 0x0100007fu; /* 127.0.0.1 in network byte order (little-endian host) */

    err = sock_connect(so, reinterpret_cast<const struct sockaddr *>(&sin), MSG_DONTWAIT);
    if (err != 0 && err != EINPROGRESS) {
      sock_close(so);
      __atomic_store_n(&gUsbTel.mux_last_err, static_cast<uint32_t>(err), __ATOMIC_RELAXED);
      __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
      muxSendTcp(dport, sport, 0u, seq + 1u, kTcpRst, nullptr, 0u);
      return;
    }

    c->active = true;
    c->is_diag = false;
    c->so = so;
    c->sport = sport;
    c->dport = dport;
    c->rx_seq = seq + 1u;
    c->tx_seq = 0u;
    c->tx_ack = 0u;
    c->tx_win = win ? win : 65536u;
    c->connect_ticks = 0u;

    if (err == 0 || sock_isconnected(so)) {
      c->connecting = false;
      __atomic_add_fetch(&gUsbTel.mux_connects, 1u, __ATOMIC_RELAXED);
      muxSendTcp(dport, sport, c->tx_seq, c->rx_seq, kTcpSyn | kTcpAck, nullptr, 0u);
      c->tx_seq += 1u;
    } else {
      c->connecting = true;
    }
    return;
  }

  if (!c) {
    __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
    muxSendTcp(dport, sport, ack, seq + payLen, kTcpRst, nullptr, 0u);
    return;
  }

  if (flags & kTcpAck) {
    c->tx_ack = ack;
    if (win > 0u) c->tx_win = win;
  }

  if (payLen > 0u && c->is_diag) {
    c->rx_seq += payLen;
    const uint8_t cmd = payload[0];
    const uint32_t page = (payLen >= 2u && payload[1] >= '0' && payload[1] <= '9')
        ? static_cast<uint32_t>(payload[1] - '0') : 0u;
    if (cmd == 'R') {
      const char rmsg[] = "rebooting\n";
      muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                 reinterpret_cast<const uint8_t *>(rmsg), sizeof(rmsg) - 1u);
      c->tx_seq += sizeof(rmsg) - 1u;
      __atomic_store_n(&gRebootRequested, 1u, __ATOMIC_RELEASE);
    } else if (cmd == 'p') {
      /* 导出 BootProgress [spawn]（CRASH/REASON/THROW/XPC 及全进程启动/退出计数） */
      if (page == 0u) {
        gDiagLogLen = 0u;
        if (boot_progress_spawn_rows) {
          gDiagLogLen = static_cast<uint32_t>(boot_progress_spawn_rows(reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
        }
      }
      const uint32_t off = page * 3500u;
      if (off < gDiagLogLen) {
        const uint32_t rem = gDiagLogLen - off;
        const uint32_t n = rem > 3500u ? 3500u : rem;
        muxDiagSendSlice(*c, gDiagBuf + off, n);
        c->tx_seq += n;
      } else {
        const char endm[] = "<END>\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(endm), sizeof(endm) - 1u);
        c->tx_seq += sizeof(endm) - 1u;
      }
    } else if (cmd == 'l') {
      /* 导出 64 KiB gLogRing 内核控制台日志（l0=最新 3500B, l1=再往前一页...） */
      const uint32_t wpos = __atomic_load_n(&gLogWritePos, __ATOMIC_ACQUIRE);
      const uint32_t total = (wpos > kLogRingSize) ? kLogRingSize : wpos;
      const uint32_t back = (page + 1u) * 3500u;
      if (page * 3500u >= total) {
        const char endm[] = "<END>\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(endm), sizeof(endm) - 1u);
        c->tx_seq += sizeof(endm) - 1u;
      } else {
        const uint32_t n = (back > total) ? (total - page * 3500u) : 3500u;
        const uint32_t start = wpos - (page * 3500u + n);
        for (uint32_t i = 0u; i < n; i++) {
          gDiagBuf[i] = gLogRing[(start + i) & kLogRingMask];
        }
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == 'd' || cmd == 'Y') {
      gDiagLogLen = 0u;
      if (cmd == 'Y' && r11_dump_prefs_and_crashes) {
        gDiagLogLen = static_cast<uint32_t>(r11_dump_prefs_and_crashes(reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      } else if (cmd == 'd' && r11_stat_paths) {
        gDiagLogLen = static_cast<uint32_t>(r11_stat_paths(reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      }
      if (gDiagLogLen == 0u) {
        const char nm[] = "unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      } else {
        const uint32_t n = (gDiagLogLen > 3500u) ? 3500u : gDiagLogLen;
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == 'L' || cmd == 'K' || cmd == 'P') {
      const char *path = (cmd == 'L') ? "/private/var/logs/lockdownd.log" :
                         (cmd == 'K') ? "/private/var/logs/keybagd.log.0" :
                                        "/private/var/root/Library/Lockdown/data_ark.plist";
      gDiagLogLen = 0u;
      if (r11_read_file_tail) {
        gDiagLogLen = static_cast<uint32_t>(r11_read_file_tail(path, page, reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      }
      if (gDiagLogLen == 0u) {
        const char nm[] = "unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      } else {
        const uint32_t n = (gDiagLogLen > 3500u) ? 3500u : gDiagLogLen;
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == 'e' || cmd == 'E') {
      if (cmd == 'E' && qcom_emmc_bench_read_16m) {
        (void)qcom_emmc_bench_read_16m();
      }
      const uint64_t rb = (&r11_emmc_rd_bytes != nullptr) ? r11_emmc_rd_bytes : 0ULL;
      const uint64_t rt = (&r11_emmc_rd_ticks != nullptr) ? r11_emmc_rd_ticks : 0ULL;
      const uint64_t wb = (&r11_emmc_wr_bytes != nullptr) ? r11_emmc_wr_bytes : 0ULL;
      const uint64_t wt = (&r11_emmc_wr_ticks != nullptr) ? r11_emmc_wr_ticks : 0ULL;
      const uint64_t bb = (&r11_emmc_bench_bytes != nullptr) ? r11_emmc_bench_bytes : 0ULL;
      const uint64_t bt = (&r11_emmc_bench_ticks != nullptr) ? r11_emmc_bench_ticks : 0ULL;
      /* 19.2 MHz ticks -> MB/s * 10 = (bytes * 192000000) / (ticks * 1048576) */
      const uint32_t r_mb10 = rt ? static_cast<uint32_t>((rb * 183ULL) / rt) : 0u;
      const uint32_t w_mb10 = wt ? static_cast<uint32_t>((wb * 183ULL) / wt) : 0u;
      const uint32_t b_mb10 = bt ? static_cast<uint32_t>((bb * 183ULL) / bt) : 0u;
      const uint32_t mode = (&r11_emmc_mode != nullptr) ? r11_emmc_mode : 0u;
      const char *mname = (mode == 2u) ? "ADMA2-HS200-192M" :
                          (mode == 1u) ? "ADMA2-50M" : "PIO-50M";
      int n = snprintf(
          reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf),
          "emmc mode=%u(%s) rw_ok=%u err=%03x adma_err=%08x\n"
          "clk gcc=%08x g4=%08x hc1=%02x hc2=%04x clk=%04x vs=%08x vs3=%08x\n"
          "dll cfg=%08x st=%08x tune_mask=%04x phase=%d\n"
          "adma rd=%u/%u wr=%u/%u c18=%u c25=%u a256=%u maxb=%u\n"
          "state fl=%u lock=%u/%u/%u u=%u mtx=%016llx/%016llx last=%x/%u vol=%s sys=%s\n"
          "rd=%lluB %u.%uMB/s wr=%lluB %u.%uMB/s bench=%lluB %u.%uMB/s berr=%x\n",
          mode, mname,
          (&r11_rw_ok != nullptr) ? r11_rw_ok : 0u,
          (&r11_emmc_native_err != nullptr) ? r11_emmc_native_err : 0u,
          (&r11_emmc_last_adma_err != nullptr) ? r11_emmc_last_adma_err : 0u,
          (&r11_emmc_gcc_cfg != nullptr) ? r11_emmc_gcc_cfg : 0u,
          (&r11_emmc_gpll4_mode != nullptr) ? r11_emmc_gpll4_mode : 0u,
          (&qcom_emmc_hc1 != nullptr) ? qcom_emmc_hc1 : 0u,
          (&r11_emmc_hc2_cur != nullptr) ? r11_emmc_hc2_cur : 0u,
          (&sirius_emmc_clock != nullptr) ? sirius_emmc_clock : 0u,
          (&r11_emmc_vspec != nullptr) ? r11_emmc_vspec : 0u,
          (&r11_emmc_vspec3 != nullptr) ? r11_emmc_vspec3 : 0u,
          (&r11_emmc_dll_cfg != nullptr) ? r11_emmc_dll_cfg : 0u,
          (&r11_emmc_dll_st != nullptr) ? r11_emmc_dll_st : 0u,
          (&r11_emmc_tune_mask != nullptr) ? r11_emmc_tune_mask : 0u,
          (&r11_emmc_tune_phase != nullptr) ? r11_emmc_tune_phase : -1,
          (&r11_emmc_adma_rd_ok != nullptr) ? r11_emmc_adma_rd_ok : 0u,
          (&r11_emmc_adma_rd_fb != nullptr) ? r11_emmc_adma_rd_fb : 0u,
          (&r11_emmc_adma_wr_ok != nullptr) ? r11_emmc_adma_wr_ok : 0u,
          (&r11_emmc_adma_wr_fb != nullptr) ? r11_emmc_adma_wr_fb : 0u,
          (&r11_emmc_c18_ok != nullptr) ? r11_emmc_c18_ok : 0u,
          (&r11_emmc_c25_ok != nullptr) ? r11_emmc_c25_ok : 0u,
          (&r11_emmc_adma_256k != nullptr) ? r11_emmc_adma_256k : 0u,
          (&r11_emmc_max_blks != nullptr) ? r11_emmc_max_blks : 0u,
          (&r11_emmc_in_flight != nullptr) ? r11_emmc_in_flight : 0u,
          (&r11_emmc_ltag != nullptr) ? r11_emmc_ltag : 0u,
          (&r11_emmc_lsub != nullptr) ? r11_emmc_lsub : 0u,
          (&r11_emmc_lcnt != nullptr) ? r11_emmc_lcnt : 0u,
          (&r11_emmc_ucnt != nullptr) ? r11_emmc_ucnt : 0u,
          static_cast<unsigned long long>((&r11_emmc_l0 != nullptr) ? r11_emmc_l0 : 0ULL),
          static_cast<unsigned long long>((&r11_emmc_l1 != nullptr) ? r11_emmc_l1 : 0ULL),
          (&r11_emmc_last_lba != nullptr) ? r11_emmc_last_lba : 0u,
          (&r11_emmc_last_n != nullptr) ? r11_emmc_last_n : 0u,
          (r11_vol_info != nullptr && r11_vol_info[0]) ? r11_vol_info : "-",
          (r11_sysos_info != nullptr && r11_sysos_info[0]) ? r11_sysos_info : "-",
          static_cast<unsigned long long>(rb), r_mb10 / 10u, r_mb10 % 10u,
          static_cast<unsigned long long>(wb), w_mb10 / 10u, w_mb10 % 10u,
          static_cast<unsigned long long>(bb), b_mb10 / 10u, b_mb10 % 10u,
          (&r11_emmc_bench_err != nullptr) ? r11_emmc_bench_err : 0u);
      if (n > 0) {
        const uint32_t sn = (static_cast<uint32_t>(n) > 3500u) ? 3500u : static_cast<uint32_t>(n);
        muxDiagSendSlice(*c, gDiagBuf, sn);
        c->tx_seq += sn;
      }
    } else if (cmd == 'Q') {
      /* 安全探测当前核 GICR/SGI 0..15 与 SPI 16..19 寄存器状态（不触碰 ICC_HPPIR*） */
      gDiagLogLen = 0u;
      if (r11_armcpu_ipi_probe) {
        gDiagLogLen = static_cast<uint32_t>(r11_armcpu_ipi_probe(reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      }
      if (gDiagLogLen == 0u) {
        const char nm[] = "ipi-probe unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      } else {
        const uint32_t n = (gDiagLogLen > 3500u) ? 3500u : gDiagLogLen;
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == 'k') {
      /* 导出 AppleKeyStore selector 调用次数与返回码 */
      gDiagLogLen = 0u;
      if (r11_aks_diag) {
        gDiagLogLen = static_cast<uint32_t>(r11_aks_diag(reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      }
      if (gDiagLogLen == 0u) {
        const char nm[] = "unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      } else {
        const uint32_t n = (gDiagLogLen > 3500u) ? 3500u : gDiagLogLen;
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == 'g') {
      /* 导出 Adreno 512 硬件状态与最近日志（无副作用） */
      gDiagLogLen = 0u;
      if (r11_gpu_diag) {
        gDiagLogLen = static_cast<uint32_t>(r11_gpu_diag(reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      }
      if (gDiagLogLen == 0u) {
        const char nm[] = "gpu unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      } else {
        const uint32_t n = (gDiagLogLen > 3500u) ? 3500u : gDiagLogLen;
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == '1' || cmd == '2' || cmd == 'Z' || cmd == 'B' || cmd == 'G' ||
               cmd == 'M' || cmd == '4' || cmd == 'h' || cmd == 'C' || cmd == 'O' || cmd == 'F' || cmd == 'V') {
      /* 分阶段触发 Adreno 512 点亮、HW 2D Blit(B)、KMD 3D 自测(M)、CPU 频率采样(C/O)/升频(F/V)与 GPU 线程 Home 测试(h) */
      if (r11_gpu_cmd) {
        r11_gpu_cmd(static_cast<char>(cmd));
        char qmsg[32];
        int qn = snprintf(qmsg, sizeof(qmsg), "gpu queued %c\n", static_cast<char>(cmd));
        if (qn > 0) {
          muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                     reinterpret_cast<const uint8_t *>(qmsg), static_cast<uint32_t>(qn));
          c->tx_seq += static_cast<uint32_t>(qn);
        }
      } else {
        const char nm[] = "gpu unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      }
    } else if (cmd == 't' || cmd == 'm' || cmd == 'a' || cmd == 'b' || cmd == 'f' || cmd == 'S') {
      const char *target = (cmd == 't') ? "lockdownd" :
                           (cmd == 'm') ? "mediaserverd" :
                           (cmd == 'a') ? "assistivetouchd" :
                           (cmd == 'f') ? "fairplayd.H2" :
                           (cmd == 'S') ? "SpringBoard" : "backboardd";
      gDiagLogLen = 0u;
      if (boot_diag_proc_threads) {
        gDiagLogLen = static_cast<uint32_t>(boot_diag_proc_threads(target, reinterpret_cast<char *>(gDiagBuf), sizeof(gDiagBuf)));
      }
      if (gDiagLogLen == 0u) {
        const char nm[] = "unavailable\n";
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                   reinterpret_cast<const uint8_t *>(nm), sizeof(nm) - 1u);
        c->tx_seq += sizeof(nm) - 1u;
      } else {
        const uint32_t n = (gDiagLogLen > 3500u) ? 3500u : gDiagLogLen;
        muxDiagSendSlice(*c, gDiagBuf, n);
        c->tx_seq += n;
      }
    } else if (cmd == 'H' || cmd == 'U' || cmd == 'D' || cmd == 'W') {
      const int32_t key = (cmd == 'W') ? 0 : (cmd == 'U') ? 1 : (cmd == 'D') ? 2 : 3;
      __atomic_store_n(&gPendingKey, key, __ATOMIC_RELEASE);
      const char kmsg[] = "key queued\n";
      muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                 reinterpret_cast<const uint8_t *>(kmsg), sizeof(kmsg) - 1u);
      c->tx_seq += sizeof(kmsg) - 1u;
    } else {
      char msg[1536];
      uint32_t mlen = formatDiagSnapshot(msg, sizeof(msg));
      muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck,
                 reinterpret_cast<const uint8_t *>(msg), mlen);
      c->tx_seq += mlen;
    }
    return;
  }

  if (payLen > 0u) {
    __atomic_add_fetch(&gUsbTel.mux_data_pkts, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.mux_last_flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.mux_last_paylen, payLen, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.mux_last_conn, c->connecting ? 1u : 0u, __ATOMIC_RELAXED);
  }

  if (payLen > 0u && !c->connecting && c->so != nullptr) {
    uint32_t off = 0u;
    while (off < payLen) {
      struct iovec iov;
      iov.iov_base = const_cast<uint8_t *>(payload + off);
      iov.iov_len  = payLen - off;
      struct msghdr msg;
      bzero(&msg, sizeof(msg));
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      size_t sent = 0;
      errno_t err = sock_send(c->so, &msg, MSG_DONTWAIT, &sent);
      __atomic_store_n(&gUsbTel.mux_last_send_err, static_cast<uint32_t>(err), __ATOMIC_RELAXED);
      if (err == EWOULDBLOCK || err == EAGAIN) break;
      if (err != 0 || sent == 0u) {
        __atomic_store_n(&gUsbTel.mux_last_err, static_cast<uint32_t>(err), __ATOMIC_RELAXED);
        __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
        muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpRst, nullptr, 0u);
        muxCloseConn(*c);
        return;
      }
      off += static_cast<uint32_t>(sent);
    }
    c->rx_seq += off;
    __atomic_add_fetch(&gUsbTel.mux_rx_bytes, off, __ATOMIC_RELAXED);
    muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck, nullptr, 0u);
  }

  if (flags & kTcpFin) {
    c->rx_seq += 1u;
    muxSendTcp(c->dport, c->sport, c->tx_seq, c->rx_seq, kTcpAck | kTcpFin, nullptr, 0u);
    muxCloseConn(*c);
  }
}

static void muxProcessFrame(const uint8_t *frame, uint32_t len)
{
  if (len < 8u) return;
  const uint32_t proto = rdBe32(frame + 0);
  const uint32_t flen  = rdBe32(frame + 4);
  if (flen > len) return;

  __atomic_add_fetch(&gUsbTel.mux_rx_pkts, 1u, __ATOMIC_RELAXED);

  if (proto == MUX_PROTO_VERSION) {
    if (flen < 20u) return;
    const uint32_t hostMajor = rdBe32(frame + 8);
    const uint32_t useMajor  = (hostMajor >= 2u) ? 2u : 1u;
    uint8_t reply[20];
    bzero(reply, sizeof(reply));
    wrBe32(reply + 0, MUX_PROTO_VERSION);
    wrBe32(reply + 4, 20u);
    wrBe32(reply + 8, useMajor);
    wrBe32(reply + 12, 0u);
    wrBe32(reply + 16, 0u);
    gMuxVersion = useMajor;
    gMuxTxSeq = 0u;
    gMuxRxSeq = 0u;
    __atomic_store_n(&gUsbTel.mux_version, gMuxVersion, __ATOMIC_RELAXED);
    muxEnqueueRaw(reply, sizeof(reply));
    IOLog("[r11-usb] USBMux version handshake v%u\n", useMajor);
    return;
  }

  const uint32_t hdrLen = (gMuxVersion >= 2u) ? 16u : 8u;
  if (flen < hdrLen) return;
  if (gMuxVersion >= 2u) {
    const uint32_t magic = rdBe32(frame + 8);
    if (magic == MUX_V2_MAGIC) {
      gMuxRxSeq = rdBe16(frame + 12);
    }
  }

  if (proto == MUX_PROTO_SETUP) {
    for (uint32_t i = 0; i < kMaxMuxConns; i++) muxCloseConn(gMuxConns[i]);
    gMuxTxSeq = 0u;
    return;
  }

  if (proto == MUX_PROTO_TCP) {
    muxHandleTcp(frame + hdrLen, flen - hdrLen);
  }
}

static void muxFeedRxBytes(const uint8_t *data, uint32_t len)
{
  if (len == 0u) return;
  if (gMuxRxLen + len > kMuxRxReasmMax) {
    gMuxRxLen = 0u;
    if (len > kMuxRxReasmMax) return;
  }
  memcpy(gMuxRxBuf + gMuxRxLen, data, len);
  gMuxRxLen += len;

  while (gMuxRxLen >= 8u) {
    const uint32_t flen = rdBe32(gMuxRxBuf + 4);
    if (flen < 8u || flen > kMuxRxReasmMax) {
      gMuxRxLen = 0u;
      break;
    }
    if (gMuxRxLen < flen) break;
    muxProcessFrame(gMuxRxBuf, flen);
    const uint32_t rem = gMuxRxLen - flen;
    if (rem > 0u) memmove(gMuxRxBuf, gMuxRxBuf + flen, rem);
    gMuxRxLen = rem;
  }
}

static void muxPollSockets()
{
  if (!gConfigured || gMuxVersion == 0u) return;
  static uint8_t sReadBuf[3800];
  for (uint32_t i = 0; i < kMaxMuxConns; i++) {
    MuxConn &c = gMuxConns[i];
    if (!c.active || c.so == nullptr) continue;

    if (c.connecting) {
      if (sock_isconnected(c.so)) {
        c.connecting = false;
        __atomic_add_fetch(&gUsbTel.mux_connects, 1u, __ATOMIC_RELAXED);
        muxSendTcp(c.dport, c.sport, c.tx_seq, c.rx_seq, kTcpSyn | kTcpAck, nullptr, 0u);
        c.tx_seq += 1u;
      } else {
        int soerr = 0;
        int optlen = sizeof(soerr);
        if (sock_getsockopt(c.so, SOL_SOCKET, SO_ERROR, &soerr, &optlen) == 0 && soerr != 0) {
          __atomic_store_n(&gUsbTel.mux_last_err, static_cast<uint32_t>(soerr), __ATOMIC_RELAXED);
          __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
          muxSendTcp(c.dport, c.sport, 0u, c.rx_seq, kTcpRst, nullptr, 0u);
          muxCloseConn(c);
        } else if (++c.connect_ticks > 1500u) {
          __atomic_store_n(&gUsbTel.mux_last_err, ETIMEDOUT, __ATOMIC_RELAXED);
          __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
          muxSendTcp(c.dport, c.sport, 0u, c.rx_seq, kTcpRst, nullptr, 0u);
          muxCloseConn(c);
        }
      }
      continue;
    }

    /* Check TX queue headroom and host window before reading */
    uint32_t nextQ = (gMuxTxHead + 1u) % kMuxTxQSlots;
    if (nextQ == gMuxTxTail) continue;
    int32_t inFlight = static_cast<int32_t>(c.tx_seq - c.tx_ack);
    if (inFlight < 0) inFlight = 0;
    const uint32_t effWin = (c.tx_win >= 4096u) ? c.tx_win : 65536u;
    if (static_cast<uint32_t>(inFlight) >= effWin) continue;
    uint32_t canRead = effWin - static_cast<uint32_t>(inFlight);
    if (canRead > sizeof(sReadBuf)) canRead = sizeof(sReadBuf);

    struct iovec iov;
    iov.iov_base = sReadBuf;
    iov.iov_len  = canRead;
    struct msghdr msg;
    bzero(&msg, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    size_t got = 0;
    errno_t err = sock_receive(c.so, &msg, MSG_DONTWAIT, &got);
    __atomic_store_n(&gUsbTel.mux_last_recv_err, static_cast<uint32_t>(err), __ATOMIC_RELAXED);
    if (err == EWOULDBLOCK || err == EAGAIN) continue;
    if (err != 0 || got == 0u) {
      __atomic_add_fetch(&gUsbTel.mux_rsts, 1u, __ATOMIC_RELAXED);
      muxSendTcp(c.dport, c.sport, c.tx_seq, c.rx_seq, kTcpRst, nullptr, 0u);
      muxCloseConn(c);
      continue;
    }
    if (muxSendTcp(c.dport, c.sport, c.tx_seq, c.rx_seq, kTcpAck, sReadBuf, static_cast<uint32_t>(got))) {
      c.tx_seq += static_cast<uint32_t>(got);
      __atomic_add_fetch(&gUsbTel.mux_tx_bytes, static_cast<uint32_t>(got), __ATOMIC_RELAXED);
    }
  }
}

/* ============================================================================
 * DWC3 Hardware Helpers
 * ============================================================================ */

static inline void dcacheClean(const void *ptr, size_t len)
{
  uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63u);
  uintptr_t end   = (reinterpret_cast<uintptr_t>(ptr) + len + 63u) & ~static_cast<uintptr_t>(63u);
  for (uintptr_t p = start; p < end; p += 64u) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static inline void dcacheFlushInv(const void *ptr, size_t len)
{
  uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63u);
  uintptr_t end   = (reinterpret_cast<uintptr_t>(ptr) + len + 63u) & ~static_cast<uintptr_t>(63u);
  for (uintptr_t p = start; p < end; p += 64u) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static bool mapWin(Window &w, uint64_t phys, uint32_t size)
{
  IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
  if (!mem) return false;
  w.map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
  mem->release();
  if (!w.map) return false;
  w.base = static_cast<uintptr_t>(w.map->getVirtualAddress());
  return w.base != 0;
}

static inline uint32_t rd32(const Window &w, uint32_t off)
{
  uint32_t v = *reinterpret_cast<volatile uint32_t *>(w.base + off);
  __asm__ volatile("dsb sy" ::: "memory");
  return v;
}

static inline void wr32(const Window &w, uint32_t off, uint32_t v)
{
  *reinterpret_cast<volatile uint32_t *>(w.base + off) = v;
  __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t enableCbcr(const Window &w, uint32_t off)
{
  uint32_t v = rd32(w, off);
  if ((v & 1u) == 0u) {
    wr32(w, off, v | 1u);
    for (uint32_t i = 0; i < 200u; i++) {
      v = rd32(w, off);
      if ((v & (1u << 31)) == 0u) break;
      IODelay(10);
    }
  }
  return rd32(w, off);
}

static bool dwcDepCmd(uint32_t ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2, uint8_t *outRsc = nullptr)
{
  wr32(gDwc3, DWC3_DEPCMDPAR2(ep), p2);
  wr32(gDwc3, DWC3_DEPCMDPAR1(ep), p1);
  wr32(gDwc3, DWC3_DEPCMDPAR0(ep), p0);
  wr32(gDwc3, DWC3_DEPCMD(ep), cmd | DEPCMD_CMDACT);
  for (uint32_t i = 0; i < 5000u; i++) {
    uint32_t v = rd32(gDwc3, DWC3_DEPCMD(ep));
    if ((v & DEPCMD_CMDACT) == 0u) {
      if (((v >> 12) & 0xfu) != 0u) {
        __atomic_add_fetch(&gUsbTel.cmd_errors, 1u, __ATOMIC_RELAXED);
      }
      if (outRsc) *outRsc = static_cast<uint8_t>((v >> 16) & 0x7fu);
      return true;
    }
    IODelay(5);
  }
  __atomic_add_fetch(&gUsbTel.cmd_timeouts, 1u, __ATOMIC_RELAXED);
  return false;
}

static void startTrb(uint32_t ep, uint32_t trbOff, uint32_t bufOff, uint32_t len, uint32_t ctrl, uint8_t *outRsc)
{
  Dwc3Trb *trb = reinterpret_cast<Dwc3Trb *>(gDmaVirt + trbOff);
  uint64_t bpa = gDmaPhys + bufOff;
  uint64_t tpa = gDmaPhys + trbOff;
  trb->bpl  = static_cast<uint32_t>(bpa & 0xffffffffULL);
  trb->bph  = static_cast<uint32_t>(bpa >> 32);
  trb->size = len & 0x00ffffffu;
  trb->ctrl = ctrl | TRB_CTRL_HWO;
  dcacheClean(trb, sizeof(Dwc3Trb));
  /* Synopsys DWC3 DEPCMD_STARTTRANSFER: PAR0 = TDAddrHigh, PAR1 = TDAddrLow */
  (void)dwcDepCmd(ep, DEPCMD_STARTTRANSFER,
                  static_cast<uint32_t>(tpa >> 32),
                  static_cast<uint32_t>(tpa & 0xffffffffULL), 0u, outRsc);
}

static void endTransfer(uint32_t ep, uint8_t &rsc)
{
  if (rsc == 0u) return;
  (void)dwcDepCmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | (static_cast<uint32_t>(rsc) << 16), 0u, 0u, 0u);
  rsc = 0u;
  IODelay(100);
}

static void armEp0Setup()
{
  gEp0Phase = kEp0Setup;
  gEp0ThreeStage = false;
  gPendingSetLineCoding = false;
  dcacheFlushInv(gDmaVirt + kSetupBufOff, 64u);
  startTrb(kEp0Out, kTrbEp0OutOff, kSetupBufOff, 8u,
           TRB_CTRL_CONTROL_SETUP | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_CTRL_ISP_IMI,
           &gEp0OutRsc);
}

static void stallEp0()
{
  __atomic_add_fetch(&gUsbTel.stalls, 1u, __ATOMIC_RELAXED);
  (void)dwcDepCmd(kEp0Out, DEPCMD_SETSTALL, 0u, 0u, 0u);
  armEp0Setup();
}

static void armCdcBulkOut()
{
  if (!gConfigured || gUsbMode != 0u || gEp1OutActive) return;
  dcacheFlushInv(gDmaVirt + kCdcRxOff, 512u);
  gEp1OutActive = true;
  startTrb(kEp1Out, kTrbEp1OutOff, kCdcRxOff, 512u,
           TRB_CTRL_NORMAL | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_CTRL_ISP_IMI,
           &gEp1OutRsc);
}

static void sendCdcBulkIn(const void *data, uint32_t len)
{
  if (!gConfigured || gUsbMode != 0u || gEp1InActive || len == 0u) return;
  if (len > 2048u) len = 2048u;
  memcpy(gDmaVirt + kCdcTxOff, data, len);
  dcacheClean(gDmaVirt + kCdcTxOff, len);
  gEp1InActive = true;
  startTrb(kEp1In, kTrbEp1InOff, kCdcTxOff, len,
           TRB_CTRL_NORMAL | TRB_CTRL_LST | TRB_CTRL_IOC,
           &gEp1InRsc);
}

static void armMuxBulkOut()
{
  if (!gConfigured || gUsbMode == 0u || gEp2OutActive) return;
  dcacheFlushInv(gDmaVirt + kMuxRxOff, kMuxRxMax);
  gEp2OutActive = true;
  startTrb(kEp2Out, kTrbEp2OutOff, kMuxRxOff, kMuxRxMax,
           TRB_CTRL_NORMAL | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_CTRL_ISP_IMI,
           &gEp2OutRsc);
}

static void drainMuxTx()
{
  if (!gConfigured || gUsbMode == 0u || gEp3InActive) return;
  if (gMuxTxHead == gMuxTxTail) return;
  const MuxTxPacket &pkt = gMuxTxQ[gMuxTxTail];
  const uint32_t len = pkt.len;
  const uint32_t bulkMps = ((rd32(gDwc3, DWC3_DSTS) & 7u) == 0u) ? 512u : 64u;
  memcpy(gDmaVirt + kMuxTxOff, pkt.data, len);
  dcacheClean(gDmaVirt + kMuxTxOff, len);
  gMuxTxTail = (gMuxTxTail + 1u) % kMuxTxQSlots;
  gEp3InActive = true;
  gMuxNeedZlp = ((len % bulkMps) == 0u);
  startTrb(kEp3In, kTrbEp3InOff, kMuxTxOff, len,
           TRB_CTRL_NORMAL | TRB_CTRL_LST | TRB_CTRL_IOC,
           &gEp3InRsc);
}

static void stopDataEndpoints()
{
  endTransfer(kEp1Out, gEp1OutRsc); gEp1OutActive = false;
  endTransfer(kEp1In,  gEp1InRsc);  gEp1InActive  = false;
  endTransfer(kEp2Out, gEp2OutRsc); gEp2OutActive = false;
  endTransfer(kEp3In,  gEp3InRsc);  gEp3InActive  = false;
  gMuxNeedZlp = false;
  muxResetAll();
}

static void configureEndpoints()
{
  stopDataEndpoints();

  /* DEPSTARTCFG with XferRscIdx = 2 on ep 0 */
  (void)dwcDepCmd(kEp0Out, DEPCMD_DEPSTARTCFG | (2u << 16), 0u, 0u, 0u);

  const uint32_t spd = rd32(gDwc3, DWC3_DSTS) & 7u;
  const uint32_t bulkMps = (spd == 0u) ? 512u : 64u;

  uint32_t epMask = (1u << kEp0Out) | (1u << kEp0In);
  if (gUsbMode == 0u) {
    /* EP1 OUT (phys 2, USB 0x01, CDC Bulk OUT) */
    (void)dwcDepCmd(kEp1Out, DEPCMD_SETEPCONFIG, (2u << 1) | (bulkMps << 3), (2u << 25) | (1u << 8), 0u);
    (void)dwcDepCmd(kEp1Out, DEPCMD_SETTRANSFRES, 1u, 0u, 0u);

    /* EP1 IN (phys 3, USB 0x81, CDC Bulk IN, FIFO 1) */
    (void)dwcDepCmd(kEp1In, DEPCMD_SETEPCONFIG, (2u << 1) | (bulkMps << 3) | (1u << 17), (3u << 25) | (1u << 8), 0u);
    (void)dwcDepCmd(kEp1In, DEPCMD_SETTRANSFRES, 1u, 0u, 0u);

    /* EP2 IN (phys 5, USB 0x82, CDC Intr IN, FIFO 2, bInterval_m1=8) */
    (void)dwcDepCmd(kEp2In, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17), (5u << 25) | (8u << 16) | (1u << 8), 0u);
    (void)dwcDepCmd(kEp2In, DEPCMD_SETTRANSFRES, 1u, 0u, 0u);

    epMask |= (1u << kEp1Out) | (1u << kEp1In) | (1u << kEp2In);
  } else {
    /* Config 3: 仅启用 Apple USBMux 数据端点 (EP 0x02 Bulk OUT / EP 0x83 Bulk IN) */
    (void)dwcDepCmd(kEp2Out, DEPCMD_SETEPCONFIG, (2u << 1) | (bulkMps << 3), (4u << 25) | (1u << 8), 0u);
    (void)dwcDepCmd(kEp2Out, DEPCMD_SETTRANSFRES, 1u, 0u, 0u);

    (void)dwcDepCmd(kEp3In, DEPCMD_SETEPCONFIG, (2u << 1) | (bulkMps << 3) | (3u << 17), (7u << 25) | (1u << 8), 0u);
    (void)dwcDepCmd(kEp3In, DEPCMD_SETTRANSFRES, 1u, 0u, 0u);

    epMask |= (1u << kEp2Out) | (1u << kEp3In);
  }

  wr32(gDwc3, DWC3_DALEPENA, epMask);
  gConfigured = true;
  armCdcBulkOut();
  armMuxBulkOut();
}

static uint32_t buildStringDesc(uint8_t *dst, const char *s)
{
  size_t n = strlen(s);
  if (n > 60u) n = 60u;
  dst[0] = static_cast<uint8_t>(2u + n * 2u);
  dst[1] = 0x03u;
  for (size_t i = 0; i < n; i++) {
    dst[2u + i * 2u] = static_cast<uint8_t>(s[i]);
    dst[3u + i * 2u] = 0u;
  }
  return static_cast<uint32_t>(2u + n * 2u);
}

static void handleSetup()
{
  dcacheFlushInv(gDmaVirt + kSetupBufOff, 64u);
  const uint8_t *s = gDmaVirt + kSetupBufOff;
  const uint8_t  bmReqType = s[0];
  const uint8_t  bRequest  = s[1];
  const uint16_t wValue    = static_cast<uint16_t>(s[2] | (s[3] << 8));
  const uint16_t wIndex    = static_cast<uint16_t>(s[4] | (s[5] << 8));
  const uint16_t wLength   = static_cast<uint16_t>(s[6] | (s[7] << 8));

  uint32_t sIdx = __atomic_fetch_add(&gUsbTel.setups, 1u, __ATOMIC_RELAXED);
  uint32_t slo = 0, shi = 0;
  memcpy(&slo, s, 4u);
  memcpy(&shi, s + 4u, 4u);
  __atomic_store_n(&gUsbTel.last_setup_lo, slo, __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.last_setup_hi, shi, __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.setup_hist_lo[sIdx & 7u], slo, __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.setup_hist_hi[sIdx & 7u], shi, __ATOMIC_RELAXED);

  uint8_t *buf = gDmaVirt + kEp0DataOff;
  uint32_t respLen = 0u;
  bool handled = false;
  (void)wIndex;

  if ((bmReqType & 0x60u) == 0x00u) { /* Standard request */
    switch (bRequest) {
    case 0x06u: { /* GET_DESCRIPTOR */
      const uint8_t dtype = static_cast<uint8_t>(wValue >> 8);
      const uint8_t didx  = static_cast<uint8_t>(wValue & 0xffu);
      const uint32_t spd  = rd32(gDwc3, DWC3_DSTS) & 7u;
      if (dtype == 0x01u) {
        if (gUsbMode != 0u) { memcpy(buf, kAppleDevDesc, sizeof(kAppleDevDesc)); respLen = sizeof(kAppleDevDesc); }
        else                { memcpy(buf, kCdcDevDesc,   sizeof(kCdcDevDesc));   respLen = sizeof(kCdcDevDesc);   }
        handled = true;
      } else if (dtype == 0x02u || dtype == 0x07u) {
        const bool wantHS = (dtype == 0x02u) ? (spd == 0u) : (spd != 0u);
        if (gUsbMode != 0u) {
          if (didx == 0u) {
            memcpy(buf, kAppleCfg1Desc, sizeof(kAppleCfg1Desc));
            respLen = sizeof(kAppleCfg1Desc);
            handled = true;
          } else if (didx == 1u) {
            memcpy(buf, kAppleCfg2Desc, sizeof(kAppleCfg2Desc));
            respLen = sizeof(kAppleCfg2Desc);
            handled = true;
          } else if (didx == 2u) {
            memcpy(buf, wantHS ? kAppleCfg3DescHS : kAppleCfg3DescFS, sizeof(kAppleCfg3DescHS));
            respLen = sizeof(kAppleCfg3DescHS);
            handled = true;
          }
          if (handled) buf[1] = dtype;
        } else if (didx == 0u) {
          memcpy(buf, wantHS ? kCdcCfgDescHS : kCdcCfgDescFS, sizeof(kCdcCfgDescHS));
          buf[1] = dtype;
          respLen = sizeof(kCdcCfgDescHS);
          handled = true;
        }
      } else if (dtype == 0x06u) {
        if (gUsbMode != 0u) { memcpy(buf, kAppleDevQualDesc, sizeof(kAppleDevQualDesc)); respLen = sizeof(kAppleDevQualDesc); }
        else                { memcpy(buf, kCdcDevQualDesc,   sizeof(kCdcDevQualDesc));   respLen = sizeof(kCdcDevQualDesc);   }
        handled = true;
      } else if (dtype == 0x03u) {
        if (didx == 0u) {
          buf[0] = 4; buf[1] = 3; buf[2] = 0x09; buf[3] = 0x04;
          respLen = 4u; handled = true;
        } else if (didx == 1u) {
          respLen = buildStringDesc(buf, gUsbMode ? "Apple Inc." : "R11 UniXNU"); handled = true;
        } else if (didx == 2u) {
          respLen = buildStringDesc(buf, gUsbMode ? "iPad" : "iOS 16.5 R11 USB Serial"); handled = true;
        } else if (didx == 3u) {
          respLen = buildStringDesc(buf, gUsbMode ? "000000000000000000000000000000008bf0aca0" : "8bf0aca0"); handled = true;
        } else if (didx == 4u) {
          respLen = buildStringDesc(buf, "Apple USBMux"); handled = true;
        }
      }
      break;
    }
    case 0x05u: { /* SET_ADDRESS */
      uint32_t dcfg = rd32(gDwc3, DWC3_DCFG);
      dcfg &= ~(0x7fu << 3);
      dcfg |= (static_cast<uint32_t>(wValue & 0x7fu) << 3);
      wr32(gDwc3, DWC3_DCFG, dcfg);
      __atomic_store_n(&gUsbTel.dcfg, dcfg, __ATOMIC_RELAXED);
      handled = true;
      break;
    }
    case 0x09u: { /* SET_CONFIGURATION */
      gConfigValue = static_cast<uint8_t>(wValue & 0xffu);
      const uint8_t dataCfg = (gUsbMode != 0u) ? 3u : 1u;
      if (gConfigValue == dataCfg) {
        configureEndpoints();
      } else {
        stopDataEndpoints();
        gConfigured = false;
      }
      __atomic_store_n(&gUsbTel.configured, gConfigValue, __ATOMIC_RELAXED);
      handled = true;
      break;
    }
    case 0x08u: { /* GET_CONFIGURATION */
      buf[0] = gConfigValue;
      respLen = 1u; handled = true;
      break;
    }
    case 0x00u: { /* GET_STATUS */
      buf[0] = ((bmReqType & 0x1fu) == 0u) ? 1u : 0u;
      buf[1] = 0u;
      respLen = 2u; handled = true;
      break;
    }
    case 0x0Au: { /* GET_INTERFACE */
      buf[0] = 0u;
      respLen = 1u; handled = true;
      break;
    }
    case 0x0Bu: /* SET_INTERFACE */
    case 0x01u: /* CLEAR_FEATURE */
    case 0x03u: /* SET_FEATURE */
      handled = true;
      break;
    default:
      break;
    }
  } else if ((bmReqType & 0x60u) == 0x20u) { /* CDC Class request */
    switch (bRequest) {
    case 0x20u: /* SET_LINE_CODING */
      __atomic_add_fetch(&gUsbTel.set_line_coding_cnt, 1u, __ATOMIC_RELAXED);
      gPendingSetLineCoding = true;
      handled = true;
      break;
    case 0x21u: /* GET_LINE_CODING */
      memcpy(buf, gLineCoding, 7u);
      respLen = 7u; handled = true;
      break;
    case 0x22u: /* SET_CONTROL_LINE_STATE */ {
      __atomic_add_fetch(&gUsbTel.set_ctrl_line_cnt, 1u, __ATOMIC_RELAXED);
      uint32_t prevDtr = gDtr;
      gDtr = wValue & 0x3u;
      __atomic_store_n(&gUsbTel.dtr, gDtr, __ATOMIC_RELAXED);
      if ((gDtr & 1u) && !(prevDtr & 1u)) {
        const char *banner = gUsbMode
            ? "\r\n[r11-usb] Apple USBMux + CDC-ACM live on OPPO R11 (iOS 16.5 UniXNU). Commands: s=status, R=reboot.\r\n"
            : "\r\n[r11-usb] CDC-ACM serial live on OPPO R11 (iOS 16.5 UniXNU). Commands: s=status, R=reboot.\r\n";
        for (const char *p = banner; *p; ++p) r11_usb_console_putc(*p);
      }
      handled = true;
      break;
    }
    case 0x23u: /* SEND_BREAK */
      handled = true;
      break;
    default:
      break;
    }
  } else if ((bmReqType & 0x60u) == 0x40u && gUsbMode != 0u) { /* Apple vendor control requests */
    if (bmReqType == 0xC0u && bRequest == 0x45u) { /* APPLE_VEND_SPECIFIC_GET_MODE */
      /* 3:3:3:0 表示初始模式（与 usbmuxd get_mode_cb 期望一致） */
      buf[0] = 3u; buf[1] = 3u; buf[2] = 3u; buf[3] = 0u;
      respLen = 4u;
      handled = true;
    } else if (bmReqType == 0xC0u && bRequest == 0x52u) { /* APPLE_VEND_SPECIFIC_SET_MODE (IN) */
      /* 返回非零 (1) 表示不切换 NCM/不重新枚举，促使 usbmuxd 在当前模式继续 SET_CONFIGURATION(3) */
      buf[0] = 1u;
      respLen = 1u;
      handled = true;
    } else if (bmReqType == 0x40u && bRequest == 0x52u) { /* APPLE_VEND_SPECIFIC_SET_MODE (OUT) */
      /* 不触发模式切换，返回 STALL 让主机回退当前模式 */
      handled = false;
    }
  }

  if (!handled) {
    stallEp0();
    return;
  }

  if (wLength == 0u) {
    gEp0ThreeStage = false;
    gEp0Phase = kEp0WaitStatusIn;
  } else if (bmReqType & 0x80u) {
    gEp0ThreeStage = true;
    uint32_t sendLen = respLen < wLength ? respLen : wLength;
    dcacheClean(buf, sendLen);
    gEp0Phase = kEp0DataIn;
    startTrb(kEp0In, kTrbEp0InOff, kEp0DataOff, sendLen,
             TRB_CTRL_CONTROL_DATA | TRB_CTRL_LST | TRB_CTRL_IOC,
             &gEp0InRsc);
  } else {
    gEp0ThreeStage = true;
    uint32_t recvLen = wLength > 512u ? 512u : wLength;
    uint32_t alignedLen = (recvLen + 63u) & ~63u;
    if (alignedLen == 0u) alignedLen = 64u;
    dcacheFlushInv(buf, alignedLen);
    gEp0Phase = kEp0DataOut;
    startTrb(kEp0Out, kTrbEp0OutOff, kEp0DataOff, alignedLen,
             TRB_CTRL_CONTROL_DATA | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_CTRL_ISP_IMI,
             &gEp0OutRsc);
  }
}

static void handleEpEvent(uint32_t evt)
{
  const uint32_t ep     = (evt >> 1) & 0x1fu;
  const uint32_t evtype = (evt >> 6) & 0xfu;
  const uint32_t status = (evt >> 12) & 0xfu;

  if (ep == kEp0Out || ep == kEp0In) {
    if (evtype == 1u) { /* XFERCOMPLETE */
      if (ep == kEp0Out && gEp0Phase == kEp0Setup) {
        gEp0OutRsc = 0u;
        handleSetup();
      } else if (ep == kEp0In && gEp0Phase == kEp0DataIn) {
        gEp0InRsc = 0u;
        gEp0Phase = kEp0WaitStatusOut;
      } else if (ep == kEp0Out && gEp0Phase == kEp0DataOut) {
        gEp0OutRsc = 0u;
        if (gPendingSetLineCoding) {
          dcacheFlushInv(gDmaVirt + kEp0DataOff, 64u);
          memcpy(gLineCoding, gDmaVirt + kEp0DataOff, 7u);
          gPendingSetLineCoding = false;
        }
        gEp0Phase = kEp0WaitStatusIn;
      } else if (gEp0Phase == kEp0StatusIn || gEp0Phase == kEp0StatusOut) {
        if (ep == kEp0In) gEp0InRsc = 0u; else gEp0OutRsc = 0u;
        armEp0Setup();
      }
    } else if (evtype == 3u && status == 2u) { /* XFERNOTREADY Control Status */
      if (ep == kEp0In && gEp0Phase == kEp0WaitStatusIn) {
        const uint32_t ctl = (gEp0ThreeStage ? TRB_CTRL_CONTROL_STATUS3 : TRB_CTRL_CONTROL_STATUS2);
        gEp0Phase = kEp0StatusIn;
        startTrb(kEp0In, kTrbEp0InOff, kEp0DataOff, 0u,
                 ctl | TRB_CTRL_LST | TRB_CTRL_IOC, &gEp0InRsc);
      } else if (ep == kEp0Out && gEp0Phase == kEp0WaitStatusOut) {
        gEp0Phase = kEp0StatusOut;
        startTrb(kEp0Out, kTrbEp0OutOff, kEp0DataOff, 0u,
                 TRB_CTRL_CONTROL_STATUS3 | TRB_CTRL_LST | TRB_CTRL_IOC, &gEp0OutRsc);
      }
    }
    return;
  }

  /* CDC Bulk IN (0x81) */
  if (ep == kEp1In && evtype == 1u) {
    gEp1InRsc = 0u;
    gEp1InActive = false;
    __atomic_add_fetch(&gUsbTel.tx_packets, 1u, __ATOMIC_RELAXED);
    return;
  }

  /* CDC Bulk OUT (0x01) */
  if (ep == kEp1Out && evtype == 1u) {
    Dwc3Trb *trb = reinterpret_cast<Dwc3Trb *>(gDmaVirt + kTrbEp1OutOff);
    dcacheFlushInv(trb, sizeof(Dwc3Trb));
    uint32_t rem = trb->size & 0x00ffffffu;
    uint32_t got = (rem <= 512u) ? (512u - rem) : 0u;
    gEp1OutRsc = 0u;
    gEp1OutActive = false;
    __atomic_add_fetch(&gUsbTel.rx_packets, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gUsbTel.rx_bytes, got, __ATOMIC_RELAXED);
    if (got > 0u) {
      dcacheFlushInv(gDmaVirt + kCdcRxOff, got);
      const uint8_t ch = gDmaVirt[kCdcRxOff];
      if (ch == 'R') {
        const char *rmsg = "\r\n[r11-usb] rebooting via PSCI...\r\n";
        for (const char *p = rmsg; *p; ++p) r11_usb_console_putc(*p);
        __atomic_store_n(&gRebootRequested, 1u, __ATOMIC_RELEASE);
      } else if (ch == 's' || ch == '?' || ch == '\r' || ch == '\n') {
        uint64_t cnt = 0, frq = 1;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        uint32_t upSec = frq ? static_cast<uint32_t>(cnt / frq) : 0u;
        char msg[768];
        const uint32_t txy = (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_last_xy : 0u;
        int n = snprintf(msg, sizeof(msg),
            "\r\n[r11-usb] t=%us st=%x cfg=%u dtr=%u swaps=%u/%u "
            "touch(st=%x pc=%u irq=%u ev=%u dn=%u up=%u xy=%u,%u) "
            "evts=%u tx=%u rx=%u mux(v%u rxp=%u txp=%u syn=%u conn=%u rst=%u port=%u)\r\n"
            "[r11-smp] req=%u run=%u cond=%u ipi_s=%llu ipi_r=%llu\r\n",
            upSec, gUsbTel.state, gUsbTel.configured, gUsbTel.dtr,
            (&native_legacy_transfer_calls) ? native_legacy_transfer_calls : 0u,
            (&native_legacy_frame_count) ? native_legacy_frame_count : 0u,
            (&gR11TouchTelemetry) ? gR11TouchTelemetry.touch_state : 0u,
            (&gR11TouchTelemetry) ? gR11TouchTelemetry.touch_polls : 0u,
            (&gR11TouchTelemetry) ? gR11TouchTelemetry.irq_asserts : 0u,
            (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_touch_events : 0u,
            (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_touch_downs : 0u,
            (&gR11TouchTelemetry) ? gR11TouchTelemetry.hid_touch_ups : 0u,
            (txy >> 16u), (txy & 0xffffu),
            gUsbTel.events_total, gUsbTel.tx_bytes, gUsbTel.rx_bytes,
            gUsbTel.mux_version, gUsbTel.mux_rx_pkts, gUsbTel.mux_tx_pkts,
            gUsbTel.mux_syns, gUsbTel.mux_connects, gUsbTel.mux_rsts,
            gUsbTel.mux_last_dport,
            (&armcpu_smp_requested) ? armcpu_smp_requested : 0u,
            (&armcpu_smp_running) ? armcpu_smp_running : 0u,
            (&armcpu_smp_conduit) ? armcpu_smp_conduit : 0u,
            static_cast<unsigned long long>((&armcpu_ipi_sent) ? armcpu_ipi_sent : 0ULL),
            static_cast<unsigned long long>((&armcpu_ipi_interrupts) ? armcpu_ipi_interrupts : 0ULL));
        if (n > 0) {
          if (n >= static_cast<int>(sizeof(msg))) n = static_cast<int>(sizeof(msg)) - 1;
          for (int i = 0; i < n; i++) r11_usb_console_putc(msg[i]);
        }
        if (&gR11BatteryTelemetry) {
          const volatile struct R11BatteryTelemetry *bt = &gR11BatteryTelemetry;
          int bn = snprintf(msg, sizeof(msg),
              "[r11-bat] st=%x ok=%u err=%u id=%04x soc=%u%% mv=%u ma=%d t=%d.%dC rm=%u fcc=%u flg=%04x "
              "spmi(st=%x chgr=%u/o%u usb=%u/o%u cs1=%02x ce=%02x urt=%02x uil=%02x) "
              "on=%u chg=%u ps(m=%x pub=%u upd=%u) btn(p=%x/%02x g5=%x/%02x g8=%x/%02x st=%x ev=%u)\r\n",
              bt->state, bt->i2c_ok, bt->i2c_err, bt->dev_type,
              bt->soc_pct, bt->voltage_mv, bt->current_ma,
              bt->temp_c_x10 / 10, (bt->temp_c_x10 < 0 ? -bt->temp_c_x10 : bt->temp_c_x10) % 10,
              bt->rm_mah, bt->fcc_mah, bt->bq_flags,
              bt->spmi_state, bt->spmi_apid_chgr, bt->spmi_owner_chgr,
              bt->spmi_apid_usb, bt->spmi_owner_usb,
              bt->chgr_status1, bt->chgr_enable_cmd, bt->usb_rt_sts, bt->usb_cmd_il,
              bt->usb_online, bt->is_charging,
              bt->ps_meta_status, bt->ps_published, bt->ps_updates,
              bt->btn_apid_pon, bt->btn_raw_pon,
              bt->btn_apid_g5, bt->btn_raw_g5,
              bt->btn_apid_g8, bt->btn_raw_g8,
              bt->btn_state, bt->btn_events);
          if (bn > 0) {
            if (bn >= static_cast<int>(sizeof(msg))) bn = static_cast<int>(sizeof(msg)) - 1;
            for (int i = 0; i < bn; i++) r11_usb_console_putc(msg[i]);
          }
        }
      }
    }
    armCdcBulkOut();
    return;
  }

  /* USBMux Bulk IN (0x83) */
  if (ep == kEp3In && evtype == 1u) {
    gEp3InRsc = 0u;
    if (gMuxNeedZlp) {
      gMuxNeedZlp = false;
      startTrb(kEp3In, kTrbEp3InOff, kMuxTxOff, 0u,
               TRB_CTRL_NORMAL | TRB_CTRL_LST | TRB_CTRL_IOC,
               &gEp3InRsc);
      return;
    }
    gEp3InActive = false;
    __atomic_add_fetch(&gUsbTel.mux_tx_pkts, 1u, __ATOMIC_RELAXED);
    drainMuxTx();
    return;
  }

  /* USBMux Bulk OUT (0x02) */
  if (ep == kEp2Out && evtype == 1u) {
    Dwc3Trb *trb = reinterpret_cast<Dwc3Trb *>(gDmaVirt + kTrbEp2OutOff);
    dcacheFlushInv(trb, sizeof(Dwc3Trb));
    uint32_t rem = trb->size & 0x00ffffffu;
    uint32_t got = (rem <= kMuxRxMax) ? (kMuxRxMax - rem) : 0u;
    gEp2OutRsc = 0u;
    gEp2OutActive = false;
    if (got > 0u) {
      dcacheFlushInv(gDmaVirt + kMuxRxOff, got);
      muxFeedRxBytes(gDmaVirt + kMuxRxOff, got);
    }
    armMuxBulkOut();
    drainMuxTx();
  }
}

static void handleDevEvent(uint32_t evt)
{
  const uint32_t evtype = (evt >> 8) & 0xfu;
  if (evtype == 0u) { /* Disconnect */
    __atomic_add_fetch(&gUsbTel.disconnects, 1u, __ATOMIC_RELAXED);
    stopDataEndpoints();
    gConfigured = false; gConfigValue = 0u; gDtr = 0u;
    __atomic_store_n(&gUsbTel.configured, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.dtr, 0u, __ATOMIC_RELAXED);
  } else if (evtype == 1u) { /* USB Reset */
    __atomic_add_fetch(&gUsbTel.resets, 1u, __ATOMIC_RELAXED);
    stopDataEndpoints();
    gConfigured = false; gConfigValue = 0u; gDtr = 0u;
    __atomic_store_n(&gUsbTel.configured, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.dtr, 0u, __ATOMIC_RELAXED);
    uint32_t dcfg = rd32(gDwc3, DWC3_DCFG) & ~(0x7fu << 3);
    wr32(gDwc3, DWC3_DCFG, dcfg);
    __atomic_store_n(&gUsbTel.dcfg, dcfg, __ATOMIC_RELAXED);
    wr32(gDwc3, DWC3_DALEPENA, (1u << kEp0Out) | (1u << kEp0In));
    if (gEp0Phase != kEp0Setup) {
      endTransfer(kEp0Out, gEp0OutRsc);
      endTransfer(kEp0In, gEp0InRsc);
      armEp0Setup();
    }
  } else if (evtype == 2u) { /* Connection Done */
    __atomic_add_fetch(&gUsbTel.connect_dones, 1u, __ATOMIC_RELAXED);
    uint32_t dsts = rd32(gDwc3, DWC3_DSTS);
    __atomic_store_n(&gUsbTel.dsts, dsts, __ATOMIC_RELAXED);
    uint32_t mps = ((dsts & 7u) == 4u) ? 512u : 64u;
    (void)dwcDepCmd(kEp0Out, DEPCMD_SETEPCONFIG, (2u << 30) | (mps << 3), (0u << 25) | (1u << 8) | (1u << 10), 0u);
    (void)dwcDepCmd(kEp0In,  DEPCMD_SETEPCONFIG, (2u << 30) | (mps << 3), (1u << 25) | (1u << 8) | (1u << 10), 0u);
  }
}

static void pumpEvents()
{
  uint32_t cnt = rd32(gDwc3, DWC3_GEVNTCOUNT0) & 0xfffcu;
  if (cnt == 0u) return;
  if (cnt > kEvBufSize) cnt = kEvBufSize;
  dcacheFlushInv(gDmaVirt + kEvBufOff, kEvBufSize);
  uint32_t processed = 0u;
  while (processed < cnt) {
    uint32_t evt = *reinterpret_cast<const uint32_t *>(gDmaVirt + kEvBufOff + gEvPos);
    gEvPos = (gEvPos + 4u) & (kEvBufSize - 1u);
    processed += 4u;
    uint32_t eIdx = __atomic_fetch_add(&gUsbTel.events_total, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.last_evt, evt, __ATOMIC_RELAXED);
    __atomic_store_n(&gUsbTel.evt_hist[eIdx & 7u], evt, __ATOMIC_RELAXED);
    if (evt & 1u) {
      handleDevEvent(evt);
    } else {
      handleEpEvent(evt);
    }
    __atomic_store_n(&gUsbTel.ep0_phase, static_cast<uint32_t>(gEp0Phase), __ATOMIC_RELAXED);
  }
  wr32(gDwc3, DWC3_GEVNTCOUNT0, processed);
}

static void drainLogToUsb()
{
  if (!gConfigured || gUsbMode != 0u || gEp1InActive) return;
  uint32_t wpos = __atomic_load_n(&gLogWritePos, __ATOMIC_ACQUIRE);
  uint32_t rpos = gLogReadPos;
  if (wpos == rpos) return;
  uint32_t avail = wpos - rpos;
  if (avail > kLogRingSize) {
    rpos = wpos - kLogRingSize;
    avail = kLogRingSize;
  }
  const uint32_t maxChunk = ((rd32(gDwc3, DWC3_DSTS) & 7u) == 0u) ? 496u : 60u;
  uint32_t chunk = avail > maxChunk ? maxChunk : avail;
  uint8_t tmp[512];
  for (uint32_t i = 0; i < chunk; i++) {
    tmp[i] = gLogRing[(rpos + i) & kLogRingMask];
  }
  gLogReadPos = rpos + chunk;
  __atomic_add_fetch(&gUsbTel.tx_bytes, chunk, __ATOMIC_RELAXED);
  sendCdcBulkIn(tmp, chunk);
}

static void usbWorkerMain(void *param, wait_result_t wr)
{
  (void)param; (void)wr;
  __atomic_store_n(&gUsbTel.magic, 0x42535557u, __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.state, 1u, __ATOMIC_RELAXED);

  if (!mapWin(gGccLow,     kGccBasePhys + 0x05000u, 0x1000u) ||
      !mapWin(gGccUsb,     kGccBasePhys + 0x0f000u, 0x1000u) ||
      !mapWin(gGccAhb2Phy, kGccBasePhys + 0x6a000u, 0x1000u) ||
      !mapWin(gGccClkRef,  kGccBasePhys + 0x88000u, 0x1000u) ||
      !mapWin(gDwc3,       kDwc3BasePhys,           kDwc3CoreSize) ||
      !mapWin(gQscratch,   kQscratchBasePhys,       kQscratchSize)) {
    __atomic_store_n(&gUsbTel.state, 0xE1u, __ATOMIC_RELAXED);
    return;
  }
  __atomic_store_n(&gUsbTel.state, 2u, __ATOMIC_RELAXED);

  uint32_t gdsc = rd32(gGccUsb, kGccUsbGdscOff & 0xfffu);
  __atomic_store_n(&gUsbTel.gdsc_before, gdsc, __ATOMIC_RELAXED);
  if (gdsc & 1u) {
    wr32(gGccUsb, kGccUsbGdscOff & 0xfffu, gdsc & ~1u);
    for (uint32_t i = 0; i < 500u; i++) {
      gdsc = rd32(gGccUsb, kGccUsbGdscOff & 0xfffu);
      if (gdsc & (1u << 31)) break;
      IODelay(20);
    }
  }
  __atomic_store_n(&gUsbTel.gdsc_after,   rd32(gGccUsb, kGccUsbGdscOff & 0xfffu), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.cbcr_cfgnoc,  enableCbcr(gGccLow,     kGccCfgNocOff   & 0xfffu), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.cbcr_aggre2,  enableCbcr(gGccUsb,     kGccUsbAggre2Off & 0xfffu), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.cbcr_master,  enableCbcr(gGccUsb,     kGccUsbMasterOff & 0xfffu), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.cbcr_sleep,   enableCbcr(gGccUsb,     kGccUsbSleepOff  & 0xfffu), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.cbcr_utmi,    enableCbcr(gGccUsb,     kGccUsbUtmiOff   & 0xfffu), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.cbcr_ahb2phy, enableCbcr(gGccAhb2Phy, kGccAhb2PhyOff   & 0xfffu), __ATOMIC_RELAXED);
  (void)enableCbcr(gGccClkRef, kGccUsbClkRefOff & 0xfffu);

  const uint32_t snps = rd32(gDwc3, DWC3_GSNPSID);
  __atomic_store_n(&gUsbTel.gsnpsid,    snps, __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.ghwparams0, rd32(gDwc3, DWC3_GHWPARAMS0), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.ghwparams1, rd32(gDwc3, DWC3_GHWPARAMS1), __ATOMIC_RELAXED);
  if ((snps >> 16) != 0x5533u) {
    __atomic_store_n(&gUsbTel.state, 0xE2u, __ATOMIC_RELAXED);
    return;
  }
  __atomic_store_n(&gUsbTel.state, 3u, __ATOMIC_RELAXED);

  gDmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
      kDmaBufSize, 0x00000000FFFFF000ULL);
  if (!gDmaDesc) {
    gDmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        kDmaBufSize, 0x0000FFFFFFFFF000ULL);
  }
  if (!gDmaDesc) {
    __atomic_store_n(&gUsbTel.state, 0xE3u, __ATOMIC_RELAXED);
    return;
  }
  gDmaDesc->prepare(kIODirectionInOut);
  gDmaVirt = static_cast<uint8_t *>(gDmaDesc->getBytesNoCopy());
  IOByteCount segLen = 0;
  gDmaPhys = static_cast<uint64_t>(gDmaDesc->getPhysicalSegment(0, &segLen));
  if (!gDmaVirt || !gDmaPhys || segLen < kDmaBufSize) {
    __atomic_store_n(&gUsbTel.state, 0xE4u, __ATOMIC_RELAXED);
    return;
  }
  bzero(gDmaVirt, kDmaBufSize);
  dcacheFlushInv(gDmaVirt, kDmaBufSize);
  __atomic_store_n(&gUsbTel.dma_phys_lo, static_cast<uint32_t>(gDmaPhys & 0xffffffffULL), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.dma_phys_hi, static_cast<uint32_t>(gDmaPhys >> 32), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.state, 4u, __ATOMIC_RELAXED);

  uint32_t dctl = rd32(gDwc3, DWC3_DCTL);
  wr32(gDwc3, DWC3_DCTL, dctl & ~(1u << 31));
  for (uint32_t i = 0; i < 2000u; i++) {
    if (rd32(gDwc3, DWC3_DSTS) & (1u << 22)) break;
    IODelay(10);
  }
  uint32_t stale = rd32(gDwc3, DWC3_GEVNTCOUNT0) & 0xfffcu;
  if (stale) wr32(gDwc3, DWC3_GEVNTCOUNT0, stale);

  wr32(gDwc3, DWC3_DCTL, (1u << 30));
  for (uint32_t i = 0; i < 5000u; i++) {
    if ((rd32(gDwc3, DWC3_DCTL) & (1u << 30)) == 0u) break;
    IODelay(10);
  }

  uint32_t gcfg = rd32(gQscratch, kQscratchGenCfg);
  wr32(gQscratch, kQscratchGenCfg, gcfg | (1u << 8));
  IODelay(100);
  gcfg = (gcfg | (1u << 0) | (1u << 3)) | (1u << 8);
  wr32(gQscratch, kQscratchGenCfg, gcfg);
  IODelay(100);
  gcfg &= ~(1u << 8);
  wr32(gQscratch, kQscratchGenCfg, gcfg);
  __atomic_store_n(&gUsbTel.qscratch_gcfg, rd32(gQscratch, kQscratchGenCfg), __ATOMIC_RELAXED);

  uint32_t hsphy = rd32(gQscratch, kQscratchHsPhyCtrl);
  hsphy |= (1u << 20) | (1u << 28);
  wr32(gQscratch, kQscratchHsPhyCtrl, hsphy);
  __atomic_store_n(&gUsbTel.qscratch_hsphy, rd32(gQscratch, kQscratchHsPhyCtrl), __ATOMIC_RELAXED);

  uint32_t gctl = rd32(gDwc3, DWC3_GCTL);
  gctl &= ~(3u << 12);
  gctl |= (2u << 12) | (1u << 0) | (1u << 16);
  wr32(gDwc3, DWC3_GCTL, gctl);
  __atomic_store_n(&gUsbTel.gctl, rd32(gDwc3, DWC3_GCTL), __ATOMIC_RELAXED);

  uint32_t phy2 = rd32(gDwc3, DWC3_GUSB2PHYCFG0);
  phy2 &= ~((1u << 6) | (1u << 8));
  wr32(gDwc3, DWC3_GUSB2PHYCFG0, phy2);
  __atomic_store_n(&gUsbTel.gusb2phycfg, rd32(gDwc3, DWC3_GUSB2PHYCFG0), __ATOMIC_RELAXED);

  uint32_t pipe3 = rd32(gDwc3, DWC3_GUSB3PIPECTL0);
  pipe3 &= ~(1u << 17);
  wr32(gDwc3, DWC3_GUSB3PIPECTL0, pipe3);

  gEvPos = 0u;
  uint64_t evpa = gDmaPhys + kEvBufOff;
  wr32(gDwc3, DWC3_GEVNTADRLO0, static_cast<uint32_t>(evpa & 0xffffffffULL));
  wr32(gDwc3, DWC3_GEVNTADRHI0, static_cast<uint32_t>(evpa >> 32));
  wr32(gDwc3, DWC3_GEVNTSIZ0,   kEvBufSize | (1u << 31));
  wr32(gDwc3, DWC3_GEVNTCOUNT0, 0u);

  uint32_t dcfg = rd32(gDwc3, DWC3_DCFG);
  dcfg &= ~((7u << 0) | (0x7fu << 3));
  wr32(gDwc3, DWC3_DCFG, dcfg);
  __atomic_store_n(&gUsbTel.dcfg, rd32(gDwc3, DWC3_DCFG), __ATOMIC_RELAXED);

  wr32(gDwc3, DWC3_DEVTEN, (1u << 0) | (1u << 1) | (1u << 2));

  (void)dwcDepCmd(kEp0Out, DEPCMD_DEPSTARTCFG, 0u, 0u, 0u);
  (void)dwcDepCmd(kEp0Out, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3), (0u << 25) | (1u << 8) | (1u << 10), 0u);
  (void)dwcDepCmd(kEp0Out, DEPCMD_SETTRANSFRES, 1u, 0u, 0u);
  (void)dwcDepCmd(kEp0In,  DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3), (1u << 25) | (1u << 8) | (1u << 10), 0u);
  (void)dwcDepCmd(kEp0In,  DEPCMD_SETTRANSFRES, 1u, 0u, 0u);
  wr32(gDwc3, DWC3_DALEPENA, (1u << kEp0Out) | (1u << kEp0In));
  armEp0Setup();

  wr32(gDwc3, DWC3_DCTL, (1u << 31));
  __atomic_store_n(&gUsbTel.dctl, rd32(gDwc3, DWC3_DCTL), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.dsts, rd32(gDwc3, DWC3_DSTS), __ATOMIC_RELAXED);
  __atomic_store_n(&gUsbTel.state, 5u, __ATOMIC_RELAXED);
  IOLog("[r11-usb] DWC3 HS mode=%u RUN_STOP=1 dma=0x%llx dsts=%08x\n", gUsbMode, gDmaPhys, gUsbTel.dsts);

  uint32_t hbTick = 0u;
  while (__atomic_load_n(&gQuiesceRequested, __ATOMIC_ACQUIRE) == 0u) {
    pumpEvents();
    muxPollSockets();
    drainMuxTx();
    drainLogToUsb();
    __atomic_add_fetch(&gUsbTel.poll_loops, 1u, __ATOMIC_RELAXED);
    if ((++hbTick % 250u) == 0u) {
      __atomic_store_n(&gUsbTel.dsts, rd32(gDwc3, DWC3_DSTS), __ATOMIC_RELAXED);
    }
    if (__atomic_load_n(&gRebootRequested, __ATOMIC_ACQUIRE) != 0u) {
      // 先将重启提示排空发送给主机，再调用 PSCI 重启回 recovery
      for (uint32_t i = 0; i < 10u; i++) {
        pumpEvents();
        drainMuxTx();
        drainLogToUsb();
        IOSleep(10u);
      }
      if (boot_reset_bootloader) {
        char text[48];
        (void)boot_reset_bootloader(text, sizeof(text));
      }
      __atomic_store_n(&gRebootRequested, 0u, __ATOMIC_RELEASE);
    }
    const int32_t pkey = __atomic_exchange_n(&gPendingKey, -1, __ATOMIC_ACQ_REL);
    if (pkey >= 0) {
      wayne_hid_key(pkey, 1);
      IOSleep(80u);
      wayne_hid_key(pkey, 0);
    }
    IOSleep(2u);
  }

  muxResetAll();
  wr32(gDwc3, DWC3_DCTL, rd32(gDwc3, DWC3_DCTL) & ~(1u << 31));
  for (uint32_t i = 0; i < 2000u; i++) {
    if (rd32(gDwc3, DWC3_DSTS) & (1u << 22)) break;
    IODelay(10);
  }
  __atomic_store_n(&gUsbTel.state, 6u, __ATOMIC_RELAXED);
  __atomic_store_n(&gQuiesced, 1u, __ATOMIC_RELEASE);
}

} /* namespace */

extern "C" volatile struct R11UsbTelemetry gR11UsbTelemetry = {};

extern "C" void
r11_usb_console_putc(int ch)
{
  uint32_t pos = __atomic_fetch_add(&gLogWritePos, 1u, __ATOMIC_RELAXED);
  gLogRing[pos & kLogRingMask] = static_cast<uint8_t>(ch & 0xff);
}

extern "C" void
r11_usb_start(void)
{
  uint32_t usbEn = 1u;
  (void)PE_parse_boot_argn("r11-usb", &usbEn, sizeof(usbEn));
  if (usbEn == 0u) return;

  // 默认启用 Apple iPad USBMux 模式（0x05AC:0x12AB，3 配置 bConfigurationValue=3）
  // 如需调试串口，可通过 boot-arg r11-usb-mode=0 切回独立 CDC-ACM (0x0525:0xA4A7)
  gUsbMode = 1u;
  (void)PE_parse_boot_argn("r11-usb-mode", &gUsbMode, sizeof(gUsbMode));

  thread_t th = THREAD_NULL;
  if (kernel_thread_start(&usbWorkerMain, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
    thread_set_thread_name(th, "r11-usb-dwc3");
    thread_deallocate(th);
  }
}

extern "C" void
r11_usb_quiesce(void)
{
  if (__atomic_load_n(&gUsbTel.state, __ATOMIC_RELAXED) < 5u) return;
  __atomic_store_n(&gQuiesceRequested, 1u, __ATOMIC_RELEASE);
  for (uint32_t i = 0; i < 200u; i++) {
    if (__atomic_load_n(&gQuiesced, __ATOMIC_ACQUIRE) != 0u) break;
    IOSleep(5u);
  }
}

extern "C" void
r11_usb_get_telemetry(struct R11UsbTelemetry *out)
{
  if (!out) return;
  memcpy(out, const_cast<const struct R11UsbTelemetry *>(&gUsbTel), sizeof(*out));
}
