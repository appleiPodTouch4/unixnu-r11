// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660, BLSP1 QUP1 @ 0x0C175000 + Synaptics S3508 RMI4 @ 0x20) 实时触摸驱动。
// QUP1 FIFO 传输引擎复用 UniXNU-wayne 真机验证实现，协议层实现标准 Synaptics RMI4 PDT + F01/F12。
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "R11TouchRegs.h"
#include "R11TouchTelemetry.h"

namespace {

struct Window {
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t base = 0;
  uint64_t  phys = 0;
  uint32_t  size = 0;
};

static Window   gAhbHalt;
static Window   gAhbVote;
static Window   gI2cClock;
static Window   gPinsI2c;
static Window   gPinVdd;
static Window   gPinsTouch;
static Window   gQup;

static uint32_t gOutFifoSize = 64u;
static uint32_t gInFifoSize  = 64u;
static uint64_t gTicksPerMs  = 19200ULL;

struct RmiFn {
  uint8_t queryBase = 0;
  uint8_t cmdBase   = 0;
  uint8_t ctrlBase  = 0;
  uint8_t dataBase  = 0;
  uint8_t irqCount  = 0;
  uint8_t fnNum     = 0;
};

static RmiFn   gF01;
static RmiFn   gF12;
static uint8_t gD1Reg   = 0;
static uint8_t gD0Reg   = 0;
static bool    gHasD0   = false;
static uint16_t gAbsX   = kR11PanelWidth;
static uint16_t gAbsY   = kR11PanelHeight;

static inline uint64_t readCounter(void) {
  uint64_t value;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
  return value;
}

static inline uint64_t counterFrequency(void) {
  uint64_t value;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
  return value;
}

static uintptr_t mapWindow(Window &w, uint64_t phys, uint32_t size) {
  w.phys = phys;
  w.size = size;
  IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
  if (!mem) return 0;
  w.map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  mem->release();
  if (!w.map) return 0;
  w.base = static_cast<uintptr_t>(w.map->getVirtualAddress());
  return w.base;
}

static uint32_t winRead(const Window &w, uint32_t off) {
  const uint32_t v = *reinterpret_cast<volatile uint32_t *>(w.base + off);
  __asm__ volatile("dsb sy" ::: "memory");
  return v;
}

static void winWrite(const Window &w, uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t *>(w.base + off) = v;
  __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t pinRead(uint32_t pin, uint32_t reg) {
  if (pin == kR11Vdd2v8Pin) return winRead(gPinVdd, reg);
  const Window &w = (pin < 66u) ? gPinsI2c : gPinsTouch;
  return winRead(w, (pin - ((pin < 66u) ? 2u : 66u)) * kTlmmPinStride + reg);
}

static void pinWrite(uint32_t pin, uint32_t reg, uint32_t v) {
  if (pin == kR11Vdd2v8Pin) { winWrite(gPinVdd, reg, v); return; }
  const Window &w = (pin < 66u) ? gPinsI2c : gPinsTouch;
  winWrite(w, (pin - ((pin < 66u) ? 2u : 66u)) * kTlmmPinStride + reg, v);
}

static inline uint32_t qupRead(uint32_t reg) { return winRead(gQup, reg); }
static inline void qupWrite(uint32_t reg, uint32_t v) { winWrite(gQup, reg, v); }

static bool voteAhb(void) {
  const uint32_t before = winRead(gAhbVote, kGccAhbVoteOff);
  if (!(before & (1u << kAhbVoteBit))) {
    winWrite(gAhbVote, kGccAhbVoteOff, before | (1u << kAhbVoteBit));
  }
  uint32_t halt = winRead(gAhbHalt, kGccAhbHaltOff);
  for (uint32_t s = 0; (halt & kCbcrClkOff) && ((halt & kCbcrFsmMask) >> kCbcrFsmShift) != kCbcrFsmOn; s++) {
    if (s >= kCbcrSpin) return false;
    halt = winRead(gAhbHalt, kGccAhbHaltOff);
  }
  return true;
}

static bool programRcg(void) {
  const uint32_t cfgBefore = winRead(gI2cClock, kGccI2cCfgOff);
  const uint32_t cfg = (cfgBefore & ~(kRcgCfgWritable | kRcgCfgSrcMask)) | kRcgDiv1 |
                       (kRcgSrcXo << kRcgCfgSrcShift);
  winWrite(gI2cClock, kGccI2cCfgOff, cfg);
  winWrite(gI2cClock, kGccI2cCmdOff, winRead(gI2cClock, kGccI2cCmdOff) | kRcgCmdUpdate);
  uint32_t cmd = winRead(gI2cClock, kGccI2cCmdOff);
  for (uint32_t s = 0; cmd & kRcgCmdUpdate; s++) {
    if (s >= kRcgUpdateSpin) return false;
    cmd = winRead(gI2cClock, kGccI2cCmdOff);
  }
  return true;
}

static bool enableBranch(void) {
  winWrite(gI2cClock, kGccI2cBranchOff, winRead(gI2cClock, kGccI2cBranchOff) | kCbcrEnable);
  uint32_t halt = winRead(gI2cClock, kGccI2cBranchOff);
  for (uint32_t s = 0; (halt & kCbcrClkOff) && ((halt & kCbcrFsmMask) >> kCbcrFsmShift) != kCbcrFsmOn; s++) {
    if (s >= kCbcrSpin) return false;
    halt = winRead(gI2cClock, kGccI2cBranchOff);
  }
  return true;
}

static void programPins(void) {
  // gpio2(SDA)/gpio3(SCL): blsp_i2c1, 2mA, bias-disable（匹配 r11-stock.dts 0x17d）
  for (uint32_t pin = 2u; pin <= 3u; pin++) {
    const uint32_t ctl = pinRead(pin, kPinCtl);
    const uint32_t next = (ctl & ~(kPinMuxMask | kPinPullMask | (kPinDrvMask << kPinDrvShift))) |
                          (kPinFuncBlspI2c1 << kPinMuxShift) | (kPinDrv2mA << kPinDrvShift) |
                          kPinPullNone;
    pinWrite(pin, kPinCtl, next);
  }
  // gpio67(ATTN): GPIO 输入 + 上拉（Synaptics 低电平有效，匹配 r11-stock.dts 0x181）
  const uint32_t irqCtl = pinRead(kR11TouchIrqPin, kPinCtl);
  pinWrite(kR11TouchIrqPin, kPinCtl,
      (irqCtl & ~(kPinMuxMask | kPinPullMask | (1u << kPinOeBit))) | kPinPullUp);
  pinWrite(kR11TouchIrqPin, kPinIntrCfg, 0u);
  pinWrite(kR11TouchIrqPin, kPinIntrStatus, 0u);
}

static void powerAndResetTouch(void) {
  // 拉高 gpio15（touchpanel_vdd 2.8V fixed regulator）并脉冲 gpio66（active-low reset）
  const uint32_t vddCtl = pinRead(kR11Vdd2v8Pin, kPinCtl);
  pinWrite(kR11Vdd2v8Pin, kPinIo, (1u << kPinOutBit));
  pinWrite(kR11Vdd2v8Pin, kPinCtl, (vddCtl & ~(kPinMuxMask | kPinPullMask)) | (1u << kPinOeBit));
  IOSleep(20);

  const uint32_t rstCtl = pinRead(kR11TouchResetPin, kPinCtl);
  pinWrite(kR11TouchResetPin, kPinIo, 0u);
  pinWrite(kR11TouchResetPin, kPinCtl, (rstCtl & ~(kPinMuxMask | kPinPullMask)) | (1u << kPinOeBit));
  IOSleep(20);
  pinWrite(kR11TouchResetPin, kPinIo, (1u << kPinOutBit));
  IOSleep(150);
}

static bool bringUpCore(void) {
  qupWrite(kQupSwReset, 1u);
  uint32_t st = qupRead(kQupState);
  for (uint32_t s = 0; (st & kQupStateMask) != kQupStateReset || !(st & kQupStateValid); s++) {
    if (s >= kCbcrSpin) {
      __atomic_store_n(&gR11TouchTelemetry.touch_last_err, st, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x11u, __ATOMIC_RELAXED);
      return false;
    }
    st = qupRead(kQupState);
  }
  qupWrite(kQupConfig, kI2cMiniCore | kI2cNValV2);
  qupWrite(kQupI2cMasterGen, kQupV2TagsEn);
  st = qupRead(kQupState);
  for (uint32_t s = 0; !(st & kQupI2cMastGen) || !(st & kQupStateValid); s++) {
    if (s >= kCbcrSpin) {
      __atomic_store_n(&gR11TouchTelemetry.touch_last_err, st, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x12u, __ATOMIC_RELAXED);
      return false;
    }
    st = qupRead(kQupState);
  }
  qupWrite(kQupMxOutputCnt, 0u);
  qupWrite(kQupMxInputCnt, 0u);
  qupWrite(kQupIoMode, kQupRepackEn);
  return true;
}

static void readFifoGeometry(void) {
  const uint32_t ioMode = qupRead(kQupIoMode);
  static const uint32_t kBlk[3] = { 4u, 16u, 32u };
  const uint32_t ob = kQupOutBlockSize(ioMode);
  const uint32_t ib = kQupInBlockSize(ioMode);
  const uint32_t outSz = (ob < 3u ? kBlk[ob] : 16u) * (2u << kQupOutFifoSize(ioMode));
  const uint32_t inSz  = (ib < 3u ? kBlk[ib] : 16u) * (2u << kQupInFifoSize(ioMode));
  if (outSz >= 16u) gOutFifoSize = outSz;
  if (inSz >= 16u) gInFifoSize = inSz;
}

static bool changeState(uint32_t want) {
  qupWrite(kQupState, want);
  uint32_t st = qupRead(kQupState);
  for (uint32_t s = 0; (st & kQupStateMask) != want || !(st & kQupStateValid); s++) {
    if (s >= kCbcrSpin) return false;
    st = qupRead(kQupState);
  }
  return true;
}

struct Segment {
  const uint8_t *tx;
  uint32_t       txLen;
  uint8_t       *rx;
  uint32_t       rxLen;
  bool           first;
  bool           last;
};

static void pushTx(const uint8_t *bytes, uint32_t len, uint32_t *sent, uint32_t room) {
  while (*sent < len && room >= 4u) {
    uint32_t chunk = len - *sent;
    if (chunk > 4u) chunk = 4u;
    uint32_t word = 0u;
    for (uint32_t i = 0; i < chunk; i++) {
      word |= static_cast<uint32_t>(bytes[*sent + i]) << (i * 8u);
    }
    qupWrite(kQupOutFifoBase, word);
    *sent += chunk;
    room -= 4u;
  }
}

static void drainRx(uint8_t *out, uint32_t len, uint32_t *got, uint32_t *tagLeft,
    uint32_t *word, uint32_t *wordLeft) {
  while (*got < len) {
    if (*wordLeft == 0u) {
      if (!(qupRead(kQupOperational) & kQupInNotEmpty)) return;
      *word = qupRead(kQupInFifoBase);
      *wordLeft = 4u;
    }
    const uint8_t b = static_cast<uint8_t>(*word & 0xffu);
    *word >>= 8u;
    (*wordLeft)--;
    if (*tagLeft) { (*tagLeft)--; continue; }
    out[(*got)++] = b;
  }
}

static bool runSegment(const Segment &seg) {
  const uint32_t configRun = seg.first ? 0u : kQupMxConfigDuringRun;
  const uint32_t rxTotal = seg.rxLen ? (kQupRxTagLen + seg.rxLen) : 0u;
  uint32_t config = kI2cMiniCore | kI2cNValV2;
  if (!rxTotal) config |= kQupNoInput;
  qupWrite(kQupMxWriteCnt, configRun | seg.txLen);
  if (rxTotal) qupWrite(kQupMxReadCnt, configRun | rxTotal);
  qupWrite(kQupConfig, config);

  if (seg.first) {
    if (!changeState(kQupStateRun)) {
      __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x51u, __ATOMIC_RELAXED);
      return false;
    }
    qupWrite(kQupI2cClkCtl, kQupI2cClk400k);
    IODelay(20);
    if (!changeState(kQupStatePause)) {
      __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x52u, __ATOMIC_RELAXED);
      return false;
    }
  }

