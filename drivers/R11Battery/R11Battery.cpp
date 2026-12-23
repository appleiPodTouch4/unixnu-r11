// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660) 电池电量计 (BLSP1 QUP2 bq27541@55) + PM660 SMB2 (SPMI v3) + IOPMPowerSource。
// 注意：VOOC 快充 MCU (stm8s_fastcg@26 / pic16f_fastcg@25) 与温控/浮充上限保持原厂状态，不做修改。
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "R11Battery.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void r11_battery_static_init(void) __asm__("__GLOBAL__sub_I_R11Battery.cpp");
extern void wayne_hid_key(int key, int down) __attribute__((weak_import));
}

namespace {

// ---------------------------------------------------------------- BLSP1 QUP2 + GCC + TLMM (gpio6/7)
static constexpr uint64_t kQup2Phys        = 0x0c176000ULL;
static constexpr uint32_t kQupSize         = 0x1000u;
static constexpr uint64_t kGccAhbHaltPhys  = 0x00117000ULL;
static constexpr uint64_t kGccI2c2Phys     = 0x0011b000ULL; // gcc-sdm660.c: 0x1b008/0x1b020/0x1b024
static constexpr uint64_t kGccAhbVotePhys  = 0x00152000ULL;
static constexpr uint32_t kGccAhbHaltOff   = 0x004u;
static constexpr uint32_t kGccI2cBranchOff = 0x008u;
static constexpr uint32_t kGccI2cCmdOff    = 0x020u;
static constexpr uint32_t kGccI2cCfgOff    = 0x024u;
static constexpr uint32_t kGccAhbVoteOff   = 0x004u;
static constexpr uint32_t kAhbVoteBit      = 17u;

static constexpr uint64_t kTlmmSouthPhys   = 0x03100000ULL;
static constexpr uint64_t kPinGpio6Phys    = kTlmmSouthPhys + 6ULL * 0x1000ULL; // SDA/SCL pair
static constexpr uint32_t kPinMuxShift     = 2u;
static constexpr uint32_t kPinMuxMask      = 0x3cu;
static constexpr uint32_t kPinPullMask     = 0x3u;
static constexpr uint32_t kPinDrvShift     = 6u;
static constexpr uint32_t kPinDrvMask      = 0x7u;
static constexpr uint32_t kPinFuncBlspI2c2 = 2u; // pinctrl-sdm660.c: gpio, blsp_spi2, blsp_i2c2

// QUP v2 寄存器与常量（已于 R11TouchLive 验证）
static constexpr uint32_t kQupConfig          = 0x000u;
static constexpr uint32_t kQupState           = 0x004u;
static constexpr uint32_t kQupIoMode          = 0x008u;
static constexpr uint32_t kQupSwReset         = 0x00cu;
static constexpr uint32_t kQupOperational     = 0x018u;
static constexpr uint32_t kQupErrorFlags      = 0x01cu;
static constexpr uint32_t kQupMxOutputCnt     = 0x100u;
static constexpr uint32_t kQupOutFifoBase     = 0x110u;
static constexpr uint32_t kQupMxWriteCnt      = 0x150u;
static constexpr uint32_t kQupMxInputCnt      = 0x200u;
static constexpr uint32_t kQupMxReadCnt       = 0x208u;
static constexpr uint32_t kQupInFifoBase      = 0x218u;
static constexpr uint32_t kQupI2cClkCtl       = 0x400u;
static constexpr uint32_t kQupI2cStatus       = 0x404u;
static constexpr uint32_t kQupI2cMasterGen    = 0x408u;
static constexpr uint32_t kI2cMiniCore        = (2u << 8);
static constexpr uint32_t kI2cNValV2          = 7u;
static constexpr uint32_t kQupNoInput         = 0x80u;
static constexpr uint32_t kQupRepackEn        = 0xc000u;
static constexpr uint32_t kQupV2TagsEn        = 1u;
static constexpr uint32_t kQupStateReset      = 0u;
static constexpr uint32_t kQupStateRun        = 1u;
static constexpr uint32_t kQupStatePause      = 3u;
static constexpr uint32_t kQupStateMask       = 3u;
static constexpr uint32_t kQupStateValid      = 0x4u;
static constexpr uint32_t kQupI2cMastGen      = 0x10u;
static constexpr uint32_t kQupInNotEmpty      = 0x20u;
static constexpr uint32_t kQupOutSvcFlag      = 0x100u;
static constexpr uint32_t kQupInSvcFlag       = 0x200u;
static constexpr uint32_t kQupMxOutputDone    = 0x400u;
static constexpr uint32_t kQupMxInputDone     = 0x800u;
static constexpr uint32_t kQupStatusErrFlags  = 0x7cu;
static constexpr uint32_t kI2cStatusErrMask   = 0x38000fcu;
static constexpr uint32_t kI2cStatusBusActive = (1u << 8);
static constexpr uint32_t kQupMxConfigRun     = 0x80000000u;
static constexpr uint32_t kQupTagStart        = 0x81u;
static constexpr uint32_t kQupTagDataWr       = 0x82u;
static constexpr uint32_t kQupTagDataWrStop   = 0x83u;
static constexpr uint32_t kQupTagDataRdStop   = 0x87u;
static constexpr uint32_t kQupClk400k         = 0x00000315u;
static constexpr uint32_t kSpin               = 65536u;

static constexpr uint8_t  kBq27541Addr        = 0x55u;

// ---------------------------------------------------------------- SPMI PMIC Arbiter v3 + PM660 SMB2
static constexpr uint64_t kSpmiCorePhys       = 0x0800f000ULL;
static constexpr uint64_t kSpmiCnfgPhys       = 0x0800a000ULL;
static constexpr uint64_t kSpmiChnlsPhys      = 0x08400000ULL;
static constexpr uint64_t kSpmiObsrvrPhys     = 0x09400000ULL;
static constexpr uint32_t kSpmiCmdOff         = 0x00u;
static constexpr uint32_t kSpmiStatusOff      = 0x08u;
static constexpr uint32_t kSpmiWdata0Off      = 0x10u;
static constexpr uint32_t kSpmiRdata0Off      = 0x18u;
static constexpr uint32_t kSpmiOpExtWriteL    = 0u;
static constexpr uint32_t kSpmiOpExtReadL     = 1u;

static constexpr uint16_t kPpidChgr           = 0x010u; // sid=0, chgr@1000
static constexpr uint16_t kPpidUsbChgPth      = 0x013u; // sid=0, usb-chgpth@1300
static constexpr uint16_t kPpidPon            = 0x008u; // sid=0, PM660 PON@800 (Power/RESIN)
static constexpr uint16_t kPpidGpio5          = 0x2c4u; // sid=2, PM660L GPIO5@c400 (VolDown)
static constexpr uint16_t kPpidGpio8          = 0x2c7u; // sid=2, PM660L GPIO8@c700 (VolUp)

static constexpr uint8_t  kRegChgrStatus1     = 0x06u;  // 0x1006 BATTERY_CHARGER_STATUS_1
static constexpr uint8_t  kRegChgrEnableCmd   = 0x42u;  // 0x1042 CHARGING_ENABLE_CMD
static constexpr uint8_t  kRegUsbIntRtSts     = 0x10u;  // 0x1310 USBIN_INT_RT_STS (bit4=PLUGIN)
static constexpr uint8_t  kRegUsbCmdIl        = 0x40u;  // 0x1340 USBIN_CMD_IL (bit0=SUSPEND)
static constexpr uint8_t  kRegRtSts           = 0x10u;  // PON_RT_STS / PMIC_MPP_REG_RT_STS

struct Window {
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t base = 0;
};

static Window gAhbHalt, gAhbVote, gI2c2Clk, gPinsI2c2, gQup2;
static Window gSpmiCore, gSpmiCnfg;
static Window gSpmiObsChgr, gSpmiChnChgr;
static Window gSpmiObsUsb,  gSpmiChnUsb;
static Window gSpmiObsPon,  gSpmiObsG5, gSpmiObsG8;

static uint32_t gOutFifoSize = 64u;
static uint64_t gTicksPerMs  = 19200ULL;
static bool     gStarted     = false;
static uint32_t gOwnerChgr   = 0xffu;
static uint32_t gOwnerUsb    = 0xffu;

static inline uint64_t readCounter(void) {
  uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v;
}
static inline uint64_t counterFreq(void) {
  uint64_t v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v;
}

static uintptr_t mapWindow(Window &w, uint64_t phys, uint32_t size) {
  IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
  if (!mem) return 0;
  w.map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  mem->release();
  if (!w.map) return 0;
  w.base = static_cast<uintptr_t>(w.map->getVirtualAddress());
  return w.base;
}

static inline uint32_t r32(const Window &w, uint32_t off) {
  uint32_t v = *reinterpret_cast<volatile uint32_t *>(w.base + off);
  __asm__ volatile("dsb sy" ::: "memory");
  return v;
}
static inline void w32(const Window &w, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t *>(w.base + off) = v;
  __asm__ volatile("dsb sy" ::: "memory");
}

// ---------------------------------------------------------------- QUP2 I2C Engine
static bool initQup2Hardware(void) {
  const uint32_t before = r32(gAhbVote, kGccAhbVoteOff);
  if (!(before & (1u << kAhbVoteBit))) w32(gAhbVote, kGccAhbVoteOff, before | (1u << kAhbVoteBit));
  uint32_t halt = r32(gAhbHalt, kGccAhbHaltOff);
  for (uint32_t s = 0; (halt & 0x80000000u) && ((halt >> 28) & 7u) != 2u; s++) {
    if (s >= kSpin) return false;
    halt = r32(gAhbHalt, kGccAhbHaltOff);
  }
  const uint32_t cfg = (r32(gI2c2Clk, kGccI2cCfgOff) & ~(0x11f000u | 0x700u)) | 1u;
  w32(gI2c2Clk, kGccI2cCfgOff, cfg);
  w32(gI2c2Clk, kGccI2cCmdOff, r32(gI2c2Clk, kGccI2cCmdOff) | 1u);
  for (uint32_t s = 0; r32(gI2c2Clk, kGccI2cCmdOff) & 1u; s++) {
    if (s >= kSpin) return false;
  }
  w32(gI2c2Clk, kGccI2cBranchOff, r32(gI2c2Clk, kGccI2cBranchOff) | 1u);
  halt = r32(gI2c2Clk, kGccI2cBranchOff);
  for (uint32_t s = 0; (halt & 0x80000000u) && ((halt >> 28) & 7u) != 2u; s++) {
    if (s >= kSpin) return false;
    halt = r32(gI2c2Clk, kGccI2cBranchOff);
  }
  for (uint32_t i = 0; i < 2u; i++) {
    const uint32_t off = i * 0x1000u;
    const uint32_t ctl = r32(gPinsI2c2, off);
    w32(gPinsI2c2, off, (ctl & ~(kPinMuxMask | kPinPullMask | (kPinDrvMask << kPinDrvShift))) |
                        (kPinFuncBlspI2c2 << kPinMuxShift));
  }
  return true;
}

static bool qup2State(uint32_t want) {
  w32(gQup2, kQupState, want);
  for (uint32_t s = 0; s < kSpin; s++) {
    const uint32_t st = r32(gQup2, kQupState);
    if ((st & kQupStateMask) == want && (st & kQupStateValid)) return true;
  }
  return false;
}

static bool qup2BringUp(void) {
  w32(gQup2, kQupSwReset, 1u);
  for (uint32_t s = 0; ; s++) {
    const uint32_t st = r32(gQup2, kQupState);
    if ((st & kQupStateMask) == kQupStateReset && (st & kQupStateValid)) break;
    if (s >= kSpin) return false;
  }
  w32(gQup2, kQupConfig, kI2cMiniCore | kI2cNValV2);
  w32(gQup2, kQupI2cMasterGen, kQupV2TagsEn);
  for (uint32_t s = 0; ; s++) {
    const uint32_t st = r32(gQup2, kQupState);
    if ((st & kQupI2cMastGen) && (st & kQupStateValid)) break;
    if (s >= kSpin) return false;
  }
  w32(gQup2, kQupMxOutputCnt, 0u);
  w32(gQup2, kQupMxInputCnt, 0u);
  w32(gQup2, kQupIoMode, kQupRepackEn);
  return true;
}

static void qup2PushTx(const uint8_t *bytes, uint32_t len, uint32_t *sent) {
  uint32_t room = gOutFifoSize;
  while (*sent < len && room >= 4u) {
    uint32_t chunk = (len - *sent > 4u) ? 4u : (len - *sent);
    uint32_t word = 0u;
    for (uint32_t i = 0; i < chunk; i++) word |= static_cast<uint32_t>(bytes[*sent + i]) << (i * 8u);
    w32(gQup2, kQupOutFifoBase, word);
    *sent += chunk;
    room -= 4u;
  }
}

static bool qup2RunSeg(const uint8_t *tx, uint32_t txLen, uint8_t *rx, uint32_t rxLen, bool first, bool last) {
  const uint32_t cr = first ? 0u : kQupMxConfigRun;
  const uint32_t rxTotal = rxLen ? (2u + rxLen) : 0u;
  w32(gQup2, kQupMxWriteCnt, cr | txLen);
  if (rxTotal) w32(gQup2, kQupMxReadCnt, cr | rxTotal);
  w32(gQup2, kQupConfig, kI2cMiniCore | kI2cNValV2 | (rxTotal ? 0u : kQupNoInput));
  if (first) {
    if (!qup2State(kQupStateRun)) return false;
    w32(gQup2, kQupI2cClkCtl, kQupClk400k);
    IODelay(20);
    if (!qup2State(kQupStatePause)) return false;
  }
  uint32_t sent = 0u;
  qup2PushTx(tx, txLen, &sent);
  if (!qup2State(kQupStateRun)) return false;

  const uint32_t want = rxLen ? kQupMxInputDone : kQupMxOutputDone;
  uint32_t got = 0u, tagLeft = rxLen ? 2u : 0u, word = 0u, wordLeft = 0u;
  const uint64_t start = readCounter(), deadline = 25ULL * gTicksPerMs;
  uint32_t op = 0u, err = 0u, bus = 0u;
  for (;;) {
    op = r32(gQup2, kQupOperational);
    err = r32(gQup2, kQupErrorFlags) & kQupStatusErrFlags;
    bus = r32(gQup2, kQupI2cStatus) & kI2cStatusErrMask;
    if (err || bus) break;
    if (op & kQupOutSvcFlag) { w32(gQup2, kQupOperational, kQupOutSvcFlag); qup2PushTx(tx, txLen, &sent); }
    if (rxLen && (op & (kQupInSvcFlag | kQupInNotEmpty))) {
      while (got < rxLen) {
        if (!wordLeft) {
          if (!(r32(gQup2, kQupOperational) & kQupInNotEmpty)) break;
          word = r32(gQup2, kQupInFifoBase);
          wordLeft = 4u;
        }
        uint8_t b = static_cast<uint8_t>(word & 0xffu);
        word >>= 8u;
        wordLeft--;
        if (tagLeft) { tagLeft--; continue; }
        rx[got++] = b;
      }
      if (op & kQupInSvcFlag) w32(gQup2, kQupOperational, kQupInSvcFlag);
    }
    if ((op & want) && (!rxLen || got == rxLen) && sent == txLen) break;
    if (readCounter() - start > deadline) break;
  }
  if (err || bus || !(op & want) || got != rxLen || sent != txLen) {
    w32(gQup2, kQupSwReset, 1u);
    return false;
  }
  if (!last && !qup2State(kQupStatePause)) return false;
  return true;
}

static bool bqWriteWord(uint8_t reg, uint16_t val) {
  const uint8_t wire[7] = {
    kQupTagStart, static_cast<uint8_t>(kBq27541Addr << 1u),
    kQupTagDataWrStop, 3u, reg,
    static_cast<uint8_t>(val & 0xffu), static_cast<uint8_t>(val >> 8u)
  };
  for (uint32_t r = 0; r < 3u; r++) {
    if (qup2BringUp() && qup2RunSeg(wire, sizeof(wire), nullptr, 0u, true, true)) {
      for (uint32_t s = 0; (r32(gQup2, kQupI2cStatus) & kI2cStatusBusActive) && s < kSpin; s++) {}
      if (qup2State(kQupStateReset)) return true;
    }
    IODelay(200);
  }
  return false;
}

static bool bqReadWord(uint8_t reg, uint16_t *out) {
  const uint8_t wr[5] = { kQupTagStart, static_cast<uint8_t>(kBq27541Addr << 1u), kQupTagDataWr, 1u, reg };
  const uint8_t rd[4] = { kQupTagStart, static_cast<uint8_t>((kBq27541Addr << 1u) | 1u), kQupTagDataRdStop, 2u };
  uint8_t rx[2] = {};
  for (uint32_t r = 0; r < 3u; r++) {
    if (qup2BringUp() &&
        qup2RunSeg(wr, sizeof(wr), nullptr, 0u, true, false) &&
        qup2RunSeg(rd, sizeof(rd), rx, 2u, false, true)) {
      for (uint32_t s = 0; (r32(gQup2, kQupI2cStatus) & kI2cStatusBusActive) && s < kSpin; s++) {}
      if (qup2State(kQupStateReset)) {
        *out = static_cast<uint16_t>(rx[0] | (static_cast<uint16_t>(rx[1]) << 8u));
        return true;
      }
    }
    IODelay(200);
  }
  return false;
}

// ---------------------------------------------------------------- SPMI PMIC Arbiter v3
static bool spmiFindApid(uint16_t targetPpid, uint32_t *outApid, uint32_t *outOwner) {
  for (uint32_t apid = 0; apid < 512u; apid++) {
    const uint32_t mapOff = 0x800u + 4u * apid;
    if (mapOff >= 0x1000u) break;
    const uint32_t v = r32(gSpmiCore, mapOff);
    if (!v) continue;
    const uint16_t ppid = static_cast<uint16_t>((v >> 8u) & 0xfffu);
    if (ppid == targetPpid) {
      *outApid = apid;
      *outOwner = r32(gSpmiCnfg, 0x700u + 4u * apid) & 0x7u;
      return true;
    }
  }
  return false;
}

static bool spmiReadByte(const Window &obs, uint8_t reg, uint8_t *out) {
  if (!obs.base) return false;
  const uint32_t cmd = (kSpmiOpExtReadL << 27u) | (static_cast<uint32_t>(reg) << 4u);
  w32(obs, kSpmiCmdOff, cmd);
  for (uint32_t i = 0; i < 10000u; i++) {
    const uint32_t st = r32(obs, kSpmiStatusOff);
    if (st & 1u) { // DONE
      if (st & 0xeu) return false;
      *out = static_cast<uint8_t>(r32(obs, kSpmiRdata0Off) & 0xffu);
      return true;
    }
    IODelay(1);
  }
  return false;
}

static bool spmiWriteByte(const Window &chn, uint32_t owner, uint8_t reg, uint8_t val) {
  if (!chn.base || owner != 0u) return false;
  w32(chn, kSpmiWdata0Off, val);
  const uint32_t cmd = (kSpmiOpExtWriteL << 27u) | (static_cast<uint32_t>(reg) << 4u);
  w32(chn, kSpmiCmdOff, cmd);
  for (uint32_t i = 0; i < 10000u; i++) {
    const uint32_t st = r32(chn, kSpmiStatusOff);
    if (st & 1u) return (st & 0xeu) == 0u;
    IODelay(1);
  }
  return false;
}

// ---------------------------------------------------------------- IOPMPowerSource
class R11PowerSource : public IOPMPowerSource {
  OSDeclareDefaultStructors(R11PowerSource);
public:
  virtual bool init(void) APPLE_KEXT_OVERRIDE {
    if (!IOPMPowerSource::init()) return false;
    setName("R11PowerSource");
    setBatteryInstalled(true);
    setExternalConnected(true);
    setExternalChargeCapable(true);
    setIsCharging(false);
    setMaxCapacity(100);
    setCurrentCapacity(50);
    setVoltage(4000);
    setAmperage(0);
    setCycleCount(0);
    setTimeRemaining(-1);
    setProperty("DesignCapacity", static_cast<unsigned long long>(3000u), 32);
    setProperty("AppleRawMaxCapacity", static_cast<unsigned long long>(3000u), 32);
    setProperty("AppleRawCurrentCapacity", static_cast<unsigned long long>(1500u), 32);
    return true;
  }

