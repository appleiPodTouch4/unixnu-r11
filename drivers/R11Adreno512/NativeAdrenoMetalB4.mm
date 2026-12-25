/*
 * NativeAdrenoMetalB4.mm — Stage B4 iOS 16.5 Userspace Metal Plugin for Adreno 512 (OPPO R11 / r11)
 *
 * 由真实 iOS 16.5 Metal.framework (_MTLRegisterDevices -> _getMetalPluginClassForService) 加载：
 *   1. 匹配 IOAcceleratorES (AGXAccelerator) -> 读取 MetalPluginName="NativeAdrenoMetal"
 *   2. 加载 /System/Library/Extensions/NativeAdrenoMetal.bundle/NativeAdrenoMetal
 *   3. 校验 [NativeAdrenoMetalDevice isSubclassOfClass:[_MTLDevice class]] == YES
 *   4. 在真实用户态进程中调用 [[NativeAdrenoMetalDevice alloc] initWithAcceleratorPort:port]
 *   5. 打开 AGXDeviceUserClient (0x4147)，分配 5 个 BO 并通过 SMMU 39-bit 与 IOConnectMapMemory64
 *      映射到用户态，提交真实 A5xx 3D ir3 shader 三角形 IB1，等待硬件 fence 并校验全部像素，
 *      通过 SetMetadata 回传结果后返回 nil 保持现有 UI 渲染不断。
 */
#include <stdint.h>
#include <stddef.h>
#include "NativeAdrenoABI.h"

extern "C" {
extern unsigned int mach_task_self_;
void *dlopen(const char *path, int mode);
void *dlsym(void *handle, const char *symbol);
int   dlclose(void *handle);
int   snprintf(char *str, size_t size, const char *fmt, ...);
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *b, int c, size_t len);
size_t strlen(const char *s);
const char *getprogname(void);
}

#define RTLD_NOW   0x2
#define RTLD_LOCAL 0x4

__attribute__((objc_root_class))
@interface NSObject
+ (id)alloc;
- (id)init;
@end

@interface _MTLDevice : NSObject
@end

@interface NativeAdrenoMetalDevice : _MTLDevice
- (id)initWithAcceleratorPort:(unsigned)port;
@end