  uint32_t sent = 0u;
  pushTx(seg.tx, seg.txLen, &sent, gOutFifoSize);
  if (!changeState(kQupStateRun)) {
    __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x53u, __ATOMIC_RELAXED);
    return false;
  }

  const uint32_t want = seg.rxLen ? kQupMxInputDone : kQupMxOutputDone;
  uint32_t got = 0u, tagLeft = seg.rxLen ? kQupRxTagLen : 0u;
  uint32_t word = 0u, wordLeft = 0u;
  const uint64_t start = readCounter();
  const uint64_t deadline = 25ULL * gTicksPerMs;
  uint32_t op = 0u, err = 0u, bus = 0u;

  for (;;) {
    op = qupRead(kQupOperational);
    err = qupRead(kQupErrorFlags) & kQupStatusErrorFlags;
    bus = qupRead(kQupI2cStatus) & kI2cStatusErrorMask;
    if (err || bus) break;
    if (op & kQupOutSvcFlag) {
      qupWrite(kQupOperational, kQupOutSvcFlag);
      pushTx(seg.tx, seg.txLen, &sent, gOutFifoSize);
    }
    if (seg.rxLen && (op & (kQupInSvcFlag | kQupInNotEmpty))) {
      drainRx(seg.rx, seg.rxLen, &got, &tagLeft, &word, &wordLeft);
      if (op & kQupInSvcFlag) qupWrite(kQupOperational, kQupInSvcFlag);
    }
    if ((op & want) && (!seg.rxLen || got == seg.rxLen) && sent == seg.txLen) break;
    if (readCounter() - start > deadline) { op = qupRead(kQupOperational); break; }
  }

  if (err || bus) {
    __atomic_store_n(&gR11TouchTelemetry.touch_last_err,
        ((err & 0xffffu) << 16u) | (bus & 0xffffu), __ATOMIC_RELAXED);
    __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x21u, __ATOMIC_RELAXED);
    if (bus & kQupNackFlag) __atomic_add_fetch(&gR11TouchTelemetry.touch_i2c_nacks, 1u, __ATOMIC_RELAXED);
    qupWrite(kQupSwReset, 1u);
    return false;
  }
  if (!(op & want) || got != seg.rxLen || sent != seg.txLen) {
    __atomic_store_n(&gR11TouchTelemetry.touch_last_err,
        ((op & 0xffffu) << 16u) | ((got & 0xffu) << 8u) | (sent & 0xffu), __ATOMIC_RELAXED);
    __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x22u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gR11TouchTelemetry.touch_i2c_timeouts, 1u, __ATOMIC_RELAXED);
    qupWrite(kQupSwReset, 1u);
    return false;
  }
  if (!seg.last && !changeState(kQupStatePause)) return false;
  return true;
}

