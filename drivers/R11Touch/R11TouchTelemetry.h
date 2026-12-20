// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660, Synaptics S3508 RMI4) 触摸与 HID 运行期遥测结构。
#ifndef R11_TOUCH_TELEMETRY_H
#define R11_TOUCH_TELEMETRY_H

#include <stdint.h>

struct R11TouchTelemetry {
  uint32_t touch_state;          // 0=未启动 1=映射中 2=QUP就绪 3=PDT就绪 4=运行中 0x8x=映射失败 0x9x=初始化失败
  uint32_t power_step;           // 0=未动gpio15直接探通 1=拉高gpio15+复位后探通
  uint32_t touch_i2c_nacks;
  uint32_t touch_i2c_timeouts;
  uint32_t touch_last_err;       // (qupErrorFlags << 16) | (i2cStatus & 0xffff)
  uint32_t touch_fail_step;      // 1=bringUp 2=runSeg 3=finish 4=pdt 5=clk/state
  uint32_t touch_polls;
  uint32_t touch_active_frames;
  uint32_t touch_gpio_irq_rst;   // (gpio67_io << 16) | gpio66_io
  uint32_t touch_last_xy_slots;  // (lastX << 20) | (lastY << 8) | activeMask
  uint32_t touch_last_raw0;
  uint32_t touch_last_raw1;

  uint32_t f01_ctrl;
  uint32_t f01_data;
  uint32_t f12_query;
  uint32_t f12_ctrl;
  uint32_t f12_data;
  uint32_t d1_addr;              // F12 2D data1 实际寄存器地址
  uint32_t d1_present;           // (q7 << 24) | (q8 << 16) | (q9 << 8) | q0
  uint32_t f01_status;           // (F01 data0 << 8) | F01 data1（最近非零或当前）
  uint32_t f01_ctrl_rb;          // (F01 ctrl0 << 8) | F01 ctrl1 回读
  uint32_t fw_id;                // 产品/固件标识 (F01 query 或 F34 build_id)
  uint32_t irq_asserts;          // gpio67 低电平触发次数

  uint32_t hid_meta_status;      // postModLoad 返回值
  uint32_t hid_btn_opens;
  uint32_t hid_touch_opens;
  uint32_t hid_touch_open_now;
  uint32_t hid_touch_events;
  uint32_t hid_touch_downs;
  uint32_t hid_touch_ups;
  uint32_t hid_btn_events;
  uint32_t hid_last_xy;          // (x << 16) | y
  uint32_t hid_queue_enqueued;
  uint32_t hid_queue_dropped;
  uint32_t hid_ent_fail;         // entitlement 拒绝次数
};

#ifdef __cplusplus
extern "C" {
#endif

extern volatile struct R11TouchTelemetry gR11TouchTelemetry;

void r11_touch_start(void);
void WayneHIDStart(void);
void WayneTouchLiveStart(void);
void wayne_hid_key(int key, int down);
void wayne_hid_touch(int finger, int down, int x, int y);
void wayne_hid_touch_frame(const uint8_t *downMask10, const int *x10, const int *y10, int maxX, int maxY);

#ifdef __cplusplus
}
#endif

// 兼容 WayneTouch/hid 原文件直接引用 gWayneUITelemetry
#define gWayneUITelemetry gR11TouchTelemetry

#endif /* R11_TOUCH_TELEMETRY_H */
