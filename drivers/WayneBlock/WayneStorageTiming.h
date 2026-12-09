#pragma once

struct WayneStorageMetric {
  uint64_t count, totalTicks, maxTicks;
};

static inline uint64_t wayneStorageTicks()
{
  uint64_t ticks;
  __asm__ volatile("isb" ::: "memory");
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
  return ticks;
}

static inline uint64_t wayneStorageMaskIrq()
{
  uint64_t saved;
  __asm__ volatile("mrs %0, daif" : "=r"(saved));
  __asm__ volatile("msr daifset, #2" ::: "memory");
  return saved;
}

static inline void wayneStorageRestoreIrq(uint64_t saved)
{
  __asm__ volatile("msr daif, %0" :: "r"(saved) : "memory");
}

/* Each channel already has one writer at a time. On the pinned single-CPU
 * build a few IRQ-masked stores keep the worker from sampling half an update. */
static inline void wayneStorageFinish(WayneStorageMetric &metric, uint64_t elapsed,
                                      uint64_t *active = nullptr)
{
  const uint64_t saved = wayneStorageMaskIrq();
  ++metric.count;
  metric.totalTicks += elapsed;
  if (elapsed > metric.maxTicks) metric.maxTicks = elapsed;
  if (active) *active = 0;
  wayneStorageRestoreIrq(saved);
}

extern "C" void wayne_block_io_snapshot(WayneStorageMetric *write, WayneStorageMetric *reader,
                                         uint64_t *activeWrite, uint32_t *pendingReaders);