static bool finishTransfer(void) {
  for (uint32_t s = 0; (qupRead(kQupI2cStatus) & kI2cStatusBusActive) && s < kCbcrSpin; s++) {}
  if (!changeState(kQupStateReset)) {
    __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x31u, __ATOMIC_RELAXED);
    return false;
  }
  return true;
}

static bool rmiWrite(uint8_t reg, const uint8_t *data, uint32_t len) {
  if (len > 16u) return false;
  uint8_t wire[24];
  wire[0] = kQupTagV2Start;
  wire[1] = static_cast<uint8_t>(kS3508Addr << 1u);
  wire[2] = kQupTagV2DataWrStop;
  wire[3] = static_cast<uint8_t>(1u + len);
  wire[4] = reg;
  for (uint32_t i = 0; i < len; i++) wire[5u + i] = data[i];
  for (uint32_t retry = 0; retry < 3u; retry++) {
    if (bringUpCore()) {
      Segment seg { wire, 5u + len, nullptr, 0u, true, true };
      if (runSegment(seg) && finishTransfer()) return true;
    }
    IODelay(200);
  }
  return false;
}

static bool rmiWriteByte(uint8_t reg, uint8_t val) {
  return rmiWrite(reg, &val, 1u);
}

static bool rmiRead(uint8_t reg, uint8_t *out, uint32_t len) {
  if (!out || len < 1u || len > 128u) return false;
  const uint8_t wr[5] = {
    kQupTagV2Start,
    static_cast<uint8_t>(kS3508Addr << 1u),
    kQupTagV2DataWr,
    1u,
    reg,
  };
  const uint8_t rd[4] = {
    kQupTagV2Start,
    static_cast<uint8_t>((kS3508Addr << 1u) | 1u),
    kQupTagV2DataRdStop,
    static_cast<uint8_t>(len),
  };
  for (uint32_t retry = 0; retry < 3u; retry++) {
    if (bringUpCore()) {
      Segment s0 { wr, sizeof(wr), nullptr, 0u, true, false };
      Segment s1 { rd, sizeof(rd), out, len, false, true };
      if (runSegment(s0) && runSegment(s1) && finishTransfer()) return true;
    }
    IODelay(200);
  }
  return false;
}

