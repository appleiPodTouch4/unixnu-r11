// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660 / Adreno 512) 分阶段硬件点亮与 HW 2D Blit 扫描加速驱动。
// 适配自同 SoC 参考驱动 refer/UniXNU-wayne/drivers/WayneAdreno512/WayneAdreno512.cpp：
//   - 默认启动后保持空闲（不改动 CPU PLL、不抢占显示），通过 USB 62099 命令分步触发，确保零启动回归；
//   - '1': 阶段 1..5（GCC / GPUCC / CX+GX GDSC / RBBM / SMMU 只读）
//   - '2': 阶段 2a（SMMU CB0 4 KiB 1:1 Stage-1 + SMR0/S2CR0 + PFP/PM4 + CP_ME_INIT + Fence）
//   - 'Z': 阶段 2b（a512_zap TZ SCM 鉴权 + CP_SET_SECURE_MODE(0) + 300/600 MHz + 映射 FB）
//   - 'E': 阶段 2c（64x64 RGBA8 片内 DMA 2D CP_BLIT 校验）
//   - 'G': 实时切换 R11LegacyDisplay HW 2D Blit 加速扫描输出
//   - 'g': 仅查询遥测与最近日志（无副作用）
#include "R11Adreno512.h"
#include "R11A512Fw.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

extern "C" {
extern void wayne_hid_key(int key, int down) __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_n __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_sum __attribute__((weak_import));
}

namespace {

constexpr uint64_t kGccPhysBase     = 0x00100000ULL;
constexpr uint64_t kGccPhysSize     = 0x00080000ULL;
constexpr uint32_t kGccGpuGpll0     = 0x5200cu;
constexpr uint32_t kGccGpuCfgAhb    = 0x71004u;
constexpr uint32_t kGccGpuBimcGfx   = 0x71010u;
constexpr uint32_t kGccBimcGfx      = 0x7106cu;

constexpr uint64_t kGpuccPhysBase   = 0x05065000ULL;
constexpr uint64_t kGpuccPhysSize   = 0x00010000ULL;
constexpr uint32_t kGpuGxClampIo    = 0x0130u;
constexpr uint32_t kGpuCxGdscr      = 0x1004u;
constexpr uint32_t kGpuCxHwCtrl     = 0x1008u;
constexpr uint32_t kGpuCxoCbcr      = 0x1020u;
constexpr uint32_t kGpuGfx3dCmd     = 0x1070u;
constexpr uint32_t kGpuGfx3dCfg     = 0x1074u;
constexpr uint32_t kGpuGxBcr        = 0x1090u;
constexpr uint32_t kGpuGxGdscr      = 0x1094u;
constexpr uint32_t kGpuGfx3dCbcr    = 0x1098u;
constexpr uint32_t kGpuRbbmTmrCmd   = 0x10b0u;
constexpr uint32_t kGpuRbbmTmrCfg   = 0x10b4u;
constexpr uint32_t kGpuRbbmTmrCbcr  = 0x10d0u;

constexpr uint64_t kSmmuPhysBase    = 0x05040000ULL;
constexpr uint64_t kSmmuPhysSize    = 0x00010000ULL;
constexpr uint32_t kSmmuCr0         = 0x0000u;
constexpr uint32_t kSmmuIdr0        = 0x0020u;
constexpr uint32_t kSmmuIdr1        = 0x0024u;
constexpr uint32_t kSmmuIdr2        = 0x0028u;
constexpr uint32_t kSmmuGfsr        = 0x0048u;
constexpr uint32_t kSmmuSmr0        = 0x0800u;
constexpr uint32_t kSmmuS2cr0       = 0x0c00u;
constexpr uint32_t kSmmuGr1Cbar0    = 0x1000u;
constexpr uint32_t kSmmuGr1Cba2r0   = 0x1800u;
constexpr uint32_t kSmmuCb0Base     = 0x8000u;
constexpr uint32_t kCbSctlr         = 0x000u;
constexpr uint32_t kCbTcr2          = 0x010u;
constexpr uint32_t kCbTtbr0Lo       = 0x020u;
constexpr uint32_t kCbTtbr1Lo       = 0x028u;
constexpr uint32_t kCbTcr           = 0x030u;
constexpr uint32_t kCbMair0         = 0x038u;
constexpr uint32_t kCbMair1         = 0x03cu;
constexpr uint32_t kCbFsr           = 0x058u;
constexpr uint32_t kCbFarLo         = 0x060u;
constexpr uint32_t kCbFarHi         = 0x064u;
constexpr uint32_t kCbTlbiAll       = 0x618u;
constexpr uint32_t kCbTlbSync       = 0x7f0u;
constexpr uint32_t kCbTlbStatus     = 0x7f4u;

constexpr uint64_t kKgslPhysBase    = 0x05000000ULL;
constexpr uint64_t kKgslPhysSize    = 0x00040000ULL;
constexpr uint32_t R(uint32_t dw) { return dw * 4u; }

constexpr uint32_t kRbbmHangIntCntl = R(0x002fu);
constexpr uint32_t kRbbmIntClrCmd   = R(0x0037u);
constexpr uint32_t kRbbmInt0Mask    = R(0x0038u);
constexpr uint32_t kRbbmClkCntl     = R(0x0067u);
constexpr uint32_t kRbbmAhbCntl0    = R(0x0093u);
constexpr uint32_t kRbbmAhbCntl1    = R(0x0094u);
constexpr uint32_t kRbbmAhbCntl2    = R(0x0095u);
constexpr uint32_t kRbbmPerfCntl    = R(0x0464u);
constexpr uint32_t kRbbmBusyMasked  = R(0x046fu);
constexpr uint32_t kRbbmAlwaysOnLo  = R(0x04d2u);
constexpr uint32_t kRbbmAlwaysOnHi  = R(0x04d3u);
constexpr uint32_t kRbbmInt0Status  = R(0x04e1u);
constexpr uint32_t kRbbmStatus      = R(0x04f5u);
constexpr uint32_t kRbbmIsdbCnt     = R(0x0533u);

constexpr uint32_t kCpRbBaseLo      = R(0x0800u);
constexpr uint32_t kCpRbCntl        = R(0x0802u);
constexpr uint32_t kCpRbRptr        = R(0x0806u);
constexpr uint32_t kCpRbWptr        = R(0x0807u);
constexpr uint32_t kCpRoqThresh1    = R(0x081fu);
constexpr uint32_t kCpRoqThresh2    = R(0x0820u);
constexpr uint32_t kCpMeqThresh     = R(0x0825u);
constexpr uint32_t kCpMerciuSize    = R(0x0826u);
constexpr uint32_t kCpPfpMeCntl     = R(0x0832u);
constexpr uint32_t kCpChickenDbg    = R(0x0833u);
constexpr uint32_t kCpPfpInstrLo    = R(0x0835u);
constexpr uint32_t kCpMeInstrLo     = R(0x0838u);
constexpr uint32_t kCpAddrModeCntl  = R(0x0860u);

constexpr uint32_t kVscAddrMode     = R(0x0bc1u);
constexpr uint32_t kGrasAddrMode    = R(0x0c81u);
constexpr uint32_t kRbDbgEcoCntl    = R(0x0cc4u);
constexpr uint32_t kRbAddrMode      = R(0x0cc5u);
constexpr uint32_t kRbModeCntl      = R(0x0cc6u);
constexpr uint32_t kPcDbgEcoCntl    = R(0x0d00u);
constexpr uint32_t kPcAddrMode      = R(0x0d01u);
constexpr uint32_t kHlsqDbgEcoCntl  = R(0x0e04u);
constexpr uint32_t kHlsqAddrMode    = R(0x0e05u);
constexpr uint32_t kVfdAddrMode     = R(0x0e41u);
constexpr uint32_t kVpcDbgEcoCntl   = R(0x0e60u);
constexpr uint32_t kVpcAddrMode     = R(0x0e61u);
constexpr uint32_t kUcheAddrMode    = R(0x0e80u);
constexpr uint32_t kUcheModeCntl    = R(0x0e81u);
constexpr uint32_t kUcheWtBaseLo    = R(0x0e87u);
constexpr uint32_t kUcheTrapBaseLo  = R(0x0e89u);
constexpr uint32_t kUcheGmemMinLo   = R(0x0e8bu);
constexpr uint32_t kUcheGmemMaxLo   = R(0x0e8du);
constexpr uint32_t kUcheDbgEco2     = R(0x0e8fu);
constexpr uint32_t kUcheCacheWays   = R(0x0e96u);
constexpr uint32_t kSpAddrMode      = R(0x0ec1u);
constexpr uint32_t kTpl1AddrMode    = R(0x0f01u);
constexpr uint32_t kTpl1ModeCntl    = R(0x0f02u);

constexpr uint32_t kVbifGateOffWr   = R(0x302au);
constexpr uint32_t kVbifRrQosArb    = R(0x3049u);
constexpr uint32_t kRbbmSecvidTrust = R(0xf400u);

constexpr uint64_t kGpuIovaBase     = 0x00200000ULL;
constexpr uint64_t kGpuFbIovaBase   = 0x01000000ULL; // 16 MiB FB 窗口 -> L2[8..15] -> L3 pages 3..10
constexpr uint64_t kGpuSrcIovaBase  = 0x02000000ULL; // 4 x 16 MiB 源窗口 -> L2[16..47] -> L3 pages 11..42
constexpr uint32_t kScanoutSlots    = 4u;
constexpr uint32_t kPtTotalBytes    = 256u * 1024u;
constexpr uint32_t kMaxWindowBytes  = 16u * 1024u * 1024u;
constexpr uint64_t kLeafAttr        = (1ULL << 10u) | (2ULL << 8u) | (1ULL << 6u) | (1ULL << 5u) | 0x3ULL;

constexpr uint32_t kDmaTotalBytes   = 2u * 1024u * 1024u;
constexpr uint32_t kOffPfpFw        = 0x000000u;
constexpr uint32_t kOffPm4Fw        = 0x010000u;
constexpr uint32_t kOffRing0        = 0x020000u;
constexpr uint32_t kOffFence        = 0x030000u;
constexpr uint32_t kOffUcheTrap     = 0x040000u;
constexpr uint32_t kOffBlitSrc      = 0x050000u;
constexpr uint32_t kOffBlitDst      = 0x060000u;

constexpr uint32_t kClkOffBit       = (1u << 31u);
constexpr uint32_t kGdscPwrOnBit    = (1u << 31u);
constexpr uint32_t kGdscSwCollapse  = (1u << 0u);
constexpr uint32_t kRetainMemBit    = (1u << 14u);

struct MmioRegion {
  IOMemoryDescriptor *desc = nullptr;
  IOMemoryMap *map = nullptr;
  volatile uint8_t *base = nullptr;

  bool open(uint64_t phys, uint64_t len) {
    if (base) return true;
    desc = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(phys),
        static_cast<IOByteCount>(len),
        kIODirectionInOut);
    if (!desc) return false;
    map = desc->map(kIOMapInhibitCache);
    if (!map) {
      desc->release();
      desc = nullptr;
      return false;
    }
    base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return base != nullptr;
  }

  uint32_t rd(uint32_t off) const {
    uint32_t v = *reinterpret_cast<volatile const uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }

  void wr(uint32_t off, uint32_t v) const {
    // 规避 SDM660 EL2 HYP 陷阱：禁止编译器对 SMMU MMIO 发射 `str wzr`。
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("str %w0, [%1]\n\tdsb st" :: "r"(v), "r"(p) : "memory");
  }

  void wr64(uint32_t offLo, uint64_t v) const {
    wr(offLo, static_cast<uint32_t>(v & 0xffffffffULL));
    wr(offLo + 4u, static_cast<uint32_t>(v >> 32u));
  }

  void wr64Atomic(uint32_t offLo, uint64_t v) const {
    volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(base + offLo);
    __asm__ volatile("str %x0, [%1]\n\tdsb st" :: "r"(v), "r"(p) : "memory");
  }
};

struct ScanoutCacheSlot {
  uint64_t firstPhys;
  uint64_t midPhys;
  uint64_t lastPhys;
  uint32_t numPages;
  uint32_t lastUsedSeq;
};

volatile R11GpuTelemetry gGpuTel = {};
uint32_t gGpuStarted = 0;
volatile uint32_t gPendingCmd = 0;

MmioRegion gGcc, gGpucc, gSmmu, gKgsl;
IOBufferMemoryDescriptor *gDmaDesc = nullptr;
IOBufferMemoryDescriptor *gPtDesc = nullptr;
IOBufferMemoryDescriptor *gZapMdtDesc = nullptr;
IOBufferMemoryDescriptor *gZapImgDesc = nullptr;
uint8_t *gDmaVirt = nullptr;
uint64_t *gPtVirt = nullptr;
uint32_t gRbWptr = 0;

IOLock *gGpuLock = nullptr;
volatile uint32_t gGpuHwReady = 0;
volatile uint32_t gScanoutEnabled = 0; // 默认关闭，经 'G' 手动验证或 r11-scanout=1 开启
volatile uint32_t gScanoutPaused = 0;  // KMD 3D 自测期间暂避，避免与 2D Blit 抢 Ring0
volatile uint32_t gLastScanoutMpidr = 0;
volatile uint32_t gScanoutSilverCnt = 0;
volatile uint32_t gScanoutGoldCnt = 0;
uint64_t gFbPhys = 0;
uint32_t gFbWidth = 0;
uint32_t gFbHeight = 0;
uint32_t gFbRowBytes = 0;
uint32_t gFbMapped = 0;
uint32_t gScanoutSeq = 0;
uint64_t gScanoutTotalUs = 0;
ScanoutCacheSlot gScanoutCache[kScanoutSlots] = {};

