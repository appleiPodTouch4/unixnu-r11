// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660, BLSP1 QUP1 I2C @ 0x0C175000 + Synaptics S3508 @ 0x20) 硬件寄存器定义。
// 所有地址与引脚已由 r11-stock.dts 与真机 TWRP dmesg 双重核实。
#ifndef R11_TOUCH_REGS_H
#define R11_TOUCH_REGS_H

// BLSP1 QUP1 I2C 控制器
#define kQupPhys             0x0c175000ULL
#define kQupSize             0x1000U

// GCC 时钟窗口（SDM660 gcc-sdm660.c）
#define kGccAhbHaltPhys      0x00117000ULL   // gcc_blsp1_ahb_clk CBCR (+0x004)
#define kGccI2cPhys          0x00119000ULL   // blsp1_qup1_i2c_apps_clk (+0x008 branch, +0x020 cmd, +0x024 cfg)
#define kGccAhbVotePhys      0x00152000ULL   // AHB vote (+0x004 bit 17)
#define kGccWindowSize       0x1000U

#define kGccAhbHaltOff       0x004U
#define kGccI2cBranchOff     0x008U
#define kGccI2cCmdOff        0x020U
#define kGccI2cCfgOff        0x024U
#define kGccAhbVoteOff       0x004U

#define kRcgCmdUpdate        0x1U
#define kRcgCfgSrcShift      8U
#define kRcgCfgSrcMask       0x700U
#define kRcgDiv1             0x1U
#define kRcgCfgWritable      0x11F000U
#define kRcgSrcXo            0U
#define kRcgUpdateSpin       65536U

#define kCbcrClkOff          0x80000000U
#define kCbcrFsmShift        28U
#define kCbcrFsmMask         0x70000000U
#define kCbcrFsmOn           2U
#define kCbcrEnable          0x1U
#define kAhbVoteBit          17U
#define kCbcrSpin            65536U

// TLMM（SDM660 pinctrl-sdm660.c）
#define kTlmmSouthPhys       0x03100000ULL   // gpio2 (SDA), gpio3 (SCL)
#define kTlmmNorthPhys       0x03900000ULL   // gpio15 (vdd_2v8), gpio66 (reset), gpio67 (irq)
#define kTlmmPinStride       0x1000U

#define kPinGpio2Phys        (kTlmmSouthPhys + 2ULL * kTlmmPinStride)
#define kPinGpio15Phys       (kTlmmNorthPhys + 15ULL * kTlmmPinStride)
#define kPinGpio66Phys       (kTlmmNorthPhys + 66ULL * kTlmmPinStride)
#define kPinPairSize         0x2000U

#define kPinCtl              0x000U
#define kPinIo               0x004U
#define kPinIntrCfg          0x008U
#define kPinIntrStatus       0x00cU

#define kPinMuxShift         2U
#define kPinMuxMask          0x3CU
#define kPinPullMask         0x3U
#define kPinDrvShift         6U
#define kPinDrvMask          0x7U
#define kPinOeBit            9U
#define kPinOutBit           1U

#define kPinFuncGpio         0U
#define kPinFuncBlspI2c1     3U
#define kPinDrv2mA           0U
#define kPinPullNone         0U
#define kPinPullUp           3U

#define kR11Vdd2v8Pin        15U             // touchpanel_vdd fixed regulator (active high)
#define kR11TouchResetPin    66U             // active low
#define kR11TouchIrqPin      67U             // active low (IRQ_TYPE_LEVEL_LOW / 0x2008)

// QUP v2 核心寄存器
#define kQupConfig           0x000U
#define kQupState            0x004U
#define kQupIoMode           0x008U
#define kQupSwReset          0x00cU
#define kQupOperational      0x018U
#define kQupErrorFlags       0x01cU
#define kQupMxOutputCnt      0x100U
#define kQupOutFifoBase      0x110U
#define kQupMxWriteCnt       0x150U
#define kQupMxInputCnt       0x200U
#define kQupMxReadCnt        0x208U
#define kQupInFifoBase       0x218U
#define kQupI2cClkCtl        0x400U
#define kQupI2cStatus        0x404U
#define kQupI2cMasterGen     0x408U

#define kQupStateReset       0U
#define kQupStateRun         1U
#define kQupStatePause       3U
#define kQupStateMask        3U
#define kQupStateValid       0x4U
#define kQupI2cMastGen       0x10U

#define kQupNackFlag         0x8U
#define kQupInNotEmpty       0x20U
#define kQupOutSvcFlag       0x100U
#define kQupInSvcFlag        0x200U
#define kQupMxOutputDone     0x400U
#define kQupMxInputDone      0x800U

#define kQupNoInput          0x80U
#define kQupRepackEn         0xC000U
#define kQupV2TagsEn         1U
#define kI2cMiniCore         (2U << 8)
#define kI2cNValV2           7U              // 8-bit FIFO entries (v2)，对齐 WayneTouchRegs.h

#define kQupOutBlockSize(x)  (((x) >> 0) & 3U)
#define kQupOutFifoSize(x)   (((x) >> 2) & 7U)
#define kQupInBlockSize(x)   (((x) >> 5) & 3U)
#define kQupInFifoSize(x)    (((x) >> 7) & 7U)

#define kQupTagV2Start       0x81U
#define kQupTagV2DataWr      0x82U
#define kQupTagV2DataWrStop  0x83U
#define kQupTagV2DataRdStop  0x87U

#define kQupStatusErrorFlags 0x7CU
#define kI2cStatusBusActive  (1U << 8)
#define kI2cStatusErrorMask  0x38000fcU      // 对齐 WayneTouchRegs.h（含 kQupNackFlag=0x8 与 bits 2..7）
#define kQupMxConfigDuringRun 0x80000000U
#define kQupRxTagLen         2U
#define kQupI2cClk400k       0x00000315U

// Synaptics S3508 RMI4 常量
#define kS3508Addr           0x20U
#define kRmiPageSelectReg    0xFFU
#define kRmiPdtEntryStart    0xE9U
#define kRmiPdtEntrySize     6U
#define kRmiMaxFingers       5U              // 单次 40B burst read 稳进 64B FIFO，后续可扩至 10
#define kRmiF12FingerBytes   8U              // [0]=type, [1..2]=X, [3..4]=Y, [5]=Z, [6]=WX, [7]=WY
#define kR11PanelWidth       1080U
#define kR11PanelHeight      1920U

#endif /* R11_TOUCH_REGS_H */
