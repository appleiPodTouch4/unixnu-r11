#ifndef WAYNE_BOOT_LOG_H
#define WAYNE_BOOT_LOG_H

/* Shared, little-endian RAM record. Firmware validates the reserved map first.
 * No kernel pointers appear on disk. seq must be even and total/~total agree. */
/* The firmware-reserved diagnostic tail is outside DarwinBoot's owned window:
 * DRAM 0x80000000..0x100000000, owned window 0x80000000..0xFFC00000. */
#define WAYNE_DIAG_TAIL_PA      0xA0000000ull
#define WAYNE_DIAG_TAIL_BYTES   0x00400000u
#define WAYNE_BOOT_LOG_PA       WAYNE_DIAG_TAIL_PA
#define WAYNE_BOOT_LOG_BYTES    0x40000u
#define WAYNE_BOOT_LOG_MAGIC    0x4C524257u /* "WBRL" */
#define WAYNE_BOOT_LOG_VERSION  1u
#define WAYNE_BOOT_LOG_HEADER   64u
#define WAYNE_BOOT_LOG_CAPACITY (WAYNE_BOOT_LOG_BYTES - WAYNE_BOOT_LOG_HEADER)
#define WAYNE_BOOT_LOG_CAPTURE  1u
#define WAYNE_BOOT_LOG_EXPORTED 2u
#define WAYNE_BOOT_LOG_PROBE    3u

/* A separate crash-tolerant I/O trace. The diagnostic tail is a firmware
 * reserved 4 MiB range outside the XNU-owned window, while the console record
 * above occupies only its first 256 KiB. Keep
 * this page outside the console seqlock/CRC domain so a watchdog reset during
 * one console character cannot destroy the last completed block-I/O event.
 * Every 64-byte record commits independently; v2 reserves the final slot for
 * the latest IOKit call boundary, leaving 63 rolling event slots. */
#define WAYNE_IO_TRACE_PA             (WAYNE_BOOT_LOG_PA + WAYNE_BOOT_LOG_BYTES)
#define WAYNE_IO_TRACE_BYTES          0x1000u
#define WAYNE_IO_TRACE_RECORD_BYTES   64u
#define WAYNE_IO_TRACE_RECORD_COUNT   (WAYNE_IO_TRACE_BYTES / WAYNE_IO_TRACE_RECORD_BYTES)
#define WAYNE_IO_TRACE_MAGIC          0x45544957u /* "WITE" */
#define WAYNE_IO_TRACE_VERSION        2u
#define WAYNE_IO_TRACE_RING_COUNT    (WAYNE_IO_TRACE_RECORD_COUNT - 1u)

#define WAYNE_IO_TRACE_REQUEST_ENTER  1u
#define WAYNE_IO_TRACE_LOCK_ACQUIRED  2u
#define WAYNE_IO_TRACE_CARD_BEGIN     3u
#define WAYNE_IO_TRACE_CARD_END       4u
#define WAYNE_IO_TRACE_REQUEST_DONE   5u
#define WAYNE_IO_TRACE_COMPLETION_END 6u
#define WAYNE_IO_TRACE_IOKIT_BEGIN    7u
#define WAYNE_IO_TRACE_IOKIT_END      8u
#define WAYNE_IO_TRACE_DIAGNOSTIC     9u
#define WAYNE_IO_TRACE_DIAG_FIRST_WRITE_LEASE_FAILED 1u