constexpr uint32_t kDynL1Count = 5u;
uint64_t *gDynL2Virt[kDynL1Count] = {};
uint64_t  gDynL2Phys[kDynL1Count] = {};
uint64_t *gDynL3Virt[kDynL1Count][512] = {};
uint64_t  gDynL3Phys[kDynL1Count][512] = {};
uint64_t  gKmdNextFence = 0;
volatile uint64_t gKmdCompletedFence = 0;

static constexpr size_t kGpuLogCap = 2048u;
char gGpuLog[kGpuLogCap];
size_t gGpuLogLen = 0;
volatile uint32_t gGpuLogLock = 0u;

void gpuLog(const char *fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  size_t len = static_cast<size_t>(n);
  if (len >= sizeof(line)) len = sizeof(line) - 1u;
  IOLog("%s", line);
  while (__atomic_exchange_n(&gGpuLogLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
    __asm__ volatile("yield" ::: "memory");
  }
  if (gGpuLogLen + len + 1u > kGpuLogCap) {
    const size_t drop = (len + 512u < gGpuLogLen) ? (len + 512u) : gGpuLogLen;
    if (drop < gGpuLogLen) {
      memmove(gGpuLog, gGpuLog + drop, gGpuLogLen - drop);
      gGpuLogLen -= drop;
    } else {
      gGpuLogLen = 0;
    }
  }
  memcpy(gGpuLog + gGpuLogLen, line, len);
  gGpuLogLen += len;
  gGpuLog[gGpuLogLen] = '\0';
  __atomic_store_n(&gGpuLogLock, 0u, __ATOMIC_RELEASE);
}

inline void dcacheClean(const void *ptr, size_t len) {
  uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
  uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
  __asm__ volatile("dsb ishst" ::: "memory");
  for (; p + 512u <= end; p += 512u) {
    __asm__ volatile(
        "dc cvac, %0\n\t"
        "dc cvac, %1\n\t"
        "dc cvac, %2\n\t"
        "dc cvac, %3\n\t"
        "dc cvac, %4\n\t"
        "dc cvac, %5\n\t"
        "dc cvac, %6\n\t"
        "dc cvac, %7"
        :: "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u),
           "r"(p + 256u), "r"(p + 320u), "r"(p + 384u), "r"(p + 448u)
        : "memory");
  }
  for (; p < end; p += 64u) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

inline void dcacheCleanInv(const void *ptr, size_t len) {
  uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
  uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
  __asm__ volatile("dsb ishst" ::: "memory");
  for (; p < end; p += 64u) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

bool allocPtPage(uint64_t **outVirt, uint64_t *outPhys) {
  IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
      4096u, 0x00000000FFFFF000ULL);
  if (!d) return false;
  if (d->prepare(kIODirectionInOut) != kIOReturnSuccess) { d->release(); return false; }
  uint64_t *v = reinterpret_cast<uint64_t *>(d->getBytesNoCopy());
  const uint64_t p = static_cast<uint64_t>(d->getPhysicalAddress());
  if (!v || !p) { d->complete(); d->release(); return false; }
  memset(v, 0, 4096u);
  dcacheCleanInv(v, 4096u);
  *outVirt = v;
  *outPhys = p;
  return true;
}

uint32_t measureCpuMhz() {
  uint64_t ns0 = 0, ns1 = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns0);
  uint64_t cnt = 125000ULL;
  uint64_t acc = 0;
  __asm__ volatile(
      "1:\n"
      "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n"
      "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n"
      "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n"
      "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n" "add %0, %0, #1\n"
      "subs %1, %1, #1\n"
      "b.ne 1b\n"
      : "+r"(acc), "+r"(cnt) :: "cc", "memory");
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns1);
  if (acc == 0xdeadbeefULL) gGpuTel.magic ^= 1u;
  const uint64_t dns = (ns1 > ns0) ? (ns1 - ns0) : 1ULL;
  return static_cast<uint32_t>((2000000000ULL + dns / 2ULL) / dns);
}

void readCpuClocks() {
  gGpuTel.cpu_mhz = measureCpuMhz();
  MmioRegion sPll, gPll;
  if (sPll.open(0x17916000ULL, 0x1000ULL)) {
    gGpuTel.silver_l = sPll.rd(0x4) & 0xffu;
    sPll.map->release(); sPll.desc->release();
  }
  if (gPll.open(0x17816000ULL, 0x1000ULL)) {
    gGpuTel.gold_l = gPll.rd(0x4) & 0xffu;
    gPll.map->release(); gPll.desc->release();
  }
  gpuLog("[r11-cpu] mhz=%u silver_L=%u(%uMHz) gold_L=%u(%uMHz)\n",
         gGpuTel.cpu_mhz,
         gGpuTel.silver_l, (gGpuTel.silver_l * 192u) / 10u,
         gGpuTel.gold_l, (gGpuTel.gold_l * 192u) / 10u);
}

static uint32_t gCpuBoostStep = 0u;
static uint32_t gGoldBoostStep = 0u;

// 只读探测 Silver/Gold PLL、RCG 与 APM 状态，避免在未知电压档位下盲超。
static void runCmdO_CpuClkProbe() {
  MmioRegion sPll, gPll, sRcg, gRcg, apm;
  const bool sOk  = sPll.open(0x17916000ULL, 0x1000ULL);
  const bool gOk  = gPll.open(0x17816000ULL, 0x1000ULL);
  const bool srOk = sRcg.open(0x17911000ULL, 0x1000ULL);
  const bool grOk = gRcg.open(0x17811000ULL, 0x1000ULL);
  const bool aOk  = apm.open(0x179d0000ULL, 0x1000ULL);

  uint32_t sMode = 0, sL = 0, sUsr = 0, sSt = 0, sCmd = 0, sCfg = 0;
  uint32_t gMode = 0, gL = 0, gUsr = 0, gSt = 0, gCmd = 0, gCfg = 0;
  uint32_t aSm = 0, aSs = 0, aGm = 0, aGs = 0;
  if (sOk)  { sMode = sPll.rd(0x0); sL = sPll.rd(0x4) & 0xffu; sUsr = sPll.rd(0xc); sSt = sPll.rd(0x2c); }
  if (gOk)  { gMode = gPll.rd(0x0); gL = gPll.rd(0x4) & 0xffu; gUsr = gPll.rd(0xc); gSt = gPll.rd(0x2c); }
  if (srOk) { sCmd = sRcg.rd(0x50); sCfg = sRcg.rd(0x54); }
  if (grOk) { gCmd = gRcg.rd(0x50); gCfg = gRcg.rd(0x54); }
  if (aOk)  { aSm = apm.rd(0x04); aSs = apm.rd(0x0c); aGm = apm.rd(0x10); aGs = apm.rd(0x18); }

  if (sOk)  { gGpuTel.silver_l = sL; sPll.map->release(); sPll.desc->release(); }
  if (gOk)  { gGpuTel.gold_l   = gL; gPll.map->release(); gPll.desc->release(); }
  if (srOk) { sRcg.map->release(); sRcg.desc->release(); }
  if (grOk) { gRcg.map->release(); gRcg.desc->release(); }
  if (aOk)  { apm.map->release();  apm.desc->release();  }

  gGpuTel.cpu_mhz = measureCpuMhz();
  gpuLog("[r11-clk] mhz=%u S(m=%08x L=%u/%uM u=%08x st=%08x rcg=%08x/%08x)\n",
         gGpuTel.cpu_mhz, sMode, sL, (sL * 192u) / 10u, sUsr, sSt, sCmd, sCfg);
  gpuLog("[r11-clk] G(m=%08x L=%u/%uM u=%08x st=%08x rcg=%08x/%08x) apm(S=%x/%x G=%x/%x)\n",
         gMode, gL, (gL * 192u) / 10u, gUsr, gSt, gCmd, gCfg, aSm, aSs, aGm, aGs);
}

static void applyGoldTargetL(uint32_t targetL, uint32_t maxL) {
  if (targetL < 58u || targetL > maxL) {
    gpuLog("[r11-clk] refuse G targetL=%u (safe range 58..%u)\n", targetL, maxL);
    return;
  }

  MmioRegion gPll, gRcg;
  if (gPll.open(0x17816000ULL, 0x1000ULL) && gRcg.open(0x17811000ULL, 0x1000ULL)) {
    const uint32_t gMode = gPll.rd(0x0);
    const uint32_t curL  = gPll.rd(0x4) & 0xffu;
    const uint32_t curCfg = gRcg.rd(0x54);
    uint32_t l = curL;
    while (l < targetL) {
      l = (l + 4u < targetL) ? (l + 4u) : targetL;
      gPll.wr(0x4, l);
      IODelay(200);
    }
    const uint32_t gSt = gPll.rd(0x2c);
    // R11 实测 m=0x7, st=0x00010000（bit16=LOCK_DET）。
    const bool pllLocked = ((gMode & 0x7u) == 0x7u) && ((gSt & ((1u << 16u) | (1u << 31u))) != 0u);
    bool muxSwitched = (curCfg == 0x00000501u);
    if (pllLocked && curCfg != 0x00000501u) {
      gRcg.wr(0x54, 0x00000501u);
      gRcg.wr(0x50, gRcg.rd(0x50) | 1u);
      for (uint32_t i = 0; i < 400u; ++i) {
        IODelay(5);
        if ((gRcg.rd(0x50) & 1u) == 0u) { muxSwitched = true; break; }
      }
    }
    const uint32_t newL = gPll.rd(0x4) & 0xffu;
    const uint32_t newCfg = gRcg.rd(0x54);
    gGpuTel.gold_l = newL;
    gpuLog("[r11-clk] G slew %u->%u(%uMHz) lock=%d mux=%d cfg=%08x->%08x st=%08x\n",
           curL, newL, (newL * 192u) / 10u, pllLocked ? 1 : 0, muxSwitched ? 1 : 0, curCfg, newCfg, gSt);
  } else {
    gpuLog("[r11-clk] FAIL map goldPll/Rcg\n");
  }
  if (gPll.map) gPll.map->release();
  if (gPll.desc) gPll.desc->release();
  if (gRcg.map) gRcg.map->release();
  if (gRcg.desc) gRcg.desc->release();
}

static void applySilverTargetL(uint32_t targetL) {
  // SDM660 pwrcl-speedbin0/1: L=91 (1747MHz) 为 corner=2 安全上限。
  if (targetL < 58u || targetL > 91u) {
    gpuLog("[r11-clk] refuse S targetL=%u (safe range 58..91)\n", targetL);
    return;
  }

  MmioRegion sPll;
  if (sPll.open(0x17916000ULL, 0x1000ULL)) {
    const uint32_t curL = sPll.rd(0x4) & 0xffu;
    uint32_t l = curL;
    while (l < targetL) {
      l = (l + 4u < targetL) ? (l + 4u) : targetL;
      sPll.wr(0x4, l);
      IODelay(200);
    }
    const uint32_t newL = sPll.rd(0x4) & 0xffu;
    const uint32_t sSt = sPll.rd(0x2c);
    gGpuTel.silver_l = newL;
    gpuLog("[r11-clk] S slew %u->%u(%uMHz) st=%08x\n",
           curL, newL, (newL * 192u) / 10u, sSt);
    sPll.map->release(); sPll.desc->release();
  } else {
    gpuLog("[r11-clk] FAIL map silverPll\n");
  }
}

static void applyCpuTargetL(uint32_t targetL) {
  if (targetL < 58u || targetL > 91u) {
    gpuLog("[r11-clk] refuse targetL=%u (safe range 58..91)\n", targetL);
    return;
  }
  applyGoldTargetL(targetL, 91u);
  applySilverTargetL(targetL);
  gGpuTel.cpu_mhz = measureCpuMhz();
  gpuLog("[r11-clk] targetL=%u done mhz=%u\n", targetL, gGpuTel.cpu_mhz);
}

// 安全分步升频：step 0 -> L=72 (1382MHz，切 Gold RCG 到 0x501), step 1 -> L=80 (1536MHz), step 2 -> L=91 (1747MHz)。
static void runCmdP_CpuBoostStep() {
  static constexpr uint32_t kSteps[3] = { 72u, 80u, 91u };
  if (gCpuBoostStep >= 3u) {
    gpuLog("[r11-clk] boost cap reached (step=%u)\n", gCpuBoostStep);
    runCmdO_CpuClkProbe();
    return;
  }
  const uint32_t targetL = kSteps[gCpuBoostStep++];
  applyCpuTargetL(targetL);
}

// 手动分步测试 Gold 大核独立升频（保持 Silver 在 1747MHz）：
// perfcl-speedbin0/1 中 L=102(1958MHz)/L=112(2150MHz) 均为 corner=2。
static void runCmdV_GoldBoostStep() {
  static constexpr uint32_t kGoldSteps[3] = { 96u, 102u, 112u };
  if (gGoldBoostStep >= 3u) {
    gpuLog("[r11-clk] G boost cap reached (step=%u)\n", gGoldBoostStep);
    runCmdO_CpuClkProbe();
    return;
  }
  const uint32_t targetL = kGoldSteps[gGoldBoostStep++];
  applyGoldTargetL(targetL, 112u);
  uint64_t mp = 0;
  __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
  gGpuTel.cpu_mhz = measureCpuMhz();
  gpuLog("[r11-clk] G targetL=%u done worker_mhz=%u mp=%x\n",
         targetL, gGpuTel.cpu_mhz, static_cast<uint32_t>(mp & 0xffffULL));
}

