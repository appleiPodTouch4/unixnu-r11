// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660, iOS 16.5 / 20F66) GOP-backed IOMobileFramebufferLegacy subclass.
// Subclasses the prelinked IOMobileFramebufferLegacy (338 virtual slots, 0x1660 bytes)
// and presents compositor IOSurface BGRA frames directly onto the firmware GOP scanout
// at 0x9D400000 (1080x1920, 32bpp).
#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>

extern "C" {
__attribute__((noreturn)) void native_legacy_backend_guard(unsigned, void *, void *);
IOService *native_legacy_display_allocate(void);
bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *, uint32_t, uint32_t);
void native_legacy_registration_observed(IOService *);
void native_legacy_swap_stage(unsigned);
void native_legacy_client_enter(task_t, uint32_t);
void native_legacy_client_observed(IOReturn, IOUserClient *);
void native_legacy_pm_observed(unsigned, IOReturn, unsigned long);

// Audited iOS 16.5 (20F66) com.apple.iokit.IOSurface getters (bound in original-bindings.S)
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint32_t native_legacy_surface_width(OSObject *);
uint32_t native_legacy_surface_height(OSObject *);
uint32_t native_legacy_surface_stride(OSObject *);
uint32_t native_legacy_surface_allocation(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy);
void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other);
void native_legacy_swap_validation_observed(bool, unsigned, const void *, const void *);
void native_legacy_surface_rejected(uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t);
bool native_legacy_prepare_scanout(void);
void native_legacy_transfer_observed(IOReturn, const void *, uint64_t);
void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes);
void native_legacy_retirement_observed(IOService *);
extern void r11_gpu_scanout_init(uint64_t fbPhys, uint32_t width, uint32_t height, uint32_t rowBytes) __attribute__((weak_import));
extern int r11_gpu_scanout_frame(void *memDesc, uint64_t offset, const void *srcVirt, uint32_t srcPitch, uint32_t width, uint32_t height, uint32_t pixelFormat) __attribute__((weak_import));
extern volatile uint64_t native_legacy_rej_surfaces[4];
extern volatile uint32_t native_legacy_rej_size[2];

// Audited iOS 16.5 (20F66) IOMobileFramebufferLegacy helpers (bound in original-bindings.S)
void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_vsync_observed(unsigned event, unsigned hz);
uint64_t mach_continuous_time(void);
}

// 32-bit BGRA ('BGRA' or lossless-compressed '&BGA' with <= 1 plane)
static inline bool nativeBgra(uint32_t format, uint32_t planes) {
    return (format == 0x42475241U && planes <= 1U) || (format == 0x26424741U && planes <= 1U);
}

// iOS 16.5 (20F66) OriginalLegacySwapRequest surfaces[4] offset (verified in swap_submit & slot 331)
static constexpr unsigned kRequestSurfacesOffset = 2184;
// iOS 16.5 (20F66) IOMobileFramebufferLegacy vsync client list head (verified in vsync_notify 0xfffffff004c1d948)
static constexpr unsigned kVsyncClientsOffset = 4992;
// iOS 16.5 (20F66) IOMobileFramebufferLegacy power state setter virtual slot (verified 0xfffffff004c1e1d8)
static constexpr unsigned kPowerStateSetterSlot = 336;