static bool rmiScanPage0(void) {
  if (!rmiWriteByte(kRmiPageSelectReg, 0u)) {
    if (!__atomic_load_n(&gR11TouchTelemetry.touch_fail_step, __ATOMIC_RELAXED))
      __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x41u, __ATOMIC_RELAXED);
    return false;
  }
  gF01 = {};
  gF12 = {};
  for (uint32_t addr = kRmiPdtEntryStart; addr >= 0x10u; addr -= kRmiPdtEntrySize) {
    uint8_t e[6] = {};
    if (!rmiRead(static_cast<uint8_t>(addr), e, sizeof(e))) {
      __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x42u, __ATOMIC_RELAXED);
      return false;
    }
    if (e[5] == 0u) break;
    RmiFn fn { e[0], e[1], e[2], e[3], static_cast<uint8_t>(e[4] & 0x7u), e[5] };
    if (fn.fnNum == 0x01u) gF01 = fn;
    else if (fn.fnNum == 0x12u) gF12 = fn;
  }
  __atomic_store_n(&gR11TouchTelemetry.f01_ctrl, gF01.ctrlBase, __ATOMIC_RELAXED);
  __atomic_store_n(&gR11TouchTelemetry.f01_data, gF01.dataBase, __ATOMIC_RELAXED);
  __atomic_store_n(&gR11TouchTelemetry.f12_query, gF12.queryBase, __ATOMIC_RELAXED);
  __atomic_store_n(&gR11TouchTelemetry.f12_ctrl, gF12.ctrlBase, __ATOMIC_RELAXED);
  __atomic_store_n(&gR11TouchTelemetry.f12_data, gF12.dataBase, __ATOMIC_RELAXED);
  if (gF01.fnNum != 0x01u || gF12.fnNum != 0x12u) {
    __atomic_store_n(&gR11TouchTelemetry.touch_fail_step, 0x43u, __ATOMIC_RELAXED);
    return false;
  }
  return true;
}