inline uint32_t pm4Parity(uint32_t val) {
  return (0x9669u >> (0xfu & (val ^ (val >> 4u) ^ (val >> 8u) ^ (val >> 12u) ^
                              (val >> 16u) ^ (val >> 20u) ^ (val >> 24u) ^ (val >> 28u)))) & 1u;
}

inline uint32_t pkt4(uint32_t regDw, uint16_t cnt) {
  return (4u << 28u) |
         (static_cast<uint32_t>(cnt) & 0x7fu) |
         (pm4Parity(cnt) << 7u) |
         ((regDw & 0x3ffffu) << 8u) |
         (pm4Parity(regDw) << 27u);
}

inline uint32_t pkt7(uint8_t opcode, uint16_t cnt) {
  return (7u << 28u) |
         (static_cast<uint32_t>(cnt) & 0x7fffu) |
         (pm4Parity(cnt) << 15u) |
         ((static_cast<uint32_t>(opcode) & 0x7fu) << 16u) |
         (pm4Parity(opcode) << 23u);
}

inline void rbEmit(uint32_t dw) {
  uint32_t *rb = reinterpret_cast<uint32_t *>(gDmaVirt + kOffRing0);
  rb[gRbWptr & 0x1fffu] = dw;
  gRbWptr = (gRbWptr + 1u) & 0x1fffu;
}

bool enableCbcr(const MmioRegion &r, uint32_t off, uint32_t *outAfter) {
  uint32_t v = r.rd(off);
  r.wr(off, v | 1u);
  for (uint32_t i = 0; i < 200u; ++i) {
    IODelay(10);
    v = r.rd(off);
    if ((v & kClkOffBit) == 0u) {
      if (outAfter) *outAfter = v;
      return true;
    }
  }
  if (outAfter) *outAfter = r.rd(off);
  return false;
}

bool updateRcgXo(const MmioRegion &r, uint32_t cmdOff, uint32_t cfgOff, bool forceRoot) {
  r.wr(cfgOff, 0u);
  uint32_t cmd = r.rd(cmdOff);
  if (forceRoot) cmd |= (1u << 1u);
  cmd |= 1u;
  r.wr(cmdOff, cmd);
  for (uint32_t i = 0; i < 200u; ++i) {
    IODelay(5);
    if ((r.rd(cmdOff) & 1u) == 0u) return true;
  }
  return false;
}

void smmuCb0TlbInvalidate() {
  gSmmu.wr(kSmmuCb0Base + kCbTlbiAll, 0u);
  gSmmu.wr(kSmmuCb0Base + kCbTlbSync, 0xffffffffu);
  for (uint32_t i = 0; i < 1000u; ++i) {
    if ((gSmmu.rd(kSmmuCb0Base + kCbTlbStatus) & 1u) == 0u) break;
    IODelay(1);
  }
}

void qcomScmCall64(uint32_t fnId, uint32_t argInfo, uint64_t a0, uint64_t a1, uint64_t a2,
                   uint64_t *r0, uint64_t *r1, uint64_t *r2) {
  register uint64_t x0 __asm__("x0") = fnId;
  register uint64_t x1 __asm__("x1") = argInfo;
  register uint64_t x2 __asm__("x2") = a0;
  register uint64_t x3 __asm__("x3") = a1;
  register uint64_t x4 __asm__("x4") = a2;
  register uint64_t x5 __asm__("x5") = 0;
  register uint64_t x6 __asm__("x6") = 0;
  uint32_t tries = 0;
  do {
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
                     :
                     : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    if (x0 == 1ULL) {
      x1 = argInfo;
      x2 = a0;
      x3 = a1;
      x4 = a2;
      x5 = 0;
    }
  } while (x0 == 1ULL && ++tries < 64u);
  if (r0) *r0 = x0;
  if (r1) *r1 = x1;
  if (r2) *r2 = x2;
}

void mapFbWindowLocked() {
  if (!gPtVirt || !gSmmu.base || gFbPhys == 0ULL || gFbWidth == 0u || gFbHeight == 0u || gFbRowBytes == 0u) {
    return;
  }
  const uint64_t totalBytes = static_cast<uint64_t>(gFbRowBytes) * gFbHeight;
  if (totalBytes == 0ULL || totalBytes > kMaxWindowBytes) return;
  const uint64_t basePage = gFbPhys & ~0xFFFULL;
  const uint32_t numPages = static_cast<uint32_t>(((gFbPhys - basePage) + totalBytes + 0xFFFULL) >> 12u);
  if (numPages > 4096u) return;

  uint64_t *l3Fb = gPtVirt + 3u * 512u;
  for (uint32_t i = 0; i < numPages; ++i) {
    l3Fb[i] = (basePage + static_cast<uint64_t>(i) * 4096ULL) | kLeafAttr;
  }
  dcacheClean(l3Fb, static_cast<size_t>(numPages) * sizeof(uint64_t));
  smmuCb0TlbInvalidate();
  gFbMapped = 1u;
  gGpuTel.fb_mapped = 1u;
  gGpuTel.fb_phys = gFbPhys;
  gGpuTel.fb_w = gFbWidth;
  gGpuTel.fb_h = gFbHeight;
  gGpuTel.fb_pitch = gFbRowBytes;
  gpuLog("[r11-gpu] fb mapped phys=%08llx %ux%u pitch=%u (%u pages)\n",
         static_cast<unsigned long long>(gFbPhys), gFbWidth, gFbHeight, gFbRowBytes, numPages);
}

void boostGpuClk(uint32_t targetMhz) {
  if (!gGpucc.base) return;
  // GPLL0_OUT_MAIN (src_sel=5, 600 MHz): hid_div=3 -> 300 MHz, hid_div=1 -> 600 MHz
  const uint32_t hidDiv = (targetMhz >= 600u) ? 1u : 3u;
  gGpucc.wr(kGpuGfx3dCfg, (5u << 8u) | hidDiv);
  gGpucc.wr(kGpuGfx3dCmd, gGpucc.rd(kGpuGfx3dCmd) | (1u << 1u) | 1u);
  bool ok = false;
  for (uint32_t i = 0; i < 400u; ++i) {
    IODelay(5);
    if ((gGpucc.rd(kGpuGfx3dCmd) & 1u) == 0u) { ok = true; break; }
  }
  const uint32_t cbcr = gGpucc.rd(kGpuGfx3dCbcr);
  gGpuTel.gfx3d_cbcr_a = cbcr;
  if (ok && (cbcr & kClkOffBit) == 0u) gGpuTel.gpu_mhz = (targetMhz >= 600u) ? 600u : 300u;
  gpuLog("[r11-gpu] clk -> %uMHz ok=%d cbcr=%08x\n", gGpuTel.gpu_mhz, ok ? 1 : 0, cbcr);
}

void runStage1PowerAndReadOnly() {
  uint32_t after = 0;
  gGpuTel.stage = 1u;
  gGpuTel.err = 0u;
  if (!gGcc.open(kGccPhysBase, kGccPhysSize)) { gGpuTel.err = 10u; gpuLog("[r11-gpu] fail map GCC\n"); return; }
  const bool ahbOk = enableCbcr(gGcc, kGccGpuCfgAhb, &after);
  gGpuTel.gcc_ahb_a = after;
  (void)enableCbcr(gGcc, kGccGpuBimcGfx, &after);
  (void)enableCbcr(gGcc, kGccBimcGfx, &after);
  gGpuTel.gcc_bimc_a = after;
  gGcc.wr(kGccGpuGpll0, gGcc.rd(kGccGpuGpll0) | (1u << 4u) | (1u << 3u));
  IODelay(50);
  if (!ahbOk) { gGpuTel.err = 11u; gpuLog("[r11-gpu] fail GCC ahb=%08x\n", after); return; }

  gGpuTel.stage = 2u;
  if (!gGpucc.open(kGpuccPhysBase, kGpuccPhysSize)) { gGpuTel.err = 20u; gpuLog("[r11-gpu] fail map GPUCC\n"); return; }
  if (!enableCbcr(gGpucc, kGpuCxoCbcr, &after)) { gGpuTel.err = 21u; gpuLog("[r11-gpu] fail cxo=%08x\n", after); return; }

  gGpucc.wr(kGpuCxGdscr, gGpucc.rd(kGpuCxGdscr) & ~kGdscSwCollapse);
  IODelay(10);
  bool cxOn = false;
  for (uint32_t i = 0; i < 500u; ++i) {
    if (((gGpucc.rd(kGpuCxHwCtrl) | gGpucc.rd(kGpuCxGdscr)) & kGdscPwrOnBit) != 0u) { cxOn = true; break; }
    IODelay(10);
  }
  gGpuTel.cx_gdscr_a = gGpucc.rd(kGpuCxGdscr);
  if (!cxOn) { gGpuTel.err = 22u; gpuLog("[r11-gpu] fail CX GDSC=%08x\n", gGpuTel.cx_gdscr_a); return; }

  gGpuTel.stage = 3u;
  if (!gSmmu.open(kSmmuPhysBase, kSmmuPhysSize)) { gGpuTel.err = 30u; gpuLog("[r11-gpu] fail map SMMU\n"); return; }
  gGpuTel.smmu_cr0  = gSmmu.rd(kSmmuCr0);
  gGpuTel.smmu_idr0 = gSmmu.rd(kSmmuIdr0);
  gGpuTel.smmu_idr1 = gSmmu.rd(kSmmuIdr1);
  gGpuTel.smmu_idr2 = gSmmu.rd(kSmmuIdr2);
  gGpuTel.smmu_smr0_b  = gSmmu.rd(kSmmuSmr0);
  gGpuTel.smmu_s2cr0_b = gSmmu.rd(kSmmuS2cr0);
  gGpuTel.smmu_cbar0_b = gSmmu.rd(kSmmuGr1Cbar0);
  gGpuTel.smmu_cba2r0_b = gSmmu.rd(kSmmuGr1Cba2r0);
  gGpuTel.smmu_gfsr = gSmmu.rd(kSmmuGfsr);
  gGpuTel.smmu_cb0_fsr = gSmmu.rd(kSmmuCb0Base + kCbFsr);

  gGpuTel.stage = 4u;
  (void)updateRcgXo(gGpucc, kGpuRbbmTmrCmd, kGpuRbbmTmrCfg, true);
  (void)enableCbcr(gGpucc, kGpuRbbmTmrCbcr, &after);
  gGpuTel.rbbmtmr_cbcr_a = after;
  (void)updateRcgXo(gGpucc, kGpuGfx3dCmd, kGpuGfx3dCfg, true);
  gGpucc.wr(kGpuGxBcr, 1u);
  IODelay(5);
  gGpucc.wr(kGpuGxBcr, 0u);
  IODelay(5);
  gGpucc.wr(kGpuGxClampIo, gGpucc.rd(kGpuGxClampIo) & ~1u);
  IODelay(5);
  gGpucc.wr(kGpuGxGdscr, gGpucc.rd(kGpuGxGdscr) & ~kGdscSwCollapse);
  IODelay(10);
  bool gxOn = false;
  for (uint32_t i = 0; i < 500u; ++i) {
    if ((gGpucc.rd(kGpuGxGdscr) & kGdscPwrOnBit) != 0u) { gxOn = true; break; }
    IODelay(10);
  }
  gGpuTel.gx_gdscr_a = gGpucc.rd(kGpuGxGdscr);
  if (!gxOn) { gGpuTel.err = 41u; gpuLog("[r11-gpu] fail GX GDSC=%08x\n", gGpuTel.gx_gdscr_a); return; }

  gGpucc.wr(kGpuGfx3dCbcr, gGpucc.rd(kGpuGfx3dCbcr) | kRetainMemBit);
  IODelay(5);
  if (!enableCbcr(gGpucc, kGpuGfx3dCbcr, &after)) { gGpuTel.err = 42u; gpuLog("[r11-gpu] fail gfx3d=%08x\n", after); return; }
  gGpuTel.gfx3d_cbcr_a = after;

  gGpuTel.stage = 5u;
  if (!gKgsl.open(kKgslPhysBase, kKgslPhysSize)) { gGpuTel.err = 50u; gpuLog("[r11-gpu] fail map KGSL\n"); return; }
  IODelay(50);
  gKgsl.wr(kRbbmClkCntl, 0x00000055u);
  IODelay(10);
  gKgsl.wr(kRbbmClkCntl, 0x00000000u);
  IODelay(20);
  gGpuTel.rbbm_status_b = gKgsl.rd(kRbbmStatus);
  gGpuTel.alwayson_t0 = (static_cast<uint64_t>(gKgsl.rd(kRbbmAlwaysOnHi)) << 32u) | gKgsl.rd(kRbbmAlwaysOnLo);
  IOSleep(5);
  gGpuTel.alwayson_t1 = (static_cast<uint64_t>(gKgsl.rd(kRbbmAlwaysOnHi)) << 32u) | gKgsl.rd(kRbbmAlwaysOnLo);
  gGpuTel.gpu_mhz = 19u;
  gGpuTel.stage = 6u;
  gGpuTel.err = 0u;
  gpuLog("[r11-gpu] st1 OK cx=%08x gx=%08x 3d=%08x rbbm=%08x ao_d=%llu smmu(cr0=%08x smr=%08x s2=%08x)\n",
         gGpuTel.cx_gdscr_a, gGpuTel.gx_gdscr_a, gGpuTel.gfx3d_cbcr_a, gGpuTel.rbbm_status_b,
         static_cast<unsigned long long>(gGpuTel.alwayson_t1 - gGpuTel.alwayson_t0),
         gGpuTel.smmu_cr0, gGpuTel.smmu_smr0_b, gGpuTel.smmu_s2cr0_b);
}