class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping = nullptr;
    uint32_t scanBudget = 16;
    bool primary = false;
    bool logicalPM = false;
    bool transferred = false;
    const OriginalLegacySwapRequest *validated[8] = {};
    IOTimerEventSource *vsyncTimer = nullptr;
    uint64_t vsyncInterval = 0, vsyncNext = 0;
    unsigned vsyncHz = 0;
    bool vsyncArmed = false;
    bool kicking = false, rekick = false;

    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if (!request) return false;
        for (auto entry : validated) if (entry == request) return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {
        for (auto &entry : validated) if (entry == request) entry = nullptr;
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if (isValidated(request)) return;
        for (auto &entry : validated) if (!entry) { entry = request; return; }
        validated[0] = request;
    }

    bool vsyncWanted() const {
        const void *head = nullptr;
        memcpy(&head, reinterpret_cast<const unsigned char *>(this) + kVsyncClientsOffset, sizeof(head));
        return head != nullptr;
    }
    void armVsync() {
        if (!vsyncTimer || vsyncArmed) return;
        vsyncArmed = true;
        vsyncNext = mach_absolute_time() + vsyncInterval;
        vsyncTimer->wakeAtTime(vsyncNext);
        native_legacy_vsync_observed(0, vsyncHz);
    }
    static void vsyncFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();
    }
    void vsyncTick() {
        vsyncArmed = false;
        if (!vsyncTimer) return;
        const uint64_t now = mach_absolute_time();
        if (vsyncWanted()) {
            native_legacy_vsync_notify(this, now, mach_continuous_time(), vsyncInterval);
            native_legacy_vsync_observed(1, vsyncHz);
        } else {
            native_legacy_vsync_observed(2, vsyncHz);
        }
        vsyncNext += vsyncInterval;
        if (vsyncNext <= now) {
            vsyncNext = now + vsyncInterval;
            native_legacy_vsync_observed(3, vsyncHz);
        }
        vsyncArmed = true;
        vsyncTimer->wakeAtTime(vsyncNext);
    }
    void startVsync() {
        unsigned hz = 60;
        PE_parse_boot_argn("sheng-vsync", &hz, sizeof(hz));
        if (!hz || hz > 240 || !primary || !bootMapping || vsyncTimer) return;
        IOWorkLoop *loop = getWorkLoop();
        if (!loop) return;
        IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(this, &NativeLegacyDisplay::vsyncFired);
        if (!timer) return;
        if (loop->addEventSource(timer) != kIOReturnSuccess) {
            timer->release();
            return;
        }
        nanoseconds_to_absolutetime(1000000000ull / hz, &vsyncInterval);
        vsyncHz = hz;
        vsyncTimer = timer;
        native_legacy_vsync_observed(4, hz);
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();
            return kIOReturnSuccess;
        }, this);
    }
    void stopVsync() {
        if (!vsyncTimer) return;
        vsyncTimer->cancelTimeout();
        if (IOWorkLoop *loop = getWorkLoop()) loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);
        vsyncArmed = false;
    }

