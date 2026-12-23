// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660) 电池电量计 (BLSP1 QUP2 bq27541@55) 与 PM660 SMB2 (SPMI v3) 遥测接口。
#ifndef R11_BATTERY_H
#define R11_BATTERY_H

#include <stdint.h>

struct R11BatteryTelemetry {
  uint32_t state;           // 0=未启动 1=映射中 2=运行中 0x8x=映射失败 0x9x=I2C失败
  uint32_t i2c_ok;          // bq27541 成功读取次数
  uint32_t i2c_err;         // bq27541 失败次数
  uint32_t dev_type;        // bq27541 Control(0x0001) -> 0x0421
  uint32_t soc_pct;         // StateOfCharge (0..100%)
  uint32_t voltage_mv;      // Voltage (mV)
  int32_t  current_ma;      // AverageCurrent (mA, 正=充电 负=放电)
  int32_t  temp_c_x10;      // 温度 * 10 (例如 243 = 24.3°C)
  uint32_t rm_mah;          // RemainingCapacity (mAh)
  uint32_t fcc_mah;         // FullChargeCapacity (mAh)
  uint32_t bq_flags;        // Flags (0x0A)
  uint32_t spmi_state;      // 0=未启动 1=映射完成 2=已找到chgr/usb APID 0x8x=失败
  uint32_t spmi_apid_chgr;  // ppid 0x010 (chgr@1000)
  uint32_t spmi_apid_usb;   // ppid 0x013 (usb-chgpth@1300)
  uint32_t spmi_owner_chgr;
  uint32_t spmi_owner_usb;
  uint32_t chgr_status1;    // 0x1006 BATTERY_CHARGER_STATUS_1
  uint32_t chgr_enable_cmd; // 0x1042 CHARGING_ENABLE_CMD
  uint32_t usb_rt_sts;      // 0x1310 USBIN_INT_RT_STS (bit4=PLUGIN)
  uint32_t usb_cmd_il;      // 0x1340 USBIN_CMD_IL (bit0=SUSPEND)
  uint32_t usb_online;      // 1=外部USB供电在线
  uint32_t is_charging;     // 1=硬件正在充电
  uint32_t ps_meta_status;  // IOPMPowerSource postModLoad 返回值
  uint32_t ps_published;    // 1=已注册 IOPMPowerSource
  uint32_t ps_updates;      // updateStatus() 调用次数
  uint32_t btn_apid_pon;    // ppid 0x008 (PM660 PON)
  uint32_t btn_apid_g5;     // ppid 0x2c4 (PM660L GPIO5, VolDown)
  uint32_t btn_apid_g8;     // ppid 0x2c7 (PM660L GPIO8, VolUp)
  uint32_t btn_raw_pon;     // PON_RT_STS (0x008:0x10) bit0=PWR bit1=RESIN
  uint32_t btn_raw_g5;      // PM660L GPIO5 RT_STS (0x2c4:0x10) bit0 低有效
  uint32_t btn_raw_g8;      // PM660L GPIO8 RT_STS (0x2c7:0x10) bit0 低有效
  uint32_t btn_state;       // 去抖状态: bit0=Power bit1=VolUp bit2=VolDown
  uint32_t btn_events;      // 上报 wayne_hid_key() 事件数
  uint32_t btn_cfg_g5;      // (owner<<24)|(reg46<<16)|(reg42<<8)|reg40
  uint32_t btn_cfg_g8;      // (owner<<24)|(reg46<<16)|(reg42<<8)|reg40
  uint32_t btn_latch;       // (g8_and<<16)|(g5_and<<8)|pon_or
};

#ifdef __cplusplus
extern "C" {
#endif

extern volatile struct R11BatteryTelemetry gR11BatteryTelemetry;

void r11_battery_start(void);

#ifdef __cplusplus
}
#endif

#endif /* R11_BATTERY_H */
