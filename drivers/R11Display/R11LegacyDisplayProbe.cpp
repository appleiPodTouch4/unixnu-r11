// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660, iOS 16.5 / 20F66) display lifecycle probe, BootProgress panel
// counters, DeviceTree display enrichment, and AppleKeyStore state service glue.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <kern/task.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_R11LegacyDisplay.cpp");
IOService *native_legacy_display_allocate(void);
void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
IOService *native_keyevents_allocate(void);

extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
extern void r11_touch_start(void) __attribute__((weak_import));
extern void r11_usb_start(void) __attribute__((weak_import));
extern void r11_battery_start(void) __attribute__((weak_import));
extern void r11_gpu_start(void) __attribute__((weak_import));
extern char boot_progress_ext[8][48];

// BootProgress panel counters (strong definitions overriding weak BootProgressStubs.c)
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match, native_legacy_object_size, native_legacy_released;
volatile uint64_t native_legacy_object, native_legacy_nub, native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object, native_legacy_guard_caller;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base, native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map, native_legacy_gop_virtual, native_legacy_gop_physical, native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls;
volatile uint32_t native_legacy_dt_attached;
volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls, native_legacy_swap_validation_result, native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request, native_legacy_swap_surface;
volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count, native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3], native_legacy_rej_options[3], native_legacy_rej_size[2], native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes, native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls;
volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
volatile int native_legacy_client_pid, native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task, native_legacy_client_object;
char native_legacy_client_class[64];
char native_legacy_client_name[32];
char native_legacy_client_log[96];
volatile uint32_t native_legacy_prepare_calls, native_legacy_prepare_reason, native_legacy_prepare_attempts;
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[32];
volatile uint32_t native_legacy_frame_time[32];
volatile uint64_t native_legacy_frame_stats[32][5];
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4], native_legacy_frame_color_other[8];
volatile uint64_t native_legacy_copy_n, native_legacy_copy_last, native_legacy_copy_max, native_legacy_copy_sum;
volatile uint64_t native_legacy_copy_bytes_last, native_legacy_copy_bytes_sum;
volatile uint32_t native_legacy_vsync_events[6];

// AppleKeyStore state service glue
volatile uint32_t native_keyevents_stage, native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;
volatile uint32_t native_aks_opens, native_aks_calls;
static volatile uint32_t aks_count[128];
static volatile int32_t aks_rc[128];
static volatile uint32_t aks_hi_cnt, aks_hi_sel;
static volatile int32_t aks_hi_rc;
struct AksShape { uint32_t sel, si, so, sti, sto, di, d_o; uint64_t i0; int32_t rc; };
static AksShape aks_shapes[12];
static volatile uint32_t aks_shape_wr;
}

static IOService *parkedLegacyDisplay = nullptr;
static IOService *activeLegacyDisplay = nullptr;
static uint64_t frameEpoch = 0;

static bool dtSetBytes(IORegistryEntry *entry, const char *key, const void *bytes, uint32_t len) {
    if (!entry || !key || !bytes) return false;
    OSData *data = OSData::withBytes(bytes, len);
    if (!data) return false;
    bool ok = entry->setProperty(key, data);
    data->release();
    return ok;
}
static bool dtSetU32(IORegistryEntry *entry, const char *key, uint32_t val) {
    return dtSetBytes(entry, key, &val, sizeof(val));
}
static bool dtSetCStr(IORegistryEntry *entry, const char *key, const char *str) {
    return dtSetBytes(entry, key, str, (uint32_t)(strlen(str) + 1));
}

static void enrichDisplayDeviceTree(void) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        unsigned scale = 2;
        PE_parse_boot_argn("offline-legacy-unit-scale", &scale, sizeof(scale));
        if (scale < 1 || scale > 3) scale = 2;
        dtSetU32(chosen, "display-scale", scale);
        dtSetU32(chosen, "display-rotation", 0);
        chosen->release();
    }
    IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane);
    if (root) {
        IORegistryEntry *product = IORegistryEntry::fromPath("/product", gIODTPlane);
        if (!product) {
            OSDictionary *props = OSDictionary::withCapacity(4);
            product = OSTypeAlloc(IORegistryEntry);
            if (props && product && product->init(props)) {
                product->setName("product");
                dtSetCStr(product, "name", "product");
                product->attachToParent(root, gIODTPlane);
            } else {
                OSSafeReleaseNULL(product);
            }
            OSSafeReleaseNULL(props);
        }
        if (product) {
            // Force QuartzCore to pick plain uncompressed 'BGRA' surfaces
            dtSetCStr(product, "artwork-display-gamut", "sRGB");
            dtSetU32(product, "artwork-scale-factor", 2);
            dtSetCStr(product, "artwork-device-idiom", "phone");
            dtSetU32(product, "device-perf-memory-class", 2);
            product->release();
        }
        IORegistryEntry *defaults = IORegistryEntry::fromPath("/defaults", gIODTPlane);
        if (!defaults) {
            OSDictionary *dprops = OSDictionary::withCapacity(4);
            defaults = OSTypeAlloc(IORegistryEntry);
            if (dprops && defaults && defaults->init(dprops)) {
                defaults->setName("defaults");
                dtSetCStr(defaults, "name", "defaults");
                defaults->attachToParent(root, gIODTPlane);
            } else {
                OSSafeReleaseNULL(defaults);
            }
            OSSafeReleaseNULL(dprops);
        }
        if (defaults) {
            dtSetU32(defaults, "sleep-disabled", 1);
            defaults->release();
        }
        root->release();
    }
}

