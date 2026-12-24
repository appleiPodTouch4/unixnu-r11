// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660 / Adreno 512) 阶段 1/2 硬件点亮与 2D Blit 扫描输出接口。
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct R11GpuTelemetry {
  uint32_t magic;          // 'R','G','P','1' = 0x31504752
  uint32_t stage;          // 0=idle 1..5=pwr/rbbm 6=smmu_ro 7=smmu_s1 8=hw_init 9=fence_ok
  uint32_t err;
  uint32_t hw_ready;

  uint32_t gcc_ahb_a;
  uint32_t gcc_bimc_a;
  uint32_t cx_gdscr_a;
  uint32_t gx_gdscr_a;
  uint32_t gfx3d_cbcr_a;
  uint32_t rbbmtmr_cbcr_a;

  uint32_t smmu_cr0;
  uint32_t smmu_idr0;
  uint32_t smmu_idr1;
  uint32_t smmu_idr2;
  uint32_t smmu_smr0_b, smmu_smr0_a;
  uint32_t smmu_s2cr0_b, smmu_s2cr0_a;
  uint32_t smmu_cbar0_b, smmu_cbar0_a;
  uint32_t smmu_cba2r0_b, smmu_cba2r0_a;
  uint32_t smmu_cb0_sctlr_a;
  uint32_t smmu_gfsr;
  uint32_t smmu_cb0_fsr;
  uint64_t smmu_cb0_far;

  uint64_t dma_phys;
  uint64_t pt_phys;

  uint32_t rbbm_status_b;
  uint32_t rbbm_status_a;
  uint32_t rbbm_int0;
  uint32_t cp_rptr_b;
  uint32_t cp_rptr_a;
  uint32_t cp_wptr_a;
  uint32_t fence_w0;
  uint32_t fence_w1;
  uint32_t fence_wait_us;
  uint64_t alwayson_t0;
  uint64_t alwayson_t1;

  uint32_t gpu_mhz;
  uint32_t zap_ok;
  uint32_t trust_before;
  uint32_t trust_after;
  int64_t  scm_pas_sup;
  int64_t  scm_init_rc;
  int64_t  scm_mem_rc;
  int64_t  scm_auth_rc;

  uint32_t blit_ok;
  uint32_t blit_matched;
  uint32_t blit_first_bad;
  uint32_t blit_wait_us;

  uint32_t fb_mapped;
  uint32_t fb_w;
  uint32_t fb_h;
  uint32_t fb_pitch;
  uint64_t fb_phys;

  uint32_t scanout_enabled;
  uint32_t scanout_frames;
  uint32_t scanout_fallbacks;
  uint32_t scanout_last_us;
  uint32_t scanout_avg_us;
  uint32_t scanout_last_err;
  uint32_t scanout_cache_hits;
  uint32_t scanout_cache_misses;
  uint32_t last_src_w;
  uint32_t last_src_h;
  uint32_t last_src_pitch;
};

void   r11_gpu_start(void);
void   r11_gpu_cmd(char ch);
size_t r11_gpu_diag(char *out, size_t cap);
void   r11_gpu_get_telemetry(struct R11GpuTelemetry *out);
void   r11_gpu_scanout_init(uint64_t fbPhys, uint32_t width, uint32_t height, uint32_t rowBytes);
int    r11_gpu_scanout_frame(void *memDesc, uint64_t offset, const void *srcVirt,
                             uint32_t srcPitch, uint32_t width, uint32_t height, uint32_t pixelFormat);

#ifdef __cplusplus
}
#endif