void runStage2SmmuAndFence() {
  if (!gSmmu.base || !gKgsl.base) {
    gpuLog("[r11-gpu] st2 need st1 first\n");
    return;
  }
  if (!gDmaDesc) {
    gDmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        kDmaTotalBytes, 0x00000000FFFFF000ULL);
    gPtDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        kPtTotalBytes, 0x00000000FFFFF000ULL);
    if (!gDmaDesc || !gPtDesc) {
      gGpuTel.err = 70u;
      gpuLog("[r11-gpu] fail alloc DMA/PT\n");
      return;
    }
    gDmaDesc->prepare(kIODirectionInOut);
    gPtDesc->prepare(kIODirectionInOut);
    gDmaVirt = reinterpret_cast<uint8_t *>(gDmaDesc->getBytesNoCopy());
    gPtVirt  = reinterpret_cast<uint64_t *>(gPtDesc->getBytesNoCopy());
  }

  const uint64_t dmaPhys = static_cast<uint64_t>(gDmaDesc->getPhysicalAddress());
  const uint64_t ptPhys  = static_cast<uint64_t>(gPtDesc->getPhysicalAddress());
  gGpuTel.dma_phys = dmaPhys;
  gGpuTel.pt_phys  = ptPhys;

  memset(gDmaVirt, 0, kDmaTotalBytes);
  memset(gPtVirt, 0, kPtTotalBytes);
  uint64_t *l1 = gPtVirt;
  uint64_t *l2 = gPtVirt + 512u;
  uint64_t *l3Dma = gPtVirt + 2u * 512u;
  l1[0] = (ptPhys + 0x1000ULL) | 0x3ULL;
  gDynL2Virt[0] = l2;
  gDynL2Phys[0] = ptPhys + 0x1000ULL;
  l2[1] = (ptPhys + 0x2000ULL) | 0x3ULL;
  for (uint32_t j = 0; j < 8u; ++j) {
    l2[8u + j] = (ptPhys + static_cast<uint64_t>(3u + j) * 0x1000ULL) | 0x3ULL;
  }
  for (uint32_t s = 0; s < kScanoutSlots; ++s) {
    for (uint32_t j = 0; j < 8u; ++j) {
      l2[16u + s * 8u + j] = (ptPhys + static_cast<uint64_t>(11u + s * 8u + j) * 0x1000ULL) | 0x3ULL;
    }
  }
  memset(gScanoutCache, 0, sizeof(gScanoutCache));
  for (uint32_t i = 0; i < 512u; ++i) {
    l3Dma[i] = (dmaPhys + static_cast<uint64_t>(i) * 4096ULL) | kLeafAttr;
  }
  dcacheCleanInv(gPtVirt, kPtTotalBytes);

  gSmmu.wr(kSmmuCb0Base + kCbSctlr, 0u);
  gSmmu.wr(kSmmuGr1Cba2r0, 0x00000001u);
  gSmmu.wr(kSmmuGr1Cbar0, 0x0001f302u);
  gSmmu.wr(kSmmuCb0Base + kCbTcr2, (7u << 15u) | (1u << 4u) | 1u);
  gSmmu.wr(kSmmuCb0Base + kCbTcr, (1u << 23u) | (2u << 12u) | (64u - 39u));
  gSmmu.wr64Atomic(kSmmuCb0Base + kCbTtbr0Lo, (1ULL << 48u) | ptPhys);
  gSmmu.wr64Atomic(kSmmuCb0Base + kCbTtbr1Lo, (1ULL << 48u));
  gSmmu.wr(kSmmuCb0Base + kCbMair0, 0x0004ff44u);
  gSmmu.wr(kSmmuCb0Base + kCbMair1, 0u);
  gSmmu.wr(kSmmuCb0Base + 0x004u, 0x70000000u);
  gSmmu.wr(kSmmuCb0Base + kCbFsr, 0xffffffffu);
  smmuCb0TlbInvalidate();
  gSmmu.wr(kSmmuCb0Base + kCbSctlr, 0x00001167u);
  IODelay(10);

  gGpuTel.smmu_cba2r0_a    = gSmmu.rd(kSmmuGr1Cba2r0);
  gGpuTel.smmu_cbar0_a     = gSmmu.rd(kSmmuGr1Cbar0);
  gGpuTel.smmu_cb0_sctlr_a = gSmmu.rd(kSmmuCb0Base + kCbSctlr);
  gGpuTel.stage = 7u;

  // 先写 SMR0 再写 S2CR0（与 SDM660 arm-smmu 一致）
  gSmmu.wr(kSmmuSmr0, 0x80000000u);
  IODelay(10);
  gGpuTel.smmu_smr0_a = gSmmu.rd(kSmmuSmr0);
  gSmmu.wr(kSmmuS2cr0, 0x00000000u);
  IODelay(10);
  gGpuTel.smmu_s2cr0_a = gSmmu.rd(kSmmuS2cr0);

  // 加载 R11 原厂 a530_pfp.fw + a530_pm4.fw 并初始化硬件寄存器
  memcpy(gDmaVirt + kOffPfpFw, kA530PfpFw + 4u, sizeof(kA530PfpFw) - 4u);
  memcpy(gDmaVirt + kOffPm4Fw, kA530Pm4Fw + 4u, sizeof(kA530Pm4Fw) - 4u);
  volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(gDmaVirt + kOffFence);
  fence[0] = 0xDEAD0000u;
  fence[1] = 0xDEAD0001u;
  dcacheCleanInv(gDmaVirt, 0x050000u);

  gKgsl.wr(kVbifRrQosArb, 0x00000003u);
  gKgsl.wr(kVbifGateOffWr, 0x00000009u);
  gKgsl.wr(kRbbmBusyMasked, 0xffffffffu);
  gKgsl.wr(kRbbmAhbCntl0, 0x00000001u);
  gKgsl.wr(kRbbmHangIntCntl, (1u << 30u) | 0xffffu);
  gKgsl.wr(kRbbmPerfCntl, 0x00000001u);

  gKgsl.wr(kUcheCacheWays, 0x00000002u);
  gKgsl.wr64(kUcheTrapBaseLo, kGpuIovaBase + kOffUcheTrap);
  gKgsl.wr64(kUcheWtBaseLo, kGpuIovaBase + kOffUcheTrap);
  gKgsl.wr64(kUcheGmemMinLo, 0x00100000ULL);
  gKgsl.wr64(kUcheGmemMaxLo, 0x00100000ULL + 0x40000ULL - 1ULL);

  gKgsl.wr(kCpMeqThresh, 0x00000040u);
  gKgsl.wr(kCpMerciuSize, 0x00000400u);
  gKgsl.wr(kCpRoqThresh2, 0x80000060u);
  gKgsl.wr(kCpRoqThresh1, 0x40201b16u);

  gKgsl.wr(kPcDbgEcoCntl, (0x200u << 11u) | (0x200u << 22u));
  gKgsl.wr(kRbDbgEcoCntl, gKgsl.rd(kRbDbgEcoCntl) | (1u << 9u));
  gKgsl.wr(kUcheModeCntl, (1u << 29u));
  gKgsl.wr(kCpChickenDbg, 0x02000000u);
  gKgsl.wr(kRbbmAhbCntl1, 0xA6FFFFFFu);
  gKgsl.wr(kRbbmAhbCntl2, 0x0000003Fu);

  const uint32_t hbb = 1u;
  gKgsl.wr(kTpl1ModeCntl, hbb << 7u);
  gKgsl.wr(kRbModeCntl, hbb << 1u);
  gKgsl.wr(kUcheDbgEco2, hbb);
  gKgsl.wr(kVpcDbgEcoCntl, gKgsl.rd(kVpcDbgEcoCntl) | (1u << 10u) | (1u << 23u));
  gKgsl.wr(kHlsqDbgEcoCntl, gKgsl.rd(kHlsqDbgEcoCntl) & ~(1u << 18u));

  gKgsl.wr(kRbbmClkCntl, 0x00000000u);
  gKgsl.wr(kRbbmIsdbCnt, 0x00000180u);

  gKgsl.wr(kCpAddrModeCntl, 1u);
  gKgsl.wr(kVscAddrMode, 1u);
  gKgsl.wr(kGrasAddrMode, 1u);
  gKgsl.wr(kRbAddrMode, 1u);
  gKgsl.wr(kPcAddrMode, 1u);
  gKgsl.wr(kHlsqAddrMode, 1u);
  gKgsl.wr(kVfdAddrMode, 1u);
  gKgsl.wr(kVpcAddrMode, 1u);
  gKgsl.wr(kUcheAddrMode, 1u);
  gKgsl.wr(kSpAddrMode, 1u);
  gKgsl.wr(kTpl1AddrMode, 1u);

  gKgsl.wr64(kCpMeInstrLo, kGpuIovaBase + kOffPm4Fw);
  gKgsl.wr64(kCpPfpInstrLo, kGpuIovaBase + kOffPfpFw);
  gKgsl.wr64(kCpRbBaseLo, kGpuIovaBase + kOffRing0);
  gKgsl.wr(kCpRbCntl, (1u << 27u) | (3u << 8u) | 12u);
  gKgsl.wr(kCpRbRptr, 0u);
  gKgsl.wr(kCpRbWptr, 0u);
  gRbWptr = 0u;
  gKgsl.wr(kRbbmIntClrCmd, 0xffffffffu);
  gKgsl.wr(kRbbmInt0Mask, 0u);
  gGpuTel.stage = 8u;

  // 释放 CP 并提交 CP_ME_INIT + CP_MEM_WRITE Fence 验证
  gKgsl.wr(kCpPfpMeCntl, 0u);
  IODelay(50);

  uint32_t *rb = reinterpret_cast<uint32_t *>(gDmaVirt + kOffRing0);
  uint32_t w = 0u;
  rb[w++] = pkt7(0x48u, 8u);
  rb[w++] = 0x0000002fu;
  rb[w++] = 0x00000003u;
  rb[w++] = 0x20000000u;
  rb[w++] = 0u; rb[w++] = 0u; rb[w++] = 0u; rb[w++] = 0u; rb[w++] = 0u;

  const uint64_t fenceIova = kGpuIovaBase + kOffFence;
  rb[w++] = pkt7(0x3du, 4u);
  rb[w++] = static_cast<uint32_t>(fenceIova & 0xffffffffULL);
  rb[w++] = static_cast<uint32_t>(fenceIova >> 32u);
  rb[w++] = 0xCAFEBABEu;
  rb[w++] = 0x51209499u;
  rb[w++] = pkt7(0x26u, 0u);

  dcacheCleanInv(rb, w * sizeof(uint32_t));
  gGpuTel.cp_rptr_b = gKgsl.rd(kCpRbRptr);
  gRbWptr = w;
  gKgsl.wr(kCpRbWptr, w);
  gGpuTel.cp_wptr_a = w;

  uint32_t waitUs = 0u;
  bool fenceDone = false;
  for (uint32_t i = 0; i < 1000u; ++i) {
    IODelay(100);
    waitUs += 100u;
    const uint32_t rptr = gKgsl.rd(kCpRbRptr);
    dcacheCleanInv(const_cast<uint32_t *>(fence), 64u);
    if (rptr == w && fence[0] == 0xCAFEBABEu && fence[1] == 0x51209499u) {
      fenceDone = true;
      break;
    }
  }
  dcacheCleanInv(const_cast<uint32_t *>(fence), 64u);
  gGpuTel.fence_wait_us = waitUs;
  gGpuTel.cp_rptr_a     = gKgsl.rd(kCpRbRptr);
  gGpuTel.rbbm_status_a = gKgsl.rd(kRbbmStatus);
  gGpuTel.rbbm_int0     = gKgsl.rd(kRbbmInt0Status);
  gGpuTel.fence_w0      = fence[0];
  gGpuTel.fence_w1      = fence[1];
  gGpuTel.smmu_gfsr     = gSmmu.rd(kSmmuGfsr);
  gGpuTel.smmu_cb0_fsr  = gSmmu.rd(kSmmuCb0Base + kCbFsr);
  gGpuTel.smmu_cb0_far  = (static_cast<uint64_t>(gSmmu.rd(kSmmuCb0Base + kCbFarHi)) << 32u) |
                          gSmmu.rd(kSmmuCb0Base + kCbFarLo);

  if (fenceDone) {
    gGpuTel.stage = 9u;
    gGpuTel.err = 0u;
  } else {
    gGpuTel.err = 81u;
  }
  gpuLog("[r11-gpu] st2 %s rptr=%u->%u/%u fence=%08x,%08x wait=%uus gfsr=%08x fsr=%08x far=%08llx\n",
         fenceDone ? "PASS_FENCE" : "TIMEOUT",
         gGpuTel.cp_rptr_b, gGpuTel.cp_rptr_a, gGpuTel.cp_wptr_a,
         gGpuTel.fence_w0, gGpuTel.fence_w1, waitUs,
         gGpuTel.smmu_gfsr, gGpuTel.smmu_cb0_fsr,
         static_cast<unsigned long long>(gGpuTel.smmu_cb0_far));
}

