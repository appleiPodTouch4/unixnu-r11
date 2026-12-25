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
  uint32_t scanout_dcache_us;
  uint32_t scanout_gpu_us;
  uint32_t cpu_mhz;
  uint32_t silver_l;
  uint32_t gold_l;

  uint32_t kmd_published;
  uint32_t kmd_selftest_ok;
  uint32_t kmd_selftest_us;
  uint32_t kmd_opens;
  uint32_t kmd_submits;
  uint32_t kmd_bos_live;
  uint64_t kmd_last_fence;
  uint32_t kmd_3d_ok;
  uint32_t kmd_3d_inside;
  uint32_t kmd_3d_outside;
  uint32_t kmd_3d_us;
  uint32_t b3_accel_ok;
  uint32_t b3_surf_3d_ok;
  uint32_t b3_surf_3d_us;
  uint32_t metal_prop_reads;
  uint32_t metal_plugin_reads;
  uint32_t metal_foreign_opens;
  char     metal_last_reader[16];
  uint32_t b4_mounted;
  int32_t  b4_mount_err;
  uint32_t b4_marks;
  uint32_t b4_last_mark;
  uint32_t b4_reports;
  char     b4_report[64];
};

void     r11_gpu_start(void);
void     r11_gpu_cmd(char ch);
void     r11_gpu_log(const char *fmt, ...);
size_t   r11_gpu_diag(char *out, size_t cap);
void     r11_gpu_get_telemetry(struct R11GpuTelemetry *out);
void     r11_gpu_scanout_init(uint64_t fbPhys, uint32_t width, uint32_t height, uint32_t rowBytes);
int      r11_gpu_scanout_frame(void *memDesc, uint64_t offset, const void *srcVirt,
                               uint32_t srcPitch, uint32_t width, uint32_t height, uint32_t pixelFormat);

int      r11_gpu_vm_map_desc(uint64_t iova, void *memDesc, uint64_t offset, uint64_t bytes, uint32_t writable);
int      r11_gpu_vm_unmap(uint64_t iova, uint64_t bytes);
int      r11_gpu_submit_ibs(const uint64_t *iovas, const uint32_t *dwords, uint32_t count, uint64_t *outFence);
int      r11_gpu_wait_fence(uint64_t fence, uint64_t timeoutNs);
uint64_t r11_gpu_read_alwayson(void);
uint64_t r11_gpu_read_completed_fence(void);
void     r11_gpu_note_kmd_stats(uint32_t published, uint32_t selftestOk, uint32_t selftestUs,
                                uint32_t opens, uint32_t submits, uint32_t bosLive, uint64_t lastFence);
void     r11_gpu_note_3d_stats(uint32_t ok, uint32_t inside, uint32_t outside, uint32_t us);
void     r11_gpu_note_b3_stats(uint32_t accelOk, uint32_t surf3dOk, uint32_t surf3dUs,
                               uint32_t propReads, uint32_t pluginReads, uint32_t foreignOpens,
                               const char *lastReader);
void     r11_gpu_note_b4_stats(uint32_t mounted, int32_t mountErr, uint32_t marks,
                               uint32_t lastMark, uint32_t reports, const char *report);
void     r11_gpu_dump_hang_state(char *buf, uint32_t len);
void     r11_gpu_kmd_publish(void);
void     r11_gpu_kmd_run_selftest(void);
void     r11_gpu_kmd_run_3d_selftest(void);
void     r11_gpu_kmd_run_b3_selftest(void);
void     r11_gpu_b4_mount(void);

#ifdef __cplusplus
}
#endif