static void aksPublish(void) {
    char head[48];
    snprintf(head, sizeof(head), "AKS st=%u op=%u cl=%u",
             native_keyevents_stage, native_aks_opens, native_aks_calls);
    for (unsigned i = 0; i < 47; ++i) boot_progress_ext[4][i] = head[i] ? head[i] : ' ';
    boot_progress_ext[4][47] = 0;
}

extern "C" volatile int native_mobile_graphics_load_status;

static void dispPublish(const char *tag, int a, int b, int c) {
    char row[48];
    snprintf(row, sizeof(row), "DSP %s %x/%x/%x st=%u", tag, a, b, c, native_legacy_stage);
    for (unsigned i = 0; i < 47; ++i) boot_progress_ext[5][i] = row[i] ? row[i] : ' ';
    boot_progress_ext[5][47] = 0;
}

static void startKeyStoreEvents(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("sheng-aks", &enabled, sizeof(enabled)) || enabled != 1 || native_keyevents_stage) return;
    native_keyevents_stage = 1;
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) return;
    IOService *provider = IOService::getResourceService();
    if (!provider) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = (int)OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) return;
    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool ok = service && service->init() && service->attach(provider) && service->start(provider);
    if (!ok) {
        if (service) service->release();
        native_keyevents_status = kIOReturnError;
        return;
    }
    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
    aksPublish();
}

extern "C" {

void native_keyevents_open_refused(void) { native_keyevents_refused_opens = native_keyevents_refused_opens + 1; }
bool native_aks_state_enabled(void) {
    unsigned v = 0;
    return PE_parse_boot_argn("sheng-aks", &v, sizeof(v)) && v == 1;
}
uint32_t native_aks_lock_state(void) {
    unsigned v = 0;
    if (!PE_parse_boot_argn("sheng-aks-sls", &v, sizeof(v)) || v > 7) v = 0;
    return v;
}
void native_aks_opened(void) { native_aks_opens = native_aks_opens + 1; aksPublish(); }
void native_aks_call(uint32_t selector, int32_t result) {
    native_aks_calls = native_aks_calls + 1;
    if (selector < 128) { aks_count[selector] = aks_count[selector] + 1; aks_rc[selector] = result; }
    else { aks_hi_cnt = aks_hi_cnt + 1; aks_hi_sel = selector; aks_hi_rc = result; }
    aksPublish();
}
void native_aks_note_shape(uint32_t sel, uint32_t si, uint32_t so,
                           uint32_t sti, uint32_t sto, uint32_t di, uint32_t d_o,
                           uint64_t i0, int32_t rc) {
    uint32_t idx = __atomic_fetch_add(&aks_shape_wr, 1u, __ATOMIC_RELAXED) % 12u;
    aks_shapes[idx] = { sel, si, so, sti, sto, di, d_o, i0, rc };
}
size_t r11_aks_diag(char *out, size_t cap) {
    if (!out || cap < 32) return 0;
    int n = snprintf(out, cap, "aks st=%u op=%u cl=%u hi=%u(s=%u rc=%x)\n",
                     native_keyevents_stage, native_aks_opens, native_aks_calls,
                     aks_hi_cnt, aks_hi_sel, (uint32_t)aks_hi_rc);
    if (n < 0) return 0;
    size_t pos = (size_t)n < cap ? (size_t)n : cap - 1;
    for (uint32_t s = 0; s < 128 && pos + 32 < cap; ++s) {
        uint32_t c = aks_count[s];
        if (!c) continue;
        int m = snprintf(out + pos, cap - pos, "s%u: %u rc=%x\n", s, c, (uint32_t)aks_rc[s]);
        if (m > 0) pos += (size_t)m < (cap - pos) ? (size_t)m : (cap - pos - 1);
    }
    uint32_t total = aks_shape_wr;
    uint32_t cnt = total < 12u ? total : 12u;
    for (uint32_t i = 0; i < cnt && pos + 80 < cap; ++i) {
        uint32_t idx = (total - cnt + i) % 12u;
        const AksShape &sh = aks_shapes[idx];
        int m = snprintf(out + pos, cap - pos,
                         "sh s%u si=%u so=%u st=%u/%u d=%u/%u i0=%llx rc=%x\n",
                         sh.sel, sh.si, sh.so, sh.sti, sh.sto, sh.di, sh.d_o,
                         (unsigned long long)sh.i0, (uint32_t)sh.rc);
        if (m > 0) pos += (size_t)m < (cap - pos) ? (size_t)m : (cap - pos - 1);
    }
    return pos;
}

__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *obj, void *caller) {
    native_legacy_guard_slot = slot;
    native_legacy_guard_object = (uintptr_t)obj;
    native_legacy_guard_caller = (uintptr_t)caller;
    panic("R11LegacyDisplay unimplemented abstract slot %u (obj=%p caller=%p)", slot, obj, caller);
}

bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *map, uint32_t w, uint32_t h) {
    native_legacy_gop_map = (uintptr_t)map;
    native_legacy_gop_virtual = map ? (uint64_t)map->getVirtualAddress() : 0;
    native_legacy_gop_physical = map ? (uint64_t)map->getPhysicalAddress() : 0;
    native_legacy_gop_bytes = map ? (uint64_t)map->getLength() : 0;
    native_legacy_gop_width = w;
    native_legacy_gop_height = h;
    return true;
}

void native_legacy_registration_observed(IOService *) {
    native_legacy_registration_calls = native_legacy_registration_calls + 1;
}

void native_legacy_swap_stage(unsigned) {}

void native_legacy_client_enter(task_t task, uint32_t type) {
    native_legacy_client_calls = native_legacy_client_calls + 1;
    native_legacy_client_task = (uintptr_t)task;
    native_legacy_client_type = type;
    native_legacy_client_pid = proc_selfpid();
    proc_selfname(native_legacy_client_name, sizeof(native_legacy_client_name));
}

void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    native_legacy_client_status = status;
    native_legacy_client_object = (uintptr_t)client;
    if (client) {
        const OSMetaClass *meta = client->getMetaClass();
        const char *cls = meta ? meta->getClassName() : nullptr;
        if (cls) strlcpy(native_legacy_client_class, cls, sizeof(native_legacy_client_class));
    }
    size_t pos = strlen(native_legacy_client_log);
    if (pos + 24 < sizeof(native_legacy_client_log)) {
        snprintf(native_legacy_client_log + pos, sizeof(native_legacy_client_log) - pos,
                 "%d:%.7s:%u:%x ", native_legacy_client_pid, native_legacy_client_name,
                 native_legacy_client_type, (unsigned)status & 0xfffu);
    }
}

void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    native_legacy_pm_stage = stage;
    native_legacy_pm_status = status;
    native_legacy_pm_ordinal = (uint32_t)ordinal;
    native_legacy_pm_calls = native_legacy_pm_calls + 1;
    if (stage == 3) native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
}

void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy) {
    uint32_t n = native_legacy_frame_count;
    uint64_t now, freq;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!frameEpoch) frameEpoch = now;
    if (n < 32) {
        native_legacy_frame_kind[n] = kind;
        native_legacy_frame_time[n] = freq ? (uint32_t)((now - frameEpoch) / freq) : 0;
        native_legacy_frame_stats[n][0] = count;
        native_legacy_frame_stats[n][1] = minx;
        native_legacy_frame_stats[n][2] = miny;
        native_legacy_frame_stats[n][3] = maxx;
        native_legacy_frame_stats[n][4] = maxy;
    }
    native_legacy_frame_count = n + 1;
}

void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other) {
    uint32_t n = native_legacy_frame_count;
    if (!n || n > 8) return;
    n -= 1;
    for (unsigned i = 0; i < 4; ++i) {
        native_legacy_frame_colors[n][i] = colors[i];
        native_legacy_frame_color_counts[n][i] = counts[i];
    }
    native_legacy_frame_color_other[n] = other;
}