namespace {

using IOServiceOpenFn  = int (*)(unsigned, unsigned, uint32_t, unsigned *);
using IOServiceCloseFn = int (*)(unsigned);
using CallFn           = int (*)(unsigned, uint32_t, const void *, size_t, void *, size_t *);
using MapFn            = int (*)(unsigned, uint32_t, unsigned, uint64_t *, uint64_t *, uint32_t);
using UnmapFn          = int (*)(unsigned, uint32_t, unsigned, uint64_t);

constexpr uint32_t kPluginOpenType = 0x4147u;
constexpr uint32_t kTunnelMagic    = 0x4e544e4cu; // 'NTNL'

static inline uint32_t pm4Parity(uint32_t val) {
  return (0x9669u >> (0xfu & (val ^ (val >> 4u) ^ (val >> 8u) ^ (val >> 12u) ^
                              (val >> 16u) ^ (val >> 20u) ^ (val >> 24u) ^ (val >> 28u)))) & 1u;
}
static inline uint32_t pkt4(uint32_t regDw, uint16_t cnt) {
  return (4u << 28u) |
         (static_cast<uint32_t>(cnt) & 0x7fu) |
         (pm4Parity(cnt) << 7u) |
         ((regDw & 0x3ffffu) << 8u) |
         (pm4Parity(regDw) << 27u);
}
static inline uint32_t pkt7(uint8_t opcode, uint16_t cnt) {
  return (7u << 28u) |
         (static_cast<uint32_t>(cnt) & 0x7fffu) |
         (pm4Parity(cnt) << 15u) |
         ((static_cast<uint32_t>(opcode) & 0x7fu) << 16u) |
         (pm4Parity(opcode) << 23u);
}

static inline void uDcacheClean(const volatile void *ptr, size_t len) {
  uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
  uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
  __asm__ volatile("dsb ishst" ::: "memory");
  for (; p < end; p += 64u) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static inline void uDcacheCleanInv(const volatile void *ptr, size_t len) {
  uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
  uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
  __asm__ volatile("dsb ishst" ::: "memory");
  for (; p < end; p += 64u) {
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static constexpr uint64_t ir3Nop() { return 0ULL; }
static constexpr uint64_t ir3End() { return (0x6ULL << 55u); }
static constexpr uint64_t ir3MovF32Imm(uint32_t dstRegId, uint32_t imm32) {
  return (1ULL << 61u) | (2ULL << 53u) | (1ULL << 50u) | (1ULL << 46u) |
         (static_cast<uint64_t>(dstRegId & 0xffu) << 32u) | static_cast<uint64_t>(imm32);
}

struct UserGpu {
  unsigned port = 0;
  unsigned conn = 0;
  IOServiceOpenFn  openFn  = nullptr;
  IOServiceCloseFn closeFn = nullptr;
  CallFn           callFn  = nullptr;
  MapFn            mapFn   = nullptr;
  UnmapFn          unmapFn = nullptr;

  void mark(uint32_t code) {
    unsigned c = 0;
    if (openFn && port && openFn(port, mach_task_self_, 0x41470000u | (code & 0xffffu), &c) == 0 && c && closeFn) {
      closeFn(c);
    }
  }

  int callMethod(uint32_t method, const void *inBuf, size_t inSize, void *outBuf, size_t outSize) {
    size_t o = outSize;
    int rc = callFn(conn, method, inBuf, inSize, outBuf, outBuf ? &o : nullptr);
    if (rc == 0) return 0;
    // 若直接 selector 被过滤，则回退到 selector 1 上的 'NTNL' 通道
    uint8_t tbuf[8 + sizeof(NativeAdrenoAbiSubmit)];
    if (inSize > sizeof(NativeAdrenoAbiSubmit)) return rc;
    uint32_t hdr[2] = {kTunnelMagic, method};
    memcpy(tbuf, hdr, 8);
    if (inBuf && inSize) memcpy(tbuf + 8, inBuf, inSize);
    o = outSize;
    return callFn(conn, 1u, tbuf, 8 + inSize, outBuf, outBuf ? &o : nullptr);
  }
};

struct MappedBo {
  uint64_t handle = 0;
  uint64_t iova   = 0;
  uint64_t bytes  = 0;
  uint32_t token  = 0;
  uint64_t uaddr  = 0;
};

static int allocAndMapBo(UserGpu &g, MappedBo &b, uint64_t bytes, uint64_t iova, uint32_t perms) {
  b.bytes = bytes;
  b.iova  = iova;
  NativeAdrenoAbiBoAlloc alloc = {bytes, 12u, 0u};
  NativeAdrenoAbiBoAllocReply ar = {};
  int rc = g.callMethod(NativeAdrenoMethodBoAlloc, &alloc, sizeof(alloc), &ar, sizeof(ar));
  if (rc != 0) return rc;
  b.handle = ar.handle;

  NativeAdrenoAbiBoMap bm = {b.handle, iova, perms, 0u, 2u, 0u};
  NativeAdrenoAbiBoMapReply bmr = {};
  rc = g.callMethod(NativeAdrenoMethodBoMap, &bm, sizeof(bm), &bmr, sizeof(bmr));
  if (rc != 0) return rc;

  NativeAdrenoAbiBoCpuMap cm = {b.handle};
  NativeAdrenoAbiBoCpuMapReply cmr = {};
  rc = g.callMethod(NativeAdrenoMethodBoCpuMap, &cm, sizeof(cm), &cmr, sizeof(cmr));
  if (rc != 0) return rc;
  b.token = cmr.token;

  uint64_t addr = 0, len = 0;
  // 0x101 = kIOMapAnywhere | kIOMapInhibitCache（与 non-cacheable SMMU PTE 匹配）
  rc = g.mapFn(g.conn, b.token, mach_task_self_, &addr, &len, 0x101u);
  if (rc != 0 || len < bytes) return rc ? rc : -3;
  b.uaddr = addr;
  return 0;
}

static void freeMappedBo(UserGpu &g, MappedBo &b) {
  if (b.uaddr && b.token) {
    g.unmapFn(g.conn, b.token, mach_task_self_, b.uaddr);
    NativeAdrenoAbiBoCpuUnmap cu = {b.handle, b.token, 0u};
    g.callMethod(NativeAdrenoMethodBoCpuUnmap, &cu, sizeof(cu), nullptr, 0);
  }
  if (b.handle) {
    NativeAdrenoAbiBoFree fr = {b.handle};
    g.callMethod(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, 0);
  }
  b = MappedBo{};
}

static void runStageB4User3dProof(unsigned port) {
  static volatile int gRanOnce = 0;
  if (__atomic_exchange_n(&gRanOnce, 1, __ATOMIC_ACQ_REL) != 0) return;

  void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
  if (!iokit) return;

  UserGpu g;
  g.port    = port;
  g.openFn  = reinterpret_cast<IOServiceOpenFn>(dlsym(iokit, "IOServiceOpen"));
  g.closeFn = reinterpret_cast<IOServiceCloseFn>(dlsym(iokit, "IOServiceClose"));
  g.callFn  = reinterpret_cast<CallFn>(dlsym(iokit, "IOConnectCallStructMethod"));
  g.mapFn   = reinterpret_cast<MapFn>(dlsym(iokit, "IOConnectMapMemory64"));
  g.unmapFn = reinterpret_cast<UnmapFn>(dlsym(iokit, "IOConnectUnmapMemory64"));
  if (!g.openFn || !g.closeFn || !g.callFn || !g.mapFn || !g.unmapFn) {
    dlclose(iokit);
    return;
  }

  g.mark(0x0001u); // 进入 initWithAcceleratorPort:
  int rc = g.openFn(port, mach_task_self_, kPluginOpenType, &g.conn);
  if (rc != 0 || g.conn == 0) {
    g.mark(0x4f01u);
    dlclose(iokit);
    return;
  }
  g.mark(0x0002u); // 已打开 AGXDeviceUserClient (0x4147)

  NativeAdrenoAbiParams params = {};
  NativeAdrenoAbiDeviceInfo info = {};
  NativeAdrenoAbiTimestamp ts = {};
  rc = g.callMethod(NativeAdrenoMethodQuery, nullptr, 0, &params, sizeof(params));
  if (rc == 0) rc = g.callMethod(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &info, sizeof(info));
  if (rc == 0) rc = g.callMethod(NativeAdrenoMethodGetTimestamp, nullptr, 0, &ts, sizeof(ts));

  constexpr uint32_t kW = 64u, kH = 64u, kPitch = kW * 4u, kSurfBytes = kPitch * kH;
  MappedBo bIb, bVs, bFs, bVb, bRt;
  if (rc == 0) rc = allocAndMapBo(g, bIb, 4096ULL,    info.va_start + 0x400000ULL, 1u);
  if (rc == 0) rc = allocAndMapBo(g, bVs, 4096ULL,    info.va_start + 0x410000ULL, 1u);
  if (rc == 0) rc = allocAndMapBo(g, bFs, 4096ULL,    info.va_start + 0x420000ULL, 1u);
  if (rc == 0) rc = allocAndMapBo(g, bVb, 4096ULL,    info.va_start + 0x430000ULL, 1u);
  if (rc == 0) rc = allocAndMapBo(g, bRt, kSurfBytes, info.va_start + 0x440000ULL, 3u);

  const char *prog = getprogname();
  if (!prog) prog = "?";

  if (rc != 0) {
    NativeAdrenoAbiMetadata meta = {};
    meta.handle = 1ULL;
    snprintf(meta.text, sizeof(meta.text), "B4_FAIL_SETUP proc=%.12s rc=%08x chip=%08x",
             prog, static_cast<uint32_t>(rc), info.chip_id);
    meta.bytes = static_cast<uint32_t>(strlen(meta.text));
    g.callMethod(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0);
    freeMappedBo(g, bRt); freeMappedBo(g, bVb); freeMappedBo(g, bFs); freeMappedBo(g, bVs); freeMappedBo(g, bIb);
    g.closeFn(g.conn);
    dlclose(iokit);
    return;
  }

  g.mark(0x0003u); // 5 个 BO 已分配并映射至 SMMU 与用户态

  volatile uint32_t *ib = reinterpret_cast<volatile uint32_t *>(bIb.uaddr);
  volatile uint64_t *vs = reinterpret_cast<volatile uint64_t *>(bVs.uaddr);
  volatile uint64_t *fs = reinterpret_cast<volatile uint64_t *>(bFs.uaddr);
  volatile uint32_t *vb = reinterpret_cast<volatile uint32_t *>(bVb.uaddr);
  volatile uint32_t *rt = reinterpret_cast<volatile uint32_t *>(bRt.uaddr);

  for (uint32_t i = 0u; i < 16u; ++i) vs[i] = ir3Nop();
  vs[0] = ir3MovF32Imm(2u, 0x00000000u);
  vs[1] = ir3MovF32Imm(3u, 0x3f800000u);
  vs[6] = ir3End();

  // Stage B4 测试色 RGBA = (0.125, 0.875, 0.50, 1.00) -> ~0xFF80DF20
  for (uint32_t i = 0u; i < 16u; ++i) fs[i] = ir3Nop();
  fs[0] = ir3MovF32Imm(0u, 0x3e000000u);
  fs[1] = ir3MovF32Imm(1u, 0x3f600000u);
  fs[2] = ir3MovF32Imm(2u, 0x3f000000u);
  fs[3] = ir3MovF32Imm(3u, 0x3f800000u);
  fs[8] = ir3End();

  vb[0] = 0xbf800000u; vb[1] = 0xbf800000u;
  vb[2] = 0x3f800000u; vb[3] = 0xbf800000u;
  vb[4] = 0xbf800000u; vb[5] = 0x3f800000u;

  constexpr uint32_t kSentinel = 0x42424242u;
  for (uint32_t i = 0u; i < kW * kH; ++i) rt[i] = kSentinel;

  uint32_t n = 0u;
  auto emit = [&](uint32_t w) { ib[n++] = w; };
  constexpr uint32_t hbb = 1u;

  emit(pkt7(0x6cu, 5u)); emit(1u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(pkt7(0x26u, 0u));
  emit(pkt4(0x0e91u, 5u)); emit(0u); emit(0u); emit(0u); emit(0u); emit(0x00000012u);
  emit(pkt7(0x26u, 0u));
  emit(pkt4(0xe78au, 1u)); emit(0x000fffffu);
  emit(pkt4(0xe100u, 1u)); emit(1u);
  emit(pkt7(0x46u, 1u));   emit(0x26u);
  emit(pkt4(0xe100u, 1u)); emit(0u);
  emit(pkt7(0x1du, 1u)); emit(0u);
  emit(pkt7(0x46u, 1u)); emit(0x19u);
  emit(pkt7(0x43u, 3u)); emit(1u << 18u); emit(0u); emit(0u);
  emit(pkt7(0x64u, 1u)); emit(1u);

  emit(pkt4(0xe3b0u, 1u)); emit(1u);
  emit(pkt4(0xe4f0u, 1u)); emit(1u);
  emit(pkt7(0x26u, 0u));
  emit(pkt4(0x0cc7u, 1u)); emit(64u << 21u);
  emit(pkt4(0xe140u, 1u)); emit(1u << 17u);
  emit(pkt4(0x0cc6u, 1u)); emit(0x40u | (hbb << 1u));
  emit(pkt4(0x0cc4u, 1u)); emit(0x00100200u);
  emit(pkt4(0x0e42u, 1u)); emit(0u);
  emit(pkt4(0x0d02u, 1u)); emit(0x1fu);
  emit(pkt4(0x0e62u, 1u)); emit(0u);
  emit(pkt4(0x0ec2u, 1u)); emit((1u << 4u) | (1u << 2u) | 0x8u);
  emit(pkt4(0x0f02u, 1u)); emit(0x00000444u | (hbb << 7u));
  emit(pkt4(0x0e06u, 1u)); emit(1u);
  emit(pkt4(0x0e00u, 2u)); emit(0x80u); emit(0u);
  emit(pkt4(0x0e60u, 1u)); emit((1u << 10u) | (1u << 23u));
  emit(pkt4(0xe2a2u, 1u)); emit(1u);
  emit(pkt4(0xe2a1u, 1u)); emit(0u);
  emit(pkt4(0xe2a0u, 1u)); emit(0xffu);
  emit(pkt4(0xe38cu, 1u)); emit(0xffffffffu);
  emit(pkt4(0xe388u, 1u)); emit(0x12u);
  emit(pkt4(0xe38du, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe764u, 1u)); emit(0u);
  emit(pkt4(0xe004u, 1u)); emit(0u);
  emit(pkt4(0xe093u, 1u)); emit(0u);
  emit(pkt4(0xe099u, 1u)); emit(0u);
  emit(pkt4(0xe292u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe5abu, 1u)); emit(0u);
  emit(pkt4(0xe5c2u, 1u)); emit(0u);
  emit(pkt4(0xe5dbu, 1u)); emit(0u);
  emit(pkt4(0xe600u, 1u)); emit(0u);
  emit(pkt4(0xe640u, 1u)); emit(0u);
  emit(pkt4(0xe700u, 4u)); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe750u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe7c0u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe7c5u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe7cau, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe7cfu, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe7d4u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe7d9u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe21cu, 1u)); emit(0u);

  emit(pkt4(0xe000u, 1u)); emit(0x80u);
  emit(pkt4(0xe006u, 1u)); emit(0u);
  emit(pkt4(0xe090u, 1u)); emit(0u);
  emit(pkt4(0xe091u, 2u)); emit(0x3ff00010u); emit(8u);
  emit(pkt4(0xe0a0u, 2u)); emit(0x00000008u); emit(0u);
  emit(pkt4(0xe0a4u, 1u)); emit(0u);

  emit(pkt4(0xe010u, 6u));
  emit(0x42000000u); emit(0x42000000u);
  emit(0x42000000u); emit(0x42000000u);
  emit(0x3f000000u); emit(0x3f000000u);

  const uint32_t br63 = (kW - 1u) | ((kH - 1u) << 16u);
  emit(pkt4(0xe0eau, 2u)); emit(0u); emit(br63);
  emit(pkt4(0xe0aau, 2u)); emit(0u); emit(br63);
  emit(pkt4(0xe0cau, 2u)); emit(0u); emit(br63);
  emit(pkt4(0xe211u, 2u)); emit(0u); emit(br63);
  emit(pkt4(0xe1d0u, 1u)); emit(0u);

  emit(pkt4(0xe704u, 2u)); emit(0u); emit(4u);
  emit(pkt4(0xe142u, 2u)); emit(0u); emit(4u);
  emit(pkt4(0xe0a2u, 2u)); emit(0u); emit(4u);

  emit(pkt4(0xe1b2u, 5u)); emit(0u); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe098u, 1u)); emit(0u);
  emit(pkt4(0xe100u, 1u)); emit(0u);
  emit(pkt4(0xe1b1u, 1u)); emit(0u);
  emit(pkt4(0xe1b0u, 1u)); emit(0u);
  emit(pkt4(0xe094u, 1u)); emit(0u);
  emit(pkt4(0xe1c0u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe1a8u, 1u)); emit(0u);

  emit(pkt4(0xe152u, 5u));
  emit(0x30u);
  emit(kPitch >> 6u);
  emit(kSurfBytes >> 6u);
  emit(static_cast<uint32_t>(bRt.iova & 0xffffffffULL));
  emit(static_cast<uint32_t>(bRt.iova >> 32u));
  emit(pkt4(0xe243u, 4u)); emit(0u); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe5d3u, 1u)); emit(0x30u);
  emit(pkt4(0xe150u, 2u)); emit((12u << 3u) | (0xfu << 7u)); emit(0u);
  emit(pkt4(0xe1a9u, 1u)); emit(0xffffu << 16u);
  emit(pkt4(0xe5c9u, 1u)); emit(1u << 8u);
  emit(pkt4(0xe147u, 1u)); emit(0xfu);
  emit(pkt4(0xe141u, 1u)); emit(0x00000008u);
  emit(pkt4(0xe146u, 1u)); emit(1u);
  emit(pkt4(0xe5cau, 1u)); emit(1u | (0xfcu << 5u) | (0xfcu << 13u));
  emit(pkt4(0xe070u, 2u)); emit(0u); emit(0x3f800000u);
  emit(pkt4(0xe200u, 2u)); emit(0u); emit(0x3f800000u);
  emit(pkt4(0xe095u, 3u)); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe2a2u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe751u, 1u)); emit(0u);
  emit(pkt4(0xe5cbu, 8u));
  emit(0u); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu); emit(0xfcu);

  constexpr uint32_t kFsOff = (63u << 8u);
  emit(pkt4(0xe58au, 1u)); emit(0u);
  emit(pkt4(0xe58bu, 1u)); emit(0u);
  emit(pkt4(0xe78bu, 5u)); emit(1u); emit(kFsOff | 1u); emit(kFsOff); emit(kFsOff); emit(kFsOff);
  emit(pkt4(0xe790u, 1u)); emit(0u);
  emit(pkt4(0xe791u, 5u)); emit(1u << 1u); emit(1u << 1u); emit(0u); emit(0u); emit(0u);
  emit(pkt4(0xe584u, 5u)); emit(1u); emit(kFsOff | 1u); emit(kFsOff); emit(kFsOff); emit(kFsOff);
  emit(pkt4(0xe589u, 1u)); emit(0u);
  emit(pkt4(0xe7c3u, 2u)); emit(0u); emit(1u);
  emit(pkt4(0xe7d7u, 2u)); emit(0u); emit(1u);
  emit(pkt4(0xe7c8u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe7cdu, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe7d2u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe7dcu, 2u)); emit(0u); emit(0u);

  emit(pkt4(0xe590u, 1u)); emit((1u << 10u) | (1u << 2u) | 0x2u);
  emit(pkt4(0xe5acu, 6u));
  emit(static_cast<uint32_t>(bVs.iova & 0xffffffffULL));
  emit(static_cast<uint32_t>(bVs.iova >> 32u));
  emit(0u); emit(0u); emit(0u); emit(0u);
  emit(pkt7(0x30u, 3u));
  emit((2u << 16u) | (8u << 18u) | (1u << 22u));
  emit(static_cast<uint32_t>(bVs.iova & 0xffffffffULL));
  emit(static_cast<uint32_t>(bVs.iova >> 32u));

  emit(pkt4(0xe5c3u, 6u));
  emit(static_cast<uint32_t>(bFs.iova & 0xffffffffULL));
  emit(static_cast<uint32_t>(bFs.iova >> 32u));
  emit(0u); emit(0u); emit(0u); emit(0u);
  emit(pkt7(0x30u, 3u));
  emit((2u << 16u) | (0xcu << 18u) | (1u << 22u));
  emit(static_cast<uint32_t>(bFs.iova & 0xffffffffULL));
  emit(static_cast<uint32_t>(bFs.iova >> 32u));

  emit(pkt4(0xe784u, 5u));
  emit(0x00000880u); emit(63u); emit(0xfcfcfcfcu); emit(0xfcfcfcfcu); emit(0xfcfcfcfcu);
  emit(pkt4(0xe5c0u, 1u)); emit(0x40002u | (1u << 2u) | (1u << 10u));
  emit(pkt4(0xe78au, 1u)); emit(0x020fffffu);
  emit(pkt4(0xe298u, 1u)); emit(0x0000ffffu);
  emit(pkt4(0xe580u, 1u)); emit(0x10u);
  emit(pkt4(0xe005u, 1u)); emit(0u);
  emit(pkt4(0xe144u, 2u)); emit(0u); emit(0u);

  emit(pkt4(0xe294u, 4u)); emit(0xffffffffu); emit(0xffffffffu); emit(0xffffffffu); emit(0xffffffffu);
  emit(pkt4(0xe593u, 1u)); emit((0xfu << 8u) | (0xfcu << 16u));
  emit(pkt4(0xe5a3u, 1u)); emit(0xffffff00u);
  emit(pkt4(0xe592u, 1u)); emit(1u);
  emit(pkt4(0xe280u, 1u)); emit(4u | 0x10000u);
  emit(pkt4(0xe29du, 1u)); emit(0xffu << 8u);
  emit(pkt4(0xe384u, 1u)); emit(4u);
  emit(pkt4(0xe385u, 1u)); emit(0u);
  emit(pkt4(0xe282u, 8u)); for (uint32_t i = 0u; i < 8u; ++i) emit(0u);
  emit(pkt4(0xe28au, 8u)); for (uint32_t i = 0u; i < 8u; ++i) emit(0u);
  emit(pkt4(0xe001u, 1u)); emit(0u);
  emit(pkt4(0xe29au, 1u)); emit(0x00ffff00u);
  emit(pkt4(0xe389u, 1u)); emit(0u);

  emit(pkt4(0xe400u, 1u)); emit(1u);
  emit(pkt4(0xe401u, 5u));
  emit(0x00fcfcfcu); emit(0x0000fcfcu); emit(0x0000fcfcu); emit(0x000000fcu); emit(0u);
  emit(pkt4(0xe408u, 2u)); emit(0u); emit(0u);
  emit(pkt4(0xe40au, 4u));
  emit(static_cast<uint32_t>(bVb.iova & 0xffffffffULL));
  emit(static_cast<uint32_t>(bVb.iova >> 32u));
  emit(24u); emit(8u);
  emit(pkt4(0xe48au, 2u));
  emit((0x67u << 20u) | (1u << 30u) | (1u << 31u));
  emit(1u);
  emit(pkt4(0xe4cau, 1u)); emit(0x3u);

  emit(pkt7(0x38u, 3u));
  emit(4u | (2u << 6u) | (2u << 10u));
  emit(1u); emit(3u);
  emit(pkt7(0x1du, 1u)); emit(0u);

  // MAIR_WRITECOMB=0xFF 使 kIOMapInhibitCache 映射为 Normal WB，提交前必须刷回 DRAM。
  uDcacheClean(vs, 128u);
  uDcacheClean(fs, 128u);
  uDcacheClean(vb, 64u);
  uDcacheCleanInv(rt, kSurfBytes);
  uDcacheClean(ib, static_cast<size_t>(n) * sizeof(uint32_t));

  NativeAdrenoAbiSubmit sub = {};
  sub.buffer_count       = 1u;
  sub.queue              = 0ULL;
  sub.buffers[0].handle  = bIb.handle;
  sub.buffers[0].iova    = bIb.iova;
  sub.buffers[0].bytes   = static_cast<uint64_t>(n) * sizeof(uint32_t);
  NativeAdrenoAbiSubmitReply sr = {};
  rc = g.callMethod(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &sr, sizeof(sr));
  if (rc == 0) {
    NativeAdrenoAbiWaitFence wf = {sr.fence, 500000000ULL};
    rc = g.callMethod(NativeAdrenoMethodWaitFence, &wf, sizeof(wf), nullptr, 0);
  }
  uDcacheCleanInv(rt, kSurfBytes);

  uint32_t inOk = 0u, inTot = 0u, outOk = 0u, outTot = 0u;
  auto matchB4 = [](uint32_t px) -> bool {
    const uint32_t r = (px >> 0u) & 0xffu;
    const uint32_t g = (px >> 8u) & 0xffu;
    const uint32_t b = (px >> 16u) & 0xffu;
    const uint32_t a = (px >> 24u) & 0xffu;
    return (r >= 0x1eu && r <= 0x22u) &&
           (g >= 0xddu && g <= 0xe2u) &&
           (b >= 0x7eu && b <= 0x82u) &&
           (a == 0xffu);
  };
  for (uint32_t y = 0u; y < kH; ++y) {
    for (uint32_t x = 0u; x < kW; ++x) {
      const uint32_t px = rt[y * kW + x];
      if (x + y <= 61u) {
        ++inTot;
        if (matchB4(px)) ++inOk;
      } else if (x + y >= 65u) {
        ++outTot;
        if (px == kSentinel) ++outOk;
      }
    }
  }
  const uint32_t px0   = rt[0];
  const bool pass = (rc == 0 && inOk == inTot && outOk == outTot && inTot > 0u);

  NativeAdrenoAbiMetadata meta = {};
  meta.handle = bRt.handle;
  snprintf(meta.text, sizeof(meta.text), "%s %.10s in=%u/%u out=%u/%u %08x rc=%x",
           pass ? "B4_PASS" : "B4_FAIL", prog, inOk, inTot, outOk, outTot, px0, static_cast<uint32_t>(rc));
  meta.bytes = static_cast<uint32_t>(strlen(meta.text));
  g.callMethod(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0);
  g.mark(pass ? 0x5001u : 0x5000u);

  if (rc == 0) {
    freeMappedBo(g, bRt);
    freeMappedBo(g, bVb);
    freeMappedBo(g, bFs);
    freeMappedBo(g, bVs);
    freeMappedBo(g, bIb);
    g.mark(0x5002u);
  }
  g.closeFn(g.conn);
  g.mark(0x5003u);
  dlclose(iokit);
}

} // namespace

@implementation NativeAdrenoMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port {
  runStageB4User3dProof(port);
  return nullptr;
}
@end