void runStageZapAndClk() {
  if (!gKgsl.base || !gDmaVirt || gGpuTel.stage < 9u) {
    gpuLog("[r11-gpu] zap need PASS_FENCE first (st=%u)\n", gGpuTel.stage);
    return;
  }
  constexpr uint64_t kGpuPasId = 13ULL;
  uint64_t r0 = 0, r1 = 0, r2 = 0;

  qcomScmCall64(0x42000207u, 1u, kGpuPasId, 0, 0, &r0, &r1, &r2);
  gGpuTel.scm_pas_sup = static_cast<int64_t>(r0 ? r0 : r1);
  gpuLog("[r11-gpu] PAS_IS_SUPPORTED(13)=(%lld,%llu)\n",
         static_cast<long long>(r0), static_cast<unsigned long long>(r1));

  if (!gZapMdtDesc) {
    gZapMdtDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        16u * 1024u, 0x00000000FFFFF000ULL);
    gZapImgDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        2u * 1024u * 1024u, 0x00000000FFFFF000ULL);
    if (!gZapMdtDesc || !gZapImgDesc) {
      gpuLog("[r11-gpu] fail alloc zap buffers\n");
      return;
    }
    gZapMdtDesc->prepare(kIODirectionInOut);
    gZapImgDesc->prepare(kIODirectionInOut);
  }

  uint8_t *mdtVirt = reinterpret_cast<uint8_t *>(gZapMdtDesc->getBytesNoCopy());
  const uint64_t mdtPhys = static_cast<uint64_t>(gZapMdtDesc->getPhysicalAddress());
  memset(mdtVirt, 0, 16u * 1024u);
  memcpy(mdtVirt, kA512ZapMdt, sizeof(kA512ZapMdt));
  dcacheCleanInv(mdtVirt, 16u * 1024u);

  uint8_t *rawImgVirt = reinterpret_cast<uint8_t *>(gZapImgDesc->getBytesNoCopy());
  const uint64_t rawImgPhys = static_cast<uint64_t>(gZapImgDesc->getPhysicalAddress());
  const uint64_t alignedOff = ((rawImgPhys + 0xFFFFFULL) & ~0xFFFFFULL) - rawImgPhys;
  const uint64_t zapPhys = rawImgPhys + alignedOff;
  uint8_t *zapVirt = rawImgVirt + alignedOff;
  constexpr uint64_t kZapMemSize = 0x2000ULL;
  memset(zapVirt, 0, kZapMemSize);
  memcpy(zapVirt, kA512ZapB02, sizeof(kA512ZapB02));
  dcacheCleanInv(zapVirt, kZapMemSize);

  qcomScmCall64(0x42000201u, 0x82u, kGpuPasId, mdtPhys, 0, &r0, &r1, &r2);
  gGpuTel.scm_init_rc = static_cast<int64_t>(r0 ? r0 : r1);
  if (r0 != 0 || r1 != 0) {
    gpuLog("[r11-gpu] zap INIT_IMAGE fail (%lld,%llu)\n",
           static_cast<long long>(r0), static_cast<unsigned long long>(r1));
    return;
  }

  qcomScmCall64(0x42000202u, 0x03u, kGpuPasId, zapPhys, kZapMemSize, &r0, &r1, &r2);
  gGpuTel.scm_mem_rc = static_cast<int64_t>(r0 ? r0 : r1);
  if (r0 != 0 || r1 != 0) {
    gpuLog("[r11-gpu] zap MEM_SETUP fail (%lld,%llu)\n",
           static_cast<long long>(r0), static_cast<unsigned long long>(r1));
    return;
  }

  qcomScmCall64(0x42000205u, 0x01u, kGpuPasId, 0, 0, &r0, &r1, &r2);
  gGpuTel.scm_auth_rc = static_cast<int64_t>(r0 ? r0 : r1);
  if (r0 != 0 || r1 != 0) {
    gpuLog("[r11-gpu] zap AUTH_RESET fail (%lld,%llu)\n",
           static_cast<long long>(r0), static_cast<unsigned long long>(r1));
    return;
  }

  gGpuTel.trust_before = gKgsl.rd(kRbbmSecvidTrust);
  volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(gDmaVirt + kOffFence);
  fence[2] = 0xDEAD0002u;
  fence[3] = 0xDEAD0003u;
  dcacheCleanInv(const_cast<uint32_t *>(fence), 64u);

  rbEmit(pkt7(0x66u, 1u));
  rbEmit(0x00000000u);
  rbEmit(pkt7(0x26u, 0u));
  const uint64_t fence2Iova = kGpuIovaBase + kOffFence + 8ULL;
  rbEmit(pkt7(0x3du, 4u));
  rbEmit(static_cast<uint32_t>(fence2Iova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(fence2Iova >> 32u));
  rbEmit(0x5A500001u);
  rbEmit(0x51209499u);
  rbEmit(pkt7(0x26u, 0u));
  dcacheCleanInv(gDmaVirt + kOffRing0, 32u * 1024u);
  gKgsl.wr(kCpRbWptr, gRbWptr);

  bool done = false;
  for (uint32_t i = 0; i < 2000u; ++i) {
    IODelay(100);
    dcacheCleanInv(const_cast<uint32_t *>(fence), 64u);
    if (gKgsl.rd(kCpRbRptr) == gRbWptr && fence[2] == 0x5A500001u && fence[3] == 0x51209499u) {
      done = true;
      break;
    }
  }
  gGpuTel.trust_after = gKgsl.rd(kRbbmSecvidTrust);
  if (done && gGpuTel.trust_after == 0u) {
    gGpuTel.zap_ok = 1u;
    boostGpuClk(300u);
    boostGpuClk(600u);
    mapFbWindowLocked();
    gGpuTel.hw_ready = 1u;
    __atomic_store_n(&gGpuHwReady, 1u, __ATOMIC_RELEASE);
  }
  gpuLog("[r11-gpu] zap %s trust=%08x->%08x clk=%uMHz fb=%u\n",
         (gGpuTel.zap_ok ? "PASS_NONSEC" : "FAIL_NONSEC"),
         gGpuTel.trust_before, gGpuTel.trust_after, gGpuTel.gpu_mhz, gFbMapped);
}