void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t pln, uint64_t stride, uint64_t alloc, uint64_t bytes) {
    native_legacy_rej_surface[0] = w;
    native_legacy_rej_surface[1] = h;
    native_legacy_rej_surface[2] = fmt;
    native_legacy_rej_surface[3] = pln;
    native_legacy_rej_surface[4] = stride;
    native_legacy_rej_surface[5] = alloc;
    native_legacy_rej_surface[6] = bytes;
}

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface) {
    if (accepted) native_legacy_swap_accepted_count = native_legacy_swap_accepted_count + 1;
    else {
        native_legacy_swap_rejected_count = native_legacy_swap_rejected_count + 1;
        native_legacy_rej_reason = reason;
        if (surface) {
            const OSMetaClass *meta = reinterpret_cast<const OSObject *>(surface)->getMetaClass();
            const char *cls = meta ? meta->getClassName() : nullptr;
            if (cls) strlcpy(native_legacy_rej_class, cls, sizeof(native_legacy_rej_class));
        }
    }
    native_legacy_swap_validation_calls = native_legacy_swap_validation_calls + 1;
    native_legacy_swap_validation_result = accepted ? 1 : 0;
    native_legacy_swap_validation_reason = reason;
    native_legacy_swap_request = (uintptr_t)request;
    native_legacy_swap_surface = (uintptr_t)surface;
}

bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls = native_legacy_prepare_calls + 1;
    native_legacy_prepare_reason = 0;
    native_legacy_prepare_attempts = 0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) { native_legacy_prepare_reason = 1; return false; }
    if (!ml_get_interrupts_enabled()) { native_legacy_prepare_reason = 2; return false; }
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        native_legacy_prepare_attempts = attempt + 1;
        if (boot_progress_prepare_scanout()) return true;
        IOSleep(1);
    }
    native_legacy_prepare_reason = 3;
    if (boot_progress_cancel_scanout) boot_progress_cancel_scanout();
    return false;
}

void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes) {
    native_legacy_transfer_calls = native_legacy_transfer_calls + 1;
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
}

void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes) {
    native_legacy_copy_bytes_last = bytes;
    native_legacy_copy_bytes_sum = native_legacy_copy_bytes_sum + bytes;
    native_legacy_copy_n = native_legacy_copy_n + 1;
    native_legacy_copy_last = ticks;
    native_legacy_copy_sum = native_legacy_copy_sum + ticks;
    if (ticks > native_legacy_copy_max) native_legacy_copy_max = ticks;
}

void native_legacy_retirement_observed(IOService *) {
    native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
}

void native_legacy_vsync_observed(unsigned event, unsigned) {
    if (event < 6) native_legacy_vsync_events[event] = native_legacy_vsync_events[event] + 1;
}

// Called from bsd_init.c after com.apple.iokit.IOMobileGraphicsFamily loads.
void native_legacy_display_probe(void) {
    if (native_legacy_stage) return;
    native_legacy_stage = 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { native_legacy_stage = 9; return; }
    native_legacy_display_static_init();
    native_legacy_meta_status = (int)OSMetaClass::postModLoad(handle);
    if (native_legacy_meta_status) { native_legacy_stage = 9; return; }

    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 || video.v_rotate || video.v_rowBytes < (uint64_t)video.v_width * 4) {
        native_legacy_stage = 2;
        return;
    }
    native_legacy_video_base = video.v_baseAddr;
    native_legacy_video_bytes = (uint64_t)video.v_rowBytes * video.v_height;

    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) { native_legacy_stage = 12; return; }
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    native_legacy_parent_match = (display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOService")) ? 1 : 0;
    native_legacy_stage = 3;
    native_legacy_init_result = display->init() ? 1 : 0;

    unsigned phase = 4;
    PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    if (native_legacy_init_result && (phase == 2 || phase == 3 || phase == 4)) {
        parkedLegacyDisplay = display;
        native_legacy_stage = 4;
        return;
    }
    native_legacy_stage = 7;
    display->release();
    native_legacy_released = 1;
    native_legacy_stage = 8;
}

extern "C" int native_kext_force_start(const char *identifier, int *status);

