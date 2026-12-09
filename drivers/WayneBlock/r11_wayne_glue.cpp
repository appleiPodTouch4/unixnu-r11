/*
 * Glue between UniXNU-wayne's proven eMMC block driver (drivers/WayneBlock,
 * copied verbatim) and this port's eMMC read path (bsd/dev/qcom_emmc.c).
 *
 * The wayne driver expects drivers/WayneSdhci's entry points; this port already
 * reads the card through qcom_emmc, so these wrappers hand it the partition
 * window the GPT probe found and serve reads through the same code. Writes are
 * refused: the R11 port has only ever been read from the card.
 */

#include <stdint.h>

/* PE_parse_boot_argn lives in pexpert; only the prototype is needed here. */
extern "C" int PE_parse_boot_argn(const char *, void *, int);
#include <stdbool.h>

extern "C" {
int qcom_emmc_read_blocks(uint64_t lba, uint32_t count, uint8_t *buf);
int qcom_emmc_read_blocks_locked(uint64_t lba, uint32_t count, uint8_t *buf);
extern volatile uint64_t qcom_emmc_part_lba;
extern volatile uint64_t qcom_emmc_part_n;
extern char qcom_emmc_part_row[512];
}

extern "C" bool
wayne_emmc_ready(void)
{
	return qcom_emmc_part_n != 0;
}

extern "C" uint64_t
wayne_emmc_window_first(void)
{
	return qcom_emmc_part_lba;
}

extern "C" uint64_t
wayne_emmc_window_count(void)
{
	return qcom_emmc_part_n;
}

volatile int r11_last_read_err;

extern "C" bool
wayne_emmc_read(uint64_t lba, uint32_t blocks, void *buffer)
{
	if (!buffer || !blocks) {
		return false;
	}
	int err = qcom_emmc_read_blocks_locked(lba, blocks, (uint8_t *)buffer);
	r11_last_read_err = err;
	return err == 0;
}

extern "C" bool
wayne_emmc_writable(void)
{
	return false;
}

extern "C" bool
wayne_emmc_write_allowed(uint64_t lba, uint64_t blocks)
{
	(void)lba;
	(void)blocks;
	return false;
}

extern "C" uint32_t
wayne_emmc_write(uint64_t lba, uint32_t blocks, const void *buffer)
{
	(void)lba;
	(void)blocks;
	(void)buffer;
	return 1;               /* non-zero: refused */
}

extern "C" bool
wayne_emmc_synchronize(void)
{
	return true;            /* nothing is ever written */
}

extern "C" bool
wayne_emmc_cache_known_disabled(void)
{
	return true;
}

extern "C" void
wayne_io_trace_event(uint32_t kind, uint32_t request, uint32_t phase, uint32_t flags,
    uint64_t block, uint32_t blockCount, uint32_t value0, uint32_t value1)
{
	(void)kind;
	(void)request;
	(void)phase;
	(void)flags;
	(void)block;
	(void)blockCount;
	(void)value0;
	(void)value1;
}

extern "C" int
wayne_log_watchdog_rearm(unsigned int seconds)
{
	(void)seconds;
	return 0;               /* no separate watchdog front end on this port */
}

extern "C" int
wayneLogCaptureCpp(uint32_t offset, uint32_t stage_word)
{
	(void)offset;
	(void)stage_word;
	return 0;
}

/*
 * Kernel entry point: publish the eMMC APFS container as an IOMedia so the APFS
 * kext's container scheme can claim it. Called from bsd_autoconf / vfs_subr; the
 * wayne driver itself checks the card and the `wayne-block` boot argument.
 */
extern "C" void wayne_block_run(void);
extern "C" void wayne_block_late_probe(void);
extern "C" void wayne_block_stage_words(volatile uint32_t *stage, volatile uint32_t *detail);
extern "C" void delay(int usec);
extern "C" void boot_progress_stage(const char *text);

extern "C" void
r11_block_paint(uint32_t stage)
{
	if (stage >= 60u && stage <= 79u) {
		delay(60000);
		if (boot_progress_stage) {
			boot_progress_stage("r11: wayne_block stage");
		}
	}
}

extern "C" void
r11_report_media_row(const char *text)
{
	if (!text) return;
	unsigned i = 0;
	while (i + 1 < sizeof(qcom_emmc_part_row) && text[i]) {
		qcom_emmc_part_row[i] = text[i];
		i++;
	}
	qcom_emmc_part_row[i] = '\0';
}

extern "C" void
r11_block_late_probe(void)
{
	wayne_block_late_probe();
}

volatile int r11_block_stage;
static volatile uint32_t r11_block_detail;
/* Diagnostics for the panel: how many times the kernel asked for the publish, and
 * what the partition window looked like at the last ask. */
volatile int r11_publish_calls;
volatile unsigned long long r11_publish_part_n;

extern "C" int
r11_block_publish(void)
{
	/*
	 * r11-skip-publish=1 makes every call site a no-op: the control that proves
	 * whether the hang is in the publish itself or in the eMMC/BSD registration
	 * before it.
	 */
	{
		static int skip = -1;

		if (skip < 0) {
			int value = 0;

			skip = (PE_parse_boot_argn("r11-skip-publish", &value, sizeof(value)) &&
			    value) ? 1 : 0;
		}
		if (skip) {
			wayne_block_stage_words((volatile uint32_t *)&r11_block_stage, &r11_block_detail);
			r11_block_stage = 30;   /* 30: publish skipped by r11-skip-publish */
			return 1;
		}
	}
	/*
	 * Called twice: once from bsd_autoconf (where the eMMC window is still unknown,
	 * so the driver bails after its gate) and again from vfs_subr once the card has
	 * been probed. The wayne driver keeps its own "already published" latch, so this
	 * wrapper must not latch: doing so skipped the call that matters.
	 */
	/* Hand the driver the panel words first, exactly like bsd_init does on wayne:
	 * its ladder then runs 20 (entry) .. 28 (done) inside r11_block_stage. */
	/* Guard against concurrent calls (e.g. bsd_autoconf vs native_autoreset_thread):
	 * wayne_block_run() is not re-entrant and calls OSMetaClass::preModLoad(). */
	static volatile int publishing;
	if (__atomic_exchange_n(&publishing, 1, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	r11_publish_part_n = qcom_emmc_part_n;
	r11_publish_calls++;
	wayne_block_stage_words((volatile uint32_t *)&r11_block_stage, &r11_block_detail);
	wayne_block_run();
	__atomic_store_n(&publishing, 0, __ATOMIC_RELEASE);
	return 1;
}
