// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 触摸与 HID 子系统延迟启动入口。
// 在 native_legacy_display_late_probe()（IOKitBSDInit 之后）中调用，默认启用（r11-touch=0 可关闭）。
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "R11TouchTelemetry.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void r11_hid_event_static_init(void) __asm__("__GLOBAL__sub_I_IOHIDEvent.cpp");
void r11_hid_queue_static_init(void) __asm__("__GLOBAL__sub_I_IOHIDEventServiceQueue.cpp");
void r11_hid_uc_static_init(void) __asm__("__GLOBAL__sub_I_IOHIDEventServiceUserClient.cpp");
void r11_hid_svc_static_init(void) __asm__("__GLOBAL__sub_I_WayneHID.cpp");
}

static bool gR11TouchStarted = false;

extern "C" void
r11_touch_start(void)
{
  unsigned enabled = 1u;
  PE_parse_boot_argn("r11-touch", &enabled, sizeof(enabled));
  if (!enabled || gR11TouchStarted) {
    return;
  }
  gR11TouchStarted = true;

  // 注意：不要调用 OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily")，
  // 本驱动直接从源码编译自包含的 IOHIDEventService / IOHIDEventServiceUserClient。
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) {
    __atomic_store_n(&gR11TouchTelemetry.hid_meta_status, 0xfeu, __ATOMIC_RELAXED);
    return;
  }
  r11_hid_event_static_init();
  r11_hid_queue_static_init();
  r11_hid_uc_static_init();
  r11_hid_svc_static_init();
  const int metaStatus = static_cast<int>(OSMetaClass::postModLoad(handle));
  __atomic_store_n(&gR11TouchTelemetry.hid_meta_status,
      static_cast<uint32_t>(metaStatus), __ATOMIC_RELAXED);
  if (metaStatus != 0) {
    IOLog("R11Touch: HID postModLoad failed: 0x%x\n", metaStatus);
    return;
  }

  WayneHIDStart();
  WayneTouchLiveStart();
  IOLog("R11Touch: started Synaptics S3508 + IOHIDEventService\n");
}