// Called from bsd_autoconf() right after IOKitBSDInit().
void native_legacy_display_late_probe(void) {
    enrichDisplayDeviceTree();
    startKeyStoreEvents();

    // Load or force-start IOSurface and IOMobileGraphicsFamily (on R11 prelinked kexts
    // are not marked loaded in OSKext, so OSKextLoadKextWithIdentifier fails and
    // native_kext_force_start() runs their C++ OSMetaClass initializers + start()).
    native_legacy_surface_status = (int)OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    int surfForce = -1, gfxForce = -1, gfxLate = -1;
    if (native_legacy_surface_status != 0) {
        native_kext_force_start("com.apple.iokit.IOSurface", &surfForce);
    }
    if (!parkedLegacyDisplay) {
        gfxLate = (int)OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
        if (gfxLate != 0) {
            native_kext_force_start("com.apple.iokit.IOMobileGraphicsFamily", &gfxForce);
        }
        const OSSymbol *sym = OSSymbol::withCString("IOMobileFramebufferLegacy");
        bool hasMeta = sym && OSMetaClass::getMetaClassWithName(sym) != nullptr;
        OSSafeReleaseNULL(sym);
        if (boot_progress_stage) {
            char msg[96];
            snprintf(msg, sizeof(msg), "R11DSP surf=%x/%x gfx=%x/%x meta=%u aks=%u",
                     native_legacy_surface_status, surfForce, gfxLate, gfxForce,
                     hasMeta ? 1u : 0u, native_keyevents_stage);
            boot_progress_stage(msg);
        }
        if (hasMeta || gfxLate == 0 || gfxForce == 0) {
            native_legacy_display_probe();
        }
    }

    IOService *display = parkedLegacyDisplay;
    parkedLegacyDisplay = nullptr;
    if (!display) {
        dispPublish("nodisp", gfxLate, gfxForce, native_legacy_meta_status);
        return;
    }

    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
        video.v_depth != 32 || video.v_rotate || video.v_rowBytes < (uint64_t)video.v_width * 4) {
        display->release();
        native_legacy_released = 1;
        native_legacy_stage = 20;
        dispPublish("novid", 0, 0, 0);
        return;
    }

    OSDictionary *matching = IOService::nameMatching("IOCoreSurfaceRoot");
    IOService *rootService = matching ? IOService::waitForMatchingService(matching, 500000000ull) : nullptr;
    if (rootService) {
        native_legacy_surface_found = 1;
        OSSafeReleaseNULL(rootService);
    }
    OSSafeReleaseNULL(matching);

    // If OSKext did not publish IOSurface's IOKitPersonalities, directly instantiate
    // and start IOSurfaceRoot on IOResources so userland (backboardd/CARenderServer)
    // can allocate IOSurfaces.
    if (!native_legacy_surface_found) {
        OSObject *srObj = OSMetaClass::allocClassWithName("IOSurfaceRoot");
        IOService *sr = OSDynamicCast(IOService, srObj);
        IOService *res = IOService::getResourceService();
        if (sr && res && sr->init() && sr->attach(res) && sr->start(res)) {
            sr->registerService();
            native_legacy_surface_found = 2;
        } else {
            OSSafeReleaseNULL(srObj);
            native_legacy_surface_found = 3;
        }
    }

    IOPlatformDevice *nub = new IOPlatformDevice;
    IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, (uint64_t)video.v_rowBytes * video.v_height);
    OSArray *ranges = OSArray::withCapacity(1);
    IOService *parent = IOService::getResourceService();
    native_legacy_nub = (uintptr_t)nub;
    bool nubStarted = false;
    if (nub && memory && ranges && parent && nub->init()) {
        ranges->setObject(memory);
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebuffer");
        if (nub->attach(parent) && nub->start(parent)) nubStarted = true;
    }
    if (!nubStarted) {
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(nub);
        display->release();
        native_legacy_released = 1;
        native_legacy_stage = 22;
        return;
    }

    IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (armIo) {
        const char type[] = "display-subsystem";
        if (dtSetBytes(nub, "device_type", type, sizeof(type))) {
            dtSetCStr(nub, "name", "disp0");
            dtSetCStr(nub, "compatible", "r11,boot-framebuffer");
            dtSetU32(nub, "dot-pitch", 401);
            nub->setName("disp0", gIODTPlane);
            native_legacy_dt_attached = nub->attachToParent(armIo, gIODTPlane) ? 1 : 0;
        }
    }

    SInt32 score = 0;
    if (display->probe(nub, &score) == display) {
        native_legacy_probe_match = 1;
        if (display->attach(nub)) {
            native_legacy_stage = 5;
            native_legacy_start_result = display->start(nub) ? 1 : 0;
        }
    }

    if (native_legacy_start_result) {
        activeLegacyDisplay = display;
        native_legacy_workloop = (uintptr_t)display->getWorkLoop();
        native_legacy_stage = 10;
        if (r11_touch_start) r11_touch_start();
        if (r11_usb_start) r11_usb_start();
        if (r11_battery_start) r11_battery_start();
        if (r11_gpu_start) r11_gpu_start();
        OSSafeReleaseNULL(armIo);
        return;
    }

    native_legacy_stage = 6;
    display->detach(nub);
    if (native_legacy_dt_attached && armIo) nub->detachFromParent(armIo, gIODTPlane);
    OSSafeReleaseNULL(armIo);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(memory);
    OSSafeReleaseNULL(nub);
    display->release();
    native_legacy_released = 1;
}

}  // extern "C"