static void rmiParseInfo(void) {
  // 读取 F01 产品/固件信息（query[11..14] 或 query[18..20] build id）
  uint8_t q[4] = {};
  if (rmiRead(static_cast<uint8_t>(gF01.queryBase + 18u), q, 3u)) {
    const uint32_t id = (static_cast<uint32_t>(q[2]) << 16u) |
                        (static_cast<uint32_t>(q[1]) << 8u) | q[0];
    __atomic_store_n(&gR11TouchTelemetry.fw_id, id, __ATOMIC_RELAXED);
  }
  // 按 RMI4 F12 规范读取 query0..query10（query0=gen_info, query1..3=Q desc,
  // query4..6=C desc, query7..9=D desc: query7=size_of_presence, query8=presence_map, query9=struct）
  uint8_t q0 = 0u, q7 = 0u, q8 = 0u, q9 = 0u;
  (void)rmiRead(gF12.queryBase, &q0, 1u);
  (void)rmiRead(static_cast<uint8_t>(gF12.queryBase + 7u), &q7, 1u);
  (void)rmiRead(static_cast<uint8_t>(gF12.queryBase + 8u), &q8, 1u);
  (void)rmiRead(static_cast<uint8_t>(gF12.queryBase + 9u), &q9, 1u);
  __atomic_store_n(&gR11TouchTelemetry.d1_present,
      (static_cast<uint32_t>(q7) << 24u) | (static_cast<uint32_t>(q8) << 16u) |
      (static_cast<uint32_t>(q9) << 8u) | static_cast<uint32_t>(q0),
      __ATOMIC_RELAXED);

  // 实机 diag257 已证实 OPPO R11 Synaptics S3508 的 F12 2D 手指数组 (data1) 直接位于
  // gF12.dataBase (0x06)：[0]=0x01(finger), [1..2]=x(le16), [3..4]=y(le16), 0x07 为 0。
  gD0Reg = gF12.dataBase;
  gHasD0 = false;
  gD1Reg = gF12.dataBase;
  __atomic_store_n(&gR11TouchTelemetry.d1_addr, gD1Reg, __ATOMIC_RELAXED);

  // 配置 F01: configured (bit 7) + normal mode (bits 1:0 = 0)，保留 no-sleep (bit 2)
  uint8_t f01Ctrl0 = 0u;
  if (rmiRead(gF01.ctrlBase, &f01Ctrl0, 1u)) {
    f01Ctrl0 = static_cast<uint8_t>((f01Ctrl0 & ~0x03u) | 0x80u | 0x04u);
    rmiWriteByte(gF01.ctrlBase, f01Ctrl0);
  }
  // 使能 F01/F12/F34 等中断位并回读 ctrl0/ctrl1，同时清掉挂起中断状态
  uint8_t f01Ctrl1 = 0u;
  if (rmiRead(static_cast<uint8_t>(gF01.ctrlBase + 1u), &f01Ctrl1, 1u)) {
    rmiWriteByte(static_cast<uint8_t>(gF01.ctrlBase + 1u), static_cast<uint8_t>(f01Ctrl1 | 0x3Fu));
  }
  uint8_t rb0 = 0u, rb1 = 0u;
  (void)rmiRead(gF01.ctrlBase, &rb0, 1u);
  (void)rmiRead(static_cast<uint8_t>(gF01.ctrlBase + 1u), &rb1, 1u);
  __atomic_store_n(&gR11TouchTelemetry.f01_ctrl_rb,
      (static_cast<uint32_t>(rb0) << 8u) | rb1, __ATOMIC_RELAXED);
  uint8_t intrClr[2] = {};
  (void)rmiRead(gF01.dataBase, intrClr, 2u);
  __atomic_store_n(&gR11TouchTelemetry.f01_status,
      (static_cast<uint32_t>(intrClr[0]) << 8u) | intrClr[1], __ATOMIC_RELAXED);
}