void emitOne2dBlit(uint64_t srcIova, uint32_t srcPitch,
                   uint64_t dstIova, uint32_t dstPitch,
                   uint32_t w, uint32_t h, uint32_t dstXOff) {
  constexpr uint32_t surfInfo = 0x30u; // RB5_R8G8B8A8_UNORM, linear, WZYX
  const uint32_t sPitchShift = srcPitch >> 6u;
  const uint32_t dPitchShift = dstPitch >> 6u;

  rbEmit(pkt7(0x6cu, 1u)); rbEmit(5u);
  rbEmit(pkt4(0x2107u, 9u));
  rbEmit(surfInfo);
  rbEmit(static_cast<uint32_t>(srcIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(srcIova >> 32u));
  rbEmit(sPitchShift);
  rbEmit(0u); rbEmit(0u); rbEmit(0u); rbEmit(0u); rbEmit(0u);
  rbEmit(pkt4(0x2181u, 1u)); rbEmit(surfInfo);

  rbEmit(pkt4(0x2110u, 9u));
  rbEmit(surfInfo);
  rbEmit(static_cast<uint32_t>(dstIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(dstIova >> 32u));
  rbEmit(dPitchShift);
  rbEmit(0u); rbEmit(0u); rbEmit(0u); rbEmit(0u); rbEmit(0u);
  rbEmit(pkt4(0x2182u, 1u)); rbEmit(surfInfo);

  rbEmit(pkt4(0x2000u, 5u));
  rbEmit(surfInfo);
  rbEmit(w | (h << 15u));
  rbEmit(static_cast<uint32_t>(srcIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(srcIova >> 32u));
  rbEmit(sPitchShift << 9u);

  rbEmit(pkt4(0x2040u, 1u)); rbEmit(surfInfo << 3u);

  rbEmit(pkt7(0x2cu, 5u));
  rbEmit(3u);
  rbEmit(0u);
  rbEmit((w - 1u) | ((h - 1u) << 16u));
  rbEmit(dstXOff);
  rbEmit((dstXOff + w - 1u) | ((h - 1u) << 16u));

  rbEmit(pkt7(0x6cu, 1u)); rbEmit(8u);
}

void runStageBlitProof() {
  if (!gKgsl.base || !gDmaVirt || gGpuTel.stage < 9u) {
    gpuLog("[r11-gpu] blit need st2/zap first\n");
    return;
  }
  constexpr uint32_t kW = 64u, kH = 64u, kPitch = kW * 4u, kSurfBytes = kPitch * kH;
  uint32_t *src = reinterpret_cast<uint32_t *>(gDmaVirt + kOffBlitSrc);
  uint32_t *dst = reinterpret_cast<uint32_t *>(gDmaVirt + kOffBlitDst);
  for (uint32_t y = 0; y < kH; ++y) {
    for (uint32_t x = 0; x < kW; ++x) {
      src[y * kW + x] = 0xFF000000u | ((y * 4u) << 16u) | ((x * 4u) << 8u) | ((x ^ y) & 0xffu);
      dst[y * kW + x] = 0xDEADBEAFu;
    }
  }
  volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(gDmaVirt + kOffFence);
  fence[4] = 0xDEAD0004u; fence[5] = 0xDEAD0005u;
  fence[6] = 0xDEAD0006u; fence[7] = 0xDEAD0007u;
  dcacheCleanInv(src, kSurfBytes);
  dcacheCleanInv(dst, kSurfBytes);
  dcacheCleanInv(const_cast<uint32_t *>(fence), 64u);

  const uint32_t hbb = 1u;
  const uint32_t blitCntl = (12u << 23u) | (0u << 28u) | (1u << 31u);
  rbEmit(pkt4(0xe141u, 1u)); rbEmit(0x00000008u);
  rbEmit(pkt4(0x2100u, 1u)); rbEmit(blitCntl);
  rbEmit(pkt4(0x2180u, 1u)); rbEmit(blitCntl);
  rbEmit(pkt4(0x2184u, 1u)); rbEmit(0x00000009u);
  rbEmit(pkt4(0xe140u, 1u)); rbEmit(1u << 17u);
  rbEmit(pkt4(0x0cc6u, 1u)); rbEmit(hbb << 1u);
  rbEmit(pkt4(0x0ec2u, 1u)); rbEmit((1u << 2u) | 0x8u);
  rbEmit(pkt4(0x0f02u, 1u)); rbEmit(0x00000244u | (hbb << 7u));
  rbEmit(pkt4(0x0e06u, 1u)); rbEmit(0x00000002u);
  rbEmit(pkt4(0xe000u, 1u)); rbEmit(0x00000181u);

  emitOne2dBlit(kGpuIovaBase + kOffBlitSrc, kPitch, kGpuIovaBase + kOffBlitDst, kPitch, kW, kH, 0u);

  const uint64_t evIova = kGpuIovaBase + kOffFence + 16ULL;
  const uint64_t f3Iova = kGpuIovaBase + kOffFence + 24ULL;
  rbEmit(pkt7(0x46u, 4u)); rbEmit(0x1du);
  rbEmit(static_cast<uint32_t>(evIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(evIova >> 32u));
  rbEmit(0x2D2D0001u);

  rbEmit(pkt7(0x46u, 4u)); rbEmit(0x04u);
  rbEmit(static_cast<uint32_t>((evIova + 4ULL) & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>((evIova + 4ULL) >> 32u));
  rbEmit(0x2D2D9499u);

  rbEmit(pkt7(0x26u, 0u));
  rbEmit(pkt7(0x3du, 4u));
  rbEmit(static_cast<uint32_t>(f3Iova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(f3Iova >> 32u));
  rbEmit(0x2D2D0002u);
  rbEmit(0x51209499u);
  rbEmit(pkt7(0x26u, 0u));

  dcacheCleanInv(gDmaVirt + kOffRing0, 32u * 1024u);
  gKgsl.wr(kCpRbWptr, gRbWptr);

  uint32_t waitUs = 0u;
  bool done = false;
  for (uint32_t i = 0; i < 2000u; ++i) {
    IODelay(100);
    waitUs += 100u;
    dcacheCleanInv(const_cast<uint32_t *>(fence), 64u);
    if (gKgsl.rd(kCpRbRptr) == gRbWptr && fence[6] == 0x2D2D0002u && fence[7] == 0x51209499u) {
      done = true;
      break;
    }
  }
  dcacheCleanInv(dst, kSurfBytes);
  uint32_t matched = 0u, firstBad = 0xffffffffu;
  for (uint32_t i = 0; i < kW * kH; ++i) {
    if (dst[i] == src[i]) ++matched;
    else if (firstBad == 0xffffffffu) firstBad = i;
  }
  gGpuTel.blit_ok = (done && matched == kW * kH) ? 1u : 0u;
  gGpuTel.blit_matched = matched;
  gGpuTel.blit_first_bad = firstBad;
  gGpuTel.blit_wait_us = waitUs;
  gpuLog("[r11-gpu] blit %s %u/4096 bad=%u wait=%uus\n",
         gGpuTel.blit_ok ? "PASS_2D_BLIT" : (done ? "MISMATCH" : "TIMEOUT"),
         matched, firstBad, waitUs);
}

void gpuWorkerMain(void *, wait_result_t) {
  gGpuTel.magic = 0x31504752u;
  gGpuLock = IOLockAlloc();
  gpuLog("[r11-gpu] worker ready (idle; send 1/2/Z/E/G/O/F/V on 62099)\n");

  uint32_t cpuBoostL = 0u;
  PE_parse_boot_argn("r11-cpu-boost", &cpuBoostL, sizeof(cpuBoostL));
  if (cpuBoostL != 0u) {
    IOSleep(1000);
    applyCpuTargetL(cpuBoostL);
    // diag309 已验证 perfcl-speedbin0/1 corner=2 的 L=112 (2150MHz) 在 AMP + 并发 M/4 下完全稳定。
    if (cpuBoostL == 91u) {
      applyGoldTargetL(112u, 112u);
      gGoldBoostStep = 3u;
    }
  }

  uint32_t autoBringup = 0u;
  PE_parse_boot_argn("r11-gpu", &autoBringup, sizeof(autoBringup));
  if (autoBringup == 1u) {
    IOSleep(3000);
    IOLockLock(gGpuLock);
    runStage1PowerAndReadOnly();
    if (gGpuTel.stage == 6u && gGpuTel.err == 0u) runStage2SmmuAndFence();
    if (gGpuTel.stage == 9u && gGpuTel.err == 0u) runStageZapAndClk();
    if (gGpuTel.zap_ok != 0u) runStageBlitProof();
    IOLockUnlock(gGpuLock);
    uint32_t autoScanout = 0u;
    PE_parse_boot_argn("r11-scanout", &autoScanout, sizeof(autoScanout));
    if (autoScanout == 1u && gGpuTel.zap_ok != 0u && gGpuTel.blit_ok != 0u) {
      __atomic_store_n(&gScanoutEnabled, 1u, __ATOMIC_RELEASE);
      gGpuTel.scanout_enabled = 1u;
      gpuLog("[r11-gpu] auto HW 2D scanout -> ON\n");
    }
  }

  for (;;) {
    uint32_t cmd = __atomic_exchange_n(&gPendingCmd, 0u, __ATOMIC_ACQ_REL);
    if (cmd != 0u && gGpuLock) {
      if (cmd == 'M') {
        __atomic_store_n(&gScanoutPaused, 1u, __ATOMIC_RELEASE);
        IOSleep(20);
        if (gGpuTel.kmd_published == 0u) {
          r11_gpu_kmd_publish();
        } else {
          r11_gpu_kmd_run_selftest();
          r11_gpu_kmd_run_3d_selftest();
          r11_gpu_kmd_run_b3_selftest();
        }
        __atomic_store_n(&gScanoutPaused, 0u, __ATOMIC_RELEASE);
      } else if (cmd == '4') {
        r11_gpu_b4_mount();
      } else if (cmd == 'H' || cmd == 'h') {
        if (wayne_hid_key) {
          wayne_hid_key(3, 1);
          IOSleep(80);
          wayne_hid_key(3, 0);
          gpuLog("[r11-hid] sent synthetic Home (Menu) press/release\n");
        } else {
          gpuLog("[r11-hid] wayne_hid_key unavailable\n");
        }
      } else if (cmd == 'C') {
        readCpuClocks();
      } else if (cmd == 'O') {
        runCmdO_CpuClkProbe();
      } else if (cmd == 'F') {
        runCmdP_CpuBoostStep();
      } else if (cmd == 'V') {
        runCmdV_GoldBoostStep();
      } else {
        IOLockLock(gGpuLock);
        if (cmd == '1') {
          runStage1PowerAndReadOnly();
        } else if (cmd == '2') {
          runStage2SmmuAndFence();
        } else if (cmd == 'Z') {
          runStageZapAndClk();
        } else if (cmd == 'E' || cmd == 'B') {
          runStageBlitProof();
        } else if (cmd == 'G') {
          const uint32_t next = (__atomic_load_n(&gScanoutEnabled, __ATOMIC_RELAXED) == 0u) ? 1u : 0u;
          __atomic_store_n(&gScanoutEnabled, next, __ATOMIC_RELEASE);
          gGpuTel.scanout_enabled = next;
          gpuLog("[r11-gpu] HW 2D scanout -> %s\n", next ? "ON" : "OFF");
        }
        IOLockUnlock(gGpuLock);
      }
    }
    IOSleep(20);
  }
}

} // namespace

extern "C" void r11_gpu_start(void) {
  if (__atomic_exchange_n(&gGpuStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
  thread_t th = THREAD_NULL;
  if (kernel_thread_start(&gpuWorkerMain, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
    thread_set_thread_name(th, "r11-adreno512");
    thread_deallocate(th);
  }
}

extern "C" void r11_gpu_cmd(char ch) {
  __atomic_store_n(&gPendingCmd, static_cast<uint32_t>(static_cast<uint8_t>(ch)), __ATOMIC_RELEASE);
}

extern "C" void r11_gpu_get_telemetry(struct R11GpuTelemetry *out) {
  if (!out) return;
  memcpy(out, const_cast<const R11GpuTelemetry *>(&gGpuTel), sizeof(*out));
}

extern "C" void r11_gpu_log(const char *fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  gpuLog("%s", line);
}

extern "C" size_t r11_gpu_diag(char *out, size_t cap) {
  if (!out || cap == 0u) return 0u;
  const uint64_t cn = (&native_legacy_copy_n != nullptr) ? native_legacy_copy_n : 0ULL;
  const uint64_t cs = (&native_legacy_copy_sum != nullptr) ? native_legacy_copy_sum : 0ULL;
  const uint64_t cpuAvgUs = (cn > 0ULL) ? ((cs / cn) * 1000ULL) / 19200ULL : 0ULL;
  int n = snprintf(
      out, cap,
      "r11-gpu st=%u err=%u rdy=%u clk=%uMHz zap=%u trust=%08x->%08x cpu=%uMHz sL=%u gL=%u\n"
      "pwr cx=%08x gx=%08x 3d=%08x tmr=%08x rbbm=%08x->%08x ao_d=%llu\n"
      "smmu cr0=%08x smr=%08x->%08x s2=%08x->%08x cbar=%08x cba2r=%08x sctlr=%08x gfsr=%08x fsr=%08x far=%08llx\n"
      "cp rptr=%u->%u/%u fence=%08x,%08x wait=%uus scm(sup=%lld init=%lld mem=%lld auth=%lld)\n"
      "blit ok=%u matched=%u/4096 bad=%u wait=%uus\n"
      "kmd pub=%u ib=%u/%uus 3d=%u(%u/%u,%uus) b3=(a=%u s=%u,%uus) prop=%u plug=%u fop=%u last=%s\n"
      "b4 mnt=%u err=%d marks=%u last=0x%04x rep=%u msg=\"%s\"\n"
      "fb map=%u phys=%08llx %ux%u pitch=%u\n"
      "scanout en=%u ok=%u fb=%u last=%uus avg=%uus dc=%uus gpu=%uus copy_n=%llu copy_avg=%lluus err=%u cache=%u/%u src=%ux%u p=%u mp=%x cl=%u/%u\n"
      "---log---\n%s",
      gGpuTel.stage, gGpuTel.err, gGpuTel.hw_ready, gGpuTel.gpu_mhz, gGpuTel.zap_ok,
      gGpuTel.trust_before, gGpuTel.trust_after,
      gGpuTel.cpu_mhz, gGpuTel.silver_l, gGpuTel.gold_l,
      gGpuTel.cx_gdscr_a, gGpuTel.gx_gdscr_a, gGpuTel.gfx3d_cbcr_a, gGpuTel.rbbmtmr_cbcr_a,
      gGpuTel.rbbm_status_b, gGpuTel.rbbm_status_a,
      static_cast<unsigned long long>(gGpuTel.alwayson_t1 - gGpuTel.alwayson_t0),
      gGpuTel.smmu_cr0, gGpuTel.smmu_smr0_b, gGpuTel.smmu_smr0_a,
      gGpuTel.smmu_s2cr0_b, gGpuTel.smmu_s2cr0_a, gGpuTel.smmu_cbar0_a, gGpuTel.smmu_cba2r0_a,
      gGpuTel.smmu_cb0_sctlr_a, gGpuTel.smmu_gfsr, gGpuTel.smmu_cb0_fsr,
      static_cast<unsigned long long>(gGpuTel.smmu_cb0_far),
      gGpuTel.cp_rptr_b, gGpuTel.cp_rptr_a, gGpuTel.cp_wptr_a,
      gGpuTel.fence_w0, gGpuTel.fence_w1, gGpuTel.fence_wait_us,
      static_cast<long long>(gGpuTel.scm_pas_sup),
      static_cast<long long>(gGpuTel.scm_init_rc),
      static_cast<long long>(gGpuTel.scm_mem_rc),
      static_cast<long long>(gGpuTel.scm_auth_rc),
      gGpuTel.blit_ok, gGpuTel.blit_matched, gGpuTel.blit_first_bad, gGpuTel.blit_wait_us,
      gGpuTel.kmd_published, gGpuTel.kmd_selftest_ok, gGpuTel.kmd_selftest_us,
      gGpuTel.kmd_3d_ok, gGpuTel.kmd_3d_inside, gGpuTel.kmd_3d_outside, gGpuTel.kmd_3d_us,
      gGpuTel.b3_accel_ok, gGpuTel.b3_surf_3d_ok, gGpuTel.b3_surf_3d_us,
      gGpuTel.metal_prop_reads, gGpuTel.metal_plugin_reads, gGpuTel.metal_foreign_opens,
      gGpuTel.metal_last_reader[0] ? const_cast<const char *>(gGpuTel.metal_last_reader) : "-",
      gGpuTel.b4_mounted, gGpuTel.b4_mount_err, gGpuTel.b4_marks, gGpuTel.b4_last_mark,
      gGpuTel.b4_reports, gGpuTel.b4_report[0] ? const_cast<const char *>(gGpuTel.b4_report) : "-",
      gGpuTel.fb_mapped, static_cast<unsigned long long>(gGpuTel.fb_phys),
      gGpuTel.fb_w, gGpuTel.fb_h, gGpuTel.fb_pitch,
      gGpuTel.scanout_enabled, gGpuTel.scanout_frames, gGpuTel.scanout_fallbacks,
      gGpuTel.scanout_last_us, gGpuTel.scanout_avg_us,
      gGpuTel.scanout_dcache_us, gGpuTel.scanout_gpu_us,
      static_cast<unsigned long long>(cn), static_cast<unsigned long long>(cpuAvgUs),
      gGpuTel.scanout_last_err,
      gGpuTel.scanout_cache_hits, gGpuTel.scanout_cache_misses,
      gGpuTel.last_src_w, gGpuTel.last_src_h, gGpuTel.last_src_pitch,
      gLastScanoutMpidr,
      gScanoutSilverCnt, gScanoutGoldCnt,
      gGpuLog);
  if (n < 0) return 0u;
  return (static_cast<size_t>(n) < cap) ? static_cast<size_t>(n) : (cap - 1u);
}

extern "C" void r11_gpu_scanout_init(uint64_t fbPhys, uint32_t width, uint32_t height, uint32_t rowBytes) {
  if (!gGpuLock) gGpuLock = IOLockAlloc();
  IOLockLock(gGpuLock);
  gFbPhys = fbPhys;
  gFbWidth = width;
  gFbHeight = height;
  gFbRowBytes = rowBytes;
  gGpuTel.fb_phys = fbPhys;
  gGpuTel.fb_w = width;
  gGpuTel.fb_h = height;
  gGpuTel.fb_pitch = rowBytes;
  if (gPtVirt && gSmmu.base) mapFbWindowLocked();
  IOLockUnlock(gGpuLock);
}

extern "C" int r11_gpu_scanout_frame(void *memDescVoid, uint64_t offset, const void *srcVirt,
                                     uint32_t srcPitch, uint32_t width, uint32_t height, uint32_t pixelFormat) {
  gGpuTel.last_src_w = width;
  gGpuTel.last_src_h = height;
  gGpuTel.last_src_pitch = srcPitch;
  auto logFallback = [&](uint32_t errCode) -> int {
    gGpuTel.scanout_fallbacks = gGpuTel.scanout_fallbacks + 1u;
    gGpuTel.scanout_last_err = errCode;
    return 0;
  };

  if (__atomic_load_n(&gGpuHwReady, __ATOMIC_ACQUIRE) == 0u ||
      __atomic_load_n(&gScanoutEnabled, __ATOMIC_RELAXED) == 0u ||
      __atomic_load_n(&gScanoutPaused, __ATOMIC_ACQUIRE) != 0u) {
    return 0;
  }
  IOMemoryDescriptor *memDesc = reinterpret_cast<IOMemoryDescriptor *>(memDescVoid);
  if (!memDesc || !srcVirt || !gGpuLock || !gPtVirt || !gDmaVirt) return logFallback(1u);

  constexpr uint32_t kFmtBGRA = 0x42475241u; // 'BGRA'
  if (pixelFormat != kFmtBGRA) return logFallback(2u);
  if (width == 0u || height == 0u || width > gFbWidth || height > gFbHeight || srcPitch < width * 4u) {
    return logFallback(3u);
  }

  bool twoPassInterleaved = false;
  uint32_t effW = width, effH = height, effSrcPitch = srcPitch, effDstPitch = gFbRowBytes;
  if ((srcPitch & 63u) == 0u && (gFbRowBytes & 63u) == 0u) {
    // 64B 对齐直通单次 blit
  } else if (srcPitch == gFbRowBytes && (srcPitch & 31u) == 0u && (height & 1u) == 0u && width * 2u <= 16383u) {
    effW = width * 2u; effH = height / 2u; effSrcPitch = srcPitch * 2u; effDstPitch = gFbRowBytes * 2u;
  } else if ((srcPitch & 63u) == 0u && (gFbRowBytes & 31u) == 0u && (height & 1u) == 0u) {
    // 奇偶交错双遍 blit（处理 R11 srcPitch=4288 -> fbPitch=4320）
    twoPassInterleaved = true;
    effW = width; effH = height / 2u; effSrcPitch = srcPitch * 2u; effDstPitch = gFbRowBytes * 2u;
  } else {
    return logFallback(4u);
  }

  const uint64_t totalBytes = static_cast<uint64_t>(srcPitch) * height;
  const uint64_t subPageOff = offset & 0xFFFULL;
  if (totalBytes == 0ULL || subPageOff + totalBytes > kMaxWindowBytes || (subPageOff & 63ULL) != 0ULL) {
    return logFallback(5u);
  }

  IOLockLock(gGpuLock);
  if (__atomic_load_n(&gScanoutPaused, __ATOMIC_ACQUIRE) != 0u) {
    IOLockUnlock(gGpuLock);
    return 0;
  }
  if (__atomic_load_n(&gKmdNextFence, __ATOMIC_ACQUIRE) > r11_gpu_read_completed_fence()) {
    IOLockUnlock(gGpuLock);
    return 0;
  }
  if (!gFbMapped) {
    mapFbWindowLocked();
    if (!gFbMapped) { IOLockUnlock(gGpuLock); return logFallback(6u); }
  }

  uint64_t t0Ns = 0, t1Ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &t0Ns);

  const uint64_t pageBaseOff = offset & ~0xFFFULL;
  const uint32_t numPages = static_cast<uint32_t>((subPageOff + totalBytes + 0xFFFULL) >> 12u);
  if (numPages > 4096u) { IOLockUnlock(gGpuLock); return logFallback(7u); }

  IOByteCount segLen = 0;
  const uint64_t firstP = static_cast<uint64_t>(memDesc->getPhysicalSegment(static_cast<IOByteCount>(pageBaseOff), &segLen)) & ~0xFFFULL;
  const uint64_t midP   = static_cast<uint64_t>(memDesc->getPhysicalSegment(static_cast<IOByteCount>(pageBaseOff + static_cast<uint64_t>(numPages / 2u) * 4096ULL), &segLen)) & ~0xFFFULL;
  const uint64_t lastP  = static_cast<uint64_t>(memDesc->getPhysicalSegment(static_cast<IOByteCount>(pageBaseOff + static_cast<uint64_t>(numPages - 1u) * 4096ULL), &segLen)) & ~0xFFFULL;

  const uint32_t seq = ++gScanoutSeq;
  int hitSlot = -1;
  for (uint32_t s = 0; s < kScanoutSlots; ++s) {
    if (gScanoutCache[s].numPages == numPages &&
        gScanoutCache[s].firstPhys == firstP &&
        gScanoutCache[s].midPhys   == midP &&
        gScanoutCache[s].lastPhys  == lastP) {
      hitSlot = static_cast<int>(s);
      break;
    }
  }

  uint32_t useSlot = 0u;
  if (hitSlot >= 0) {
    useSlot = static_cast<uint32_t>(hitSlot);
    gScanoutCache[useSlot].lastUsedSeq = seq;
    gGpuTel.scanout_cache_hits = gGpuTel.scanout_cache_hits + 1u;
  } else {
    uint32_t lruSlot = 0u, minSeq = 0xffffffffu;
    for (uint32_t s = 0; s < kScanoutSlots; ++s) {
      if (gScanoutCache[s].numPages == 0u) { lruSlot = s; break; }
      if (gScanoutCache[s].lastUsedSeq < minSeq) { minSeq = gScanoutCache[s].lastUsedSeq; lruSlot = s; }
    }
    useSlot = lruSlot;
    uint64_t *l3Src = gPtVirt + (11u + useSlot * 8u) * 512u;
    uint32_t pIdx = 0u;
    while (pIdx < numPages) {
      IOByteCount sLen = 0;
      const uint64_t pAddr = static_cast<uint64_t>(
          memDesc->getPhysicalSegment(static_cast<IOByteCount>(pageBaseOff + static_cast<uint64_t>(pIdx) * 4096ULL), &sLen));
      if (pAddr == 0ULL || sLen == 0u) {
        gScanoutCache[useSlot].numPages = 0u;
        IOLockUnlock(gGpuLock);
        return logFallback(8u);
      }
      uint64_t curP = pAddr & ~0xFFFULL;
      uint32_t segPages = static_cast<uint32_t>((sLen + (pAddr & 0xFFFULL) + 0xFFFULL) >> 12u);
      if (segPages == 0u) segPages = 1u;
      for (uint32_t k = 0; k < segPages && pIdx < numPages; ++k) {
        l3Src[pIdx++] = curP | kLeafAttr;
        curP += 4096ULL;
      }
    }
    dcacheClean(l3Src, static_cast<size_t>(numPages) * sizeof(uint64_t));
    smmuCb0TlbInvalidate();
    gScanoutCache[useSlot].firstPhys   = firstP;
    gScanoutCache[useSlot].midPhys     = midP;
    gScanoutCache[useSlot].lastPhys    = lastP;
    gScanoutCache[useSlot].numPages    = numPages;
    gScanoutCache[useSlot].lastUsedSeq = seq;
    gGpuTel.scanout_cache_misses = gGpuTel.scanout_cache_misses + 1u;
  }

  uint64_t tDc0 = 0, tDc1 = 0, tG0 = 0, mp = 0;
  __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
  gLastScanoutMpidr = static_cast<uint32_t>(mp & 0xffffULL);
  if ((mp & 0xff00ULL) != 0ULL) {
    __atomic_fetch_add(&gScanoutGoldCnt, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&gScanoutSilverCnt, 1u, __ATOMIC_RELAXED);
  }
  absolutetime_to_nanoseconds(mach_absolute_time(), &tDc0);
  dcacheClean(srcVirt, static_cast<size_t>(totalBytes));
  absolutetime_to_nanoseconds(mach_absolute_time(), &tDc1);
  tG0 = tDc1;

  const uint64_t srcIova = kGpuSrcIovaBase + static_cast<uint64_t>(useSlot) * 0x01000000ULL + subPageOff;
  const uint64_t dstIova = kGpuFbIovaBase + (gFbPhys & 0xFFFULL);
  // 独占 cache line 1 (+64..+127)，与 st1/st2/blit (+0..+63) 和 KMD 3D (+128..+191) 彻底隔离。
  const uint64_t evIova  = kGpuIovaBase + kOffFence + 64ULL;
  const uint64_t fnIova  = kGpuIovaBase + kOffFence + 72ULL;

  volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(gDmaVirt + kOffFence);
  fence[18] = 0u; fence[19] = 0u;
  dcacheCleanInv(const_cast<uint32_t *>(fence + 16), 64u);

  const uint32_t wStart = gRbWptr;
  const uint32_t hbb = 1u;
  const uint32_t blitCntl = (12u << 23u) | (0u << 28u) | (1u << 31u);
  rbEmit(pkt4(0xe141u, 1u)); rbEmit(0x00000008u);
  rbEmit(pkt4(0x2100u, 1u)); rbEmit(blitCntl);
  rbEmit(pkt4(0x2180u, 1u)); rbEmit(blitCntl);
  rbEmit(pkt4(0x2184u, 1u)); rbEmit(0x00000009u);
  rbEmit(pkt4(0xe140u, 1u)); rbEmit(1u << 17u);
  rbEmit(pkt4(0x0cc6u, 1u)); rbEmit(hbb << 1u);
  rbEmit(pkt4(0x0ec2u, 1u)); rbEmit((1u << 2u) | 0x8u);
  rbEmit(pkt4(0x0f02u, 1u)); rbEmit(0x00000244u | (hbb << 7u));
  rbEmit(pkt4(0x0e06u, 1u)); rbEmit(0x00000002u);
  rbEmit(pkt4(0xe000u, 1u)); rbEmit(0x00000181u);

  if (!twoPassInterleaved) {
    emitOne2dBlit(srcIova, effSrcPitch, dstIova, effDstPitch, effW, effH, 0u);
  } else {
    emitOne2dBlit(srcIova, effSrcPitch, dstIova, effDstPitch, effW, effH, 0u);
    const uint64_t oddSrc = srcIova + srcPitch;
    const uint64_t oddDst = dstIova + (gFbRowBytes & ~63u);
    const uint32_t oddX   = (gFbRowBytes & 63u) >> 2u;
    emitOne2dBlit(oddSrc, effSrcPitch, oddDst, effDstPitch, effW, effH, oddX);
  }

  rbEmit(pkt7(0x46u, 4u)); rbEmit(0x1du);
  rbEmit(static_cast<uint32_t>(evIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(evIova >> 32u));
  rbEmit(seq);

  rbEmit(pkt7(0x46u, 4u)); rbEmit(0x04u);
  rbEmit(static_cast<uint32_t>((evIova + 4ULL) & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>((evIova + 4ULL) >> 32u));
  rbEmit(seq);

  rbEmit(pkt7(0x26u, 0u));
  rbEmit(pkt7(0x3du, 4u));
  rbEmit(static_cast<uint32_t>(fnIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(fnIova >> 32u));
  rbEmit(0x5CA00000u | (seq & 0xffffu));
  rbEmit(seq);
  rbEmit(pkt7(0x26u, 0u));

  uint32_t *rbBase = reinterpret_cast<uint32_t *>(gDmaVirt + kOffRing0);
  if (gRbWptr > wStart) {
    dcacheClean(rbBase + wStart, (gRbWptr - wStart) * sizeof(uint32_t));
  } else {
    dcacheClean(rbBase + wStart, (8192u - wStart) * sizeof(uint32_t));
    if (gRbWptr > 0u) dcacheClean(rbBase, gRbWptr * sizeof(uint32_t));
  }
  gKgsl.wr(kCpRbWptr, gRbWptr);

  bool done = false;
  for (uint32_t i = 0; i < 6000u; ++i) {
    IODelay(5);
    if (gKgsl.rd(kCpRbRptr) == gRbWptr) {
      dcacheCleanInv(const_cast<uint32_t *>(fence + 16), 64u);
      if (fence[19] == seq) { done = true; break; }
    }
  }

  absolutetime_to_nanoseconds(mach_absolute_time(), &t1Ns);
  const uint32_t dtUs = (t1Ns > t0Ns) ? static_cast<uint32_t>((t1Ns - t0Ns) / 1000ULL) : 0u;
  gGpuTel.scanout_dcache_us = (tDc1 > tDc0) ? static_cast<uint32_t>((tDc1 - tDc0) / 1000ULL) : 0u;
  gGpuTel.scanout_gpu_us    = (t1Ns > tG0)  ? static_cast<uint32_t>((t1Ns - tG0) / 1000ULL) : 0u;
  if (done) {
    gGpuTel.scanout_frames = gGpuTel.scanout_frames + 1u;
    gGpuTel.scanout_last_us = dtUs;
    gScanoutTotalUs += dtUs;
    gGpuTel.scanout_avg_us = static_cast<uint32_t>(gScanoutTotalUs / gGpuTel.scanout_frames);
    gGpuTel.scanout_last_err = 0u;
  } else {
    __atomic_store_n(&gScanoutEnabled, 0u, __ATOMIC_RELEASE);
    gGpuTel.scanout_enabled = 0u;
    gGpuTel.scanout_fallbacks = gGpuTel.scanout_fallbacks + 1u;
    gGpuTel.scanout_last_err = 99u;
    gpuLog("[r11-gpu] scanout TIMEOUT seq=%u rptr=%u/%u fsr=%08x far=%08llx\n",
           seq, gKgsl.rd(kCpRbRptr), gRbWptr, gSmmu.rd(kSmmuCb0Base + kCbFsr),
           static_cast<unsigned long long>(
               (static_cast<uint64_t>(gSmmu.rd(kSmmuCb0Base + kCbFarHi)) << 32u) |
               gSmmu.rd(kSmmuCb0Base + kCbFarLo)));
  }
  IOLockUnlock(gGpuLock);
  return done ? 1 : 0;
}

extern "C" int r11_gpu_vm_map_desc(uint64_t iova, void *memDescVoid, uint64_t offset,
                                     uint64_t bytes, uint32_t writable) {
  if (__atomic_load_n(&gGpuHwReady, __ATOMIC_ACQUIRE) == 0u || !gGpuLock || !gPtVirt || !memDescVoid) return -1;
  if ((iova & 0xFFFULL) != 0ULL || (offset & 0xFFFULL) != 0ULL || bytes == 0ULL || (bytes & 0xFFFULL) != 0ULL) return -2;
  // Client VA window: [0x10000000 .. 0x13fffffff] (4.75 GiB, strictly above kernel 256 MiB window)
  constexpr uint64_t kClientMinIova = 0x10000000ULL;
  constexpr uint64_t kClientMaxIova = static_cast<uint64_t>(kDynL1Count) * 0x40000000ULL;
  if (iova < kClientMinIova || iova + bytes > kClientMaxIova || iova + bytes < iova) return -3;

  IOMemoryDescriptor *memDesc = reinterpret_cast<IOMemoryDescriptor *>(memDescVoid);
  const uint64_t pteAttr = writable
      ? kLeafAttr
      : ((1ULL << 10u) | (2ULL << 8u) | (3ULL << 6u) | (1ULL << 5u) | 0x3ULL); // AP_RO (3<<6)

  IOLockLock(gGpuLock);
  const uint32_t totalPages = static_cast<uint32_t>(bytes >> 12u);
  uint32_t pIdx = 0u;
  int rc = 0;
  while (pIdx < totalPages) {
    IOByteCount sLen = 0;
    const uint64_t pAddr = static_cast<uint64_t>(
        memDesc->getPhysicalSegment(static_cast<IOByteCount>(offset + static_cast<uint64_t>(pIdx) * 4096ULL), &sLen));
    if (pAddr == 0ULL || sLen == 0u) { rc = -4; break; }
    uint64_t curP = pAddr & ~0xFFFULL;
    uint32_t segPages = static_cast<uint32_t>((sLen + (pAddr & 0xFFFULL) + 0xFFFULL) >> 12u);
    if (segPages == 0u) segPages = 1u;

    for (uint32_t k = 0; k < segPages && pIdx < totalPages; ++k) {
      const uint64_t va = iova + static_cast<uint64_t>(pIdx) * 4096ULL;
      const uint32_t i1 = static_cast<uint32_t>((va >> 30u) & 0x1ffu);
      const uint32_t i2 = static_cast<uint32_t>((va >> 21u) & 0x1ffu);
      const uint32_t i3 = static_cast<uint32_t>((va >> 12u) & 0x1ffu);

      if (!gDynL2Virt[i1]) {
        if (!allocPtPage(&gDynL2Virt[i1], &gDynL2Phys[i1])) { rc = -5; break; }
        gPtVirt[i1] = gDynL2Phys[i1] | 0x3ULL;
        dcacheClean(&gPtVirt[i1], sizeof(uint64_t));
      }
      if (!gDynL3Virt[i1][i2]) {
        if (!allocPtPage(&gDynL3Virt[i1][i2], &gDynL3Phys[i1][i2])) { rc = -6; break; }
        gDynL2Virt[i1][i2] = gDynL3Phys[i1][i2] | 0x3ULL;
        dcacheClean(&gDynL2Virt[i1][i2], sizeof(uint64_t));
      }
      gDynL3Virt[i1][i2][i3] = curP | pteAttr;
      curP += 4096ULL;
      ++pIdx;
    }
    if (rc != 0) break;
  }

  // Clean touched L3 pages and invalidate CB0 TLB
  if (rc == 0) {
    uint64_t va = iova;
    const uint64_t vaEnd = iova + bytes;
    while (va < vaEnd) {
      const uint32_t i1 = static_cast<uint32_t>((va >> 30u) & 0x1ffu);
      const uint32_t i2 = static_cast<uint32_t>((va >> 21u) & 0x1ffu);
      if (gDynL3Virt[i1][i2]) dcacheClean(gDynL3Virt[i1][i2], 4096u);
      va = (va & ~0x1FFFFFULL) + 0x200000ULL;
    }
    smmuCb0TlbInvalidate();
  }
  IOLockUnlock(gGpuLock);
  return rc;
}

extern "C" int r11_gpu_vm_unmap(uint64_t iova, uint64_t bytes) {
  if (__atomic_load_n(&gGpuHwReady, __ATOMIC_ACQUIRE) == 0u || !gGpuLock || !gPtVirt) return -1;
  if ((iova & 0xFFFULL) != 0ULL || bytes == 0ULL || (bytes & 0xFFFULL) != 0ULL) return -2;
  constexpr uint64_t kClientMinIova = 0x10000000ULL;
  constexpr uint64_t kClientMaxIova = static_cast<uint64_t>(kDynL1Count) * 0x40000000ULL;
  if (iova < kClientMinIova || iova + bytes > kClientMaxIova || iova + bytes < iova) return -3;

  IOLockLock(gGpuLock);
  const uint32_t totalPages = static_cast<uint32_t>(bytes >> 12u);
  for (uint32_t p = 0; p < totalPages; ++p) {
    const uint64_t va = iova + static_cast<uint64_t>(p) * 4096ULL;
    const uint32_t i1 = static_cast<uint32_t>((va >> 30u) & 0x1ffu);
    const uint32_t i2 = static_cast<uint32_t>((va >> 21u) & 0x1ffu);
    const uint32_t i3 = static_cast<uint32_t>((va >> 12u) & 0x1ffu);
    if (gDynL3Virt[i1][i2]) gDynL3Virt[i1][i2][i3] = 0ULL;
  }
  uint64_t va = iova;
  const uint64_t vaEnd = iova + bytes;
  while (va < vaEnd) {
    const uint32_t i1 = static_cast<uint32_t>((va >> 30u) & 0x1ffu);
    const uint32_t i2 = static_cast<uint32_t>((va >> 21u) & 0x1ffu);
    if (gDynL3Virt[i1][i2]) dcacheClean(gDynL3Virt[i1][i2], 4096u);
    va = (va & ~0x1FFFFFULL) + 0x200000ULL;
  }
  smmuCb0TlbInvalidate();
  IOLockUnlock(gGpuLock);
  return 0;
}

extern "C" uint64_t r11_gpu_read_completed_fence(void) {
  if (!gDmaVirt) return 0ULL;
  volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(gDmaVirt + kOffFence);
  // 独占 cache line 2 (+128..+191)，避免与 scanout 并发 dcacheCleanInv 互踩。
  dcacheCleanInv(const_cast<uint32_t *>(fence + 32), 64u);
  const uint64_t hw = (static_cast<uint64_t>(fence[33]) << 32u) | fence[32];
  uint64_t cur = __atomic_load_n(&gKmdCompletedFence, __ATOMIC_RELAXED);
  if (hw > cur) {
    __atomic_store_n(&gKmdCompletedFence, hw, __ATOMIC_RELEASE);
    cur = hw;
  }
  return cur;
}

extern "C" int r11_gpu_submit_ibs(const uint64_t *iovas, const uint32_t *dwords,
                                    uint32_t count, uint64_t *outFence) {
  if (__atomic_load_n(&gGpuHwReady, __ATOMIC_ACQUIRE) == 0u || !gGpuLock || !gDmaVirt) return -1;
  if (!iovas || !dwords || count == 0u || count > 128u || !outFence) return -2;

  IOLockLock(gGpuLock);
  const uint64_t nextFence = __atomic_add_fetch(&gKmdNextFence, 1ULL, __ATOMIC_ACQ_REL);
  const uint32_t wStart = gRbWptr;

  // Allow preemption/yield in IB and dispatch all indirect buffers via CP_INDIRECT_BUFFER_PFE (0x3f)
  rbEmit(pkt7(0x1cu, 1u)); rbEmit(0x00000002u); // CP_YIELD_ENABLE
  for (uint32_t i = 0; i < count; ++i) {
    if (dwords[i] == 0u) continue;
    rbEmit(pkt7(0x3fu, 3u)); // CP_INDIRECT_BUFFER_PFE (A5xx)
    rbEmit(static_cast<uint32_t>(iovas[i] & 0xffffffffULL));
    rbEmit(static_cast<uint32_t>(iovas[i] >> 32u));
    rbEmit(dwords[i]);
  }
  // Reset render mode to NULL and turn off IB-level yield (matching Linux a5xx_gpu.c)
  rbEmit(pkt7(0x6cu, 5u));
  rbEmit(0u); rbEmit(0u); rbEmit(0u); rbEmit(0u); rbEmit(0u);
  rbEmit(pkt7(0x1cu, 1u)); rbEmit(0x00000001u);

  // Flush CCU + UCHE caches and write 64-bit monotonic completion fence to fence[32..33] (cache line 2)
  const uint64_t fnIova = kGpuIovaBase + kOffFence + 128ULL;
  const uint64_t evIova = kGpuIovaBase + kOffFence + 136ULL;
  rbEmit(pkt7(0x46u, 4u)); // PC_CCU_FLUSH_COLOR_TS
  rbEmit(0x1du);
  rbEmit(static_cast<uint32_t>(evIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(evIova >> 32u));
  rbEmit(static_cast<uint32_t>(nextFence & 0xffffffffULL));

  rbEmit(pkt7(0x46u, 4u)); // CACHE_FLUSH_TS
  rbEmit(0x04u);
  rbEmit(static_cast<uint32_t>((evIova + 4ULL) & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>((evIova + 4ULL) >> 32u));
  rbEmit(static_cast<uint32_t>(nextFence & 0xffffffffULL));

  rbEmit(pkt7(0x26u, 0u)); // CP_WAIT_FOR_IDLE
  rbEmit(pkt7(0x3du, 4u)); // CP_MEM_WRITE 64-bit fence
  rbEmit(static_cast<uint32_t>(fnIova & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(fnIova >> 32u));
  rbEmit(static_cast<uint32_t>(nextFence & 0xffffffffULL));
  rbEmit(static_cast<uint32_t>(nextFence >> 32u));
  rbEmit(pkt7(0x26u, 0u)); // CP_WAIT_FOR_IDLE

  uint32_t *rbBase = reinterpret_cast<uint32_t *>(gDmaVirt + kOffRing0);
  if (gRbWptr > wStart) {
    dcacheClean(rbBase + wStart, (gRbWptr - wStart) * sizeof(uint32_t));
  } else {
    dcacheClean(rbBase + wStart, (8192u - wStart) * sizeof(uint32_t));
    if (gRbWptr > 0u) dcacheClean(rbBase, gRbWptr * sizeof(uint32_t));
  }
  gKgsl.wr(kCpRbWptr, gRbWptr);
  IOLockUnlock(gGpuLock);

  *outFence = nextFence;
  return 0;
}

extern "C" int r11_gpu_wait_fence(uint64_t fence, uint64_t timeoutNs) {
  if (fence == 0ULL) return 0;
  if (r11_gpu_read_completed_fence() >= fence) return 0;
  if (timeoutNs == 0ULL) return -1;

  uint64_t t0 = 0, now = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &t0);
  const uint64_t deadline = t0 + timeoutNs;
  for (;;) {
    IODelay(20);
    if (r11_gpu_read_completed_fence() >= fence) return 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    if (now >= deadline) {
      __atomic_store_n(&gScanoutEnabled, 0u, __ATOMIC_RELEASE);
      gGpuTel.scanout_enabled = 0u;
      return -1;
    }
  }
}

extern "C" uint64_t r11_gpu_read_alwayson(void) {
  if (!gKgsl.base) return 0ULL;
  const uint32_t hi1 = gKgsl.rd(kRbbmAlwaysOnHi);
  const uint32_t lo  = gKgsl.rd(kRbbmAlwaysOnLo);
  const uint32_t hi2 = gKgsl.rd(kRbbmAlwaysOnHi);
  if (hi1 != hi2) {
    return (static_cast<uint64_t>(hi2) << 32u) | gKgsl.rd(kRbbmAlwaysOnLo);
  }
  return (static_cast<uint64_t>(hi1) << 32u) | lo;
}

extern "C" void r11_gpu_note_kmd_stats(uint32_t published, uint32_t selftestOk, uint32_t selftestUs,
                                         uint32_t opens, uint32_t submits, uint32_t bosLive, uint64_t lastFence) {
  gGpuTel.kmd_published   = published;
  gGpuTel.kmd_selftest_ok = selftestOk;
  gGpuTel.kmd_selftest_us = selftestUs;
  gGpuTel.kmd_opens       = opens;
  gGpuTel.kmd_submits     = submits;
  gGpuTel.kmd_bos_live    = bosLive;
  gGpuTel.kmd_last_fence  = lastFence;
}

extern "C" void r11_gpu_note_3d_stats(uint32_t ok, uint32_t inside, uint32_t outside, uint32_t us) {
  gGpuTel.kmd_3d_ok      = ok;
  gGpuTel.kmd_3d_inside  = inside;
  gGpuTel.kmd_3d_outside = outside;
  gGpuTel.kmd_3d_us      = us;
}

extern "C" void r11_gpu_note_b3_stats(uint32_t accelOk, uint32_t surf3dOk, uint32_t surf3dUs,
                                        uint32_t propReads, uint32_t pluginReads, uint32_t foreignOpens,
                                        const char *lastReader) {
  gGpuTel.b3_accel_ok         = accelOk;
  gGpuTel.b3_surf_3d_ok       = surf3dOk;
  gGpuTel.b3_surf_3d_us       = surf3dUs;
  gGpuTel.metal_prop_reads    = propReads;
  gGpuTel.metal_plugin_reads  = pluginReads;
  gGpuTel.metal_foreign_opens = foreignOpens;
  if (lastReader) {
    for (uint32_t i = 0; i < 15u; ++i) {
      const char c = lastReader[i];
      gGpuTel.metal_last_reader[i] = c;
      if (c == '\0') break;
    }
    gGpuTel.metal_last_reader[15] = '\0';
  }
}

extern "C" void r11_gpu_note_b4_stats(uint32_t mounted, int32_t mountErr, uint32_t marks,
                                        uint32_t lastMark, uint32_t reports, const char *report) {
  gGpuTel.b4_mounted   = mounted;
  gGpuTel.b4_mount_err = mountErr;
  gGpuTel.b4_marks     = marks;
  gGpuTel.b4_last_mark = lastMark;
  gGpuTel.b4_reports   = reports;
  if (report) {
    for (uint32_t i = 0; i < 63u; ++i) {
      const char c = report[i];
      gGpuTel.b4_report[i] = c;
      if (c == '\0') break;
    }
    gGpuTel.b4_report[63] = '\0';
  }
}

extern "C" void r11_gpu_dump_hang_state(char *buf, uint32_t len) {
  if (!buf || len == 0u) return;
  if (!gKgsl.base || !gSmmu.base) {
    snprintf(buf, len, "unmapped");
    return;
  }
  const uint32_t rbbm = gKgsl.rd(kRbbmStatus);
  const uint32_t rint = gKgsl.rd(kRbbmInt0Status);
  const uint32_t rptr = gKgsl.rd(kCpRbRptr);
  const uint32_t ib1b = gKgsl.rd(R(0x0b1fu));
  const uint32_t ib1s = gKgsl.rd(R(0x0b21u));
  const uint32_t gfsr = gSmmu.rd(kSmmuGfsr);
  const uint32_t fsr  = gSmmu.rd(kSmmuCb0Base + kCbFsr);
  const uint64_t far  = (static_cast<uint64_t>(gSmmu.rd(kSmmuCb0Base + kCbFarHi)) << 32u) |
                        gSmmu.rd(kSmmuCb0Base + kCbFarLo);
  snprintf(buf, len, "rbbm=%08x int=%08x rptr=%u/%u ib1=%08x/%u gfsr=%08x fsr=%08x far=%08llx",
           rbbm, rint, rptr, gRbWptr, ib1b, ib1s, gfsr, fsr,
           static_cast<unsigned long long>(far));
}