  void applySnapshot(uint32_t soc, uint32_t mv, int32_t ma, int32_t tempX10,
                     uint32_t rmMah, uint32_t fccMah, bool usbOnline, bool charging, bool full) {
    setBatteryInstalled(true);
    setExternalConnected(usbOnline);
    setExternalChargeCapable(usbOnline);
    setIsCharging(charging);
    setAtWarnLevel(!usbOnline && soc <= 20u);
    setAtCriticalLevel(!usbOnline && soc <= 10u);
    setMaxCapacity(100u);
    setCurrentCapacity(soc > 100u ? 100u : soc);
    setVoltage(mv);
    setAmperage(ma);
    if (fccMah > 0u) {
      setProperty("AppleRawMaxCapacity", static_cast<unsigned long long>(fccMah), 32);
      setProperty("NominalChargeCapacity", static_cast<unsigned long long>(fccMah), 32);
    }
    if (rmMah > 0u) {
      setProperty("AppleRawCurrentCapacity", static_cast<unsigned long long>(rmMah), 32);
    }
    setProperty("FullyCharged", full ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("InstantAmperage", static_cast<unsigned long long>(static_cast<uint32_t>(ma)), 32);
    setProperty("Temperature", static_cast<unsigned long long>(static_cast<uint32_t>(tempX10 * 10)), 32);
    setTimeRemaining((charging || usbOnline) ? -1 : ((ma < -20 && rmMah > 0) ? static_cast<int>((rmMah * 60u) / static_cast<uint32_t>(-ma)) : -1));
    updateStatus();
    __atomic_add_fetch(&gR11BatteryTelemetry.ps_updates, 1u, __ATOMIC_RELAXED);
  }
};
OSDefineMetaClassAndStructors(R11PowerSource, IOPMPowerSource);

static R11PowerSource *gPowerSource = nullptr;

static void buttonsThreadMain(void *, wait_result_t) {
  bool primed = false;
  uint32_t prevRaw = 0u;
  uint32_t stable = 0u;
  uint8_t ponOr = 0u, g5And = 0xffu, g8And = 0xffu;

  for (;;) {
    uint8_t pon = 0u, g5 = 0xffu, g8 = 0xffu;
    const bool okPon = gSpmiObsPon.base && spmiReadByte(gSpmiObsPon, kRegRtSts, &pon);
    const bool okG5  = gSpmiObsG5.base  && spmiReadByte(gSpmiObsG5,  kRegRtSts, &g5);
    const bool okG8  = gSpmiObsG8.base  && spmiReadByte(gSpmiObsG8,  kRegRtSts, &g8);
    if (okPon) {
      __atomic_store_n(&gR11BatteryTelemetry.btn_raw_pon, pon, __ATOMIC_RELAXED);
      ponOr |= pon;
    }
    if (okG5) {
      __atomic_store_n(&gR11BatteryTelemetry.btn_raw_g5,  g5,  __ATOMIC_RELAXED);
      g5And &= g5;
    }
    if (okG8) {
      __atomic_store_n(&gR11BatteryTelemetry.btn_raw_g8,  g8,  __ATOMIC_RELAXED);
      g8And &= g8;
    }
    __atomic_store_n(&gR11BatteryTelemetry.btn_latch,
        (static_cast<uint32_t>(g8And) << 16u) |
        (static_cast<uint32_t>(g5And) << 8u) |
        static_cast<uint32_t>(ponOr), __ATOMIC_RELAXED);

    uint32_t raw = 0u;
    // PM660 PON_RT_STS: bit0=KPDPWR_N_SET (高有效), bit1=RESIN_N_SET (高有效，音量下兜底)
    if (okPon && (pon & 0x01u) != 0u) raw |= (1u << 0);
    // PM660L GPIO8 (VolUp): active-low
    if (okG8 && (g8 & 0x01u) == 0u) raw |= (1u << 1);
    // PM660L GPIO5 (VolDown): active-low，结合 PON bit1 作为兜底
    if ((okG5 && (g5 & 0x01u) == 0u) || (okPon && (pon & 0x02u) != 0u)) raw |= (1u << 2);

    if (!primed) {
      primed = true;
      prevRaw = raw;
      stable = raw;
      __atomic_store_n(&gR11BatteryTelemetry.btn_state, stable, __ATOMIC_RELAXED);
    } else if (raw == prevRaw && raw != stable) {
      // 连续两次采样一致（约 25-50ms 去抖）后上报按键边沿
      const uint32_t changed = raw ^ stable;
      stable = raw;
      __atomic_store_n(&gR11BatteryTelemetry.btn_state, stable, __ATOMIC_RELAXED);
      for (int key = 0; key < 3; key++) {
        const uint32_t mask = 1u << static_cast<uint32_t>(key);
        if (changed & mask) {
          const int down = (stable & mask) ? 1 : 0;
          if (wayne_hid_key) wayne_hid_key(key, down);
          __atomic_add_fetch(&gR11BatteryTelemetry.btn_events, 1u, __ATOMIC_RELAXED);
        }
      }
    } else {
      prevRaw = raw;
    }

    IOSleep(25);
  }
}

static void batteryThreadMain(void *, wait_result_t) {
  const uint64_t freq = counterFreq();
  if (freq >= 1000000ULL && freq <= 1000000000ULL) gTicksPerMs = freq / 1000ULL;

  __atomic_store_n(&gR11BatteryTelemetry.state, 1u, __ATOMIC_RELAXED);

  // 1) 初始化 SPMI v3（读 PM660 SMB2 充电状态，失败不影响 bq27541 电量计）
  if (mapWindow(gSpmiCore, kSpmiCorePhys, 0x1000u) &&
      mapWindow(gSpmiCnfg, kSpmiCnfgPhys, 0x3000u)) {
    __atomic_store_n(&gR11BatteryTelemetry.spmi_state, 1u, __ATOMIC_RELAXED);
    uint32_t apidChgr = 0u, apidUsb = 0u;
    const bool hasChgr = spmiFindApid(kPpidChgr, &apidChgr, &gOwnerChgr);
    const bool hasUsb  = spmiFindApid(kPpidUsbChgPth, &apidUsb, &gOwnerUsb);
    if (hasChgr) {
      __atomic_store_n(&gR11BatteryTelemetry.spmi_apid_chgr, apidChgr, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.spmi_owner_chgr, gOwnerChgr, __ATOMIC_RELAXED);
      (void)mapWindow(gSpmiObsChgr, kSpmiObsrvrPhys + 0x8000ULL * apidChgr, 0x1000u);
      (void)mapWindow(gSpmiChnChgr, kSpmiChnlsPhys  + 0x8000ULL * apidChgr, 0x1000u);
    }
    if (hasUsb) {
      __atomic_store_n(&gR11BatteryTelemetry.spmi_apid_usb, apidUsb, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.spmi_owner_usb, gOwnerUsb, __ATOMIC_RELAXED);
      (void)mapWindow(gSpmiObsUsb, kSpmiObsrvrPhys + 0x8000ULL * apidUsb, 0x1000u);
      (void)mapWindow(gSpmiChnUsb, kSpmiChnlsPhys  + 0x8000ULL * apidUsb, 0x1000u);
    }
    if (hasChgr && hasUsb) {
      __atomic_store_n(&gR11BatteryTelemetry.spmi_state, 2u, __ATOMIC_RELAXED);
    }

    // 探测物理按键 SPMI 外设并启动独立 25ms 轮询线程（仅读 observer 通道）
    uint32_t apidPon = 0xffffu, ownerPon = 0xffu;
    uint32_t apidG5  = 0xffffu, ownerG5  = 0xffu;
    uint32_t apidG8  = 0xffffu, ownerG8  = 0xffu;
    const bool hasPon = spmiFindApid(kPpidPon,   &apidPon, &ownerPon);
    const bool hasG5  = spmiFindApid(kPpidGpio5, &apidG5,  &ownerG5);
    const bool hasG8  = spmiFindApid(kPpidGpio8, &apidG8,  &ownerG8);
    __atomic_store_n(&gR11BatteryTelemetry.btn_apid_pon, hasPon ? apidPon : 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&gR11BatteryTelemetry.btn_apid_g5,  hasG5  ? apidG5  : 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&gR11BatteryTelemetry.btn_apid_g8,  hasG8  ? apidG8  : 0xffffu, __ATOMIC_RELAXED);
    if (hasPon) (void)mapWindow(gSpmiObsPon, kSpmiObsrvrPhys + 0x8000ULL * apidPon, 0x1000u);
    if (hasG5) {
      (void)mapWindow(gSpmiObsG5, kSpmiObsrvrPhys + 0x8000ULL * apidG5, 0x1000u);
      uint8_t r40 = 0u, r42 = 0u, r46 = 0u;
      (void)spmiReadByte(gSpmiObsG5, 0x40u, &r40);
      (void)spmiReadByte(gSpmiObsG5, 0x42u, &r42);
      (void)spmiReadByte(gSpmiObsG5, 0x46u, &r46);
      __atomic_store_n(&gR11BatteryTelemetry.btn_cfg_g5,
          ((ownerG5 & 0xffu) << 24u) | (static_cast<uint32_t>(r46) << 16u) |
          (static_cast<uint32_t>(r42) << 8u) | r40, __ATOMIC_RELAXED);
    }
    if (hasG8) {
      (void)mapWindow(gSpmiObsG8, kSpmiObsrvrPhys + 0x8000ULL * apidG8, 0x1000u);
      uint8_t r40 = 0u, r42 = 0u, r46 = 0u;
      (void)spmiReadByte(gSpmiObsG8, 0x40u, &r40);
      (void)spmiReadByte(gSpmiObsG8, 0x42u, &r42);
      (void)spmiReadByte(gSpmiObsG8, 0x46u, &r46);
      __atomic_store_n(&gR11BatteryTelemetry.btn_cfg_g8,
          ((ownerG8 & 0xffu) << 24u) | (static_cast<uint32_t>(r46) << 16u) |
          (static_cast<uint32_t>(r42) << 8u) | r40, __ATOMIC_RELAXED);
    }
    if (gSpmiObsPon.base || gSpmiObsG5.base || gSpmiObsG8.base) {
      thread_t bth = THREAD_NULL;
      if (kernel_thread_start(buttonsThreadMain, nullptr, &bth) == KERN_SUCCESS && bth != THREAD_NULL) {
        thread_set_thread_name(bth, "r11-buttons");
        thread_deallocate(bth);
      }
    }
  } else {
    __atomic_store_n(&gR11BatteryTelemetry.spmi_state, 0x81u, __ATOMIC_RELAXED);
  }

  // 2) 初始化 BLSP1 QUP2（bq27541@55）
  if (!mapWindow(gAhbHalt,  kGccAhbHaltPhys, 0x1000u) ||
      !mapWindow(gAhbVote,  kGccAhbVotePhys, 0x1000u) ||
      !mapWindow(gI2c2Clk,  kGccI2c2Phys,    0x1000u) ||
      !mapWindow(gPinsI2c2, kPinGpio6Phys,   0x2000u) ||
      !mapWindow(gQup2,     kQup2Phys,       kQupSize)) {
    __atomic_store_n(&gR11BatteryTelemetry.state, 0x81u, __ATOMIC_RELAXED);
    return;
  }
  if (!initQup2Hardware() || !qup2BringUp()) {
    __atomic_store_n(&gR11BatteryTelemetry.state, 0x91u, __ATOMIC_RELAXED);
    return;
  }

  // 探测 bq27541 DEVICE_TYPE（期望 0x0421）
  uint16_t devType = 0u;
  if (bqWriteWord(0x00u, 0x0001u)) {
    IOSleep(2);
    if (bqReadWord(0x00u, &devType)) {
      __atomic_store_n(&gR11BatteryTelemetry.dev_type, devType, __ATOMIC_RELAXED);
    }
  }
  __atomic_store_n(&gR11BatteryTelemetry.state, 2u, __ATOMIC_RELAXED);

  // 3) 注册 IOPMPowerSource 到 IOPlatformExpert
  IOService *provider = IOService::getPlatform();
  if (!provider) provider = IOService::getResourceService();
  if (provider) {
    R11PowerSource *ps = OSTypeAlloc(R11PowerSource);
    if (ps && ps->init() && ps->attach(provider)) {
      if (ps->start(provider)) {
        ps->registerService();
        gPowerSource = ps;
        __atomic_store_n(&gR11BatteryTelemetry.ps_published, 1u, __ATOMIC_RELAXED);
      } else {
        ps->detach(provider);
        ps->release();
      }
    } else if (ps) {
      ps->release();
    }
  }

  for (;;) {
    uint16_t tempRaw = 0u, mv = 0u, flags = 0u, rm = 0u, fcc = 0u, curRaw = 0u, soc = 0u;
    bool ok = bqReadWord(0x2cu, &soc) && bqReadWord(0x08u, &mv);
    if (ok) {
      (void)bqReadWord(0x06u, &tempRaw);
      (void)bqReadWord(0x0au, &flags);
      (void)bqReadWord(0x10u, &rm);
      (void)bqReadWord(0x12u, &fcc);
      (void)bqReadWord(0x14u, &curRaw);
      const int32_t ma = static_cast<int16_t>(curRaw);
      const int32_t tempX10 = static_cast<int32_t>(tempRaw) - 2731;
      __atomic_add_fetch(&gR11BatteryTelemetry.i2c_ok, 1u, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.soc_pct, soc, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.voltage_mv, mv, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.current_ma, ma, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.temp_c_x10, tempX10, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.rm_mah, rm, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.fcc_mah, fcc, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.bq_flags, flags, __ATOMIC_RELAXED);

      uint8_t chgrSt1 = 0u, chgrEn = 0u, usbRt = 0u, usbCmd = 0u;
      bool usbOnline = false, charging = false;
      if (gSpmiObsUsb.base && spmiReadByte(gSpmiObsUsb, kRegUsbIntRtSts, &usbRt)) {
        __atomic_store_n(&gR11BatteryTelemetry.usb_rt_sts, usbRt, __ATOMIC_RELAXED);
        usbOnline = (usbRt & 0x10u) != 0u; // USBIN_PLUGIN_RT_STS
        if (spmiReadByte(gSpmiObsUsb, kRegUsbCmdIl, &usbCmd)) {
          __atomic_store_n(&gR11BatteryTelemetry.usb_cmd_il, usbCmd, __ATOMIC_RELAXED);
          // 若 USB 在线但输入被挂起，仅按安全默认解除挂起（不修改电流/浮充上限）
          if (usbOnline && (usbCmd & 0x01u) && gOwnerUsb == 0u) {
            (void)spmiWriteByte(gSpmiChnUsb, gOwnerUsb, kRegUsbCmdIl, static_cast<uint8_t>(usbCmd & ~0x01u));
          }
        }
      }
      if (gSpmiObsChgr.base && spmiReadByte(gSpmiObsChgr, kRegChgrStatus1, &chgrSt1)) {
        __atomic_store_n(&gR11BatteryTelemetry.chgr_status1, chgrSt1, __ATOMIC_RELAXED);
        if (spmiReadByte(gSpmiObsChgr, kRegChgrEnableCmd, &chgrEn)) {
          __atomic_store_n(&gR11BatteryTelemetry.chgr_enable_cmd, chgrEn, __ATOMIC_RELAXED);
          if (usbOnline && !(chgrEn & 0x01u) && gOwnerChgr == 0u) {
            (void)spmiWriteByte(gSpmiChnChgr, gOwnerChgr, kRegChgrEnableCmd, static_cast<uint8_t>(chgrEn | 0x01u));
          }
        }
        const uint8_t chgType = chgrSt1 & 0x07u; // 0..4=trickle/pre/fast/fullon/taper
        charging = usbOnline && (chgType <= 4u || ma > 10);
      } else {
        charging = (ma > 10);
        usbOnline = charging;
      }
      __atomic_store_n(&gR11BatteryTelemetry.usb_online, usbOnline ? 1u : 0u, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11BatteryTelemetry.is_charging, charging ? 1u : 0u, __ATOMIC_RELAXED);

      const bool full = (soc >= 100u) || ((flags & (1u << 9u)) != 0u);
      if (gPowerSource) {
        gPowerSource->applySnapshot(soc, mv, ma, tempX10, rm, fcc, usbOnline, charging, full);
      }
    } else {
      __atomic_add_fetch(&gR11BatteryTelemetry.i2c_err, 1u, __ATOMIC_RELAXED);
    }
    IOSleep(5000);
  }
}

} // namespace

extern "C" volatile struct R11BatteryTelemetry gR11BatteryTelemetry = {};

extern "C" void
r11_battery_start(void)
{
  unsigned enabled = 1u;
  PE_parse_boot_argn("r11-battery", &enabled, sizeof(enabled));
  if (!enabled || gStarted) return;
  gStarted = true;

  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) {
    __atomic_store_n(&gR11BatteryTelemetry.ps_meta_status, 0xfeu, __ATOMIC_RELAXED);
    return;
  }
  r11_battery_static_init();
  const int metaStatus = static_cast<int>(OSMetaClass::postModLoad(handle));
  __atomic_store_n(&gR11BatteryTelemetry.ps_meta_status,
      static_cast<uint32_t>(metaStatus), __ATOMIC_RELAXED);
  if (metaStatus != 0) {
    IOLog("R11Battery: postModLoad failed: 0x%x\n", metaStatus);
    return;
  }

  thread_t th = THREAD_NULL;
  if (kernel_thread_start(batteryThreadMain, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
    thread_set_thread_name(th, "r11-battery");
    thread_deallocate(th);
  }
}