public:
    void free() override {
        stopVsync();
        if (logicalPM) { PMstop(); logicalPM = false; }
        primary = false;
        OSSafeReleaseNULL(bootMapping);
        IOMobileFramebufferLegacy::free();
    }
    void stop(IOService *provider) override {
        stopVsync();
        transferred = false;
        for (auto &entry : validated) entry = nullptr;
        if (logicalPM) { PMstop(); logicalPM = false; }
        primary = false;
        IOMobileFramebufferLegacy::stop(provider);
        OSSafeReleaseNULL(bootMapping);
    }

    // Tell the original family that firmware already powered the panel so user-client
    // waits do not stall with kIOReturnBusy.
    void announcePoweredByFirmware() {
        struct StateRequest {
            uint32_t skipRequested, requested, skipPowered, powered;
            uint8_t changed;
            uint8_t pad[11];
        } request = {1, 0, 0, 1, 1, {}};
        typedef int (*Setter)(void *, StateRequest *, bool);
        Setter setter = reinterpret_cast<Setter *>(*reinterpret_cast<void **>(this))[kPowerStateSetterSlot];
        setter(this, &request, false);
    }

    bool start(IOService *provider) override {
        if (!startDisplay(provider)) return false;
        startVsync();
        return true;
    }

    bool startDisplay(IOService *provider) {
        if (!IOMobileFramebufferLegacy::start(provider)) return false;
        if (primary && bootMapping) announcePoweredByFirmware();
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-pm", &enabled, sizeof(enabled));
        if (!enabled) return true;
        unsigned phase = 0;
        PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
        if (enabled != 1 || phase != 4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1, kIOReturnNotReady, 0);
            IOMobileFramebufferLegacy::stop(provider);
            return false;
        }
        static IOPMPowerState states[2] = {};
        states[0].version = states[1].version = 1;
        states[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        logicalPM = initialized;
        if (!logicalPM) {
            native_legacy_pm_observed(1, kIOReturnNotReady, 0);
            IOMobileFramebufferLegacy::stop(provider);
            return false;
        }
        provider->joinPMtree(this);
        IOReturn status = registerPowerDriver(this, states, 2);
        native_legacy_pm_observed(1, status, 0);
        if (status == kIOReturnSuccess) {
            status = changePowerStateToPriv(1);
            native_legacy_pm_observed(2, status, 1);
        }
        if (status != kIOReturnSuccess) {
            PMstop();
            logicalPM = false;
            IOMobileFramebufferLegacy::stop(provider);
            return false;
        }
        return true;
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *device) override {
        if (!logicalPM) return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
        if (ordinal > 1 || !bootMapping) {
            native_legacy_pm_observed(3, kIOReturnUnsupported, ordinal);
            return kIOReturnUnsupported;
        }
        native_legacy_pm_observed(3, kIOReturnSuccess, ordinal);
        IOReturn status = IOMobileFramebufferLegacy::setPowerState(ordinal, device);
        native_legacy_pm_observed(4, status, ordinal);
        return status;
    }

    void registerService(IOOptionBits options = 0) override {
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-register", &enabled, sizeof(enabled));
        if (enabled != 1) native_legacy_backend_guard(84, this, __builtin_return_address(0));
        unsigned hz = 0;
        PE_parse_boot_argn("sheng-vsync", &hz, sizeof(hz));
        if (primary && hz > 60 && hz <= 240) native_legacy_set_refresh_properties(this);
        IOService::registerService(options);
        native_legacy_registration_observed(this);
    }

    bool isMainDisplay() override { return primary; }

    bool getRefreshAttributes(uint64_t *words, bool fixed) override {
        return IOMobileFramebufferLegacy::getRefreshAttributes(words, fixed);
    }

    void kickSwapQueue() override {
        armVsync();
        if (kicking) { rekick = true; return; }
        kicking = true;
        do {
            rekick = false;
            kickOnce();
        } while (rekick && !transferred);
        kicking = false;
    }

    void kickOnce() {
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-transfer", &enabled, sizeof(enabled));
        if (enabled != 1 || transferred || !bootMapping || !primary) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        if (!request || !isValidated(request)) return;

        OSObject *surface = nullptr;
        memcpy(&surface, reinterpret_cast<const unsigned char *>(request) + kRequestSurfacesOffset, sizeof(surface));
        uint32_t width = 0, height = 0;
        getDisplayDimensions(&width, &height);
        PE_Video video = {};
        if (PE_current_console(&video) || video.v_baseAddr != bootMapping->getPhysicalAddress() ||
            video.v_width < width || video.v_height < height || video.v_depth != 32 || video.v_rotate ||
            !native_legacy_surface_bounds(width, height, video.v_rowBytes, bootMapping->getLength(), bootMapping->getLength())) {
            native_legacy_transfer_observed(kIOReturnNotReady, request, 0);
            return;
        }

        if (!surface) {
            if (!native_legacy_prepare_scanout()) {
                native_legacy_transfer_observed(kIOReturnNotReady, request, 0);
                return;
            }
            if (!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(), video.v_rowBytes, width, height, 0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument, request, 0);
                return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            transferred = true;
            native_legacy_frame_observed(1, 0, 0, 0, 0, 0);
            native_legacy_transfer_observed(kIOReturnSuccess, request, (uint64_t)width * height * 4);
            finishTransfer(request);
            return;
        }

        if (!surface->metaCast("IOSurface")) {
            native_legacy_transfer_observed(kIOReturnBadArgument, request, 0);
            return;
        }
        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        uint64_t sourceStride = native_legacy_surface_stride(surface);
        uint64_t allocation = native_legacy_surface_allocation(surface);
        if (!memory || !memory->metaCast("IOMemoryDescriptor") ||
            !native_legacy_surface_bounds(width, height, sourceStride, allocation, memory->getLength()) ||
            native_legacy_surface_width(surface) < width || native_legacy_surface_height(surface) < height ||
            !nativeBgra(native_legacy_surface_format(surface), native_legacy_surface_planes(surface))) {
            native_legacy_transfer_observed(kIOReturnNotReady, request, 0);
            return;
        }
        if (!native_legacy_prepare_scanout()) {
            native_legacy_transfer_observed(kIOReturnNotReady, request, 0);
            return;
        }
        IOMemoryMap *source = memory->map(kIOMapAnywhere | kIOMapReadOnly);
        if (!source || !source->getVirtualAddress() || source->getLength() < allocation) {
            OSSafeReleaseNULL(source);
            native_legacy_transfer_observed(kIOReturnNoMemory, request, 0);
            return;
        }
        if (scanBudget) {
            --scanBudget;
            uint64_t scan[5];
            if (native_legacy_frame_scan(reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(), sourceStride, width, height, scan))
                native_legacy_frame_observed(0, scan[0], scan[1], scan[2], scan[3], scan[4]);
            uint32_t colors[4];
            uint64_t counts[4], other = 0;
            if (native_legacy_frame_colors(reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(), sourceStride, width, height, colors, counts, &other))
                native_legacy_frame_colors_observed(colors, counts, other);
        }
        uint64_t copyStart;
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(copyStart));
        const bool gpuBlitOk = r11_gpu_scanout_frame &&
            r11_gpu_scanout_frame(memory, 0,
                reinterpret_cast<const void *>(source->getVirtualAddress()),
                (uint32_t)sourceStride, width, height, 0x42475241u) != 0;
        if (!gpuBlitOk && !native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(), video.v_rowBytes, reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(), sourceStride, width, height)) {
            OSSafeReleaseNULL(source);
            native_legacy_transfer_observed(kIOReturnBadArgument, request, 0);
            return;
        }
        if (!gpuBlitOk) {
            __asm__ volatile("dsb sy" ::: "memory");
        }
        uint64_t copyEnd;
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(copyEnd));
        uint64_t length = (uint64_t)width * height * 4;
        native_legacy_copy_timing_observed(copyEnd - copyStart, length);
        OSSafeReleaseNULL(source);
        transferred = true;
        native_legacy_transfer_observed(kIOReturnSuccess, request, length);
        finishTransfer(request);
    }

    bool retireSwap(const OriginalLegacySwapRequest *request, bool force) {
        unsigned retire = 0, cpuPresent = 0;
        PE_parse_boot_argn("offline-legacy-retire", &retire, sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present", &cpuPresent, sizeof(cpuPresent));
        if (!(retire == 1 || cpuPresent == 1 || force)) return false;
        if (!activateOnlyPendingSwap(request)) return false;
        removeValidated(request);
        IOMobileFramebufferLegacy::completeCurrentSwap();
        native_legacy_retirement_observed(this);
        return true;
    }

    void finishTransfer(const OriginalLegacySwapRequest *request, bool force = false) {
        if (!retireSwap(request, force)) return;
        transferred = false;
        kickSwapQueue();
    }

    IOReturn collectCompletionReports(uint32_t, void *, uint32_t *count, uint32_t) override {
        if (count) *count = 0;
        return kIOReturnUnsupported;
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        auto bytes = reinterpret_cast<const unsigned char *>(request);
        OSObject *surface = nullptr;
        unsigned reason = 1;
        bool accepted = false;
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-validate", &enabled, sizeof(enabled));
        if (enabled == 1 && primary && bootMapping && request) {
            reason = 2;
            OSObject *surfaces[4] = {};
            memcpy(surfaces, bytes + kRequestSurfacesOffset, sizeof(surfaces));
            surface = surfaces[0];
            uint32_t width = 0, height = 0;
            getDisplayDimensions(&width, &height);
            if (surface && surface->metaCast("IOSurface")) {
                reason = 4;
                IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
                uint64_t sw = native_legacy_surface_width(surface);
                uint64_t sh = native_legacy_surface_height(surface);
                uint32_t fmt = native_legacy_surface_format(surface);
                uint32_t pln = native_legacy_surface_planes(surface);
                uint64_t strd = native_legacy_surface_stride(surface);
                uint64_t alloc = native_legacy_surface_allocation(surface);
                if (width && height && sw >= width && sh >= height && nativeBgra(fmt, pln) &&
                    memory && memory->metaCast("IOMemoryDescriptor") &&
                    native_legacy_surface_bounds(width, height, strd, alloc, memory->getLength())) {
                    reason = 0;
                    accepted = true;
                } else {
                    native_legacy_surface_rejected(sw, sh, fmt, pln, strd, alloc, memory ? memory->getLength() : 0);
                }
            } else if (!surfaces[0] && !surfaces[1] && !surfaces[2] && !surfaces[3] && width && height) {
                reason = 5;
                accepted = true;
            }
        }
        if (!accepted) {
            native_legacy_rej_size[0] = 0;
            native_legacy_rej_size[1] = 0;
            if (request) {
                OSObject *rs[4] = {};
                memcpy(rs, bytes + kRequestSurfacesOffset, sizeof(rs));
                for (unsigned i = 0; i < 4; ++i) native_legacy_rej_surfaces[i] = (uint64_t)(uintptr_t)rs[i];
                uint32_t dw = 0, dh = 0;
                getDisplayDimensions(&dw, &dh);
                native_legacy_rej_size[0] = dw;
                native_legacy_rej_size[1] = dh;
            }
        }
        if (accepted) addValidated(request); else removeValidated(request);
        native_legacy_swap_validation_observed(accepted, reason, request, surface);
        return accepted;
    }

    IOReturn getDotPitch(uint32_t *pitch) override {
        if (!pitch) return kIOReturnBadArgument;
        *pitch = 0;
        IOService *provider = getProvider();
        if (!provider) return kIOReturnNotReady;
        OSObject *property = provider->getProperty("dot-pitch");
        if (!property) return kIOReturnNotFound;
        OSData *data = OSDynamicCast(OSData, property);
        if (!data || data->getLength() != sizeof(*pitch)) return kIOReturnBadArgument;
        memcpy(pitch, data->getBytesNoCopy(), sizeof(*pitch));
        return kIOReturnSuccess;
    }

    IOReturn supportedFrameInfo(uint32_t, uint32_t *, char *, uint32_t *) override {
        // iOS 16.5 selector 74 期间会写坏 IOMobileFramebufferUserClient+0x00（见 diag251），此处直接返回不支持。
        return kIOReturnUnsupported;
    }

    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **client) override {
        native_legacy_client_enter(task, type);
        IOReturn status = IOMobileFramebufferLegacy::newUserClient(task, security, type, client);
        native_legacy_client_observed(status, status == kIOReturnSuccess && client ? *client : nullptr);
        return status;
    }

    bool startHardware() override {
        unsigned enabled = 0;
        PE_parse_boot_argn("offline-legacy-gop", &enabled, sizeof(enabled));
        if (enabled != 1) return false;
        PE_Video video = {};
        IOService *provider = getProvider();
        if (!provider || PE_current_console(&video) || !video.v_baseAddr ||
            !video.v_width || !video.v_height || video.v_depth != 32 || video.v_rotate ||
            video.v_width > 16384 || video.v_height > 16384 || video.v_rowBytes < video.v_width * 4 ||
            video.v_rowBytes > UINT64_MAX / video.v_height) return false;
        IOMemoryMap *mapping = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!mapping) return false;
        bool valid = mapping->getVirtualAddress() && mapping->getPhysicalAddress() == video.v_baseAddr &&
                     mapping->getLength() == video.v_rowBytes * video.v_height;
        if (valid) {
            // 1080x1920 触发 backboardd 选用 1242x2208 缩放画布（与 evb10 实测一致）；
            // 报告 1072x1904 让 WindowServer 与显示缓冲保持 1:1，无额外缩放。
            uint32_t logicalW = (uint32_t)video.v_width;
            uint32_t logicalH = (uint32_t)video.v_height;
            if (logicalW == 1080u && logicalH == 1920u) {
                logicalW = 1072u;
                logicalH = 1904u;
            }
            installBootDimensions(logicalW, logicalH);
            uint32_t width = 0, height = 0;
            getDisplayDimensions(&width, &height);
            valid = (width == logicalW && height == logicalH);
            if (valid) {
                OSSafeReleaseNULL(bootMapping);
                bootMapping = mapping;
                mapping = nullptr;
                primary = true;
                valid = native_legacy_gop_mapping_observed(this, bootMapping, width, height);
                if (valid && r11_gpu_scanout_init) {
                    r11_gpu_scanout_init((uint64_t)video.v_baseAddr, (uint32_t)video.v_width,
                                         (uint32_t)video.v_height, (uint32_t)video.v_rowBytes);
                }
            }
        }
        OSSafeReleaseNULL(mapping);
        return valid;
    }

#define LEAF(n) __attribute__((noreturn, noinline)) void opaque##n() override { native_legacy_backend_guard(n, this, __builtin_return_address(0)); }
    LEAF(211)
    LEAF(242)
    LEAF(243)
    LEAF(292)
    LEAF(293)
    LEAF(322)
    LEAF(329)
#undef LEAF
};

OSDefineMetaClassAndStructors(NativeLegacyDisplay, IOMobileFramebufferLegacy)

extern "C" IOService *native_legacy_display_allocate(void) {
    return new NativeLegacyDisplay;
}
