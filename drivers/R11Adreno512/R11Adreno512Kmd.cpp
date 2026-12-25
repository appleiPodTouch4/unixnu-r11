/*
 * WayneAdreno512Kmd.cpp — Native Adreno 512 Kernel-Mode Driver (KMD) for Xiaomi Mi 6X (wayne / SDM660)
 *
 * Exposes NativeAdrenoABI v2 over IOKit:
 *   - Service:    NativeAdrenoGpu (IOService, attached to IOPlatformExpert)
 *   - UserClient: AGXDeviceUserClient (IOUserClient, open type 0x4147, direct + 'NTNL' tunnel)
 *   - Hardware:   Backed by live Adreno 512 SMMU CB0 dynamic 39-bit VM + Ring0 CP_INDIRECT_BUFFER_PFE (0x3f)
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <string.h>

#include "R11Adreno512.h"
#include <stdarg.h>
#include "NativeAdrenoABI.h"
#include "R11MetalPluginBlob.h"

extern "C" void proc_selfname(char *, int);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" int  r11_vfs_path_writable(const char *path);
extern "C" int  r11_vfs_mkdir(const char *path, uint32_t mode);
extern "C" int  r11_vfs_write_file(const char *path, const void *data, size_t size, uint32_t mode);
extern "C" int  r11_vfs_mount_bindfs(const char *src, const char *dst);
extern "C" int  r11_vfs_path_exists(const char *path);

namespace {

enum : uint32_t {
  kPluginOpenType   = 0x4147u, // 'AG'
  kHandoffOpenType  = 0x4148u, // 'AH'
  kTunnelMagic      = 0x4e544e4cu, // 'NTNL'
  kMaxClients       = 8u,
  kMaxBosPerClient  = 512u,
  kChipIdA512       = 0x05010200u, // Adreno 512 (5.1.2.0)
  kGmemBytesA512    = 0x40000u,    // 256 KiB GMEM
  kHighestBankBit   = 14u,         // HBB=14 (hbb_reg = 1)
  kInputBits        = 39u,
  kOutputBits       = 36u,
};

constexpr uint64_t kGmemBaseA512 = 0x00100000ULL;
constexpr uint64_t kMaxBoBytes   = (1ULL << NativeAdrenoAbiMaxBoBytesShift);

struct ClientWindow {
  uint64_t start;
  uint64_t size;
};

// Partition client VA space inside [0x10000000 .. 0x13fffffff] (4.75 GiB available)
// Slot 0 (render server / kernel): 1 GiB; Slots 1..7: 256 MiB each (total 2.75 GiB)
static const ClientWindow kClientWindows[kMaxClients] = {
    {0x10000000ULL, 0x40000000ULL},
    {0x50000000ULL, 0x10000000ULL},
    {0x60000000ULL, 0x10000000ULL},
    {0x70000000ULL, 0x10000000ULL},
    {0x80000000ULL, 0x10000000ULL},
    {0x90000000ULL, 0x10000000ULL},
    {0xA0000000ULL, 0x10000000ULL},
    {0xB0000000ULL, 0x10000000ULL},
};

static inline void kmdDcacheCleanInv(const void *ptr, size_t len) {
  uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
  uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
  __asm__ volatile("dsb ishst" ::: "memory");
  for (; p < end; p += 64u) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void kmdUsbPrint(const char *s) {
  if (!s) return;
  if (s[0] == '\r' && s[1] == '\n') s += 2;
  r11_gpu_log("%s", s);
}

static inline uint32_t kmdPm4Parity(uint32_t val) {
  return (0x9669u >> (0xfu & (val ^ (val >> 4u) ^ (val >> 8u) ^ (val >> 12u) ^
                              (val >> 16u) ^ (val >> 20u) ^ (val >> 24u) ^ (val >> 28u)))) & 1u;
}

static inline uint32_t kmdPkt4(uint32_t regDw, uint16_t cnt) {
  return (4u << 28u) |
         (static_cast<uint32_t>(cnt) & 0x7fu) |
         (kmdPm4Parity(cnt) << 7u) |
         ((regDw & 0x3ffffu) << 8u) |
         (kmdPm4Parity(regDw) << 27u);
}

static inline uint32_t kmdPkt7(uint8_t opcode, uint16_t cnt) {
  return (7u << 28u) |
         (static_cast<uint32_t>(cnt) & 0x7fffu) |
         (kmdPm4Parity(cnt) << 15u) |
         ((static_cast<uint32_t>(opcode) & 0x7fu) << 16u) |
         (kmdPm4Parity(opcode) << 23u);
}

// Adreno A5xx ir3 ISA 64-bit instruction encoders (verified against Mesa isa/ir3-cat0.xml & ir3-cat1.xml)
static constexpr uint64_t ir3Nop() {
  return 0ULL;
}
static constexpr uint64_t ir3End() {
  return (0x6ULL << 55u); // cat0(000) | OPC(0110)
}
static constexpr uint64_t ir3MovF32Imm(uint32_t dstRegId, uint32_t imm32) {
  // cat1(001) | OPC(00) | mov-immed(10<<53) | SRC_TYPE=f32(1<<50) | DST_TYPE=f32(1<<46) | DST(32..39) | IMM(0..31)
  return (1ULL << 61u) | (2ULL << 53u) | (1ULL << 50u) | (1ULL << 46u) |
         (static_cast<uint64_t>(dstRegId & 0xffu) << 32u) | static_cast<uint64_t>(imm32);
}

struct KmdGlobal {
  IOLock *lock = nullptr;
  IOService *service = nullptr;
  bool published = false;
  bool slots[kMaxClients] = {};
  uint32_t selftestOk = 0;
  uint32_t selftestUs = 0;
  uint32_t totalOpens = 0;
  uint32_t totalSubmits = 0;
  uint32_t liveBos = 0;
  uint64_t lastFence = 0;
  uint64_t faults = 0;
  uint64_t suspends = 0;
  uint32_t b3AccelOk = 0;
  uint32_t b3Surf3dOk = 0;
  uint32_t b3Surf3dUs = 0;
  uint32_t metalPropReads = 0;
  uint32_t metalPluginReads = 0;
  uint32_t metalForeignOpens = 0;
  char     metalLastReader[16] = {};
  uint32_t b4BundleMounted = 0;
  int32_t  b4MountErr = 0;
  uint32_t b4UserMarks = 0;
  uint32_t b4UserLastMark = 0;
  uint32_t b4UserReports = 0;
  char     b4UserReport[64] = {};
};

static KmdGlobal gKmd;

static void syncTelemetryLocked() {
  r11_gpu_note_kmd_stats(
      gKmd.published ? 1u : 0u,
      gKmd.selftestOk,
      gKmd.selftestUs,
      gKmd.totalOpens,
      gKmd.totalSubmits,
      gKmd.liveBos,
      gKmd.lastFence);
  r11_gpu_note_b3_stats(
      gKmd.b3AccelOk,
      gKmd.b3Surf3dOk,
      gKmd.b3Surf3dUs,
      gKmd.metalPropReads,
      gKmd.metalPluginReads,
      gKmd.metalForeignOpens,
      gKmd.metalLastReader);
  r11_gpu_note_b4_stats(
      gKmd.b4BundleMounted,
      gKmd.b4MountErr,
      gKmd.b4UserMarks,
      gKmd.b4UserLastMark,
      gKmd.b4UserReports,
      gKmd.b4UserReport);
}

static void noteAcceleratorPropertyRead(const char *key) {
  char who[20] = {};
  proc_selfname(who, sizeof(who));
  const bool isKernel = (current_task() == kernel_task) || (strncmp(who, "kernel_task", 11) == 0);
  if (!isKernel) {
    __atomic_add_fetch(&gKmd.metalPropReads, 1u, __ATOMIC_RELAXED);
    if (key && strcmp(key, "MetalPluginName") == 0) {
      const uint32_t n = __atomic_add_fetch(&gKmd.metalPluginReads, 1u, __ATOMIC_RELAXED);
      for (uint32_t i = 0; i < 15u; ++i) {
        gKmd.metalLastReader[i] = who[i];
        if (who[i] == '\0') break;
      }
      gKmd.metalLastReader[15] = '\0';
      if (n <= 8u) {
        IOLog("[gpu-b3] Metal.framework discovery (#%u): proc='%s' queried MetalPluginName\n", n, who);
      }
    }
    r11_gpu_note_b3_stats(
        gKmd.b3AccelOk,
        gKmd.b3Surf3dOk,
        gKmd.b3Surf3dUs,
        gKmd.metalPropReads,
        gKmd.metalPluginReads,
        gKmd.metalForeignOpens,
        gKmd.metalLastReader);
  }
}

} // namespace

// Stage B3: Expose real IOAcceleratorES -> AGXAccelerator -> NativeAdrenoGpu ancestry so:
//   1) Userspace Metal.framework (_MTLRegisterDevices -> IOServiceMatching("IOAcceleratorES")) discovers the GPU
//   2) Original iOS 18 sandbox profiles naming AGXAccelerator / IOAcceleratorES / AGXDeviceUserClient admit opens
class IOAcceleratorES : public IOService {
  OSDeclareDefaultStructors(IOAcceleratorES)
};
OSDefineMetaClassAndStructors(IOAcceleratorES, IOService)

class AGXAccelerator : public IOAcceleratorES {
  OSDeclareDefaultStructors(AGXAccelerator)
public:
  virtual OSObject *copyProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
  virtual OSObject *copyProperty(const OSString *aKey) const APPLE_KEXT_OVERRIDE;
  virtual OSObject *copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;
  virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)

class NativeAdrenoGpu : public AGXAccelerator {
  OSDeclareDefaultStructors(NativeAdrenoGpu)
};
OSDefineMetaClassAndStructors(NativeAdrenoGpu, AGXAccelerator)

class AGXDeviceUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AGXDeviceUserClient)

  struct BoEntry {
    uint64_t handle;
    uint64_t bytes;
    uint64_t iova;
    IOMemoryDescriptor *desc;
    IOMemoryDescriptor *cpuView;
    uint32_t cpuLeases;
    uint32_t token;
    bool imported;
    bool mapped;
    bool prepared;
  };

  task_t   fTask = nullptr;
  bool     fLive = false;
  bool     fKernel = false;
  uint32_t fSlot = kMaxClients;
  uint64_t fNextHandle = 1ULL;
  uint64_t fLastFence = 0ULL;
  bool     fQueues[NativeAdrenoAbiMaxQueues] = {};
  BoEntry *fBos = nullptr;

  uint64_t fMetaHandle = 0ULL;
  uint32_t fMetaLen = 0u;
  char     fMetaText[NativeAdrenoAbiMetadataBytes] = {};
  char     fProcName[20] = {};

  BoEntry *findBoLocked(uint64_t handle);
  BoEntry *findBoByTokenLocked(uint32_t token);
  void     freeBoLocked(BoEntry *bo, IOMemoryDescriptor **outViewToDrop);
  void     dropView(IOMemoryDescriptor *view);
  IOReturn buildCpuViewLocked(BoEntry *bo, IOMemoryDescriptor **outDesc);

  static IOReturn actionTrampoline(OSObject *target, void *reference, IOExternalMethodArguments *args);

public:
  bool     mount(task_t owningTask, bool isKernel);
  IOReturn dispatchAbi(uint32_t method, const void *inBuf, size_t inSize, void *outBuf, size_t outSize);
  IOReturn importSurfaceDescriptor(IOMemoryDescriptor *desc, uint64_t bytes, uint64_t *outHandle);
  void    *kernelBoVirt(uint64_t handle);

  virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
  virtual void     free(void) APPLE_KEXT_OVERRIDE;
  virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
  virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                  IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

bool AGXDeviceUserClient::mount(task_t owningTask, bool isKernel) {
  fTask = owningTask;
  fKernel = isKernel;
  proc_selfname(fProcName, sizeof(fProcName));

  fBos = IONewZero(BoEntry, kMaxBosPerClient);
  if (!fBos) return false;

  IOLockLock(gKmd.lock);
  uint32_t slot = kMaxClients;
  if (isKernel || strncmp(fProcName, "backboardd", sizeof(fProcName)) == 0) {
    if (!gKmd.slots[0]) slot = 0u;
  }
  for (uint32_t i = 1u; slot == kMaxClients && i < kMaxClients; ++i) {
    if (!gKmd.slots[i]) slot = i;
  }
  if (slot == kMaxClients && !gKmd.slots[0]) {
    slot = 0u;
  }
  if (slot == kMaxClients) {
    IOLockUnlock(gKmd.lock);
    IODelete(fBos, BoEntry, kMaxBosPerClient);
    fBos = nullptr;
    return false;
  }

  gKmd.slots[slot] = true;
  fSlot = slot;
  fLive = true;
  fNextHandle = 1ULL;
  fLastFence = 0ULL;
  memset(fQueues, 0, sizeof(fQueues));
  fQueues[0] = true; // queue 0 created by open()
  gKmd.totalOpens = gKmd.totalOpens + 1u;
  syncTelemetryLocked();
  IOLockUnlock(gKmd.lock);
  return true;
}

AGXDeviceUserClient::BoEntry *AGXDeviceUserClient::findBoLocked(uint64_t handle) {
  if (!fBos || handle == 0ULL) return nullptr;
  for (uint32_t i = 0u; i < kMaxBosPerClient; ++i) {
    if (fBos[i].handle == handle) return &fBos[i];
  }
  return nullptr;
}

AGXDeviceUserClient::BoEntry *AGXDeviceUserClient::findBoByTokenLocked(uint32_t token) {
  if (!fBos || token == 0u || token > kMaxBosPerClient) return nullptr;
  BoEntry *bo = &fBos[token - 1u];
  return (bo->handle != 0ULL && bo->token == token) ? bo : nullptr;
}

void AGXDeviceUserClient::dropView(IOMemoryDescriptor *view) {
  if (!view) return;
  while (removeMappingForDescriptor(view)) {
  }
  view->release();
}

void AGXDeviceUserClient::freeBoLocked(BoEntry *bo, IOMemoryDescriptor **outViewToDrop) {
  if (!bo || bo->handle == 0ULL) return;
  if (bo->mapped) {
    (void)r11_gpu_vm_unmap(bo->iova, bo->bytes);
    bo->mapped = false;
    bo->iova = 0ULL;
  }
  if (bo->cpuView) {
    if (outViewToDrop) {
      *outViewToDrop = bo->cpuView;
    } else {
      bo->cpuView->release();
    }
    bo->cpuView = nullptr;
  }
  if (bo->desc) {
    if (bo->prepared) {
      bo->desc->complete(kIODirectionInOut);
      bo->prepared = false;
    }
    bo->desc->release();
    bo->desc = nullptr;
  }
  bo->handle = 0ULL;
  bo->bytes = 0ULL;
  bo->cpuLeases = 0u;
  bo->token = 0u;
  bo->imported = false;
  if (gKmd.liveBos > 0u) gKmd.liveBos = gKmd.liveBos - 1u;
  syncTelemetryLocked();
}

void *AGXDeviceUserClient::kernelBoVirt(uint64_t handle) {
  void *ptr = nullptr;
  IOLockLock(gKmd.lock);
  BoEntry *bo = findBoLocked(handle);
  if (bo && bo->desc) {
    IOBufferMemoryDescriptor *bmd = OSDynamicCast(IOBufferMemoryDescriptor, bo->desc);
    if (bmd) ptr = bmd->getBytesNoCopy();
  }
  IOLockUnlock(gKmd.lock);
  return ptr;
}

IOReturn AGXDeviceUserClient::importSurfaceDescriptor(IOMemoryDescriptor *desc, uint64_t bytes, uint64_t *outHandle) {
  if (!desc || bytes == 0ULL || (bytes & 0xFFFULL) != 0ULL || bytes > kMaxBoBytes || !outHandle) {
    return kIOReturnBadArgument;
  }
  *outHandle = 0ULL;
  desc->retain();
  if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
    desc->release();
    return kIOReturnVMError;
  }

  IOLockLock(gKmd.lock);
  if (!fLive || !fBos) {
    IOLockUnlock(gKmd.lock);
    desc->complete(kIODirectionInOut);
    desc->release();
    return kIOReturnNotReady;
  }
  int freeIdx = -1;
  for (uint32_t i = 0u; i < kMaxBosPerClient; ++i) {
    if (fBos[i].handle == 0ULL) { freeIdx = static_cast<int>(i); break; }
  }
  if (freeIdx < 0) {
    IOLockUnlock(gKmd.lock);
    desc->complete(kIODirectionInOut);
    desc->release();
    return kIOReturnNoSpace;
  }
  BoEntry &bo  = fBos[freeIdx];
  bo.handle    = fNextHandle++;
  bo.bytes     = bytes;
  bo.iova      = 0ULL;
  bo.desc      = desc;
  bo.cpuView   = nullptr;
  bo.cpuLeases = 0u;
  bo.token     = static_cast<uint32_t>(freeIdx) + 1u;
  bo.imported  = true;
  bo.mapped    = false;
  bo.prepared  = true;
  gKmd.liveBos = gKmd.liveBos + 1u;
  *outHandle   = bo.handle;
  syncTelemetryLocked();
  IOLockUnlock(gKmd.lock);
  return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::buildCpuViewLocked(BoEntry *bo, IOMemoryDescriptor **outDesc) {
  if (!bo || !bo->desc || bo->imported || !outDesc) return kIOReturnBadArgument;
  if (bo->cpuView) {
    bo->cpuView->retain();
    *outDesc = bo->cpuView;
    return kIOReturnSuccess;
  }

  // Gather physical spans so userspace gets an uncached mapping matching non-cacheable SMMU PTEs
  const uint32_t maxSpans = 65536u;
  uint32_t spanCount = 0u;
  uint64_t off = 0ULL;
  while (off < bo->bytes && spanCount < maxSpans) {
    IOByteCount segLen = 0;
    const uint64_t pa = static_cast<uint64_t>(bo->desc->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen));
    if (pa == 0ULL || segLen == 0u) return kIOReturnNoMemory;
    const uint64_t step = (off + segLen > bo->bytes) ? (bo->bytes - off) : static_cast<uint64_t>(segLen);
    off += step;
    ++spanCount;
  }
  if (off < bo->bytes || spanCount == 0u) return kIOReturnNoResources;

  IOAddressRange *ranges = IONewData(IOAddressRange, spanCount);
  if (!ranges) return kIOReturnNoMemory;

  off = 0ULL;
  for (uint32_t i = 0u; i < spanCount; ++i) {
    IOByteCount segLen = 0;
    const uint64_t pa = static_cast<uint64_t>(bo->desc->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen));
    const uint64_t step = (off + segLen > bo->bytes) ? (bo->bytes - off) : static_cast<uint64_t>(segLen);
    ranges[i].address = pa;
    ranges[i].length  = step;
    off += step;
  }

  IOMemoryDescriptor *view = IOMemoryDescriptor::withAddressRanges(
      ranges, spanCount,
      static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryTypePhysical64),
      nullptr);
  IODeleteData(ranges, IOAddressRange, spanCount);
  if (!view) return kIOReturnNoMemory;

  bo->cpuView = view;
  bo->cpuView->retain(); // one reference retained in bo->cpuView, one returned to caller
  *outDesc = view;
  return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
  if (memory) *memory = nullptr;
  if (!memory || !options) return kIOReturnBadArgument;

  IOMemoryDescriptor *desc = nullptr;
  IOReturn rc = kIOReturnNotFound;

  IOLockLock(gKmd.lock);
  if (fLive) {
    BoEntry *bo = findBoByTokenLocked(type);
    if (bo && bo->cpuLeases > 0u) {
      rc = buildCpuViewLocked(bo, &desc);
    }
  }
  IOLockUnlock(gKmd.lock);

  if (rc == kIOReturnSuccess && desc) {
    *memory = desc;
    *options = kIOMapAnywhere | kIOMapInhibitCache;
  }
  return rc;
}

IOReturn AGXDeviceUserClient::dispatchAbi(uint32_t method, const void *inBuf, size_t inSize,
                                          void *outBuf, size_t outSize) {
  switch (method) {
    case NativeAdrenoMethodQuery: {
      if (outSize != sizeof(NativeAdrenoAbiParams) || !outBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiParams p = {};
      p.abi_version  = NativeAdrenoAbiVersion;
      p.input_bits   = kInputBits;
      p.output_bits  = kOutputBits;
      p.flags        = NativeAdrenoParamsHostImport;
      p.max_bo_bytes = kMaxBoBytes;
      memcpy(outBuf, &p, sizeof(p));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetDeviceInfo: {
      if (outSize != sizeof(NativeAdrenoAbiDeviceInfo) || !outBuf) return kIOReturnBadArgument;
      IOLockLock(gKmd.lock);
      const uint32_t slot = (fSlot < kMaxClients) ? fSlot : 0u;
      IOLockUnlock(gKmd.lock);
      NativeAdrenoAbiDeviceInfo info = {};
      info.chip_id          = kChipIdA512;
      info.gmem_bytes       = kGmemBytesA512;
      info.gmem_base        = kGmemBaseA512;
      info.uche_trap_base   = 0ULL;
      info.va_start         = kClientWindows[slot].start;
      info.va_size          = kClientWindows[slot].size;
      info.highest_bank_bit = kHighestBankBit;
      info.ubwc_swizzle     = 0u;
      info.macrotile_mode   = 0u;
      info.ubwc_version     = 0u;
      info.flags            = NativeAdrenoDeviceClientIova;
      info.reserved         = 0u;
      memcpy(outBuf, &info, sizeof(info));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetTimestamp: {
      if (outSize != sizeof(NativeAdrenoAbiTimestamp) || !outBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiTimestamp ts = {};
      ts.ticks = r11_gpu_read_alwayson();
      memcpy(outBuf, &ts, sizeof(ts));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetStatus: {
      if (outSize != sizeof(NativeAdrenoAbiStatus) || !outBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiStatus st = {};
      IOLockLock(gKmd.lock);
      st.faults   = gKmd.faults;
      st.suspends = gKmd.suspends;
      IOLockUnlock(gKmd.lock);
      memcpy(outBuf, &st, sizeof(st));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoAlloc: {
      if (inSize != sizeof(NativeAdrenoAbiBoAlloc) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiBoAllocReply) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiBoAlloc req = {};
      memcpy(&req, inBuf, sizeof(req));
      if (req.bytes == 0ULL || (req.bytes & 0xFFFULL) != 0ULL || req.bytes > kMaxBoBytes) {
        return kIOReturnBadArgument;
      }
      if (req.align_log2 < 12u || req.align_log2 > 24u || req.contiguous > 1u) {
        return kIOReturnBadArgument;
      }

      const mach_vm_size_t align = (1ULL << req.align_log2);
      IOBufferMemoryDescriptor *bmd = nullptr;
      if (req.contiguous != 0u) {
        bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
            static_cast<mach_vm_size_t>(req.bytes), 0x00000000FFFFF000ULL);
      } else {
        bmd = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut,
            static_cast<mach_vm_size_t>(req.bytes), align);
      }
      if (!bmd) return kIOReturnNoMemory;
      if (bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        bmd->release();
        return kIOReturnNoMemory;
      }
      void *kv = bmd->getBytesNoCopy();
      if (kv) {
        memset(kv, 0, static_cast<size_t>(req.bytes));
        kmdDcacheCleanInv(kv, static_cast<size_t>(req.bytes));
      }

      IOLockLock(gKmd.lock);
      if (!fLive || !fBos) {
        IOLockUnlock(gKmd.lock);
        bmd->complete(kIODirectionInOut);
        bmd->release();
        return kIOReturnNotReady;
      }
      int freeIdx = -1;
      for (uint32_t i = 0u; i < kMaxBosPerClient; ++i) {
        if (fBos[i].handle == 0ULL) { freeIdx = static_cast<int>(i); break; }
      }
      if (freeIdx < 0) {
        IOLockUnlock(gKmd.lock);
        bmd->complete(kIODirectionInOut);
        bmd->release();
        return kIOReturnNoSpace;
      }
      BoEntry &bo = fBos[freeIdx];
      bo.handle    = fNextHandle++;
      bo.bytes     = req.bytes;
      bo.iova      = 0ULL;
      bo.desc      = bmd;
      bo.cpuView   = nullptr;
      bo.cpuLeases = 0u;
      bo.token     = static_cast<uint32_t>(freeIdx) + 1u;
      bo.imported  = false;
      bo.mapped    = false;
      bo.prepared  = true;
      gKmd.liveBos = gKmd.liveBos + 1u;
      syncTelemetryLocked();
      NativeAdrenoAbiBoAllocReply rep = {bo.handle};
      IOLockUnlock(gKmd.lock);

      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoImport: {
      if (inSize != sizeof(NativeAdrenoAbiBoImport) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiBoAllocReply) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiBoImport req = {};
      memcpy(&req, inBuf, sizeof(req));
      if ((req.address & 0xFFFULL) != 0ULL || req.bytes == 0ULL ||
          (req.bytes & 0xFFFULL) != 0ULL || req.bytes > kMaxBoBytes) {
        return kIOReturnBadArgument;
      }
      task_t callerTask = fKernel ? kernel_task : current_task();
      IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(
          static_cast<mach_vm_address_t>(req.address),
          static_cast<mach_vm_size_t>(req.bytes),
          kIODirectionInOut, callerTask);
      if (!desc) return kIOReturnVMError;
      if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return kIOReturnVMError;
      }

      IOLockLock(gKmd.lock);
      if (!fLive || !fBos) {
        IOLockUnlock(gKmd.lock);
        desc->complete(kIODirectionInOut);
        desc->release();
        return kIOReturnNotReady;
      }
      int freeIdx = -1;
      for (uint32_t i = 0u; i < kMaxBosPerClient; ++i) {
        if (fBos[i].handle == 0ULL) { freeIdx = static_cast<int>(i); break; }
      }
      if (freeIdx < 0) {
        IOLockUnlock(gKmd.lock);
        desc->complete(kIODirectionInOut);
        desc->release();
        return kIOReturnNoSpace;
      }
      BoEntry &bo = fBos[freeIdx];
      bo.handle    = fNextHandle++;
      bo.bytes     = req.bytes;
      bo.iova      = 0ULL;
      bo.desc      = desc;
      bo.cpuView   = nullptr;
      bo.cpuLeases = 0u;
      bo.token     = 0u; // imported BOs have no CPU-map token
      bo.imported  = true;
      bo.mapped    = false;
      bo.prepared  = true;
      gKmd.liveBos = gKmd.liveBos + 1u;
      syncTelemetryLocked();
      NativeAdrenoAbiBoAllocReply rep = {bo.handle};
      IOLockUnlock(gKmd.lock);

      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoMap: {
      if (inSize != sizeof(NativeAdrenoAbiBoMap) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiBoMapReply) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiBoMap req = {};
      memcpy(&req, inBuf, sizeof(req));
      if (req.reserved != 0u || (req.iova & 0xFFFULL) != 0ULL || (req.permissions & 1u) == 0u) {
        return kIOReturnBadArgument;
      }

      IOLockLock(gKmd.lock);
      if (!fLive || fSlot >= kMaxClients) {
        IOLockUnlock(gKmd.lock);
        return kIOReturnNotReady;
      }
      BoEntry *bo = findBoLocked(req.handle);
      if (!bo || bo->mapped) {
        IOLockUnlock(gKmd.lock);
        return bo ? kIOReturnExclusiveAccess : kIOReturnNotFound;
      }
      const ClientWindow &win = kClientWindows[fSlot];
      const uint64_t end = req.iova + bo->bytes;
      if (end < req.iova || req.iova < win.start || end > win.start + win.size) {
        IOLockUnlock(gKmd.lock);
        return kIOReturnBadArgument;
      }
      for (uint32_t i = 0u; i < kMaxBosPerClient; ++i) {
        if (fBos[i].handle != 0ULL && fBos[i].mapped) {
          const uint64_t oStart = fBos[i].iova;
          const uint64_t oEnd   = oStart + fBos[i].bytes;
          if (req.iova < oEnd && end > oStart) {
            IOLockUnlock(gKmd.lock);
            return kIOReturnExclusiveAccess;
          }
        }
      }

      const int mapRc = r11_gpu_vm_map_desc(req.iova, bo->desc, 0ULL, bo->bytes,
                                              (req.permissions & 2u) != 0u ? 1u : 0u);
      if (mapRc != 0) {
        IOLockUnlock(gKmd.lock);
        return kIOReturnVMError;
      }
      bo->iova   = req.iova;
      bo->mapped = true;
      IOLockUnlock(gKmd.lock);

      NativeAdrenoAbiBoMapReply rep = {req.iova};
      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoFree: {
      if (inSize != sizeof(NativeAdrenoAbiBoFree) || !inBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiBoFree req = {};
      memcpy(&req, inBuf, sizeof(req));

      IOMemoryDescriptor *viewToDrop = nullptr;
      IOLockLock(gKmd.lock);
      BoEntry *bo = fLive ? findBoLocked(req.handle) : nullptr;
      if (!bo) {
        IOLockUnlock(gKmd.lock);
        return kIOReturnNotFound;
      }
      freeBoLocked(bo, &viewToDrop);
      IOLockUnlock(gKmd.lock);

      if (viewToDrop) dropView(viewToDrop);
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoCpuMap: {
      if (inSize != sizeof(NativeAdrenoAbiBoCpuMap) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiBoCpuMapReply) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiBoCpuMap req = {};
      memcpy(&req, inBuf, sizeof(req));

      IOLockLock(gKmd.lock);
      BoEntry *bo = fLive ? findBoLocked(req.handle) : nullptr;
      if (!bo || bo->imported) {
        IOLockUnlock(gKmd.lock);
        return bo ? kIOReturnUnsupported : kIOReturnNotFound;
      }
      bo->cpuLeases = bo->cpuLeases + 1u;
      NativeAdrenoAbiBoCpuMapReply rep = {};
      rep.token    = bo->token;
      rep.reserved = 0u;
      rep.bytes    = bo->bytes;
      IOLockUnlock(gKmd.lock);

      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoCpuUnmap: {
      if (inSize != sizeof(NativeAdrenoAbiBoCpuUnmap) || !inBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiBoCpuUnmap req = {};
      memcpy(&req, inBuf, sizeof(req));
      if (req.reserved != 0u) return kIOReturnBadArgument;

      IOMemoryDescriptor *viewToDrop = nullptr;
      IOLockLock(gKmd.lock);
      BoEntry *bo = fLive ? findBoLocked(req.handle) : nullptr;
      if (!bo || bo->token != req.token || bo->cpuLeases == 0u) {
        IOLockUnlock(gKmd.lock);
        return kIOReturnBadArgument;
      }
      bo->cpuLeases = bo->cpuLeases - 1u;
      if (bo->cpuLeases == 0u && bo->cpuView) {
        viewToDrop = bo->cpuView;
        bo->cpuView = nullptr;
      }
      IOLockUnlock(gKmd.lock);

      if (viewToDrop) dropView(viewToDrop);
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodCreateQueue: {
      if (inSize != sizeof(NativeAdrenoAbiQueue) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiQueueReply) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiQueue req = {};
      memcpy(&req, inBuf, sizeof(req));
      if (req.queue != 0ULL) return kIOReturnBadArgument;

      IOLockLock(gKmd.lock);
      if (!fLive) { IOLockUnlock(gKmd.lock); return kIOReturnNotReady; }
      uint64_t qid = 0ULL;
      for (uint32_t i = 1u; i < NativeAdrenoAbiMaxQueues; ++i) {
        if (!fQueues[i]) { fQueues[i] = true; qid = i; break; }
      }
      IOLockUnlock(gKmd.lock);
      if (qid == 0ULL) return kIOReturnNoSpace;

      NativeAdrenoAbiQueueReply rep = {qid};
      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodCloseQueue: {
      if (inSize != sizeof(NativeAdrenoAbiQueue) || !inBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiQueue req = {};
      memcpy(&req, inBuf, sizeof(req));
      if (req.queue == 0ULL || req.queue >= NativeAdrenoAbiMaxQueues) return kIOReturnBadArgument;

      IOLockLock(gKmd.lock);
      if (!fLive || !fQueues[req.queue]) {
        IOLockUnlock(gKmd.lock);
        return kIOReturnNotFound;
      }
      fQueues[req.queue] = false;
      IOLockUnlock(gKmd.lock);
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodSubmit: {
      if (inSize != sizeof(NativeAdrenoAbiSubmit) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiSubmitReply) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiSubmit *req = IONewZero(NativeAdrenoAbiSubmit, 1);
      if (!req) return kIOReturnNoMemory;
      memcpy(req, inBuf, sizeof(*req));

      if (req->reserved != 0u || req->buffer_count == 0u ||
          req->buffer_count > NativeAdrenoAbiMaxBuffers ||
          req->queue >= NativeAdrenoAbiMaxQueues) {
        IODelete(req, NativeAdrenoAbiSubmit, 1);
        return kIOReturnBadArgument;
      }

      if (req->wait_fence != 0ULL) {
        if (r11_gpu_wait_fence(req->wait_fence, req->wait_timeout_ns) != 0) {
          IODelete(req, NativeAdrenoAbiSubmit, 1);
          return kIOReturnTimeout;
        }
      }

      uint64_t iovas[NativeAdrenoAbiMaxBuffers];
      uint32_t dwords[NativeAdrenoAbiMaxBuffers];
      uint32_t count = 0u;

      IOLockLock(gKmd.lock);
      if (!fLive || !fQueues[req->queue]) {
        IOLockUnlock(gKmd.lock);
        IODelete(req, NativeAdrenoAbiSubmit, 1);
        return kIOReturnNotReady;
      }
      for (uint32_t i = 0u; i < req->buffer_count; ++i) {
        const NativeAdrenoAbiSubmitBuffer &b = req->buffers[i];
        BoEntry *bo = findBoLocked(b.handle);
        if (!bo || !bo->mapped || b.bytes == 0ULL || (b.bytes & 3ULL) != 0ULL ||
            b.iova < bo->iova || b.iova + b.bytes > bo->iova + bo->bytes || b.iova + b.bytes < b.iova) {
          IOLockUnlock(gKmd.lock);
          IODelete(req, NativeAdrenoAbiSubmit, 1);
          return kIOReturnBadArgument;
        }
        iovas[count]  = b.iova;
        dwords[count] = static_cast<uint32_t>(b.bytes >> 2u);
        ++count;
      }

      uint64_t fence = 0ULL;
      const int subRc = r11_gpu_submit_ibs(iovas, dwords, count, &fence);
      if (subRc == 0) {
        fLastFence = fence;
        gKmd.totalSubmits = gKmd.totalSubmits + 1u;
        gKmd.lastFence = fence;
        syncTelemetryLocked();
      }
      IOLockUnlock(gKmd.lock);
      IODelete(req, NativeAdrenoAbiSubmit, 1);

      if (subRc != 0) return kIOReturnIOError;
      NativeAdrenoAbiSubmitReply rep = {fence};
      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodWaitFence: {
      if (inSize != sizeof(NativeAdrenoAbiWaitFence) || !inBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiWaitFence req = {};
      memcpy(&req, inBuf, sizeof(req));
      return (r11_gpu_wait_fence(req.fence, req.timeout_ns) == 0)
                 ? kIOReturnSuccess
                 : kIOReturnTimeout;
    }

    case NativeAdrenoMethodSetMetadata: {
      if (inSize != sizeof(NativeAdrenoAbiMetadata) || !inBuf) return kIOReturnBadArgument;
      NativeAdrenoAbiMetadata req = {};
      memcpy(&req, inBuf, sizeof(req));
      if (req.reserved != 0u || req.bytes > NativeAdrenoAbiMetadataBytes) return kIOReturnBadArgument;
      char safeText[64] = {};
      uint32_t copyLen = req.bytes < 63u ? req.bytes : 63u;
      if (copyLen > 0u) memcpy(safeText, req.text, copyLen);
      safeText[copyLen] = '\0';
      uint32_t repNum = 0u;
      IOLockLock(gKmd.lock);
      fMetaHandle = req.handle;
      fMetaLen    = req.bytes;
      memset(fMetaText, 0, sizeof(fMetaText));
      if (req.bytes > 0u) memcpy(fMetaText, req.text, req.bytes);
      gKmd.b4UserReports = gKmd.b4UserReports + 1u;
      repNum = gKmd.b4UserReports;
      memcpy(gKmd.b4UserReport, safeText, sizeof(gKmd.b4UserReport));
      syncTelemetryLocked();
      IOLockUnlock(gKmd.lock);
      IOLog("[gpu-b4] USER_META (#%u proc='%s'): %s\n", repNum, fProcName, safeText);
      r11_gpu_log("[gpu-b4] META #%u proc=%s: %s\n", repNum, fProcName, safeText);
      return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetMetadata: {
      if (inSize != sizeof(NativeAdrenoAbiMetadata) || !inBuf ||
          outSize != sizeof(NativeAdrenoAbiMetadata) || !outBuf) {
        return kIOReturnBadArgument;
      }
      NativeAdrenoAbiMetadata req = {};
      memcpy(&req, inBuf, sizeof(req));
      NativeAdrenoAbiMetadata rep = {};
      IOLockLock(gKmd.lock);
      rep.handle = fMetaHandle;
      rep.bytes  = (req.bytes < fMetaLen) ? req.bytes : fMetaLen;
      if (rep.bytes > NativeAdrenoAbiMetadataBytes) rep.bytes = NativeAdrenoAbiMetadataBytes;
      if (rep.bytes > 0u) memcpy(rep.text, fMetaText, rep.bytes);
      IOLockUnlock(gKmd.lock);
      memcpy(outBuf, &rep, sizeof(rep));
      return kIOReturnSuccess;
    }

    default:
      return kIOReturnUnsupported;
  }
}

IOReturn AGXDeviceUserClient::actionTrampoline(OSObject *target, void *, IOExternalMethodArguments *args) {
  AGXDeviceUserClient *uc = OSDynamicCast(AGXDeviceUserClient, target);
  if (!uc || !args) return kIOReturnBadArgument;
  return uc->dispatchAbi(args->selector, args->structureInput, args->structureInputSize,
                         args->structureOutput, args->structureOutputSize);
}

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                             IOExternalMethodDispatch *, OSObject *target, void *reference) {
  static const IOExternalMethodDispatch kTable[] = {
      {&actionTrampoline, 0, 0, 0, sizeof(NativeAdrenoAbiParams)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiBoAlloc), 0, sizeof(NativeAdrenoAbiBoAllocReply)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiBoMap), 0, sizeof(NativeAdrenoAbiBoMapReply)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiBoFree), 0, 0},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiSubmit), 0, sizeof(NativeAdrenoAbiSubmitReply)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiWaitFence), 0, 0},
      {&actionTrampoline, 0, 0, 0, sizeof(NativeAdrenoAbiTimestamp)},
      {&actionTrampoline, 0, 0, 0, sizeof(NativeAdrenoAbiStatus)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiMetadata), 0, 0},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiMetadata), 0, sizeof(NativeAdrenoAbiMetadata)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiQueue), 0, sizeof(NativeAdrenoAbiQueueReply)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiQueue), 0, 0},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiBoCpuMap), 0, sizeof(NativeAdrenoAbiBoCpuMapReply)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiBoCpuUnmap), 0, 0},
      {&actionTrampoline, 0, 0, 0, sizeof(NativeAdrenoAbiDeviceInfo)},
      {&actionTrampoline, 0, sizeof(NativeAdrenoAbiBoImport), 0, sizeof(NativeAdrenoAbiBoAllocReply)},
  };

  if (arguments && arguments->structureInput && arguments->structureInputSize >= 8u &&
      static_cast<const uint32_t *>(arguments->structureInput)[0] == kTunnelMagic) {
    const uint32_t *hdr = static_cast<const uint32_t *>(arguments->structureInput);
    if (hdr[1] == 0xffffffffu) return kIOReturnSuccess;
    return dispatchAbi(hdr[1],
                       reinterpret_cast<const uint8_t *>(arguments->structureInput) + 8u,
                       arguments->structureInputSize - 8u,
                       arguments->structureOutput,
                       arguments->structureOutputSize);
  }

  if (selector < 1u || selector > sizeof(kTable) / sizeof(kTable[0])) {
    return kIOReturnUnsupported;
  }
  return IOUserClient::externalMethod(
      selector, arguments,
      const_cast<IOExternalMethodDispatch *>(&kTable[selector - 1u]),
      target ? target : this, reference);
}

IOReturn AGXDeviceUserClient::clientClose(void) {
  uint64_t waitFence = 0ULL;
  IOLockLock(gKmd.lock);
  waitFence = fLastFence;
  IOLockUnlock(gKmd.lock);

  if (waitFence != 0ULL) {
    (void)r11_gpu_wait_fence(waitFence, 2000000000ULL);
  }

  for (;;) {
    IOMemoryDescriptor *viewToDrop = nullptr;
    bool anyMore = false;
    IOLockLock(gKmd.lock);
    if (fBos) {
      for (uint32_t i = 0u; i < kMaxBosPerClient; ++i) {
        if (fBos[i].handle != 0ULL) {
          freeBoLocked(&fBos[i], &viewToDrop);
          anyMore = true;
          break;
        }
      }
    }
    IOLockUnlock(gKmd.lock);
    if (viewToDrop) dropView(viewToDrop);
    if (!anyMore) break;
  }

  IOLockLock(gKmd.lock);
  if (fLive) {
    fLive = false;
    if (fSlot < kMaxClients) gKmd.slots[fSlot] = false;
    fSlot = kMaxClients;
  }
  IOLockUnlock(gKmd.lock);

  if (!fKernel) {
    r11_gpu_log("[gpu-b4] clientClose proc=%s\n", fProcName);
  }
  if (!isInactive()) terminate();
  return kIOReturnSuccess;
}

void AGXDeviceUserClient::free(void) {
  if (fLive) (void)clientClose();
  if (fBos) {
    IODelete(fBos, BoEntry, kMaxBosPerClient);
    fBos = nullptr;
  }
  IOUserClient::free();
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *aKey) const {
  noteAcceleratorPropertyRead(aKey ? aKey->getCStringNoCopy() : nullptr);
  return IORegistryEntry::copyProperty(aKey);
}

OSObject *AGXAccelerator::copyProperty(const OSString *aKey) const {
  noteAcceleratorPropertyRead(aKey ? aKey->getCStringNoCopy() : nullptr);
  return IORegistryEntry::copyProperty(aKey);
}

OSObject *AGXAccelerator::copyProperty(const char *aKey) const {
  noteAcceleratorPropertyRead(aKey);
  return IORegistryEntry::copyProperty(aKey);
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler) {
  if (handler) *handler = nullptr;
  if (!handler || !gKmd.published) return kIOReturnNotReady;
  // Progress markers from NativeAdrenoMetalPlugin (0x4147xxxx where xxxx != 0)
  if ((type >> 16u) == kPluginOpenType && (type & 0xffffu) != 0u) {
    const uint32_t code = type & 0xffffu;
    const uint32_t n = __atomic_add_fetch(&gKmd.b4UserMarks, 1u, __ATOMIC_RELAXED);
    gKmd.b4UserLastMark = code;
    char who[20] = {};
    proc_selfname(who, sizeof(who));
    if (n <= 24u) {
      IOLog("[gpu-b4] MARK #%u proc='%s' code=0x%04x\n", n, who, code);
      r11_gpu_log("[gpu-b4] MARK #%u proc=%s code=0x%04x\n", n, who, code);
    }
    IOLockLock(gKmd.lock);
    syncTelemetryLocked();
    IOLockUnlock(gKmd.lock);
    return kIOReturnUnsupported;
  }
  if (type != kPluginOpenType && type != kHandoffOpenType) {
    if (owningTask != kernel_task) {
      __atomic_add_fetch(&gKmd.metalForeignOpens, 1u, __ATOMIC_RELAXED);
      IOLockLock(gKmd.lock);
      syncTelemetryLocked();
      IOLockUnlock(gKmd.lock);
    }
    return kIOReturnUnsupported;
  }

  AGXDeviceUserClient *uc = new AGXDeviceUserClient;
  if (!uc) return kIOReturnNoMemory;
  if (!uc->initWithTask(owningTask, securityID, type, properties)) {
    uc->release();
    return kIOReturnNoResources;
  }
  if (!uc->attach(this) || !uc->start(this)) {
    uc->detach(this);
    uc->release();
    return kIOReturnNoResources;
  }
  const bool isKernel = (owningTask == kernel_task);
  if (!isKernel) {
    uc->setProperty("NativeSandboxGrant", kOSBooleanTrue);
  }
  if (!uc->mount(owningTask, isKernel)) {
    uc->stop(this);
    uc->detach(this);
    uc->release();
    return kIOReturnBusy;
  }
  *handler = uc;
  return kIOReturnSuccess;
}

extern "C" void r11_gpu_kmd_run_selftest(void) {
  char buf[384];
  if (!gKmd.published || !gKmd.service) {
    kmdUsbPrint("\r\n[gpu-kmd] not published yet\r\n");
    return;
  }

  uint64_t t0Ns = 0, t1Ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &t0Ns);

  IOUserClient *rawUc = nullptr;
  IOReturn rc = gKmd.service->newUserClient(kernel_task, nullptr, kPluginOpenType, nullptr, &rawUc);
  AGXDeviceUserClient *uc = OSDynamicCast(AGXDeviceUserClient, rawUc);
  if (rc != kIOReturnSuccess || !uc) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-kmd] FAIL newUserClient rc=%08x\r\n", static_cast<uint32_t>(rc));
    kmdUsbPrint(buf);
    if (rawUc) rawUc->release();
    return;
  }

  NativeAdrenoAbiParams params = {};
  NativeAdrenoAbiDeviceInfo info = {};
  NativeAdrenoAbiTimestamp ts0 = {};
  rc = uc->dispatchAbi(NativeAdrenoMethodQuery, nullptr, 0, &params, sizeof(params));
  if (rc == kIOReturnSuccess) {
    rc = uc->dispatchAbi(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &info, sizeof(info));
  }
  if (rc == kIOReturnSuccess) {
    rc = uc->dispatchAbi(NativeAdrenoMethodGetTimestamp, nullptr, 0, &ts0, sizeof(ts0));
  }
  if (rc != kIOReturnSuccess || params.abi_version != NativeAdrenoAbiVersion || info.chip_id != kChipIdA512) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-kmd] FAIL query/info rc=%08x abi=%u chip=%08x\r\n",
             static_cast<uint32_t>(rc), params.abi_version, info.chip_id);
    kmdUsbPrint(buf);
    uc->clientClose();
    uc->release();
    return;
  }

  // Allocate 3 BOs: IB1 command buffer (4 KiB), 64x64 RGBA8 src (16 KiB), 64x64 RGBA8 dst (16 KiB)
  constexpr uint32_t kW = 64u, kH = 64u, kPitch = kW * 4u, kSurfBytes = kPitch * kH;
  NativeAdrenoAbiBoAlloc allocIb  = {4096ULL, 12u, 0u};
  NativeAdrenoAbiBoAlloc allocBuf = {kSurfBytes, 12u, 0u};
  NativeAdrenoAbiBoAllocReply repIb = {}, repSrc = {}, repDst = {};

  rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &allocIb, sizeof(allocIb), &repIb, sizeof(repIb));
  if (rc == kIOReturnSuccess) {
    rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &allocBuf, sizeof(allocBuf), &repSrc, sizeof(repSrc));
  }
  if (rc == kIOReturnSuccess) {
    rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &allocBuf, sizeof(allocBuf), &repDst, sizeof(repDst));
  }
  if (rc != kIOReturnSuccess) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-kmd] FAIL BoAlloc rc=%08x\r\n", static_cast<uint32_t>(rc));
    kmdUsbPrint(buf);
    uc->clientClose();
    uc->release();
    return;
  }

  // Map all 3 BOs dynamically into client SMMU VA window (creates new L3 page table dynamically!)
  const uint64_t ibIova  = info.va_start + 0x00000ULL;
  const uint64_t srcIova = info.va_start + 0x10000ULL;
  const uint64_t dstIova = info.va_start + 0x20000ULL;

  NativeAdrenoAbiBoMap mIb  = {repIb.handle,  ibIova,  1u, 0u, 2u, 0u};
  NativeAdrenoAbiBoMap mSrc = {repSrc.handle, srcIova, 1u, 0u, 2u, 0u};
  NativeAdrenoAbiBoMap mDst = {repDst.handle, dstIova, 3u, 0u, 2u, 0u};
  NativeAdrenoAbiBoMapReply mr = {};

  rc = uc->dispatchAbi(NativeAdrenoMethodBoMap, &mIb, sizeof(mIb), &mr, sizeof(mr));
  if (rc == kIOReturnSuccess) {
    rc = uc->dispatchAbi(NativeAdrenoMethodBoMap, &mSrc, sizeof(mSrc), &mr, sizeof(mr));
  }
  if (rc == kIOReturnSuccess) {
    rc = uc->dispatchAbi(NativeAdrenoMethodBoMap, &mDst, sizeof(mDst), &mr, sizeof(mr));
  }
  if (rc != kIOReturnSuccess) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-kmd] FAIL BoMap rc=%08x\r\n", static_cast<uint32_t>(rc));
    kmdUsbPrint(buf);
    uc->clientClose();
    uc->release();
    return;
  }

  uint32_t *ib  = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(repIb.handle));
  uint32_t *src = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(repSrc.handle));
  uint32_t *dst = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(repDst.handle));
  if (!ib || !src || !dst) {
    kmdUsbPrint("\r\n[gpu-kmd] FAIL kernelBoVirt\r\n");
    uc->clientClose();
    uc->release();
    return;
  }

  for (uint32_t y = 0u; y < kH; ++y) {
    for (uint32_t x = 0u; x < kW; ++x) {
      src[y * kW + x] = 0xFF000000u | ((y * 4u) << 16u) | ((x * 4u) << 8u) | (((x ^ y) + 0x5Au) & 0xffu);
      dst[y * kW + x] = 0xCAFE0000u | (y * kW + x);
    }
  }

  // Build A5xx 2D CP_BLIT command stream directly inside the client IB1 BO!
  uint32_t n = 0u;
  auto emit = [&](uint32_t w) { ib[n++] = w; };
  constexpr uint32_t hbb = 1u;
  constexpr uint32_t blitCntl = (12u << 23u) | (0u << 28u) | (1u << 31u);
  constexpr uint32_t surfInfo = 0x30u; // RB5_R8G8B8A8_UNORM linear
  constexpr uint32_t pitchShift = kPitch >> 6u; // 4

  emit(kmdPkt4(0xe141u, 1u)); emit(0x00000008u);                 // RB_RENDER_CNTL
  emit(kmdPkt4(0x2100u, 1u)); emit(blitCntl);                    // RB_2D_BLIT_CNTL
  emit(kmdPkt4(0x2180u, 1u)); emit(blitCntl);                    // GRAS_2D_BLIT_CNTL
  emit(kmdPkt4(0x2184u, 1u)); emit(0x00000009u);                 // UNKNOWN_2184
  emit(kmdPkt4(0xe140u, 1u)); emit(1u << 17u);                   // RB_CNTL (BYPASS)
  emit(kmdPkt4(0x0cc6u, 1u)); emit(hbb << 1u);                   // RB_MODE_CNTL
  emit(kmdPkt4(0x0ec2u, 1u)); emit((1u << 2u) | 0x8u);           // SP_MODE_CNTL
  emit(kmdPkt4(0x0f02u, 1u)); emit(0x00000244u | (hbb << 7u));   // TPL1_MODE_CNTL
  emit(kmdPkt4(0x0e06u, 1u)); emit(0x00000002u);                 // HLSQ_MODE_CNTL
  emit(kmdPkt4(0xe000u, 1u)); emit(0x00000181u);                 // GRAS_CL_CNTL

  emit(kmdPkt7(0x6cu, 1u)); emit(5u);                            // CP_SET_RENDER_MODE(BLIT2D)

  emit(kmdPkt4(0x2107u, 9u));                                    // RB_2D_SRC_INFO
  emit(surfInfo);
  emit(static_cast<uint32_t>(srcIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(srcIova >> 32u));
  emit(pitchShift);
  emit(0u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0x2181u, 1u)); emit(surfInfo);                    // GRAS_2D_SRC_INFO

  emit(kmdPkt4(0x2110u, 9u));                                    // RB_2D_DST_INFO
  emit(surfInfo);
  emit(static_cast<uint32_t>(dstIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(dstIova >> 32u));
  emit(pitchShift);
  emit(0u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0x2182u, 1u)); emit(surfInfo);                    // GRAS_2D_DST_INFO

  emit(kmdPkt4(0x2000u, 5u));                                    // TPL1_A2D_SRC_TEXTURE_INFO
  emit(surfInfo);
  emit(kW | (kH << 15u));
  emit(static_cast<uint32_t>(srcIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(srcIova >> 32u));
  emit(pitchShift << 9u);

  emit(kmdPkt4(0x2040u, 1u)); emit(surfInfo << 3u);              // SP_A2D_OUTPUT_INFO

  emit(kmdPkt7(0x2cu, 5u));                                      // CP_BLIT(BLIT_OP_SCALE)
  emit(3u);
  emit(0u);
  emit((kW - 1u) | ((kH - 1u) << 16u));
  emit(0u);
  emit((kW - 1u) | ((kH - 1u) << 16u));

  emit(kmdPkt7(0x6cu, 1u)); emit(8u);                            // CP_SET_RENDER_MODE(END2D)

  kmdDcacheCleanInv(ib, n * sizeof(uint32_t));
  kmdDcacheCleanInv(src, kSurfBytes);
  kmdDcacheCleanInv(dst, kSurfBytes);

  NativeAdrenoAbiSubmit *sub = IONewZero(NativeAdrenoAbiSubmit, 1);
  if (!sub) {
    kmdUsbPrint("\r\n[gpu-kmd] FAIL alloc Submit\r\n");
    uc->clientClose();
    uc->release();
    return;
  }
  sub->buffer_count     = 1u;
  sub->queue            = 0ULL;
  sub->buffers[0].handle = repIb.handle;
  sub->buffers[0].iova   = ibIova;
  sub->buffers[0].bytes  = static_cast<uint64_t>(n) * sizeof(uint32_t);

  NativeAdrenoAbiSubmitReply subRep = {};
  rc = uc->dispatchAbi(NativeAdrenoMethodSubmit, sub, sizeof(*sub), &subRep, sizeof(subRep));
  IODelete(sub, NativeAdrenoAbiSubmit, 1);

  if (rc == kIOReturnSuccess) {
    NativeAdrenoAbiWaitFence wf = {subRep.fence, 500000000ULL}; // 500 ms timeout
    rc = uc->dispatchAbi(NativeAdrenoMethodWaitFence, &wf, sizeof(wf), nullptr, 0);
  }

  kmdDcacheCleanInv(dst, kSurfBytes);
  uint32_t matched = 0u;
  uint32_t firstBad = 0xffffffffu;
  for (uint32_t i = 0u; i < kW * kH; ++i) {
    if (dst[i] == src[i]) ++matched;
    else if (firstBad == 0xffffffffu) firstBad = i;
  }

  absolutetime_to_nanoseconds(mach_absolute_time(), &t1Ns);
  const uint32_t dtUs = (t1Ns > t0Ns) ? static_cast<uint32_t>((t1Ns - t0Ns) / 1000ULL) : 0u;
  const bool pass = (rc == kIOReturnSuccess && matched == kW * kH);

  // Cleanly free BOs & close client
  NativeAdrenoAbiBoFree fr = {};
  fr.handle = repIb.handle;  (void)uc->dispatchAbi(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, 0);
  fr.handle = repSrc.handle; (void)uc->dispatchAbi(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, 0);
  fr.handle = repDst.handle; (void)uc->dispatchAbi(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, 0);
  uc->clientClose();
  uc->release();

  IOLockLock(gKmd.lock);
  gKmd.selftestOk = pass ? 1u : 0u;
  gKmd.selftestUs = dtUs;
  syncTelemetryLocked();
  IOLockUnlock(gKmd.lock);

  snprintf(buf, sizeof(buf),
           "\r\n[gpu-kmd] %s chip=%08x gmem=%uK ib_dw=%u fence=%llu matched=%u/4096 (bad=%u) dt=%uus rc=%08x ao=%llu\r\n",
           pass ? "PASS_KMD_IB1" : "FAIL_KMD_IB1",
           info.chip_id, info.gmem_bytes >> 10u, n,
           static_cast<unsigned long long>(subRep.fence),
           matched, firstBad, dtUs, static_cast<uint32_t>(rc),
           static_cast<unsigned long long>(ts0.ticks));
  kmdUsbPrint(buf);
  IOLog("%s", buf + 2);
}

extern "C" void r11_gpu_kmd_run_3d_selftest(void) {
  char buf[384];
  if (!gKmd.published || !gKmd.service) {
    kmdUsbPrint("\r\n[gpu-3d] KMD not published yet\r\n");
    return;
  }

  uint64_t t0Ns = 0, t1Ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &t0Ns);

  IOUserClient *rawUc = nullptr;
  IOReturn rc = gKmd.service->newUserClient(kernel_task, nullptr, kPluginOpenType, nullptr, &rawUc);
  AGXDeviceUserClient *uc = OSDynamicCast(AGXDeviceUserClient, rawUc);
  if (rc != kIOReturnSuccess || !uc) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-3d] FAIL newUserClient rc=%08x\r\n", static_cast<uint32_t>(rc));
    kmdUsbPrint(buf);
    if (rawUc) rawUc->release();
    return;
  }

  NativeAdrenoAbiDeviceInfo info = {};
  rc = uc->dispatchAbi(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &info, sizeof(info));
  if (rc != kIOReturnSuccess) {
    uc->clientClose(); uc->release();
    return;
  }

  // Allocate 5 client BOs: IB1 (4K), VS shader (4K), FS shader (4K), Vertex Buffer (4K), 64x64 RGBA8 RT (16K)
  constexpr uint32_t kW = 64u, kH = 64u, kPitch = kW * 4u, kSurfBytes = kPitch * kH;
  NativeAdrenoAbiBoAlloc alloc4k = {4096ULL, 12u, 0u};
  NativeAdrenoAbiBoAlloc allocRt = {kSurfBytes, 12u, 0u};
  NativeAdrenoAbiBoAllocReply rIb = {}, rVs = {}, rFs = {}, rVb = {}, rRt = {};

  rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rIb, sizeof(rIb));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rVs, sizeof(rVs));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rFs, sizeof(rFs));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rVb, sizeof(rVb));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &allocRt, sizeof(allocRt), &rRt, sizeof(rRt));
  if (rc != kIOReturnSuccess) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-3d] FAIL BoAlloc rc=%08x\r\n", static_cast<uint32_t>(rc));
    kmdUsbPrint(buf);
    uc->clientClose(); uc->release();
    return;
  }

  const uint64_t ibIova = info.va_start + 0x100000ULL;
  const uint64_t vsIova = info.va_start + 0x110000ULL;
  const uint64_t fsIova = info.va_start + 0x120000ULL;
  const uint64_t vbIova = info.va_start + 0x130000ULL;
  const uint64_t rtIova = info.va_start + 0x140000ULL;

  NativeAdrenoAbiBoMap maps[5] = {
      {rIb.handle, ibIova, 1u, 0u, 2u, 0u},
      {rVs.handle, vsIova, 1u, 0u, 2u, 0u},
      {rFs.handle, fsIova, 1u, 0u, 2u, 0u},
      {rVb.handle, vbIova, 1u, 0u, 2u, 0u},
      {rRt.handle, rtIova, 3u, 0u, 2u, 0u},
  };
  NativeAdrenoAbiBoMapReply mr = {};
  for (uint32_t i = 0u; i < 5u && rc == kIOReturnSuccess; ++i) {
    rc = uc->dispatchAbi(NativeAdrenoMethodBoMap, &maps[i], sizeof(maps[i]), &mr, sizeof(mr));
  }
  if (rc != kIOReturnSuccess) {
    snprintf(buf, sizeof(buf), "\r\n[gpu-3d] FAIL BoMap rc=%08x\r\n", static_cast<uint32_t>(rc));
    kmdUsbPrint(buf);
    uc->clientClose(); uc->release();
    return;
  }

  uint32_t *ib = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(rIb.handle));
  uint64_t *vs = reinterpret_cast<uint64_t *>(uc->kernelBoVirt(rVs.handle));
  uint64_t *fs = reinterpret_cast<uint64_t *>(uc->kernelBoVirt(rFs.handle));
  uint32_t *vb = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(rVb.handle));
  uint32_t *rt = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(rRt.handle));
  if (!ib || !vs || !fs || !vb || !rt) {
    uc->clientClose(); uc->release();
    return;
  }

  // 1) Real A5xx ir3 Vertex Shader (instrlen = 1 = 16 instructions = 128 B):
  //    VFD loads (x, y) into r0.x, r0.y; VS sets r0.z = 0.0f, r0.w = 1.0f, 4 nops, then end
  for (uint32_t i = 0u; i < 16u; ++i) vs[i] = ir3Nop();
  vs[0] = ir3MovF32Imm(2u, 0x00000000u); // mov.f32f32 r0.z, 0.0f
  vs[1] = ir3MovF32Imm(3u, 0x3f800000u); // mov.f32f32 r0.w, 1.0f
  vs[6] = ir3End();

  // 2) Real A5xx ir3 Fragment Shader (instrlen = 1 = 16 instructions = 128 B):
  //    Writes constant RGBA = (0.25, 0.50, 0.75, 1.00) -> ~0xFFBF8040 into r0.xyzw, 4 nops, then end
  for (uint32_t i = 0u; i < 16u; ++i) fs[i] = ir3Nop();
  fs[0] = ir3MovF32Imm(0u, 0x3e800000u); // mov.f32f32 r0.x, 0.25f (R ~ 0x40)
  fs[1] = ir3MovF32Imm(1u, 0x3f000000u); // mov.f32f32 r0.y, 0.50f (G ~ 0x80)
  fs[2] = ir3MovF32Imm(2u, 0x3f400000u); // mov.f32f32 r0.z, 0.75f (B ~ 0xBF)
  fs[3] = ir3MovF32Imm(3u, 0x3f800000u); // mov.f32f32 r0.w, 1.00f (A = 0xFF)
  fs[8] = ir3End();

  // 3) Vertex Buffer: right triangle in clip space: (-1,-1), (1,-1), (-1,1) -> screen (0,0),(64,0),(0,64)
  vb[0] = 0xbf800000u; vb[1] = 0xbf800000u; // (-1.0f, -1.0f)
  vb[2] = 0x3f800000u; vb[3] = 0xbf800000u; // ( 1.0f, -1.0f)
  vb[4] = 0xbf800000u; vb[5] = 0x3f800000u; // (-1.0f,  1.0f)

  // 4) Clear render target to known sentinel 0x11223344
  constexpr uint32_t kSentinel = 0x11223344u;
  for (uint32_t i = 0u; i < kW * kH; ++i) rt[i] = kSentinel;

  // 5) Build Mesa-exact A5xx 3D BYPASS pipeline command stream in IB1
  uint32_t n = 0u;
  auto emit = [&](uint32_t w) { ib[n++] = w; };
  constexpr uint32_t hbb = 1u;

  // CP_SET_RENDER_MODE(BYPASS = 1) + fd5_cache_flush + HLSQ_UPDATE_CNTL + fd5_emit_lrz_flush
  emit(kmdPkt7(0x6cu, 5u));
  emit(1u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt7(0x26u, 0u));                              // CP_WAIT_FOR_IDLE
  emit(kmdPkt4(0x0e91u, 5u));                            // UCHE_CACHE_INVALIDATE_MIN..INVALIDATE
  emit(0u); emit(0u); emit(0u); emit(0u); emit(0x00000012u);
  emit(kmdPkt7(0x26u, 0u));                              // CP_WAIT_FOR_IDLE
  emit(kmdPkt4(0xe78au, 1u)); emit(0x000fffffu);         // HLSQ_UPDATE_CNTL

  // fd5_emit_lrz_flush (clears LRZ power-on state so LRZ_BUSY never stalls GRAS->RB)
  emit(kmdPkt4(0xe100u, 1u)); emit(1u);                  // GRAS_LRZ_CNTL = ENABLE
  emit(kmdPkt7(0x46u, 1u));   emit(0x26u);               // CP_EVENT_WRITE(LRZ_FLUSH_INVALIDATE = 0x26)
  emit(kmdPkt4(0xe100u, 1u)); emit(0u);                  // GRAS_LRZ_CNTL = 0

  // CP_SKIP_IB2_ENABLE_GLOBAL(0), invalidate CCU color (0x19), disable all draw state groups (bit 18), visibility override
  emit(kmdPkt7(0x1du, 1u)); emit(0u);
  emit(kmdPkt7(0x46u, 1u)); emit(0x19u); // PC_CCU_INVALIDATE_COLOR = 0x19
  emit(kmdPkt7(0x43u, 3u)); emit(1u << 18u); emit(0u); emit(0u); // CP_SET_DRAW_STATE DISABLE_ALL_GROUPS = bit 18!
  emit(kmdPkt7(0x64u, 1u)); emit(1u); // CP_SET_VISIBILITY_OVERRIDE

  // Power & CCU & global restore (Adreno 512: num_sp_cores = 2, hbb = 1)
  emit(kmdPkt4(0xe3b0u, 1u)); emit(1u);                  // PC_POWER_CNTL
  emit(kmdPkt4(0xe4f0u, 1u)); emit(1u);                  // VFD_POWER_CNTL
  emit(kmdPkt7(0x26u, 0u));                              // CP_WAIT_FOR_IDLE
  emit(kmdPkt4(0x0cc7u, 1u)); emit(64u << 21u);          // RB_CCU_CNTL (BYPASS: 32*2=64)
  emit(kmdPkt4(0xe140u, 1u)); emit(1u << 17u);           // RB_CNTL (BYPASS)
  emit(kmdPkt4(0x0cc6u, 1u)); emit(0x40u | (hbb << 1u)); // RB_MODE_CNTL
  emit(kmdPkt4(0x0cc4u, 1u)); emit(0x00100200u);         // RB_DBG_ECO_CNTL (BIT(9) required on A512!)
  emit(kmdPkt4(0x0e42u, 1u)); emit(0u);                  // VFD_MODE_CNTL
  emit(kmdPkt4(0x0d02u, 1u)); emit(0x1fu);               // PC_MODE_CNTL
  emit(kmdPkt4(0x0e62u, 1u)); emit(0u);                  // VPC_MODE_CNTL
  emit(kmdPkt4(0x0ec2u, 1u)); emit((1u << 4u) | (1u << 2u) | 0x8u); // SP_MODE_CNTL
  emit(kmdPkt4(0x0f02u, 1u)); emit(0x00000444u | (hbb << 7u));      // TPL1_MODE_CNTL
  emit(kmdPkt4(0x0e06u, 1u)); emit(1u);                  // HLSQ_MODE_CNTL
  emit(kmdPkt4(0x0e00u, 2u)); emit(0x80u); emit(0u);     // HLSQ_TIMEOUT_THRESHOLD_0/1
  emit(kmdPkt4(0x0e60u, 1u)); emit((1u << 10u) | (1u << 23u)); // VPC_DBG_ECO_CNTL (ALLFLATOPTDIS | LMLOADKILLDIS)
  emit(kmdPkt4(0xe2a2u, 1u)); emit(1u);                  // VPC_SO_OVERRIDE (SO_DISABLE)
  emit(kmdPkt4(0xe2a1u, 1u)); emit(0u);                  // VPC_SO_BUF_CNTL
  emit(kmdPkt4(0xe2a0u, 1u)); emit(0xffu);               // VPC_FS_PRIMITIVEID_CNTL
  emit(kmdPkt4(0xe38cu, 1u)); emit(0xffffffffu);         // PC_RESTART_INDEX
  emit(kmdPkt4(0xe388u, 1u)); emit(0x12u);               // PC_RASTER_CNTL
  emit(kmdPkt4(0xe38du, 3u)); emit(0u); emit(0u); emit(0u); // PC_GS_LAYERED / GS_PARAM / HS_PARAM
  emit(kmdPkt4(0xe764u, 1u)); emit(0u);                  // TPL1_TP_FS_ROTATION_CNTL
  emit(kmdPkt4(0xe004u, 1u)); emit(0u);                  // GRAS_CL_ARRAY_SIZE
  emit(kmdPkt4(0xe093u, 1u)); emit(0u);                  // GRAS_SU_LAYERED
  emit(kmdPkt4(0xe099u, 1u)); emit(0u);                  // GRAS_SU_CONSERVATIVE_RAS_CNTL
  emit(kmdPkt4(0xe292u, 2u)); emit(0u); emit(0u);        // UNKNOWN_E292/E293
  emit(kmdPkt4(0xe5abu, 1u)); emit(0u);                  // UNKNOWN_E5AB
  emit(kmdPkt4(0xe5c2u, 1u)); emit(0u);                  // UNKNOWN_E5C2
  emit(kmdPkt4(0xe5dbu, 1u)); emit(0u);                  // UNKNOWN_E5DB
  emit(kmdPkt4(0xe600u, 1u)); emit(0u);                  // SP_HS_CTRL_REG0
  emit(kmdPkt4(0xe640u, 1u)); emit(0u);                  // SP_GS_CTRL_REG0
  emit(kmdPkt4(0xe700u, 4u)); emit(0u); emit(0u); emit(0u); emit(0u); // TPL1_VS_TEX_COUNT..
  emit(kmdPkt4(0xe750u, 2u)); emit(0u); emit(0u);        // TPL1_FS_TEX_COUNT..
  emit(kmdPkt4(0xe7c0u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7c5u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7cau, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7cfu, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7d4u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7d9u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe21cu, 1u)); emit(0u);                  // RB_CLEAR_CNTL

  // Clipper, Rasterizer, Viewport (64x64), Scissors
  emit(kmdPkt4(0xe000u, 1u)); emit(0x80u);               // GRAS_CL_CNTL (VP_CLIP_CODE_IGNORE)
  emit(kmdPkt4(0xe006u, 1u)); emit(0u);                  // GRAS_CL_GUARDBAND_CLIP_ADJ
  emit(kmdPkt4(0xe090u, 1u)); emit(0u);                  // GRAS_SU_CNTL (no culling)
  emit(kmdPkt4(0xe091u, 2u)); emit(0x3ff00010u); emit(8u); // GRAS_SU_POINT_MINMAX / SIZE
  emit(kmdPkt4(0xe0a0u, 2u)); emit(0x00000008u); emit(0u); // GRAS_SC_CNTL (0x8!) / BIN_CNTL
  emit(kmdPkt4(0xe0a4u, 1u)); emit(0u);                  // GRAS_SC_SCREEN_SCISSOR_CNTL

  emit(kmdPkt4(0xe010u, 6u));                            // GRAS_CL_VPORT_XOFFSET..ZSCALE
  emit(0x42000000u); emit(0x42000000u);                  // xoff=32.0f, xscale=32.0f
  emit(0x42000000u); emit(0x42000000u);                  // yoff=32.0f, yscale=32.0f
  emit(0x3f000000u); emit(0x3f000000u);                  // zoff=0.5f,  zscale=0.5f

  const uint32_t br63 = (kW - 1u) | ((kH - 1u) << 16u);
  emit(kmdPkt4(0xe0eau, 2u)); emit(0u); emit(br63);      // GRAS_SC_WINDOW_SCISSOR_TL/BR
  emit(kmdPkt4(0xe0aau, 2u)); emit(0u); emit(br63);      // GRAS_SC_SCREEN_SCISSOR_TL/BR_0
  emit(kmdPkt4(0xe0cau, 2u)); emit(0u); emit(br63);      // GRAS_SC_VIEWPORT_SCISSOR_TL/BR_0
  emit(kmdPkt4(0xe211u, 2u)); emit(0u); emit(br63);      // RB_RESOLVE_CNTL_1/2
  emit(kmdPkt4(0xe1d0u, 1u)); emit(0u);                  // RB_WINDOW_OFFSET

  // MSAA disabled (1x)
  emit(kmdPkt4(0xe704u, 2u)); emit(0u); emit(4u);        // TPL1_TP_RAS/DEST_MSAA_CNTL
  emit(kmdPkt4(0xe142u, 2u)); emit(0u); emit(4u);        // RB_RAS/DEST_MSAA_CNTL
  emit(kmdPkt4(0xe0a2u, 2u)); emit(0u); emit(4u);        // GRAS_SC_RAS/DEST_MSAA_CNTL

  // Depth / Stencil / Alpha / Blend disabled
  emit(kmdPkt4(0xe1b2u, 5u)); emit(0u); emit(0u); emit(0u); emit(0u); emit(0u); // RB_DEPTH_BUFFER_INFO
  emit(kmdPkt4(0xe098u, 1u)); emit(0u);                  // GRAS_SU_DEPTH_BUFFER_INFO
  emit(kmdPkt4(0xe100u, 1u)); emit(0u);                  // GRAS_LRZ_CNTL
  emit(kmdPkt4(0xe1b1u, 1u)); emit(0u);                  // RB_DEPTH_CNTL
  emit(kmdPkt4(0xe1b0u, 1u)); emit(0u);                  // RB_DEPTH_PLANE_CNTL
  emit(kmdPkt4(0xe094u, 1u)); emit(0u);                  // GRAS_SU_DEPTH_PLANE_CNTL
  emit(kmdPkt4(0xe1c0u, 2u)); emit(0u); emit(0u);        // RB_STENCIL_CONTROL / INFO
  emit(kmdPkt4(0xe1a8u, 1u)); emit(0u);                  // RB_ALPHA_CONTROL

  // MRT0 = 64x64 RGBA8 linear at rtIova
  emit(kmdPkt4(0xe152u, 5u));                            // RB_MRT_BUF_INFO(0)..BASE_HI
  emit(0x30u);                                           // RB5_R8G8B8A8_UNORM, TILE5_LINEAR, WZYX
  emit(kPitch >> 6u);                                    // RB_MRT_PITCH (4)
  emit(kSurfBytes >> 6u);                                // RB_MRT_ARRAY_PITCH (256)
  emit(static_cast<uint32_t>(rtIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(rtIova >> 32u));
  emit(kmdPkt4(0xe243u, 4u)); emit(0u); emit(0u); emit(0u); emit(0u); // RB_MRT_FLAG_BUFFER(0)
  emit(kmdPkt4(0xe5d3u, 1u)); emit(0x30u);               // SP_FS_MRT_REG(0)
  emit(kmdPkt4(0xe150u, 2u)); emit((12u << 3u) | (0xfu << 7u)); emit(0u); // RB_MRT_CONTROL(0) / BLEND
  emit(kmdPkt4(0xe1a9u, 1u)); emit(0xffffu << 16u);      // RB_BLEND_CNTL (SAMPLE_MASK=0xffff)
  emit(kmdPkt4(0xe5c9u, 1u)); emit(1u << 8u);            // SP_BLEND_CNTL (UNK8)
  emit(kmdPkt4(0xe147u, 1u)); emit(0xfu);                // RB_RENDER_COMPONENTS (RT0=0xf)
  emit(kmdPkt4(0xe141u, 1u)); emit(0x00000008u);         // RB_RENDER_CNTL
  emit(kmdPkt4(0xe146u, 1u)); emit(1u);                  // RB_FS_OUTPUT_CNTL (MRT=1 — must match SP_FS_OUTPUT_CNTL!)
  emit(kmdPkt4(0xe5cau, 1u)); emit(1u | (0xfcu << 5u) | (0xfcu << 13u)); // SP_FS_OUTPUT_CNTL (MRT=1)
  emit(kmdPkt4(0xe070u, 2u)); emit(0u); emit(0x3f800000u); // GRAS_CL_VIEWPORT_ZCLAMP_NEAR/FAR
  emit(kmdPkt4(0xe200u, 2u)); emit(0u); emit(0x3f800000u); // RB_VIEWPORT_ZCLAMP_NEAR/FAR
  emit(kmdPkt4(0xe095u, 3u)); emit(0u); emit(0u); emit(0u); // GRAS_SU_POLY_OFFSET_SCALE/OFFSET/CLAMP
  emit(kmdPkt4(0xe2a2u, 2u)); emit(0u); emit(0u);        // VPC_SO_OVERRIDE=0 (sysmem), VPC_SO_CNTL=0
  emit(kmdPkt4(0xe751u, 1u)); emit(0u);                  // TPL1_CS_TEX_COUNT=0
  emit(kmdPkt4(0xe5cbu, 8u));                            // SP_FS_OUTPUT_REG(0..7)
  emit(0u); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu);

  // Shaders (VS instroff=0, FS instroff=64-1=63 matching Mesa fd5_program.c setup_stages!)
  constexpr uint32_t kFsOff = (63u << 8u);
  emit(kmdPkt4(0xe58au, 1u)); emit(0u);                  // SP_VS_CONFIG_MAX_CONST
  emit(kmdPkt4(0xe58bu, 1u)); emit(0u);                  // SP_FS_CONFIG_MAX_CONST
  emit(kmdPkt4(0xe78bu, 5u)); emit(1u); emit(kFsOff | 1u); emit(kFsOff); emit(kFsOff); emit(kFsOff); // HLSQ_VS..GS_CONFIG
  emit(kmdPkt4(0xe790u, 1u)); emit(0u);                  // HLSQ_CS_CONFIG
  emit(kmdPkt4(0xe791u, 5u)); emit(1u << 1u); emit(1u << 1u); emit(0u); emit(0u); emit(0u); // HLSQ_VS..GS_CNTL
  emit(kmdPkt4(0xe584u, 5u)); emit(1u); emit(kFsOff | 1u); emit(kFsOff); emit(kFsOff); emit(kFsOff); // SP_VS..GS_CONFIG
  emit(kmdPkt4(0xe589u, 1u)); emit(0u);                  // SP_CS_CONFIG
  emit(kmdPkt4(0xe7c3u, 2u)); emit(0u); emit(1u);        // HLSQ_VS_CONSTLEN / INSTRLEN
  emit(kmdPkt4(0xe7d7u, 2u)); emit(0u); emit(1u);        // HLSQ_FS_CONSTLEN / INSTRLEN
  emit(kmdPkt4(0xe7c8u, 2u)); emit(0u); emit(0u);        // HS
  emit(kmdPkt4(0xe7cdu, 2u)); emit(0u); emit(0u);        // DS
  emit(kmdPkt4(0xe7d2u, 2u)); emit(0u); emit(0u);        // GS
  emit(kmdPkt4(0xe7dcu, 2u)); emit(0u); emit(0u);        // CS

  emit(kmdPkt4(0xe590u, 1u)); emit((1u << 10u) | (1u << 2u) | 0x2u); // SP_VS_CTRL_REG0 (full=1, buf=1)
  emit(kmdPkt4(0xe5acu, 6u));                            // SP_VS_OBJ_START + pvtmem
  emit(static_cast<uint32_t>(vsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(vsIova >> 32u));
  emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt7(0x30u, 3u));                              // CP_LOAD_STATE4 (VS shader, indirect, 1 unit)
  emit((2u << 16u) | (8u << 18u) | (1u << 22u));
  emit(static_cast<uint32_t>(vsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(vsIova >> 32u));

  emit(kmdPkt4(0xe5c3u, 6u));                            // SP_FS_OBJ_START + pvtmem
  emit(static_cast<uint32_t>(fsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(fsIova >> 32u));
  emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt7(0x30u, 3u));                              // CP_LOAD_STATE4 (FS shader, indirect, 1 unit)
  emit((2u << 16u) | (0xcu << 18u) | (1u << 22u));
  emit(static_cast<uint32_t>(fsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(fsIova >> 32u));

  emit(kmdPkt4(0xe784u, 5u));                            // HLSQ_CONTROL_0..4
  emit(0x00000880u); emit(63u); emit(0xfcfcfcfcu); emit(0xfcfcfcfcu); emit(0xfcfcfcfcu);
  emit(kmdPkt4(0xe5c0u, 1u)); emit(0x40002u | (1u << 2u) | (1u << 10u)); // SP_FS_CTRL_REG0 (full=1, buf=1)
  emit(kmdPkt4(0xe78au, 1u)); emit(0x020fffffu);         // HLSQ_UPDATE_CNTL
  emit(kmdPkt4(0xe298u, 1u)); emit(0x0000ffffu);         // VPC_GS_SIV_CNTL
  emit(kmdPkt4(0xe580u, 1u)); emit(0x10u);               // SP_SP_CNTL
  emit(kmdPkt4(0xe005u, 1u)); emit(0u);                  // GRAS_CNTL
  emit(kmdPkt4(0xe144u, 2u)); emit(0u); emit(0u);        // RB_RENDER_CONTROL0/1

  // VS -> VPC linkage (position only at r0.xyzw -> loc 0, stride=4)
  emit(kmdPkt4(0xe294u, 4u)); emit(0xffffffffu); emit(0xffffffffu); emit(0xffffffffu); emit(0xffffffffu);
  emit(kmdPkt4(0xe593u, 1u)); emit((0xfu << 8u) | (0xfcu << 16u)); // SP_VS_OUT_REG(0)
  emit(kmdPkt4(0xe5a3u, 1u)); emit(0xffffff00u);         // SP_VS_VPC_DST_REG(0)
  emit(kmdPkt4(0xe592u, 1u)); emit(1u);                  // SP_PRIMITIVE_CNTL (VSOUT=1)
  emit(kmdPkt4(0xe280u, 1u)); emit(4u | 0x10000u);       // VPC_CNTL_0 (STRIDE_IN_VPC=4)
  emit(kmdPkt4(0xe29du, 1u)); emit(0xffu << 8u);         // VPC_PACK (NUMNONPOSVAR=0, PSIZELOC=0xff)
  emit(kmdPkt4(0xe384u, 1u)); emit(4u);                  // PC_PRIMITIVE_CNTL (STRIDE_IN_VPC=4)
  emit(kmdPkt4(0xe385u, 1u)); emit(0u);                  // PC_PRIM_VTX_CNTL
  emit(kmdPkt4(0xe282u, 8u));
  for (uint32_t i = 0u; i < 8u; ++i) emit(0u);
  emit(kmdPkt4(0xe28au, 8u));
  for (uint32_t i = 0u; i < 8u; ++i) emit(0u);
  emit(kmdPkt4(0xe001u, 1u)); emit(0u);                  // GRAS_VS_CL_CNTL
  emit(kmdPkt4(0xe29au, 1u)); emit(0x00ffff00u);         // VPC_CLIP_CNTL
  emit(kmdPkt4(0xe389u, 1u)); emit(0u);                  // PC_CLIP_CNTL

  // VFD Vertex Fetch (1 attribute: VFMT5_32_32_FLOAT -> r0.xy, stride 8B)
  emit(kmdPkt4(0xe400u, 1u)); emit(1u);                  // VFD_CONTROL_0 (VTXCNT=1)
  emit(kmdPkt4(0xe401u, 5u));
  emit(0x00fcfcfcu); emit(0x0000fcfcu); emit(0x0000fcfcu); emit(0x000000fcu); emit(0u);
  emit(kmdPkt4(0xe408u, 2u)); emit(0u); emit(0u);        // VFD_INDEX_OFFSET / INSTANCE_START
  emit(kmdPkt4(0xe40au, 4u));                            // VFD_FETCH(0): base_lo, base_hi, size=24, stride=8
  emit(static_cast<uint32_t>(vbIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(vbIova >> 32u));
  emit(24u);
  emit(8u);
  emit(kmdPkt4(0xe48au, 2u));                            // VFD_DECODE(0) + STEP_RATE
  emit((0x67u << 20u) | (1u << 30u) | (1u << 31u));      // VFMT5_32_32_FLOAT | UNK30 | FLOAT
  emit(1u);
  emit(kmdPkt4(0xe4cau, 1u)); emit(0x3u);                // VFD_DEST_CNTL(0): WRITEMASK=0x3, REGID=r0.x(0)

  // CP_DRAW_INDX_OFFSET (0x38, 3 dwords): DI_PT_TRILIST(4) | AUTO_INDEX(2<<6) | INDEX4_SIZE_32_BIT(2<<10), 1 inst, 3 verts
  emit(kmdPkt7(0x38u, 3u));
  emit(4u | (2u << 6u) | (2u << 10u));
  emit(1u);
  emit(3u);

  // Match fd5_emit_sysmem_fini
  emit(kmdPkt7(0x1du, 1u)); emit(0u);

  kmdDcacheCleanInv(vs, 128u);
  kmdDcacheCleanInv(fs, 128u);
  kmdDcacheCleanInv(vb, 64u);
  kmdDcacheCleanInv(rt, kSurfBytes);
  kmdDcacheCleanInv(ib, n * sizeof(uint32_t));

  NativeAdrenoAbiSubmit *sub = IONewZero(NativeAdrenoAbiSubmit, 1);
  if (!sub) { uc->clientClose(); uc->release(); return; }
  sub->buffer_count      = 1u;
  sub->queue             = 0ULL;
  sub->buffers[0].handle = rIb.handle;
  sub->buffers[0].iova   = ibIova;
  sub->buffers[0].bytes  = static_cast<uint64_t>(n) * sizeof(uint32_t);

  NativeAdrenoAbiSubmitReply subRep = {};
  rc = uc->dispatchAbi(NativeAdrenoMethodSubmit, sub, sizeof(*sub), &subRep, sizeof(subRep));
  IODelete(sub, NativeAdrenoAbiSubmit, 1);

  if (rc == kIOReturnSuccess) {
    NativeAdrenoAbiWaitFence wf = {subRep.fence, 500000000ULL};
    rc = uc->dispatchAbi(NativeAdrenoMethodWaitFence, &wf, sizeof(wf), nullptr, 0);
  }

  kmdDcacheCleanInv(rt, kSurfBytes);
  uint32_t insideOk = 0u, insideTot = 0u, outsideOk = 0u, outsideTot = 0u;
  auto matchColor = [](uint32_t px) -> bool {
    const uint32_t r = (px >> 0u) & 0xffu;
    const uint32_t g = (px >> 8u) & 0xffu;
    const uint32_t b = (px >> 16u) & 0xffu;
    const uint32_t a = (px >> 24u) & 0xffu;
    return (r >= 0x3eu && r <= 0x42u) &&
           (g >= 0x7eu && g <= 0x82u) &&
           (b >= 0xbdu && b <= 0xc2u) &&
           (a == 0xffu);
  };
  for (uint32_t y = 0u; y < kH; ++y) {
    for (uint32_t x = 0u; x < kW; ++x) {
      const uint32_t px = rt[y * kW + x];
      if (x + y <= 61u) {
        ++insideTot;
        if (matchColor(px)) ++insideOk;
      } else if (x + y >= 65u) {
        ++outsideTot;
        if (px == kSentinel) ++outsideOk;
      }
    }
  }
  const uint32_t pxIn0 = rt[0];
  const uint32_t pxInM = rt[10u * kW + 10u];
  const uint32_t pxOut = rt[50u * kW + 50u];

  absolutetime_to_nanoseconds(mach_absolute_time(), &t1Ns);
  const uint32_t dtUs = (t1Ns > t0Ns) ? static_cast<uint32_t>((t1Ns - t0Ns) / 1000ULL) : 0u;
  const bool pass = (rc == kIOReturnSuccess && insideOk == insideTot && outsideOk == outsideTot && insideTot > 0u);

  // Only unmap & free BOs if the GPU fence completed cleanly (never unmap/free pages while GPU is busy!)
  if (rc == kIOReturnSuccess) {
    uc->clientClose();
    uc->release();
  }

  r11_gpu_note_3d_stats(pass ? 1u : 0u, insideOk, outsideOk, dtUs);
  char hangBuf[160] = {};
  if (rc != kIOReturnSuccess) r11_gpu_dump_hang_state(hangBuf, sizeof(hangBuf));
  snprintf(buf, sizeof(buf),
           "\r\n[gpu-3d] %s ib_dw=%u fence=%llu in=%u/%u out=%u/%u px(0=%08x 10,10=%08x 50,50=%08x) dt=%uus rc=%08x %s\r\n",
           pass ? "PASS_3D_SHADER" : "FAIL_3D_SHADER",
           n, static_cast<unsigned long long>(subRep.fence),
           insideOk, insideTot, outsideOk, outsideTot,
           pxIn0, pxInM, pxOut, dtUs, static_cast<uint32_t>(rc), hangBuf);
  kmdUsbPrint(buf);
  IOLog("%s", buf + 2);
}

extern "C" void r11_gpu_kmd_run_b3_selftest(void) {
  char buf[384];
  if (!gKmd.published || !gKmd.service) {
    kmdUsbPrint("\r\n[gpu-b3] KMD not published yet\r\n");
    return;
  }

  uint64_t t0Ns = 0, t1Ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &t0Ns);

  // 1) Verify IOAcceleratorES -> AGXAccelerator -> NativeAdrenoGpu ancestry & MetalPluginName contract
  IOAcceleratorES *asAccelEs = OSDynamicCast(IOAcceleratorES, gKmd.service);
  AGXAccelerator  *asAgx     = OSDynamicCast(AGXAccelerator,  gKmd.service);
  OSMetaClassBase *metaEs    = gKmd.service->metaCast("IOAcceleratorES");
  OSMetaClassBase *metaAgx   = gKmd.service->metaCast("AGXAccelerator");
  OSObject        *plugObj   = gKmd.service->copyProperty("MetalPluginName");
  OSString        *plugStr   = OSDynamicCast(OSString, plugObj);
  const bool pluginOk = (plugStr != nullptr && plugStr->isEqualTo("NativeAdrenoMetal"));
  if (plugObj) plugObj->release();

  // Verify foreign IOGPU open (type = 1) is cleanly rejected
  IOUserClient *foreignUc = nullptr;
  const IOReturn foreignRc = gKmd.service->newUserClient(kernel_task, nullptr, 1u, nullptr, &foreignUc);
  if (foreignUc) foreignUc->release();
  const bool accelOk = (asAccelEs != nullptr && asAgx != nullptr &&
                        metaEs != nullptr && metaAgx != nullptr &&
                        pluginOk && foreignRc == kIOReturnUnsupported);

  // 2) Zero-Copy IOSurface (kIOMemoryKernelUserShared) 3D Hardware Render Target Proof
  constexpr uint32_t kW = 64u, kH = 64u, kPitch = kW * 4u, kSurfBytes = kPitch * kH;
  IOBufferMemoryDescriptor *surfDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, kSurfBytes, 4096ULL);
  if (!accelOk || !surfDesc) {
    if (surfDesc) surfDesc->release();
    snprintf(buf, sizeof(buf),
             "\r\n[gpu-b3] FAIL accelOk=%d (es=%d agx=%d mes=%d magx=%d plug=%d frc=%08x) surfDesc=%p\r\n",
             accelOk ? 1 : 0, asAccelEs ? 1 : 0, asAgx ? 1 : 0, metaEs ? 1 : 0, metaAgx ? 1 : 0,
             pluginOk ? 1 : 0, static_cast<uint32_t>(foreignRc), surfDesc);
    kmdUsbPrint(buf);
    return;
  }

  uint32_t *surfCpu = reinterpret_cast<uint32_t *>(surfDesc->getBytesNoCopy());
  constexpr uint32_t kSentinel = 0x55667788u;
  for (uint32_t i = 0u; i < kW * kH; ++i) surfCpu[i] = kSentinel;
  kmdDcacheCleanInv(surfCpu, kSurfBytes);

  IOUserClient *rawUc = nullptr;
  IOReturn rc = gKmd.service->newUserClient(kernel_task, nullptr, kPluginOpenType, nullptr, &rawUc);
  AGXDeviceUserClient *uc = OSDynamicCast(AGXDeviceUserClient, rawUc);
  if (rc != kIOReturnSuccess || !uc) {
    if (rawUc) rawUc->release();
    surfDesc->release();
    return;
  }

  NativeAdrenoAbiDeviceInfo info = {};
  rc = uc->dispatchAbi(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &info, sizeof(info));

  // Import the shared IOSurface descriptor zero-copy into AGXDeviceUserClient!
  uint64_t surfHandle = 0ULL;
  if (rc == kIOReturnSuccess) {
    rc = uc->importSurfaceDescriptor(surfDesc, kSurfBytes, &surfHandle);
  }

  NativeAdrenoAbiBoAlloc alloc4k = {4096ULL, 12u, 0u};
  NativeAdrenoAbiBoAllocReply rIb = {}, rVs = {}, rFs = {}, rVb = {};
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rIb, sizeof(rIb));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rVs, sizeof(rVs));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rFs, sizeof(rFs));
  if (rc == kIOReturnSuccess) rc = uc->dispatchAbi(NativeAdrenoMethodBoAlloc, &alloc4k, sizeof(alloc4k), &rVb, sizeof(rVb));

  const uint64_t ibIova   = info.va_start + 0x200000ULL;
  const uint64_t vsIova   = info.va_start + 0x210000ULL;
  const uint64_t fsIova   = info.va_start + 0x220000ULL;
  const uint64_t vbIova   = info.va_start + 0x230000ULL;
  const uint64_t surfIova = info.va_start + 0x240000ULL;

  NativeAdrenoAbiBoMap maps[5] = {
      {rIb.handle, ibIova,   1u, 0u, 2u, 0u},
      {rVs.handle, vsIova,   1u, 0u, 2u, 0u},
      {rFs.handle, fsIova,   1u, 0u, 2u, 0u},
      {rVb.handle, vbIova,   1u, 0u, 2u, 0u},
      {surfHandle, surfIova, 3u, 0u, 2u, 0u},
  };
  NativeAdrenoAbiBoMapReply mr = {};
  for (uint32_t i = 0u; i < 5u && rc == kIOReturnSuccess; ++i) {
    rc = uc->dispatchAbi(NativeAdrenoMethodBoMap, &maps[i], sizeof(maps[i]), &mr, sizeof(mr));
  }

  uint32_t *ib = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(rIb.handle));
  uint64_t *vs = reinterpret_cast<uint64_t *>(uc->kernelBoVirt(rVs.handle));
  uint64_t *fs = reinterpret_cast<uint64_t *>(uc->kernelBoVirt(rFs.handle));
  uint32_t *vb = reinterpret_cast<uint32_t *>(uc->kernelBoVirt(rVb.handle));
  if (rc != kIOReturnSuccess || !ib || !vs || !fs || !vb) {
    uc->clientClose(); uc->release(); surfDesc->release();
    return;
  }

  for (uint32_t i = 0u; i < 16u; ++i) vs[i] = ir3Nop();
  vs[0] = ir3MovF32Imm(2u, 0x00000000u);
  vs[1] = ir3MovF32Imm(3u, 0x3f800000u);
  vs[6] = ir3End();

  // Stage B3 distinct color: RGBA = (0.75, 0.25, 0.50, 1.00) -> ~0xFF8040BF in memory
  for (uint32_t i = 0u; i < 16u; ++i) fs[i] = ir3Nop();
  fs[0] = ir3MovF32Imm(0u, 0x3f400000u); // 0.75f (~0xBF)
  fs[1] = ir3MovF32Imm(1u, 0x3e800000u); // 0.25f (~0x40)
  fs[2] = ir3MovF32Imm(2u, 0x3f000000u); // 0.50f (~0x80)
  fs[3] = ir3MovF32Imm(3u, 0x3f800000u); // 1.00f (0xFF)
  fs[8] = ir3End();

  vb[0] = 0xbf800000u; vb[1] = 0xbf800000u;
  vb[2] = 0x3f800000u; vb[3] = 0xbf800000u;
  vb[4] = 0xbf800000u; vb[5] = 0x3f800000u;

  uint32_t n = 0u;
  auto emit = [&](uint32_t w) { ib[n++] = w; };
  constexpr uint32_t hbb = 1u;

  emit(kmdPkt7(0x6cu, 5u)); emit(1u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt7(0x26u, 0u));
  emit(kmdPkt4(0x0e91u, 5u)); emit(0u); emit(0u); emit(0u); emit(0u); emit(0x00000012u);
  emit(kmdPkt7(0x26u, 0u));
  emit(kmdPkt4(0xe78au, 1u)); emit(0x000fffffu);
  emit(kmdPkt4(0xe100u, 1u)); emit(1u);
  emit(kmdPkt7(0x46u, 1u));   emit(0x26u);
  emit(kmdPkt4(0xe100u, 1u)); emit(0u);
  emit(kmdPkt7(0x1du, 1u)); emit(0u);
  emit(kmdPkt7(0x46u, 1u)); emit(0x19u);
  emit(kmdPkt7(0x43u, 3u)); emit(1u << 18u); emit(0u); emit(0u);
  emit(kmdPkt7(0x64u, 1u)); emit(1u);

  emit(kmdPkt4(0xe3b0u, 1u)); emit(1u);
  emit(kmdPkt4(0xe4f0u, 1u)); emit(1u);
  emit(kmdPkt7(0x26u, 0u));
  emit(kmdPkt4(0x0cc7u, 1u)); emit(64u << 21u);
  emit(kmdPkt4(0xe140u, 1u)); emit(1u << 17u);
  emit(kmdPkt4(0x0cc6u, 1u)); emit(0x40u | (hbb << 1u));
  emit(kmdPkt4(0x0cc4u, 1u)); emit(0x00100200u);
  emit(kmdPkt4(0x0e42u, 1u)); emit(0u);
  emit(kmdPkt4(0x0d02u, 1u)); emit(0x1fu);
  emit(kmdPkt4(0x0e62u, 1u)); emit(0u);
  emit(kmdPkt4(0x0ec2u, 1u)); emit((1u << 4u) | (1u << 2u) | 0x8u);
  emit(kmdPkt4(0x0f02u, 1u)); emit(0x00000444u | (hbb << 7u));
  emit(kmdPkt4(0x0e06u, 1u)); emit(1u);
  emit(kmdPkt4(0x0e00u, 2u)); emit(0x80u); emit(0u);
  emit(kmdPkt4(0x0e60u, 1u)); emit((1u << 10u) | (1u << 23u));
  emit(kmdPkt4(0xe2a2u, 1u)); emit(1u);
  emit(kmdPkt4(0xe2a1u, 1u)); emit(0u);
  emit(kmdPkt4(0xe2a0u, 1u)); emit(0xffu);
  emit(kmdPkt4(0xe38cu, 1u)); emit(0xffffffffu);
  emit(kmdPkt4(0xe388u, 1u)); emit(0x12u);
  emit(kmdPkt4(0xe38du, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe764u, 1u)); emit(0u);
  emit(kmdPkt4(0xe004u, 1u)); emit(0u);
  emit(kmdPkt4(0xe093u, 1u)); emit(0u);
  emit(kmdPkt4(0xe099u, 1u)); emit(0u);
  emit(kmdPkt4(0xe292u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe5abu, 1u)); emit(0u);
  emit(kmdPkt4(0xe5c2u, 1u)); emit(0u);
  emit(kmdPkt4(0xe5dbu, 1u)); emit(0u);
  emit(kmdPkt4(0xe600u, 1u)); emit(0u);
  emit(kmdPkt4(0xe640u, 1u)); emit(0u);
  emit(kmdPkt4(0xe700u, 4u)); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe750u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7c0u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7c5u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7cau, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7cfu, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7d4u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7d9u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe21cu, 1u)); emit(0u);

  emit(kmdPkt4(0xe000u, 1u)); emit(0x80u);
  emit(kmdPkt4(0xe006u, 1u)); emit(0u);
  emit(kmdPkt4(0xe090u, 1u)); emit(0u);
  emit(kmdPkt4(0xe091u, 2u)); emit(0x3ff00010u); emit(8u);
  emit(kmdPkt4(0xe0a0u, 2u)); emit(0x00000008u); emit(0u);
  emit(kmdPkt4(0xe0a4u, 1u)); emit(0u);

  emit(kmdPkt4(0xe010u, 6u));
  emit(0x42000000u); emit(0x42000000u);
  emit(0x42000000u); emit(0x42000000u);
  emit(0x3f000000u); emit(0x3f000000u);

  const uint32_t br63 = (kW - 1u) | ((kH - 1u) << 16u);
  emit(kmdPkt4(0xe0eau, 2u)); emit(0u); emit(br63);
  emit(kmdPkt4(0xe0aau, 2u)); emit(0u); emit(br63);
  emit(kmdPkt4(0xe0cau, 2u)); emit(0u); emit(br63);
  emit(kmdPkt4(0xe211u, 2u)); emit(0u); emit(br63);
  emit(kmdPkt4(0xe1d0u, 1u)); emit(0u);

  emit(kmdPkt4(0xe704u, 2u)); emit(0u); emit(4u);
  emit(kmdPkt4(0xe142u, 2u)); emit(0u); emit(4u);
  emit(kmdPkt4(0xe0a2u, 2u)); emit(0u); emit(4u);

  emit(kmdPkt4(0xe1b2u, 5u)); emit(0u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe098u, 1u)); emit(0u);
  emit(kmdPkt4(0xe100u, 1u)); emit(0u);
  emit(kmdPkt4(0xe1b1u, 1u)); emit(0u);
  emit(kmdPkt4(0xe1b0u, 1u)); emit(0u);
  emit(kmdPkt4(0xe094u, 1u)); emit(0u);
  emit(kmdPkt4(0xe1c0u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe1a8u, 1u)); emit(0u);

  // Bind Zero-Copy IOSurface at surfIova as RB_MRT_BUF_INFO(0) render target!
  emit(kmdPkt4(0xe152u, 5u));
  emit(0x30u);
  emit(kPitch >> 6u);
  emit(kSurfBytes >> 6u);
  emit(static_cast<uint32_t>(surfIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(surfIova >> 32u));
  emit(kmdPkt4(0xe243u, 4u)); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe5d3u, 1u)); emit(0x30u);
  emit(kmdPkt4(0xe150u, 2u)); emit((12u << 3u) | (0xfu << 7u)); emit(0u);
  emit(kmdPkt4(0xe1a9u, 1u)); emit(0xffffu << 16u);
  emit(kmdPkt4(0xe5c9u, 1u)); emit(1u << 8u);
  emit(kmdPkt4(0xe147u, 1u)); emit(0xfu);
  emit(kmdPkt4(0xe141u, 1u)); emit(0x00000008u);
  emit(kmdPkt4(0xe146u, 1u)); emit(1u);
  emit(kmdPkt4(0xe5cau, 1u)); emit(1u | (0xfcu << 5u) | (0xfcu << 13u));
  emit(kmdPkt4(0xe070u, 2u)); emit(0u); emit(0x3f800000u);
  emit(kmdPkt4(0xe200u, 2u)); emit(0u); emit(0x3f800000u);
  emit(kmdPkt4(0xe095u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe2a2u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe751u, 1u)); emit(0u);
  emit(kmdPkt4(0xe5cbu, 8u));
  emit(0u); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu);

  constexpr uint32_t kFsOff = (63u << 8u);
  emit(kmdPkt4(0xe58au, 1u)); emit(0u);
  emit(kmdPkt4(0xe58bu, 1u)); emit(0u);
  emit(kmdPkt4(0xe78bu, 5u)); emit(1u); emit(kFsOff | 1u); emit(kFsOff); emit(kFsOff); emit(kFsOff);
  emit(kmdPkt4(0xe790u, 1u)); emit(0u);
  emit(kmdPkt4(0xe791u, 5u)); emit(1u << 1u); emit(1u << 1u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt4(0xe584u, 5u)); emit(1u); emit(kFsOff | 1u); emit(kFsOff); emit(kFsOff); emit(kFsOff);
  emit(kmdPkt4(0xe589u, 1u)); emit(0u);
  emit(kmdPkt4(0xe7c3u, 2u)); emit(0u); emit(1u);
  emit(kmdPkt4(0xe7d7u, 2u)); emit(0u); emit(1u);
  emit(kmdPkt4(0xe7c8u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7cdu, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7d2u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe7dcu, 2u)); emit(0u); emit(0u);

  emit(kmdPkt4(0xe590u, 1u)); emit((1u << 10u) | (1u << 2u) | 0x2u);
  emit(kmdPkt4(0xe5acu, 6u));
  emit(static_cast<uint32_t>(vsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(vsIova >> 32u));
  emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt7(0x30u, 3u));
  emit((2u << 16u) | (8u << 18u) | (1u << 22u));
  emit(static_cast<uint32_t>(vsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(vsIova >> 32u));

  emit(kmdPkt4(0xe5c3u, 6u));
  emit(static_cast<uint32_t>(fsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(fsIova >> 32u));
  emit(0u); emit(0u); emit(0u); emit(0u);
  emit(kmdPkt7(0x30u, 3u));
  emit((2u << 16u) | (0xcu << 18u) | (1u << 22u));
  emit(static_cast<uint32_t>(fsIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(fsIova >> 32u));

  emit(kmdPkt4(0xe784u, 5u));
  emit(0x00000880u); emit(63u); emit(0xfcfcfcfcu); emit(0xfcfcfcfcu); emit(0xfcfcfcfcu);
  emit(kmdPkt4(0xe5c0u, 1u)); emit(0x40002u | (1u << 2u) | (1u << 10u));
  emit(kmdPkt4(0xe78au, 1u)); emit(0x020fffffu);
  emit(kmdPkt4(0xe298u, 1u)); emit(0x0000ffffu);
  emit(kmdPkt4(0xe580u, 1u)); emit(0x10u);
  emit(kmdPkt4(0xe005u, 1u)); emit(0u);
  emit(kmdPkt4(0xe144u, 2u)); emit(0u); emit(0u);

  emit(kmdPkt4(0xe294u, 4u)); emit(0xffffffffu); emit(0xffffffffu); emit(0xffffffffu); emit(0xffffffffu);
  emit(kmdPkt4(0xe593u, 1u)); emit((0xfu << 8u) | (0xfcu << 16u));
  emit(kmdPkt4(0xe5a3u, 1u)); emit(0xffffff00u);
  emit(kmdPkt4(0xe592u, 1u)); emit(1u);
  emit(kmdPkt4(0xe280u, 1u)); emit(4u | 0x10000u);
  emit(kmdPkt4(0xe29du, 1u)); emit(0xffu << 8u);
  emit(kmdPkt4(0xe384u, 1u)); emit(4u);
  emit(kmdPkt4(0xe385u, 1u)); emit(0u);
  emit(kmdPkt4(0xe282u, 8u)); for (uint32_t i = 0u; i < 8u; ++i) emit(0u);
  emit(kmdPkt4(0xe28au, 8u)); for (uint32_t i = 0u; i < 8u; ++i) emit(0u);
  emit(kmdPkt4(0xe001u, 1u)); emit(0u);
  emit(kmdPkt4(0xe29au, 1u)); emit(0x00ffff00u);
  emit(kmdPkt4(0xe389u, 1u)); emit(0u);

  emit(kmdPkt4(0xe400u, 1u)); emit(1u);
  emit(kmdPkt4(0xe401u, 5u));
  emit(0x00fcfcfcu); emit(0x0000fcfcu); emit(0x0000fcfcu); emit(0x000000fcu); emit(0u);
  emit(kmdPkt4(0xe408u, 2u)); emit(0u); emit(0u);
  emit(kmdPkt4(0xe40au, 4u));
  emit(static_cast<uint32_t>(vbIova & 0xffffffffULL));
  emit(static_cast<uint32_t>(vbIova >> 32u));
  emit(24u); emit(8u);
  emit(kmdPkt4(0xe48au, 2u));
  emit((0x67u << 20u) | (1u << 30u) | (1u << 31u));
  emit(1u);
  emit(kmdPkt4(0xe4cau, 1u)); emit(0x3u);

  emit(kmdPkt7(0x38u, 3u));
  emit(4u | (2u << 6u) | (2u << 10u));
  emit(1u); emit(3u);
  emit(kmdPkt7(0x1du, 1u)); emit(0u);

  kmdDcacheCleanInv(vs, 128u);
  kmdDcacheCleanInv(fs, 128u);
  kmdDcacheCleanInv(vb, 64u);
  kmdDcacheCleanInv(ib, n * sizeof(uint32_t));

  NativeAdrenoAbiSubmit *sub = IONewZero(NativeAdrenoAbiSubmit, 1);
  if (!sub) { uc->clientClose(); uc->release(); surfDesc->release(); return; }
  sub->buffer_count      = 1u;
  sub->queue             = 0ULL;
  sub->buffers[0].handle = rIb.handle;
  sub->buffers[0].iova   = ibIova;
  sub->buffers[0].bytes  = static_cast<uint64_t>(n) * sizeof(uint32_t);

  NativeAdrenoAbiSubmitReply subRep = {};
  rc = uc->dispatchAbi(NativeAdrenoMethodSubmit, sub, sizeof(*sub), &subRep, sizeof(subRep));
  IODelete(sub, NativeAdrenoAbiSubmit, 1);

  if (rc == kIOReturnSuccess) {
    NativeAdrenoAbiWaitFence wf = {subRep.fence, 500000000ULL};
    rc = uc->dispatchAbi(NativeAdrenoMethodWaitFence, &wf, sizeof(wf), nullptr, 0);
  }

  // Read back directly from the zero-copy IOSurface shared memory pointer!
  kmdDcacheCleanInv(surfCpu, kSurfBytes);
  uint32_t insideOk = 0u, insideTot = 0u, outsideOk = 0u, outsideTot = 0u;
  auto matchB3Color = [](uint32_t px) -> bool {
    const uint32_t r = (px >> 0u) & 0xffu;
    const uint32_t g = (px >> 8u) & 0xffu;
    const uint32_t b = (px >> 16u) & 0xffu;
    const uint32_t a = (px >> 24u) & 0xffu;
    return (r >= 0xbdu && r <= 0xc2u) &&
           (g >= 0x3eu && g <= 0x42u) &&
           (b >= 0x7eu && b <= 0x82u) &&
           (a == 0xffu);
  };
  for (uint32_t y = 0u; y < kH; ++y) {
    for (uint32_t x = 0u; x < kW; ++x) {
      const uint32_t px = surfCpu[y * kW + x];
      if (x + y <= 61u) {
        ++insideTot;
        if (matchB3Color(px)) ++insideOk;
      } else if (x + y >= 65u) {
        ++outsideTot;
        if (px == kSentinel) ++outsideOk;
      }
    }
  }
  const uint32_t px0 = surfCpu[0];
  const uint32_t pxOut = surfCpu[50u * kW + 50u];

  absolutetime_to_nanoseconds(mach_absolute_time(), &t1Ns);
  const uint32_t dtUs = (t1Ns > t0Ns) ? static_cast<uint32_t>((t1Ns - t0Ns) / 1000ULL) : 0u;
  const bool surf3dOk = (rc == kIOReturnSuccess && insideOk == insideTot && outsideOk == outsideTot && insideTot > 0u);

  if (rc == kIOReturnSuccess) {
    uc->clientClose();
    uc->release();
  }
  surfDesc->release();

  IOLockLock(gKmd.lock);
  gKmd.b3AccelOk  = accelOk ? 1u : 0u;
  gKmd.b3Surf3dOk = surf3dOk ? 1u : 0u;
  gKmd.b3Surf3dUs = dtUs;
  syncTelemetryLocked();
  IOLockUnlock(gKmd.lock);

  snprintf(buf, sizeof(buf),
           "\r\n[gpu-b3] %s accel=AGXAccelerator:IOAcceleratorES(%d) plugin=NativeAdrenoMetal "
           "zcopy_in=%u/%u out=%u/%u px(0=%08x 50,50=%08x) dt=%uus rc=%08x\r\n",
           (accelOk && surf3dOk) ? "PASS_B3_ACCEL_3D" : "FAIL_B3_ACCEL_3D",
           accelOk ? 1 : 0, insideOk, insideTot, outsideOk, outsideTot,
           px0, pxOut, dtUs, static_cast<uint32_t>(rc));
  kmdUsbPrint(buf);
  IOLog("%s", buf + 2);
}

extern "C" void r11_gpu_kmd_static_init(void) __asm__("__GLOBAL__sub_I_R11Adreno512Kmd.cpp");
static uint32_t gKmdStaticInited = 0u;
static void metalBundleStageWorker(void *, wait_result_t) {
  // 等待 /private/var/tmp 可写后再写入 bundle 并通过 bindfs 叠加到 /System/Library/Extensions。
  for (uint32_t tries = 0u; tries < 600u; ++tries) {
    if (r11_vfs_path_writable("/private/var/tmp") != 0) break;
    IOSleep(250);
  }
  if (r11_vfs_path_writable("/private/var/tmp") == 0) {
    r11_gpu_log("[gpu-b4] TIMEOUT waiting for writable /private/var/tmp");
    IOLog("[gpu-b4] TIMEOUT waiting for writable /private/var/tmp\n");
    return;
  }

  int rc = r11_vfs_mkdir("/private/var/tmp/ngpu", 0755u);
  if (rc != 0 && rc != 17 /* EEXIST */) {
    r11_gpu_log("[gpu-b4] FAIL mkdir ngpu rc=%d", rc);
    IOLockLock(gKmd.lock); gKmd.b4MountErr = rc; syncTelemetryLocked(); IOLockUnlock(gKmd.lock);
    return;
  }
  rc = r11_vfs_mkdir("/private/var/tmp/ngpu/NativeAdrenoMetal.bundle", 0755u);
  if (rc != 0 && rc != 17 /* EEXIST */) {
    r11_gpu_log("[gpu-b4] FAIL mkdir bundle rc=%d", rc);
    IOLockLock(gKmd.lock); gKmd.b4MountErr = rc; syncTelemetryLocked(); IOLockUnlock(gKmd.lock);
    return;
  }
  rc = r11_vfs_write_file("/private/var/tmp/ngpu/NativeAdrenoMetal.bundle/Info.plist",
                          kNativeAdrenoMetalPlist, sizeof(kNativeAdrenoMetalPlist), 0644u);
  if (rc != 0) {
    r11_gpu_log("[gpu-b4] FAIL write Info.plist rc=%d", rc);
    IOLockLock(gKmd.lock); gKmd.b4MountErr = rc; syncTelemetryLocked(); IOLockUnlock(gKmd.lock);
    return;
  }
  rc = r11_vfs_write_file("/private/var/tmp/ngpu/NativeAdrenoMetal.bundle/NativeAdrenoMetal",
                          kNativeAdrenoMetalBin, sizeof(kNativeAdrenoMetalBin), 0755u);
  if (rc != 0) {
    r11_gpu_log("[gpu-b4] FAIL write NativeAdrenoMetal rc=%d", rc);
    IOLockLock(gKmd.lock); gKmd.b4MountErr = rc; syncTelemetryLocked(); IOLockUnlock(gKmd.lock);
    return;
  }
  rc = r11_vfs_mount_bindfs("/private/var/tmp/ngpu", "/System/Library/Extensions");
  const int agxVis = r11_vfs_path_exists("/System/Library/Extensions/AGXMetalA11.bundle");
  const int ownVis = r11_vfs_path_exists("/System/Library/Extensions/NativeAdrenoMetal.bundle/NativeAdrenoMetal");

  IOLockLock(gKmd.lock);
  gKmd.b4MountErr      = rc;
  gKmd.b4BundleMounted = (rc == 0 && agxVis != 0 && ownVis != 0) ? 1u : 0u;
  syncTelemetryLocked();
  IOLockUnlock(gKmd.lock);

  r11_gpu_log("[gpu-b4] %s rc=%d agx11=%d own=%d bin=%zuB\n",
              (rc == 0 && agxVis && ownVis) ? "PASS_BUNDLE_MOUNT" : "FAIL_BUNDLE_MOUNT",
              rc, agxVis, ownVis, sizeof(kNativeAdrenoMetalBin));
  IOLog("[gpu-b4] %s bindfs(/private/var/tmp/ngpu -> /System/Library/Extensions) rc=%d agx11=%d own=%d bin=%zuB\n",
        (rc == 0 && agxVis && ownVis) ? "PASS_BUNDLE_MOUNT" : "FAIL_BUNDLE_MOUNT",
        rc, agxVis, ownVis, sizeof(kNativeAdrenoMetalBin));
}