static void r11TouchThreadMain(void *, wait_result_t) {
  const uint64_t freq = counterFrequency();
  if (freq >= 1000000ULL && freq <= 1000000000ULL) gTicksPerMs = freq / 1000ULL;

  __atomic_store_n(&gR11TouchTelemetry.touch_state, 1u, __ATOMIC_RELAXED);

  struct Needed { Window *w; uint64_t phys; uint32_t sz; };
  const Needed needed[] = {
    { &gAhbHalt,   kGccAhbHaltPhys, kGccWindowSize },
    { &gAhbVote,   kGccAhbVotePhys, kGccWindowSize },
    { &gI2cClock,  kGccI2cPhys,     kGccWindowSize },
    { &gPinsI2c,   kPinGpio2Phys,   kPinPairSize   },
    { &gPinVdd,    kPinGpio15Phys,  0x1000u        },
    { &gPinsTouch, kPinGpio66Phys,  kPinPairSize   },
    { &gQup,       kQupPhys,        kQupSize       },
  };
  for (uint32_t i = 0; i < sizeof(needed) / sizeof(needed[0]); i++) {
    if (!mapWindow(*needed[i].w, needed[i].phys, needed[i].sz)) {
      __atomic_store_n(&gR11TouchTelemetry.touch_state, 0x81u + i, __ATOMIC_RELAXED);
      return;
    }
  }

  if (!voteAhb() || !programRcg() || !enableBranch()) {
    __atomic_store_n(&gR11TouchTelemetry.touch_state, 0x90u, __ATOMIC_RELAXED);
    return;
  }
  programPins();
  if (!bringUpCore()) {
    __atomic_store_n(&gR11TouchTelemetry.touch_state, 0x91u, __ATOMIC_RELAXED);
    return;
  }
  readFifoGeometry();
  __atomic_store_n(&gR11TouchTelemetry.touch_state, 2u, __ATOMIC_RELAXED);

  // 先不碰供电与复位直接扫描；如果无 ACK，再拉高 gpio15 (2.8V) 并脉冲 gpio66 复位后重试
  bool ok = rmiScanPage0();
  if (!ok) {
    __atomic_store_n(&gR11TouchTelemetry.power_step, 1u, __ATOMIC_RELAXED);
    powerAndResetTouch();
    ok = rmiScanPage0();
  }
  if (!ok) {
    __atomic_store_n(&gR11TouchTelemetry.touch_state, 0x92u, __ATOMIC_RELAXED);
    return;
  }
  __atomic_store_n(&gR11TouchTelemetry.touch_state, 3u, __ATOMIC_RELAXED);
  rmiParseInfo();
  __atomic_store_n(&gR11TouchTelemetry.touch_state, 4u, __ATOMIC_RELAXED);

  uint8_t buf[kRmiMaxFingers * kRmiF12FingerBytes] = {};
  uint8_t downMask[10] = {};
  int xCoords[10] = {};
  int yCoords[10] = {};
  bool prevAnyDown = false;
  uint32_t lastSentMask = 0u;
  int lastSentX[10] = {};
  int lastSentY[10] = {};
  uint64_t lastSentTicks = 0ULL;
  uint32_t failCount = 0u;
  uint32_t idlePollMs = 0u;

  for (;;) {
    const uint32_t gpio67 = pinRead(kR11TouchIrqPin, kPinIo) & 1u;
    const uint32_t gpio66 = pinRead(kR11TouchResetPin, kPinIo) & 1u;
    __atomic_store_n(&gR11TouchTelemetry.touch_gpio_irq_rst,
        (gpio67 << 16u) | gpio66, __ATOMIC_RELAXED);

    const uint32_t pollsSoFar = __atomic_load_n(&gR11TouchTelemetry.touch_polls, __ATOMIC_RELAXED);
    const uint32_t openClients = __atomic_load_n(&gR11TouchTelemetry.hid_touch_open_now, __ATOMIC_RELAXED);

    if (pollsSoFar >= 1u) {
      if (openClients == 0u) {
        IOSleep(200);
        continue;
      }
      // Synaptics ATTN (gpio67) 为低电平有效：空闲=1，有新触摸数据=0
      if (gpio67 != 0u) {
        if (!prevAnyDown) {
          idlePollMs += 5u;
          if (idlePollMs < 100u) { IOSleep(5); continue; }
          idlePollMs = 0u;
        } else {
          idlePollMs += 4u;
          if (idlePollMs < 16u) { IOSleep(4); continue; }
          idlePollMs = 0u;
        }
      } else {
        idlePollMs = 0u;
        __atomic_add_fetch(&gR11TouchTelemetry.irq_asserts, 1u, __ATOMIC_RELAXED);
      }
    }

    bzero(buf, sizeof(buf));
    if (!rmiRead(gD1Reg, buf, sizeof(buf))) {
      if (++failCount >= 25u) {
        failCount = 0u;
        powerAndResetTouch();
        if (rmiScanPage0()) rmiParseInfo();
      }
      IOSleep(40);
      continue;
    }
    failCount = 0u;
    // 读取 F01 device_status + interrupt_status 清掉 ATTN 引脚
    uint8_t st[2] = {};
    if (rmiRead(gF01.dataBase, st, 2u)) {
      if (st[0] || st[1] || pollsSoFar == 0u) {
        __atomic_store_n(&gR11TouchTelemetry.f01_status,
            (static_cast<uint32_t>(st[0]) << 8u) | st[1], __ATOMIC_RELAXED);
      }
    }
    __atomic_add_fetch(&gR11TouchTelemetry.touch_polls, 1u, __ATOMIC_RELAXED);

    // 记录 0x06 (F12 data1) 首指全部 8 字节：[0..3]=type/xl/xh/yl，[4..7]=yh/z/wx/wy
    const uint32_t raw0 = (static_cast<uint32_t>(buf[0]) << 24u) |
                          (static_cast<uint32_t>(buf[1]) << 16u) |
                          (static_cast<uint32_t>(buf[2]) << 8u) | buf[3];
    const uint32_t raw1 = (static_cast<uint32_t>(buf[4]) << 24u) |
                          (static_cast<uint32_t>(buf[5]) << 16u) |
                          (static_cast<uint32_t>(buf[6]) << 8u) | buf[7];
    if (raw0 || raw1 || pollsSoFar == 0u || gpio67 == 0u) {
      __atomic_store_n(&gR11TouchTelemetry.touch_last_raw0, raw0, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11TouchTelemetry.touch_last_raw1, raw1, __ATOMIC_RELAXED);
    }

    bzero(downMask, sizeof(downMask));
    uint32_t activeMask = 0u;
    uint32_t lastX = 0u, lastY = 0u;
    bool anyDown = false;

    for (uint32_t i = 0; i < kRmiMaxFingers; i++) {
      const uint8_t *p = buf + i * kRmiF12FingerBytes;
      const uint8_t objType = p[0] & 0x0Fu;
      // RMI4 F12 object type: 1=finger, 2=stylus, 6=gloved finger
      if (objType == 1u || objType == 2u || objType == 6u) {
        uint32_t x = (static_cast<uint32_t>(p[2]) << 8u) | p[1];
        uint32_t y = (static_cast<uint32_t>(p[4]) << 8u) | p[3];
        // 边缘坐标钳位而非丢弃，改善底部小横条与四边起手滑动灵敏度
        if (x >= gAbsX) x = gAbsX - 1u;
        if (y >= gAbsY) y = gAbsY - 1u;
        downMask[i] = 1u;
        xCoords[i] = static_cast<int>(x);
        yCoords[i] = static_cast<int>(y);
        activeMask |= (1u << i);
        lastX = x;
        lastY = y;
        anyDown = true;
      }
    }

    if (anyDown) {
      __atomic_add_fetch(&gR11TouchTelemetry.touch_active_frames, 1u, __ATOMIC_RELAXED);
      __atomic_store_n(&gR11TouchTelemetry.touch_last_xy_slots,
          ((lastX & 0xFFFu) << 20u) | ((lastY & 0xFFFu) << 8u) | (activeMask & 0xFFu),
          __ATOMIC_RELAXED);
    }

    if (anyDown || prevAnyDown) {
      const uint64_t nowTicks = readCounter();
      bool shouldSend = (activeMask != lastSentMask);
      if (!shouldSend && anyDown && (nowTicks - lastSentTicks) >= 6ULL * gTicksPerMs) {
        for (uint32_t i = 0; i < kRmiMaxFingers; i++) {
          if (downMask[i]) {
            int dx = xCoords[i] - lastSentX[i]; if (dx < 0) dx = -dx;
            int dy = yCoords[i] - lastSentY[i]; if (dy < 0) dy = -dy;
            if (dx + dy >= 2) { shouldSend = true; break; }
          }
        }
      }
      if (shouldSend) {
        wayne_hid_touch_frame(downMask, xCoords, yCoords,
            static_cast<int>(gAbsX), static_cast<int>(gAbsY));
        lastSentMask = activeMask;
        lastSentTicks = nowTicks;
        for (uint32_t i = 0; i < kRmiMaxFingers; i++) {
          if (downMask[i]) { lastSentX[i] = xCoords[i]; lastSentY[i] = yCoords[i]; }
        }
      }
    }
    prevAnyDown = anyDown;
    IOSleep(anyDown ? 4u : 5u);
  }
}

} // namespace

extern "C" volatile struct R11TouchTelemetry gR11TouchTelemetry = {};

extern "C" void WayneTouchLiveStart(void) {
  thread_t th = THREAD_NULL;
  if (kernel_thread_start(r11TouchThreadMain, nullptr, &th) == KERN_SUCCESS) {
    thread_set_thread_name(th, "r11-s3508-touch");
    thread_deallocate(th);
  } else {
    __atomic_store_n(&gR11TouchTelemetry.touch_state, 0xFEu, __ATOMIC_RELAXED);
  }
}