#define WAYNE_IO_TRACE_CALL_DEVICE_ATTACH       1u
#define WAYNE_IO_TRACE_CALL_DEVICE_START        2u
#define WAYNE_IO_TRACE_CALL_DRIVER_ATTACH       3u
#define WAYNE_IO_TRACE_CALL_DRIVER_START        4u
#define WAYNE_IO_TRACE_CALL_GPT_SCHEME_INIT     5u
#define WAYNE_IO_TRACE_CALL_GPT_SCHEME_ATTACH   6u
#define WAYNE_IO_TRACE_CALL_GPT_SCHEME_PROBE    7u
#define WAYNE_IO_TRACE_CALL_GPT_SCHEME_START    8u
#define WAYNE_IO_TRACE_CALL_GPT_SCHEME_REGISTER 9u
#define WAYNE_IO_TRACE_CALL_WHOLE_REGISTER      10u
#define WAYNE_IO_TRACE_CALL_PARTITION_REGISTER  11u
#define WAYNE_IO_TRACE_CALL_APFS_SCHEME_PROBE   12u
#define WAYNE_IO_TRACE_CALL_APFS_SCHEME_START   13u
#define WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER 14u
#define WAYNE_IO_TRACE_CALL_APFS_CONTAINER_PROBE 15u
#define WAYNE_IO_TRACE_CALL_APFS_CONTAINER_START 16u
#define WAYNE_IO_TRACE_CALL_APFS_CONTAINER_REGISTER 17u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_ENTRY 18u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_AUTHORIZATION 19u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_WATCHDOG_REARM 20u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_VALIDATE 21u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_RECORD_WRITE 22u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_CONTINUATION_WRITE 23u
#define WAYNE_IO_TRACE_CALL_CHECKPOINT_RETURN 24u
#define WAYNE_IO_TRACE_CALL_MATCH_ROOT_WAIT_BEGIN_LOG 25u
#define WAYNE_IO_TRACE_CALL_MATCH_FIRST_TIMER_SAMPLE 26u
#define WAYNE_IO_TRACE_CALL_MATCH_FIRST_UNLOCK_SAMPLE 27u
#define WAYNE_IO_TRACE_CALL_MATCH_SCHEDULER_BEGIN_LOG 28u
#define WAYNE_IO_TRACE_CALL_MATCH_SCHEDULER_YIELDS 29u
#define WAYNE_IO_TRACE_CALL_MATCH_SCHEDULER_END_LOG 30u
#define WAYNE_IO_TRACE_CALL_MATCH_SECOND_TIMER_SAMPLE 31u
#define WAYNE_IO_TRACE_CALL_MATCH_SECOND_UNLOCK_SAMPLE 32u
#define WAYNE_IO_TRACE_CALL_MATCH_ROOT_WAIT_END_LOG 33u
#define WAYNE_IO_TRACE_CALL_MATCH_SCHEDULER_YIELD_PASS 34u
#define WAYNE_IO_TRACE_CALL_MATCH_SCHEDULER_SKIP_LOG 35u
#define WAYNE_IO_TRACE_CALL_MATCH_NATIVE_ROOT_WAIT 36u
#define WAYNE_IO_TRACE_CALL_WAIT_NOTIFY_LOCK 37u
#define WAYNE_IO_TRACE_CALL_WAIT_COPY_EXISTING 38u
#define WAYNE_IO_TRACE_CALL_WAIT_SET_NOTIFICATION 39u
#define WAYNE_IO_TRACE_CALL_WAIT_SLEEP_DEADLINE 40u
#define WAYNE_IO_TRACE_CALL_WAIT_UNLOCK_NOTIFY 41u
#define WAYNE_IO_TRACE_CALL_WAIT_REMOVE_CANCELLATION 42u
#define WAYNE_IO_TRACE_CALL_WAIT_REMOVE_NOTIFICATION 43u
#define WAYNE_IO_TRACE_CALL_WAIT_RETURN 44u
#define WAYNE_IO_TRACE_CALL_WAIT_RECURSIVE_SLEEP_BEGIN 45u
#define WAYNE_IO_TRACE_CALL_WAIT_RECURSIVE_SLEEP_RETURN 46u
#define WAYNE_IO_TRACE_CALL_WAIT_RELOCK_BEGIN 47u
#define WAYNE_IO_TRACE_CALL_WAIT_RELOCK_END 48u
#define WAYNE_IO_TRACE_CALL_WAIT_LOWLEVEL_ENTRY 49u
#define WAYNE_IO_TRACE_CALL_WAIT_ASSERT_RETURN 50u
#define WAYNE_IO_TRACE_CALL_WAIT_THREAD_RETURN 51u
#define WAYNE_IO_TRACE_CALL_WAIT_LOWLEVEL_RETURN 52u
#define WAYNE_IO_TRACE_CALL_WAIT_UNLOCK_BEGIN 53u
#define WAYNE_IO_TRACE_CALL_WAIT_UNLOCK_RETURN 54u

typedef struct {
  unsigned int magic;
  unsigned int version;
  unsigned int header_bytes;
  unsigned int capacity;
  unsigned int boot_id;
  unsigned int seq;
  unsigned int total;
  unsigned int total_inverse;
  unsigned int state;
  unsigned int stage;
  unsigned int reset_seconds;
  unsigned int reserved[5];
  unsigned char text[WAYNE_BOOT_LOG_CAPACITY];
} WayneBootLog;

typedef char WayneBootLogSizeCheck[(sizeof(WayneBootLog) == WAYNE_BOOT_LOG_BYTES) ? 1 : -1];

typedef struct {
  unsigned int magic;
  unsigned int version;
  unsigned int run_id;
  unsigned int sequence;
  unsigned int kind;
  unsigned int request;
  unsigned int phase;
  unsigned int flags;
  unsigned int block_low;
  unsigned int block_high;
  unsigned int block_count;
  unsigned int value0;
  unsigned int value1;
  unsigned int crc32;
  unsigned int commit_inverse;
  unsigned int reserved;
} WayneIoTraceRecord;

typedef char WayneIoTraceRecordSizeCheck[
    (sizeof(WayneIoTraceRecord) == WAYNE_IO_TRACE_RECORD_BYTES) ? 1 : -1];
typedef char WayneIoTracePageSizeCheck[
    (WAYNE_IO_TRACE_RECORD_COUNT * sizeof(WayneIoTraceRecord) == WAYNE_IO_TRACE_BYTES) ? 1 : -1];

#endif