extern "C" void r11_gpu_kmd_publish(void) {
  if (__atomic_exchange_n(&gKmdStaticInited, 1u, __ATOMIC_ACQ_REL) == 0u) {
    // 使用 preModLoad/postModLoad 注册 OSMetaClass 到 sAllClassesDict，
    // 确保 metaCast() 与 userspace IOServiceMatching() 能查到加速器和 UserClient 类。
    void *loadHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!loadHandle) {
      kmdUsbPrint("\r\n[gpu-kmd] OSMetaClass preModLoad failed\r\n");
      IOLog("[gpu-kmd] OSMetaClass preModLoad failed\n");
      return;
    }
    r11_gpu_kmd_static_init();
    const OSReturn mr = OSMetaClass::postModLoad(loadHandle);
    char mBuf[96];
    snprintf(mBuf, sizeof(mBuf), "\r\n[gpu-kmd] OSMetaClass postModLoad rc=%08x\r\n",
             static_cast<uint32_t>(mr));
    kmdUsbPrint(mBuf);
    IOLog("%s", mBuf + 2);
    if (mr != 0) {
      return;
    }
  }
  if (gKmd.published) return;
  gKmd.lock = IOLockAlloc();
  if (!gKmd.lock) return;

  NativeAdrenoGpu *svc = new NativeAdrenoGpu;
  if (!svc || !svc->init() || !svc->attach(IOService::getPlatform())) {
    if (svc) svc->release();
    return;
  }
  svc->setName("AGXAccelerator");
  svc->setProperty("IOClass", "AGXAccelerator");
  svc->setProperty("IOMatchCategory", "IOAccelerator");
  svc->setProperty("IOUserClientClass", "AGXDeviceUserClient");
  svc->setProperty("MetalPluginName", "NativeAdrenoMetal");
  svc->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
  svc->setProperty("NativeSandboxGrantProcess", "*");
  svc->setProperty("gpu-model", "Adreno 512");
  svc->setProperty("chip-id", kChipIdA512, 32);
  svc->setProperty("abi-version", NativeAdrenoAbiVersion, 32);
  svc->registerService();

  IOLockLock(gKmd.lock);
  gKmd.service   = svc;
  gKmd.published = true;
  syncTelemetryLocked();
  IOLockUnlock(gKmd.lock);

  IOLog("[gpu-kmd] AGXAccelerator : IOAcceleratorES published (Adreno 512 chip=%08x ABI v%u MetalPluginName=NativeAdrenoMetal)\n",
        kChipIdA512, NativeAdrenoAbiVersion);
  r11_gpu_kmd_run_selftest();
  r11_gpu_kmd_run_3d_selftest();
  r11_gpu_kmd_run_b3_selftest();

  /* Stage B4 改为通过 USB 命令 '4' 单独触发，便于隔离排查 KMD 与 bindfs 阶段。 */
}

static uint32_t gB4MountStarted = 0u;
extern "C" void r11_gpu_b4_mount(void) {
  if (!gKmd.published) {
    r11_gpu_log("[gpu-b4] KMD not published yet\n");
    return;
  }
  if (__atomic_exchange_n(&gB4MountStarted, 1u, __ATOMIC_ACQ_REL) != 0u) {
    r11_gpu_log("[gpu-b4] bundle mount already started\n");
    return;
  }
  thread_t th = THREAD_NULL;
  if (kernel_thread_start(&metalBundleStageWorker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
    thread_set_thread_name(th, "r11-b4-bundle");
    thread_deallocate(th);
  }
}
