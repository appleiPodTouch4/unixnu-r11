// SPDX-License-Identifier: MIT
// Opt-in diagnostic screen for this board's bring-up. Uses the existing XNU
// framebuffer mapping and architectural counter; never changes translation,
// storage, signatures, device registers, power, or display mode.
#include <stdint.h>
#include <stddef.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/sched.h>
#include <kern/host.h>
#include <mach/host_info.h>
extern kern_return_t host_statistics64(host_t host, host_flavor_t flavor, host_info_t info, mach_msg_type_number_t *count);
#include <string.h>
extern void proc_selfname(char *, int);
extern int proc_selfpid(void);
#include <machine/machine_routines.h>
#include <kern/misc_protos.h>
#include <kern/boot_progress.h>
#include <arm/cpu_data_internal.h>
#include <arm/thread.h>
#include <console/video_console.h>
#include "BootProgressCore.h"
#include "BootProgressDisplay.h"
#include "BootProgressPulse.h"
#include "BootProgressLifecycle.h"
static struct bp_exits exit_records,exit_snapshot;
static unsigned exit_lock,exit_dropped;
// Every process name that was exec'd, with its starts, its exits and the second of its first start. The exit records keep only failed exits,
// so a service that starts, works and ends quietly (or never starts) was invisible; this says which of the system's helpers ran at all (int-201:
// the wallpaper's extension, Safari's and the widgets' processes).
static unsigned seconds(void);
enum {BpCensus = 448};   // every process name of a boot (int-213: 389 names, 56 kept)
static struct {char name[24];unsigned short started,exited,first;} census[BpCensus];
static unsigned census_count,census_lock,census_dropped;
static void census_note(const char *name,int exited) {
  if(!name || !name[0])return;
  if(__atomic_exchange_n(&census_lock,1,__ATOMIC_ACQUIRE)) {__atomic_fetch_add(&census_dropped,1,__ATOMIC_RELAXED);return;}
  unsigned i=0;
  while(i<census_count && strncmp(census[i].name,name,sizeof census[i].name-1))++i;
  if(i==census_count) {
    if(census_count>=BpCensus) {__atomic_fetch_add(&census_dropped,1,__ATOMIC_RELAXED);__atomic_store_n(&census_lock,0,__ATOMIC_RELEASE);return;}
    strlcpy(census[i].name,name,sizeof census[i].name);census[i].first=(unsigned short)seconds();++census_count;
  }
  if(exited) {if(census[i].exited<65535)++census[i].exited;} else if(census[i].started<65535)++census[i].started;
  __atomic_store_n(&census_lock,0,__ATOMIC_RELEASE);
}

// Every xpcproxy that ended without exec'ing its job (a job launch that failed in its spawn setup): the job's label from argv, how often, and the
// last exit status and exit-reason namespace/code (int-214: 219 such exits in 4 minutes, launchd the busiest process; the wallpaper's and the
// widgets' extensions are launched this way).
extern int proc_selfexecutableargs(uint8_t *buf,size_t *buflen);
enum {BpXpcFails = 32};
static struct {char label[64];unsigned short count;int status;unsigned ns;uint64_t code;} xpc_fails[BpXpcFails];
static unsigned xpc_fail_count,xpc_fail_lock,xpc_fail_dropped;
static uint8_t xpc_args[512];
static char r11_xpc_bb_regs[64];
extern void boot_progress_xpc_regs(char *, unsigned long) __attribute__((weak_import));
extern char r11_spawn_eacces[96] __attribute__((weak_import));
static void xpc_fail_note(int status,unsigned ns,uint64_t code) {
  char label[64]="?";
  if(!__atomic_exchange_n(&xpc_fail_lock,1,__ATOMIC_ACQUIRE)) {
    // argc, then the exec path and argv strings: the label is the last of the first three strings (path, "xpcproxy", label).
    size_t length=sizeof xpc_args-1;
    if(!proc_selfexecutableargs(xpc_args,&length) && length>4) {
      xpc_args[length<sizeof xpc_args?length:sizeof xpc_args-1]=0;
      unsigned found=0;
      for(size_t at=4;at<length && found<3;) {
        if(!xpc_args[at]){++at;continue;}
        const char *text=(const char *)xpc_args+at;
        if(++found>1)strlcpy(label,text,sizeof label);
        at+=strnlen(text,length-at)+1;
      }
    }
    unsigned i=0;
    while(i<xpc_fail_count && strcmp(xpc_fails[i].label,label))++i;
    if(i==xpc_fail_count && xpc_fail_count<BpXpcFails) {strlcpy(xpc_fails[i].label,label,sizeof xpc_fails[i].label);++xpc_fail_count;}
    if(i<xpc_fail_count) {
      if(xpc_fails[i].count<65535)++xpc_fails[i].count;
      xpc_fails[i].status=status;xpc_fails[i].ns=ns;xpc_fails[i].code=code;
      if(strnstr(label,"backboard",64) && boot_progress_xpc_regs && !r11_xpc_bb_regs[0])
        boot_progress_xpc_regs(r11_xpc_bb_regs, sizeof(r11_xpc_bb_regs));
    } else ++xpc_fail_dropped;
    __atomic_store_n(&xpc_fail_lock,0,__ATOMIC_RELEASE);
  } else __atomic_fetch_add(&xpc_fail_dropped,1,__ATOMIC_RELAXED);
}

static struct bp_display display;
static struct bp_core state, render_snapshot;
static unsigned render_busy;
// boot-diag-resume=<seconds>: after the OS stops scanning out frames for that long, take the panel back for
// the diagnostic page. Any new validated scanout yields it again through boot_progress_prepare_scanout.
static unsigned resume_after,last_scanout_at;
static char build_tag[32];
static int panel_minimal;
const char *boot_progress_tag(void) { return build_tag; }
static struct bp_pulse pulse;
struct bp_panic_info boot_progress_panic_vinfo;
// Interrupt-delivery audit owned by ArmCpu (drivers/ArmCpu). Weak imports: a build
// without the driver simply omits the AUD row. The console has no scrollback, so
// this row is the only place those numbers survive on a photograph.
extern volatile uint32_t armcpu_audit_el __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_dist_ctlr __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_dist_typer __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_isen __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_pend __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_act __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_waker __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_daif __attribute__((weak_import));
extern volatile uint64_t armcpu_audit_tirq __attribute__((weak_import));
extern volatile uint32_t armcpu_audit_tid __attribute__((weak_import));
// eMMC probe verdict (bsd/dev/qcom_emmc.c). The driver's BP_STAGE text lands on
// the single stage row and is overwritten by the next stage; these survive.
extern volatile uint32_t qcom_emmc_stage __attribute__((weak_import));
extern volatile int32_t qcom_emmc_err __attribute__((weak_import));
// Scratch Data mount observations (bsd/kern/kern_exec.c, native_owner_data_*).
// Weak: a build without XNU_OWNER_DATA_MOUNT simply omits the data rows.
extern volatile int native_owner_data_stage __attribute__((weak_import));
extern volatile int native_owner_data_status __attribute__((weak_import));
extern volatile int native_owner_data_readonly __attribute__((weak_import));
extern volatile int native_owner_data_mount_error __attribute__((weak_import));
extern volatile int native_owner_data_var_error __attribute__((weak_import));
extern volatile int native_owner_data_dev_error __attribute__((weak_import));
extern volatile int native_owner_data_md_error __attribute__((weak_import));
extern volatile int native_owner_data_seed_magic __attribute__((weak_import));
extern volatile int native_owner_data_seed_error __attribute__((weak_import));
extern volatile int native_owner_data_device __attribute__((weak_import));
extern volatile uint64_t native_owner_data_seed_base __attribute__((weak_import));
extern volatile uint64_t native_owner_data_seed_size __attribute__((weak_import));
extern char native_owner_data_root_type[32] __attribute__((weak_import));
extern volatile int native_owner_data_md0_busy __attribute__((weak_import));
extern char native_owner_data_device_path[64] __attribute__((weak_import));
extern volatile uint64_t native_owner_data_md0_base __attribute__((weak_import));
extern volatile uint64_t native_owner_data_md0_size __attribute__((weak_import));
extern volatile int native_owner_data_private_error __attribute__((weak_import));
extern volatile int native_owner_data_devfs_probe __attribute__((weak_import));
extern volatile int native_owner_data_devfs_mount_error __attribute__((weak_import));
extern volatile int r11_block_state __attribute__((weak_import));
extern volatile int r11_block_stage __attribute__((weak_import));
extern volatile int r11_match_stage __attribute__((weak_import));
extern volatile int native_owner_data_apfs_error __attribute__((weak_import));
extern volatile int r11_publish_calls __attribute__((weak_import));
extern volatile unsigned long long r11_publish_part_n __attribute__((weak_import));
extern volatile int r11_wd_state __attribute__((weak_import));
extern volatile int r11_wd_ticks __attribute__((weak_import));
extern volatile int qcom_emmc_dbg_bmajor __attribute__((weak_import));
extern volatile int qcom_emmc_dbg_cmajor __attribute__((weak_import));
extern volatile int qcom_emmc_dbg_stage __attribute__((weak_import));
extern volatile int native_owner_data_kmount_stage __attribute__((weak_import));
extern volatile int native_owner_data_varsym_error __attribute__((weak_import));
extern volatile int native_owner_data_launchd_error __attribute__((weak_import));
extern volatile int native_owner_rootdev_read_error __attribute__((weak_import));
extern volatile int native_owner_rootdev_nxsb __attribute__((weak_import));
extern volatile int native_owner_rootdev_mount_error __attribute__((weak_import));
extern volatile int native_owner_rootdev_private_var __attribute__((weak_import));
extern volatile uint32_t native_owner_rootdev_block_size __attribute__((weak_import));
extern volatile uint64_t native_owner_rootdev_block_count __attribute__((weak_import));
// APFS kext load/registration (bsd/kern/bsd_init.c, boot arg offline-apfs-load=1).
extern volatile int native_apfs_load_status __attribute__((weak_import));
extern volatile uint32_t native_apfs_registered __attribute__((weak_import));
extern volatile int native_owner_vfs_apfs __attribute__((weak_import));
extern volatile int native_owner_kext_count __attribute__((weak_import));
extern volatile int native_owner_apfs_state __attribute__((weak_import));
extern volatile uint32_t native_owner_apfs_flags __attribute__((weak_import));
extern volatile int native_owner_effaceable_state __attribute__((weak_import));
extern volatile uint32_t native_owner_effaceable_flags __attribute__((weak_import));
extern volatile int native_apfs_start_status_store __attribute__((weak_import));
extern volatile int native_apfs_load_status_store __attribute__((weak_import));
extern volatile int native_apfs_force_status_store __attribute__((weak_import));
extern volatile int native_apfs_vfs_rename_store __attribute__((weak_import));
extern volatile int native_apfs_register_store __attribute__((weak_import));
extern volatile int native_apfs_mountroot_store __attribute__((weak_import));
extern volatile int native_root_loop_entries __attribute__((weak_import));
extern volatile int native_root_loop_apfs_seen __attribute__((weak_import));
extern volatile int native_root_loop_apfs_flags __attribute__((weak_import));
extern volatile int native_root_apfs_tried __attribute__((weak_import));
extern volatile int native_root_apfs_error __attribute__((weak_import));
extern volatile int native_root_attempt_error __attribute__((weak_import));
extern char native_root_attempt_name[16] __attribute__((weak_import));
extern char native_apfs_vfs_renamed_from_store[16] __attribute__((weak_import));
extern volatile uint64_t native_vfs_fsname_ptr __attribute__((weak_import));
extern char r11_match_svc_name[40] __attribute__((weak_import));
extern volatile int native_vfs_fsadd_calls __attribute__((weak_import));
extern volatile uint64_t native_vfs_fsadd_lr __attribute__((weak_import));
extern volatile int native_vfs_fsadd_result __attribute__((weak_import));
extern char native_vfs_fsadd_name[16] __attribute__((weak_import));

extern volatile int native_apfs_start_found __attribute__((weak_import));

extern volatile uint64_t qcom_emmc_blocks __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_lasterr __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_probe __attribute__((weak_import));
extern volatile unsigned int sirius_emmc_oprobe __attribute__((weak_import));
extern volatile unsigned int sirius_emmc_pwrctl __attribute__((weak_import));
extern volatile unsigned int sirius_emmc_resp __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_r1 __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_ext __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_d1 __attribute__((weak_import));
extern volatile unsigned long long qcom_emmc_d1q __attribute__((weak_import));
extern volatile uint64_t qcom_emmc_part_lba __attribute__((weak_import));
extern char qcom_emmc_part_row[512] __attribute__((weak_import));
extern volatile uint64_t qcom_emmc_part_n __attribute__((weak_import));
extern volatile int qcom_emmc_part_ok __attribute__((weak_import));
extern volatile unsigned qcom_emmc_gpt_nent __attribute__((weak_import));
extern volatile unsigned qcom_emmc_gpt_entry_lba __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_bs __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_bc __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_dat __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_sdm __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_d0 __attribute__((weak_import));
// boot-irq56: the DMA/PIO comparison of the LBA-1 block and the CMD13 status after it.
// d2q = first eight bytes the controller's DMA engine wrote, r2 = its (err|sig|nz),
// sdma_ok/dmaerr = completed transfers and the raw status of the last one, st13 = the
// card's status word after the data phase (0x00000900 = Transfer, no error).
extern volatile unsigned long long qcom_emmc_d2q __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_r2 __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_sdma_ok __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_dmaerr __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_st13 __attribute__((weak_import));
// boot-irq57: the host-controller layout. hc2_boot is what the bootloader left in
// Host Control 2, hc2 what the driver programmed (0x3000 = V4EN + 64-bit addressing),
// hc1 Host Control 1 (DMA select + bus width), v4 whether V4EN stuck. On a v4 host the
// block count is the 32-bit register at 0x00, which is what `bc` now shows.
extern volatile unsigned int qcom_emmc_hc1 __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_hc2 __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_hc2_boot __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_v4 __attribute__((weak_import));
// boot-irq59: the bootloader's eMMC state, read before the normal re-identification.
// hc1_boot = Host Control 1 (bus width / HS / DMA select), clk_boot = clock control,
// ps_boot = PRESENT_STATE, vspec_boot = CORE_VENDOR_SPEC. irq58's warm read black-screened;
// this image only observes the state.
extern volatile unsigned int qcom_emmc_hc1_boot __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_clk_boot __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_ps_boot __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_vspec_boot __attribute__((weak_import));
// boot-irq60: w = 1 after the boot-state read, 2 after CMD13, 3 when the warm ADMA2
// LBA1 read delivered EFI PART and the driver kept the bootloader's 8-bit/HS400 state.
extern volatile unsigned int qcom_emmc_warm __attribute__((weak_import));
// boot-irq67: CMD6 HS_TIMING/BUS_WIDTH result: (error<<24) | busy-timeout(0x800000) |
// low 24 bits of R1.  c6 on the EMMC2 row says whether the card accepted the switch.
extern volatile unsigned int qcom_emmc_c6_hs __attribute__((weak_import));
extern volatile unsigned int qcom_emmc_c6_bw __attribute__((weak_import));
// The panic screen (scripts/xnu-panic-screen.c) also copies the formatted panic message here (first panic only, NUL-terminated):
// a panic on a secondary core parks just that core, the next swap paints over the panic screen, and the live banner keeps the text.
char boot_progress_panic_text[256];
static unsigned long boot_progress_panic_caller = 0;
void boot_progress_panic_msg(const char *msg, unsigned long caller) {
  if (!display.bound || !display.frame) return;
  if (!msg) msg = "(null)";
  if (!boot_progress_panic_text[0]) {
    strlcpy(boot_progress_panic_text, msg, sizeof(boot_progress_panic_text));
    boot_progress_panic_caller = caller;
  }
  const char *show = boot_progress_panic_text;
  char b[BP_COLS];
  snprintf(b, sizeof(b), "PANIC lr=%016lx", boot_progress_panic_caller);
  bp_line_bg(&display, 18, b, 0xffffffff, 0xffaa0000);
  size_t len = strlen(show);
  for (unsigned r = 0; r < 3; ++r) {
    size_t off = (size_t)r * 80u;
    if (off >= len) break;
    snprintf(b, sizeof(b), "%.80s", show + off);
    bp_line_bg(&display, 19 + r, b, 0xffffffff, 0xff880000);
  }
  if (exit_records.reason[0]) {
    size_t rlen = strlen(exit_records.reason);
    for (unsigned r = 0; r < 4; ++r) {
      size_t off = (size_t)r * 80u;
      if (off >= rlen) break;
      snprintf(b, sizeof(b), "%.80s", exit_records.reason + off);
      bp_line_bg(&display, 22 + r, b, 0xffffff80, 0xff552200);
    }
  }
}
_Static_assert(offsetof(struct bp_panic_info,height)==offsetof(struct vc_info,v_height),"panic height ABI");
_Static_assert(offsetof(struct bp_panic_info,width)==offsetof(struct vc_info,v_width),"panic width ABI");
_Static_assert(offsetof(struct bp_panic_info,depth)==offsetof(struct vc_info,v_depth),"panic depth ABI");
_Static_assert(offsetof(struct bp_panic_info,stride)==offsetof(struct vc_info,v_rowbytes),"panic stride ABI");
_Static_assert(offsetof(struct bp_panic_info,frame)==offsetof(struct vc_info,v_baseaddr),"panic address ABI");
// Called from ArmCpu::interrupt() on the boot core -- interrupt context, no locks,
// no allocation. Paints a 10x10 square straight into the scanout buffer so that a
// handler which never returns still leaves readable evidence: without it a frozen
// panel and a cleared panel look identical in a photograph. The column advances
// with seq, so the count is visible too.
void boot_progress_irq_blip(unsigned irq, unsigned seq)
{
  // Same rule as boot_progress_step_blip: the live display geometry is the one
  // that is guaranteed non-zero once the panel is up. panic_vinfo is only
  // filled by bind() when pulse is still pending, so relying on it alone makes
  // every blip a no-op on a normal boot.
  uintptr_t frame = display.frame;
  unsigned stride = display.stride, height = display.height, width = display.width;
  if(!frame || !stride || height < 64 || !width) {
    frame = __atomic_load_n(&boot_progress_panic_vinfo.frame,__ATOMIC_ACQUIRE);
    stride = boot_progress_panic_vinfo.stride;
    height = boot_progress_panic_vinfo.height;
    width = boot_progress_panic_vinfo.width;
  }
  if(!frame || !stride || height < 64 || !width)return;
  unsigned x = 12u + ((seq >> 4) & 63u) * 12u;
  if(x + 12u > width)return;
  unsigned y = height - 28u;
  const uint32_t c = (irq == 27) ? 0xff00ff00u : 0xffff0000u;   // green = PPI 27, red = anything else
  for(unsigned dy = 0; dy < 10; ++dy) {
    volatile uint32_t *row = (volatile uint32_t *)(frame + (uintptr_t)(y + dy) * stride);
    for(unsigned dx = 0; dx < 10; ++dx) row[x + dx] = c;
  }
}
// Blue square, drawn as the FIRST statement of boot_progress_irq(), at a
// different height from the green one. Three outcomes become distinguishable in
// a single photograph: no square at all = the interrupt never reached the xnu
// IRQ body (so the fault is in the vector or the prologue); blue only = the IRQ
// body ran and died before the driver handler -- boot_progress_irq() itself, the
// panel lock, or the poll; blue and green = ArmCpu::interrupt() was entered and
// the hang is inside the handler.
void boot_progress_irq_entry_blip(unsigned seq)
{
  uintptr_t frame = display.frame;
  unsigned stride = display.stride, height = display.height, width = display.width;
  if(!frame || !stride || height < 96 || !width) {
    frame = __atomic_load_n(&boot_progress_panic_vinfo.frame,__ATOMIC_ACQUIRE);
    stride = boot_progress_panic_vinfo.stride;
    height = boot_progress_panic_vinfo.height;
    width = boot_progress_panic_vinfo.width;
  }
  if(!frame || !stride || height < 96 || !width)return;
  const unsigned x = 12u + ((seq - 1u) & 7u) * 12u;
  if(x + 10u > width)return;
  const unsigned y = height - 70u;
  const uint32_t c = 0xff4080ffu;   // blue
  for(unsigned dy = 0; dy < 10; ++dy) {
    volatile uint32_t *row = (volatile uint32_t *)(frame + (uintptr_t)(y + dy) * stride);
    for(unsigned dx = 0; dx < 10; ++dx) row[x + dx] = c;
  }
}
// One cell per ArmCpu::start() step, along the bottom of the scanout buffer.
// The panel repaints its text rows every frame but never touches this strip,
// and the panic renderer parks instead of clearing, so a hang inside start()
// leaves the step readable even when the panel froze. The caller passes the
// counter from ArmCpu.cpp: 1..13 are steps, 0xE1..0xE6 are early failures,
// which light the last cell red.
void boot_progress_step_blip(unsigned step)
{
  // Take the geometry from the display the panel is actually painting on, not
  // from boot_progress_panic_vinfo: bind() only fills that struct when pulse is
  // not ready yet, so on a normal boot its frame stays 0 and every blip would
  // return here without drawing anything -- a silent "no evidence" is the worst
  // possible outcome for a diagnostic whose whole job is to survive a hang.
  uintptr_t frame = display.frame;
  unsigned stride = display.stride, height = display.height, width = display.width;
  if(!frame || !stride || height < 80 || !width) {
    frame = __atomic_load_n(&boot_progress_panic_vinfo.frame,__ATOMIC_ACQUIRE);
    stride = boot_progress_panic_vinfo.stride;
    height = boot_progress_panic_vinfo.height;
    width = boot_progress_panic_vinfo.width;
  }
  if(!frame || !stride || height < 80 || !width)return;
  const unsigned cell = 14u, gap = 6u, count = 24u;
  const unsigned total = count * cell + (count - 1u) * gap;
  if(total + 24u > width)return;
  const unsigned x0 = (width - total) / 2u;
  const unsigned y0 = height - 46u;
  const unsigned fail = step >= 0xE0u;
  const unsigned lit = fail ? (count - 1u) : ((step >= 1u && step <= count) ? step - 1u : 0xffffffffu);
  const uint32_t on = fail ? 0xffff2020u : 0xff30ff30u;
  const uint32_t off = 0xff101010u;
  for(unsigned i = 0; i < count; ++i) {
    const uint32_t c = (i == lit) ? on : off;
    const unsigned x = x0 + i * (cell + gap);
    for(unsigned dy = 0; dy < cell; ++dy) {
      volatile uint32_t *row = (volatile uint32_t *)(frame + (uintptr_t)(y0 + dy) * stride);
      for(unsigned dx = 0; dx < cell; ++dx) row[x + dx] = c;
    }
  }
}
static unsigned pulse_worker_status,bind_count,bind_result=3,bind_depth;
static uintptr_t bind_base;
static uint64_t irq_entries,irq_entry_pc;
static unsigned enabled, busy, started, last_draw = ~0U;
uint64_t boot_progress_epoch, boot_progress_frequency;
static uint64_t irq_count, thread_count;
// PSTATE.DAIF of the thread that last changed the stage (see boot_progress_stage).
static uint64_t bp_stage_daif;
// boot-progress-sync=<n>: paint from the calling thread whenever a stage or a console line is
// recorded. The monitor thread only repaints on its timer, so an IRQ-off spin leaves the screen
// showing whatever was drawn last -- which is not the last thing XNU did. With the sync painter the
// frame always carries the newest stage, and a photograph of a frozen panel names the real hang.
static unsigned sync_draw;
static uint64_t sync_last_tick;
static uint64_t last_pc, last_psr, last_sp;
struct pc_sample { uint64_t pc, psr; unsigned second; int pid; char name[64]; };
static struct pc_sample samples[8];
static unsigned sample_count, sample_second = ~0U;
volatile unsigned boot_progress_frozen, boot_progress_reason;
volatile unsigned boot_progress_display_owned;
volatile uint64_t boot_progress_last_pc;
volatile uint64_t boot_progress_observation[24];
__attribute__((noinline)) void boot_progress_stop_checkpoint(void) { __asm__ volatile("" ::: "memory"); }

extern volatile uint64_t native_ufs_block_reads, native_ufs_verified_blocks;
extern volatile uint64_t native_ufs_verify_ticks __attribute__((weak_import)), native_ufs_read_ticks __attribute__((weak_import));
extern volatile uint64_t native_ufs_block_failures;
extern volatile uint32_t native_ufs_integrity_failures, native_ufs_blocks_published;
extern volatile uint32_t native_ufs_probe_calls __attribute__((weak_import)), native_ufs_matched __attribute__((weak_import));
extern volatile uint32_t native_ufs_root_step __attribute__((weak_import));
extern const char *volatile native_ufs_root_failure __attribute__((weak_import));
extern volatile uint32_t native_virtio_ready, native_virtio_read_requests, native_virtio_read_failures;
extern volatile uint64_t native_virtio_verified_blocks;
extern void native_ufs_progress_text(char *, size_t);
extern unsigned int vm_page_free_count;
extern unsigned int vm_page_active_count,vm_page_inactive_count,vm_page_wire_count,vm_page_speculative_count;
extern uint64_t max_mem;
extern volatile uint32_t native_ram_block_sparse __attribute__((weak_import));
extern volatile uint64_t native_ram_block_bytes,native_ram_block_resident_bytes __attribute__((weak_import));
extern unsigned int vm_page_free_min,vm_page_free_reserved,vm_page_free_target;
extern void boot_progress_exit_fault(int,unsigned,char *,unsigned long) __attribute__((weak_import));
extern void boot_progress_exit_reason(int,unsigned,char *,unsigned long) __attribute__((weak_import));
extern char boot_progress_throw_text[330] __attribute__((weak_import));
extern void boot_ui_trace_snapshot(unsigned) __attribute__((weak_import));
extern char boot_ui_trace_rows[14][120] __attribute__((weak_import));
extern char boot_ui_trace_label[120] __attribute__((weak_import));
extern unsigned boot_ui_trace_ready __attribute__((weak_import));
extern volatile unsigned boot_ui_trace_phase __attribute__((weak_import));
extern volatile unsigned boot_ui_trace_index __attribute__((weak_import));
extern void boot_process_capture(void) __attribute__((weak_import));
extern void boot_process_snapshot(void) __attribute__((weak_import));
extern void boot_log_tick(unsigned) __attribute__((weak_import));
extern uint64_t sched_pcpu_mask, sched_rcpu_mask;   // XNU, patches/xnu/fajita-pcpu.patch (pcpu=, rcpu=)
extern void sheng_cpufreq_poll(void) __attribute__((weak_import));
// fajita: the touch bring-up (FajitaTouchProbe.cpp, fajita-touch=<stage>) starts itself from here once IOKit is up; the display
// kit's late probe may call it first. It returns at once when the argument is absent or the thread already runs.
extern void native_touch_probe(void) __attribute__((weak_import));
extern char boot_process_rows[10][120] __attribute__((weak_import));
extern unsigned boot_ui_trace_role_rows(unsigned,char [][120],unsigned,unsigned) __attribute__((weak_import));
extern char native_touch_rows[4][120] __attribute__((weak_import));
extern char native_cpufreq_row[120] __attribute__((weak_import));
extern volatile uint32_t native_hid_input_events[8] __attribute__((weak_import));
extern volatile int native_hid_input_results[8] __attribute__((weak_import));
extern volatile uint32_t native_touch_loop_step __attribute__((weak_import));
extern volatile uint32_t native_touch_seq,native_touch_count __attribute__((weak_import));
extern volatile int native_touch_xs[12],native_touch_ys[12],native_touch_ids[12] __attribute__((weak_import));
extern char *debug_buf_base __attribute__((weak_import));
extern unsigned int kernel_debugger_entry_count __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_stage __attribute__((weak_import));
extern volatile unsigned native_touch_stage_req __attribute__((weak_import));
extern volatile unsigned boot_process_passes,boot_process_seen __attribute__((weak_import));
extern volatile unsigned boot_process_attempts __attribute__((weak_import));
extern volatile unsigned boot_process_busy __attribute__((weak_import));
static unsigned process_worker_status,process_capture_age;
extern volatile uint32_t __attribute__((weak_import)) armcpu_smp_requested,armcpu_smp_running,armcpu_smp_conduit,armcpu_boot_mpidr;
extern volatile uint32_t __attribute__((weak_import)) sirius_usb_step,sirius_usb_gcc,sirius_usb_smmu,sirius_usb_dwc,sirius_usb_dsts,sirius_usb_clk,sirius_usb_pll;
extern volatile uint32_t __attribute__((weak_import)) armcpu_smp_step[8],armcpu_smp_seen_mpidr[8],armcpu_smp_fail[8],armcpu_smp_sys[8][5],armcpu_boot_sys[5],armcpu_gic_stride,armcpu_gic_typer_probe[2];
extern volatile int32_t __attribute__((weak_import)) armcpu_smp_psci_rc[8];
extern volatile uint32_t __attribute__((weak_import)) armcpu_irq_phase,armcpu_irq_id,armcpu_quiesce_calls,armcpu_halt_calls;
extern int nprocs;
extern volatile int native_owner_root_accepted;

extern volatile uint32_t native_legacy_stage __attribute__((weak_import));
extern volatile uint32_t native_legacy_pm_stage __attribute__((weak_import));
extern volatile uint32_t native_legacy_pm_calls __attribute__((weak_import));
extern volatile uint32_t native_legacy_pm_callbacks __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_validation_calls __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_validation_result __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_validation_reason __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_accepted_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_rejected_count __attribute__((weak_import));
extern volatile uint64_t native_legacy_rej_surface[7] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_reason __attribute__((weak_import));
extern volatile uint64_t native_legacy_rej_surfaces[4] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_state[3] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_options[3] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_size[2] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_rects[2][4] __attribute__((weak_import));
extern char native_legacy_rej_class[32] __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_kind[32] __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_time[32] __attribute__((weak_import));
extern volatile uint64_t native_legacy_frame_stats[32][5] __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_colors[8][4] __attribute__((weak_import));
extern volatile uint64_t native_legacy_frame_color_counts[8][4] __attribute__((weak_import));
extern volatile uint64_t native_legacy_frame_color_other[8] __attribute__((weak_import));
extern volatile uint32_t native_legacy_transfer_calls __attribute__((weak_import));
extern volatile int native_legacy_transfer_status __attribute__((weak_import));
extern volatile uint32_t native_legacy_retirement_calls __attribute__((weak_import));
struct BootR11TouchTelemetry {
  uint32_t touch_state, power_step, touch_i2c_nacks, touch_i2c_timeouts;
  uint32_t touch_last_err, touch_fail_step;
  uint32_t touch_polls, touch_active_frames, touch_gpio_irq_rst, touch_last_xy_slots;
  uint32_t touch_last_raw0, touch_last_raw1;
  uint32_t f01_ctrl, f01_data, f12_query, f12_ctrl, f12_data, d1_addr, d1_present;
  uint32_t f01_status, f01_ctrl_rb, fw_id, irq_asserts;
  uint32_t hid_meta_status, hid_btn_opens, hid_touch_opens, hid_touch_open_now;
  uint32_t hid_touch_events, hid_touch_downs, hid_touch_ups, hid_btn_events;
  uint32_t hid_last_xy, hid_queue_enqueued, hid_queue_dropped, hid_ent_fail;
};
extern volatile struct BootR11TouchTelemetry gR11TouchTelemetry __attribute__((weak_import));
struct BootR11UsbTelemetry {
  uint32_t magic, state, gsnpsid, ghwparams0, ghwparams1;
  uint32_t gdsc_before, gdsc_after, cbcr_master, cbcr_sleep, cbcr_utmi, cbcr_ahb2phy, cbcr_aggre2, cbcr_cfgnoc;
  uint32_t qscratch_gcfg, qscratch_hsphy, gctl, gusb2phycfg, dcfg, dctl, dsts, dma_phys_lo, dma_phys_hi;
  uint32_t events_total, resets, connect_dones, disconnects, setups, last_setup_lo, last_setup_hi;
  uint32_t configured, dtr, tx_packets, tx_bytes, rx_packets, rx_bytes, cmd_timeouts, last_evt, poll_loops;
  uint32_t ep0_phase, cmd_errors, stalls, set_line_coding_cnt, set_ctrl_line_cnt;
  uint32_t setup_hist_lo[8], setup_hist_hi[8], evt_hist[8];
  uint32_t mux_version, mux_rx_pkts, mux_tx_pkts, mux_syns, mux_connects, mux_rsts, mux_rx_bytes, mux_tx_bytes, mux_last_dport, mux_last_err;
  uint32_t mux_data_pkts, mux_last_send_err, mux_last_recv_err, mux_last_flags, mux_last_paylen, mux_last_conn;
};
extern volatile struct BootR11UsbTelemetry gR11UsbTelemetry __attribute__((weak_import));
struct BootR11BatteryTelemetry {
  uint32_t state, i2c_ok, i2c_err, dev_type, soc_pct, voltage_mv;
  int32_t  current_ma, temp_c_x10;
  uint32_t rm_mah, fcc_mah, bq_flags;
  uint32_t spmi_state, spmi_apid_chgr, spmi_apid_usb, spmi_owner_chgr, spmi_owner_usb;
  uint32_t chgr_status1, chgr_enable_cmd, usb_rt_sts, usb_cmd_il;
  uint32_t usb_online, is_charging, ps_meta_status, ps_published, ps_updates;
  uint32_t btn_apid_pon, btn_apid_g5, btn_apid_g8;
  uint32_t btn_raw_pon, btn_raw_g5, btn_raw_g8;
  uint32_t btn_state, btn_events;
  uint32_t btn_cfg_g5, btn_cfg_g8, btn_latch;
};
extern volatile struct BootR11BatteryTelemetry gR11BatteryTelemetry __attribute__((weak_import));
extern volatile uint32_t native_legacy_guard_slot __attribute__((weak_import));
extern volatile uint32_t native_legacy_prepare_calls __attribute__((weak_import));
extern volatile uint32_t native_legacy_prepare_reason __attribute__((weak_import));
extern volatile uint32_t native_legacy_prepare_attempts __attribute__((weak_import));
extern volatile uint32_t native_legacy_client_calls __attribute__((weak_import));
extern volatile uint32_t native_legacy_client_type __attribute__((weak_import));
extern volatile int native_legacy_client_pid __attribute__((weak_import));
extern volatile int native_legacy_client_status __attribute__((weak_import));
extern char native_legacy_client_class[64] __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_virtual __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_physical __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_bytes __attribute__((weak_import));
extern volatile int native_legacy_transfer_status __attribute__((weak_import));
extern volatile uint64_t native_legacy_transfer_bytes __attribute__((weak_import));
static volatile unsigned touch_passes,touch_dots,touch_pad_w;
static uint64_t ticks(void) {
  uint64_t v; __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v)); return v;
}
static unsigned seconds(void) {
  return boot_progress_frequency ? (unsigned)((ticks() - boot_progress_epoch) / boot_progress_frequency) : 0;
}
static int take(void) {
  if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
    __atomic_fetch_add(&state.dropped, 1, __ATOMIC_RELAXED); return 0;
  }
  return 1;
}
static void release(void) { __atomic_store_n(&busy, 0, __ATOMIC_RELEASE); }
// The text of every page row and of the last banner paint, for the UFS log (BootLog.c).
char boot_progress_page_text[48][BP_COLS];
char boot_progress_banner_text[49][120];
volatile unsigned boot_progress_banner_rows;
static void capture(unsigned row, const char *text) {
  if(row<48){strncpy(boot_progress_page_text[row],text,BP_COLS-1);boot_progress_page_text[row][BP_COLS-1]=0;}
}
static void line(unsigned row, const char *text, uint32_t color) {
  capture(row,text);
  /* 14/15 are the two rows between the eMMC verdict and the console bar: the Data bring-up rows live there. */
  if (panel_minimal && row > 3 && !(row >= 14 && row <= 23)) return;
  // Reserve the last diagnostic row for a readable independent pulse.
  if(row==47 && __atomic_load_n(&pulse.ready,__ATOMIC_ACQUIRE))return;
  bp_line(&display,row,text,color);
}
// Title bar and section headings: same grid, a tinted row background.
#define BP_BAR_LIVE 0xff1f3a68
#define BP_BAR_STOP 0xff7a1f1f
#define BP_BAR_SECTION 0xff1a2029
static void bar(unsigned row, const char *text, uint32_t color, uint32_t background) {
  capture(row,text);
  if (panel_minimal && row > 2 && row != 16) return;
  if(row==47 && __atomic_load_n(&pulse.ready,__ATOMIC_ACQUIRE))return;
  bp_line_bg(&display,row,text,color,background);
}
static void draw(unsigned now) {
  const struct bp_core *visible=started ? &render_snapshot : &state;
  char b[BP_COLS];
  uint64_t tcr, ttbr0, ttbr1, sctlr;
  // Interrupt-delivery audit owned by ArmCpu. Repainted with every tick, so unlike
  // the console copy it is still on screen after the kext logs have scrolled it
  // away; this is the row a photograph should be read from.
  if (&armcpu_audit_el) {
    snprintf(b,sizeof(b),"AUD el=%x dctl=%x dtyp=%x isen=%x pend=%x act=%x wak=%x daif=%x tid=%x tirq=%llu",
      armcpu_audit_el,armcpu_audit_dist_ctlr,armcpu_audit_dist_typer,armcpu_audit_isen,
      armcpu_audit_pend,armcpu_audit_act,armcpu_audit_waker,armcpu_audit_daif,armcpu_audit_tid,
      (unsigned long long)armcpu_audit_tirq);
    line(45,b,0xffa0ffa0);
  }
  if (&qcom_emmc_stage) {
    snprintf(b,sizeof(b),"EMMC st=%u err=%d blk=%llu e=%04x p=%02x",
      qcom_emmc_stage,(int)qcom_emmc_err,(unsigned long long)qcom_emmc_blocks,
      &qcom_emmc_lasterr ? qcom_emmc_lasterr : 0u,
      &qcom_emmc_probe ? qcom_emmc_probe : 0u);
    /* boot-irq45: r1/ext live on this row rather than their own: row 25 sits inside the
     * kernel console area and the console text painted over it (boot-irq44's photograph
     * showed no EMMC3 row at all). r1 = err<<16 | sig<<8, nz = nonzero bytes of the
     * LBA 1 read, ext = EXT_CSD revision << 8 | sector-count-present. */
    snprintf(b+strlen(b),sizeof(b)-strlen(b)," r1=%06x nz=%u sig=%u ext=%04x",
      qcom_emmc_r1 & 0xffffffu, qcom_emmc_r1 & 0xffffu,
      (qcom_emmc_r1 >> 16) & 1u, qcom_emmc_ext & 0xffffu);
    line(27,b,0xffffc060);
    if (&sirius_emmc_oprobe) {
      snprintf(b,sizeof(b),"EMMC2 vspec=%04x pwrctl=%04x r=%08x c6=%08x/%08x",
        sirius_emmc_oprobe,
        &sirius_emmc_pwrctl ? sirius_emmc_pwrctl : 0u,
        &sirius_emmc_resp ? sirius_emmc_resp : 0u,
        &qcom_emmc_c6_hs ? qcom_emmc_c6_hs : 0u,
        &qcom_emmc_c6_bw ? qcom_emmc_c6_bw : 0u);
      line(26,b,0xffffc060);


    }
  }
  __asm__ volatile("mrs %0,tcr_el1" : "=r"(tcr));
  __asm__ volatile("mrs %0,ttbr0_el1" : "=r"(ttbr0));
  __asm__ volatile("mrs %0,ttbr1_el1" : "=r"(ttbr1));
  __asm__ volatile("mrs %0,sctlr_el1" : "=r"(sctlr));
  const uint64_t observation[24]={enabled,display.bound,now,visible->activity_at,
    irq_count,thread_count,visible->dropped,visible->reason,visible->reads,visible->verified,
    visible->failures,last_pc,last_psr,last_sp,tcr,ttbr0,ttbr1,sctlr,
    visible->history_count,visible->log_lines,display.width,display.height,display.stride,display.frame};
  for(unsigned i=0;i<24;++i) boot_progress_observation[i]=observation[i];
  const char *title = visible->continuous && visible->reason ? "LIVE: DEADLINE EXCEEDED - OS and diagnostic recording continue" :
          visible->reason == 1 ? "STOP: NO STAGE / IO ACTIVITY FOR 30s - diagnostic snapshot" :
          visible->reason == 2 ? "STOP: 120s OBSERVATION LIMIT - activity does not prove forward progress" :
          "UniXNU boot diagnostics - live XNU - native 4K - no automatic reboot";
  // Session/build label from the sheng-build-tag boot argument (e.g. ks-001, gpu-003), so a photograph says which image it is.
  if(build_tag[0]) snprintf(b,sizeof(b)," [%s] %s",build_tag,title); else snprintf(b,sizeof(b)," %s",title);
  bar(0, b, 0xffffffff, visible->reason && !visible->continuous ? BP_BAR_STOP : BP_BAR_LIVE);
  snprintf(b,sizeof(b),"time=%us idle=%us IRQ=%llu monitor=%llu lost=%u root=%d procs=%d free=%u",
    now, now-visible->activity_at, irq_count, thread_count, visible->dropped,
    native_owner_root_accepted, nprocs, vm_page_free_count);
  line(1,b,0xffffffff);
  /* boot-irq47: the eMMC verdict gets the start of its own line. Appended to the status
   * line it ran past the last column and was cut off (boot-irq46). r1 = (err<<16)|(sig<<8)
   * of the CMD17 LBA-1 read, n = its non-zero byte count, x = EXT_CSD revision << 8 |
   * sector-count-present, s = whether the block began with "EFI PART". */
  /* boot-irq48: row 2 is the eMMC diagnostics line.
   * boot-irq56: it now carries both reads of LBA 1 side by side. d1 is the PIO copy
   * (what irq49..irq55 reported), d2 the DMA copy; s/s2 are their "EFI PART" tests and
   * n/n2 their non-zero byte counts, e/e2 their command error codes. d1=d2=EFI PART
   * means the old "EFI EFI " was a host-side drain/sampling artefact; d1=d2="EFI EFI "
   * at 400 kHz leaves the card's own data phase as the only suspect. d0 is bytes
   * 510..511 of LBA 0 (0x55AA when block addressing is right). */
  {
    char sig[9]; uint64_t d = qcom_emmc_d1q;
    for (unsigned i = 0; i < 8; i++) {
      unsigned char ch = (unsigned char)(d >> (56 - 8 * i));
      sig[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
    }
    sig[8] = 0;
    snprintf(b,sizeof(b),"emmc d1=%016llx sig=%s part=%llx/%llu ok=%d gpt=%u@%u",
      qcom_emmc_d1q, sig,
      (unsigned long long)(&qcom_emmc_part_lba ? qcom_emmc_part_lba : 0),
      (unsigned long long)(&qcom_emmc_part_n ? qcom_emmc_part_n : 0),
      &qcom_emmc_part_ok ? qcom_emmc_part_ok : 0,
      &qcom_emmc_gpt_nent ? qcom_emmc_gpt_nent : 0,
      &qcom_emmc_gpt_entry_lba ? qcom_emmc_gpt_entry_lba : 0);
  }
  line(2,b,0xffffffff);
  if (&qcom_emmc_part_row) {
    snprintf(b,sizeof(b),"part %s",qcom_emmc_part_row);
    line(3,b,0xff88ff88);
  }
  /* r11-panel-minimal drops the stage row (5), which is the one line that says
   * where a boot stopped. When the eMMC verdict never arrived -- the panel then
   * shows an empty "part" row -- put the last stage text on its row instead. */
  if (!(&qcom_emmc_part_ok && qcom_emmc_part_ok)) {
    unsigned last_stage = visible->history_count ? (visible->history_count-1)%BP_HISTORY : 0;

    snprintf(b,sizeof(b),"stage: %.96s",visible->history[last_stage].text);
    line(3,b,0xffff6666);
  }
  /* boot-irq54: the data-phase instruments get row 3 to themselves, in place of the
   * static TCR/TTBR/SCTLR text. bs/bc = BLOCK_SIZE/BLOCK_COUNT read back, dat = the four
   * DAT line levels sampled right after CMD17, sdm = SDMA address valid. Earlier attempts
   * (row 25, row 4) were painted over by the console and by the CPU line.
   * boot-irq57: v4/hc1/hc2 show which SDHCI register layout the host uses; hc2 is printed
   * as after/boot. bc is the count register the driver actually wrote: the v4 32-bit one
   * at 0x00 when v4=1, the v3 16-bit one at 0x06 otherwise. ok = completed DMA transfers,
   * st = the card's CMD13 status after the data phase, de = the controller's
   * (ERR_INT_STATUS << 16) | INT_STATUS from the last DMA read.
   * boot-irq61: ps/clk/vs moved back to the stage text; row 3 keeps hc1/hc2/w and the
   * block/DMA status so st/de stay inside the panel width. */
  {
    extern volatile uint64_t r11_emmc_rd_bytes __attribute__((weak_import));
    extern volatile uint64_t r11_emmc_rd_ticks __attribute__((weak_import));
    extern volatile uint32_t r11_emmc_c18_ok __attribute__((weak_import));
    extern volatile uint32_t r11_emmc_c18_fb __attribute__((weak_import));
    extern volatile uint32_t r11_emmc_gcc_cfg __attribute__((weak_import));
    uint64_t rdb = &r11_emmc_rd_bytes ? r11_emmc_rd_bytes : 0ull;
    uint64_t rdt = &r11_emmc_rd_ticks ? r11_emmc_rd_ticks : 0ull;
    if (rdb > 0 && rdt > 0) {
      static uint32_t r11_emmc_flip = 0;
      extern volatile uint32_t r11_rw_ok __attribute__((weak_import));
      extern volatile uint32_t r11_rw_err __attribute__((weak_import));
      extern volatile uint32_t r11_rw_last_err __attribute__((weak_import));
      extern volatile uint32_t r11_emmc_cache_off __attribute__((weak_import));
      extern volatile uint32_t r11_persist_mode __attribute__((weak_import));
      extern volatile uint64_t r11_emmc_wr_bytes __attribute__((weak_import));
      extern volatile uint64_t r11_emmc_wr_ticks __attribute__((weak_import));
      extern volatile uint32_t r11_emmc_c25_ok __attribute__((weak_import));
      extern volatile uint32_t r11_emmc_c25_fb __attribute__((weak_import));
      uint64_t f = 0; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); if (!f) f = 19200000ull;
      uint64_t wrb = &r11_emmc_wr_bytes ? r11_emmc_wr_bytes : 0ull;
      uint64_t wrt = &r11_emmc_wr_ticks ? r11_emmc_wr_ticks : 0ull;
      if (((++r11_emmc_flip) & 2u) && (&r11_rw_ok || wrb > 0)) {
        uint64_t wkbps = (wrt > 0) ? ((wrb * f) / (wrt * 1024ull)) : 0ull;
        snprintf(b,sizeof(b),"emmcW rw=%u/%x c=%u m=%u wr=%lluKiB %llu.%lluMB/s c25=%u/%u e=%x",
          &r11_rw_ok ? r11_rw_ok : 0u, &r11_rw_err ? r11_rw_err : 0u,
          &r11_emmc_cache_off ? r11_emmc_cache_off : 0u,
          &r11_persist_mode ? r11_persist_mode : 0u,
          (unsigned long long)(wrb >> 10), (unsigned long long)(wkbps / 1024ull),
          (unsigned long long)(((wkbps % 1024ull) * 10ull) / 1024ull),
          &r11_emmc_c25_ok ? r11_emmc_c25_ok : 0u,
          &r11_emmc_c25_fb ? r11_emmc_c25_fb : 0u,
          &r11_rw_last_err ? r11_rw_last_err : 0u);
      } else {
        uint64_t kbps = (rdb * f) / (rdt * 1024ull);
        snprintf(b,sizeof(b),"emmc2 rd=%lluMiB spd=%llu.%lluMB/s c18=%u/%u gcc=%04x hc1=%02x/%02x",
          (unsigned long long)(rdb >> 20), (unsigned long long)(kbps / 1024ull),
          (unsigned long long)(((kbps % 1024ull) * 10ull) / 1024ull),
          &r11_emmc_c18_ok ? r11_emmc_c18_ok : 0u, &r11_emmc_c18_fb ? r11_emmc_c18_fb : 0u,
          &r11_emmc_gcc_cfg ? (r11_emmc_gcc_cfg & 0xffffu) : 0u,
          &qcom_emmc_hc1 ? qcom_emmc_hc1 : 0u, &qcom_emmc_hc1_boot ? qcom_emmc_hc1_boot : 0u);
      }
    } else {
      snprintf(b,sizeof(b),"emmc2 v4=%u hc1=%02x/%02x hc2=%04x/%04x w=%u bs=%u bc=%u sdm=%u ok=%u st=%08x de=%08x",
        &qcom_emmc_v4 ? qcom_emmc_v4 : 0u,
        &qcom_emmc_hc1 ? qcom_emmc_hc1 : 0u,
        &qcom_emmc_hc1_boot ? qcom_emmc_hc1_boot : 0u,
        &qcom_emmc_hc2 ? qcom_emmc_hc2 : 0u,
        &qcom_emmc_hc2_boot ? qcom_emmc_hc2_boot : 0u,
        &qcom_emmc_warm ? qcom_emmc_warm : 0u,
        qcom_emmc_bs & 0xffffu, qcom_emmc_bc,
        qcom_emmc_sdm & 1u,
        &qcom_emmc_sdma_ok ? qcom_emmc_sdma_ok : 0u,
        &qcom_emmc_st13 ? qcom_emmc_st13 : 0u,
        &qcom_emmc_dmaerr ? qcom_emmc_dmaerr : 0u);
    }
  }
  if (!panel_minimal) line(3,b,0xffffffff);
  // Row 4 carried the root-match counters (fnd/cand/fam/passes). They answered
  // their question and are now dead: the pass that publishes the DT nodes is not
  // a match on a service named "device-tree" (nothing is), so every one of those
  // numbers reads -1/0 no matter how far the port gets. 2026-11-03 21:40 read
  // "ADT in=1 why=1 pr=1 | passes=0" together with "SM a=25 r=0": matching was
  // running 25 times, the filter was simply looking for the wrong name.
  //
  // What matters now is whether ArmCpu ever gets to run: the GIC and the machine
  // timer are behind its start(), and IRQ=0 is what parks every earlier stage.
  //   pr/acc  ArmCpu::probe() calls / nubs accepted
  //   reg     ArmCpu published itself as the CPU driver
  //   gic     prepareGic()+enableGic() completed
  //   tirq    architectural timer interrupts taken
  //   g0/g1   GICD_IGROUPR0 / GICD_ISENABLER0 read back after enabling
  {
    extern volatile unsigned armcpu_probe_calls __attribute__((weak_import));
    extern volatile unsigned armcpu_probe_accepted __attribute__((weak_import));
    extern volatile unsigned armcpu_probe_declined_type __attribute__((weak_import));
    extern volatile unsigned armcpu_probe_declined_number __attribute__((weak_import));
    extern volatile int armcpu_probe_last_number __attribute__((weak_import));
    extern volatile unsigned armcpu_registered __attribute__((weak_import));
    extern volatile unsigned armcpu_gic_ready __attribute__((weak_import));
    extern volatile unsigned armcpu_gic_stage __attribute__((weak_import));
    extern volatile unsigned long long armcpu_timer_interrupts __attribute__((weak_import));
    extern volatile unsigned armcpu_irq_id __attribute__((weak_import));
    extern volatile unsigned armcpu_irq_stray __attribute__((weak_import));
    extern volatile unsigned armcpu_irq_stray_id __attribute__((weak_import));
    extern volatile unsigned armcpu_irq_fuse __attribute__((weak_import));
    extern volatile unsigned armcpu_irq_pending_after_probe __attribute__((weak_import));
    extern volatile unsigned armcpu_gic_boot[8] __attribute__((weak_import));
    extern volatile unsigned armcpu_selftest_el __attribute__((weak_import));
    extern volatile unsigned armcpu_selftest_sgi1 __attribute__((weak_import));
    extern volatile unsigned armcpu_selftest_sgi0 __attribute__((weak_import));
    extern volatile unsigned armcpu_live_hppir1 __attribute__((weak_import));
    extern volatile unsigned armcpu_live_pending __attribute__((weak_import));
    unsigned pr=&armcpu_probe_calls?armcpu_probe_calls:0u;
    unsigned acc=&armcpu_probe_accepted?armcpu_probe_accepted:0u;
    unsigned dt=&armcpu_probe_declined_type?armcpu_probe_declined_type:0u;
    unsigned dn=&armcpu_probe_declined_number?armcpu_probe_declined_number:0u;
    int num=&armcpu_probe_last_number?armcpu_probe_last_number:-1;
    unsigned reg=&armcpu_registered?armcpu_registered:0u;
    unsigned gic=&armcpu_gic_ready?armcpu_gic_ready:0u;
    unsigned stage=&armcpu_gic_stage?armcpu_gic_stage:0u;
    unsigned long long tirq=&armcpu_timer_interrupts?armcpu_timer_interrupts:0ull;
    unsigned el=&armcpu_selftest_el?armcpu_selftest_el:0u;
    unsigned sg1=&armcpu_selftest_sgi1?armcpu_selftest_sgi1:0u;
    unsigned sg0=&armcpu_selftest_sgi0?armcpu_selftest_sgi0:0u;
    unsigned hp=&armcpu_live_hppir1?armcpu_live_hppir1:0xdeadbeefu;
    unsigned pend=&armcpu_live_pending?armcpu_live_pending:0u;
    unsigned stray=&armcpu_irq_stray?armcpu_irq_stray:0u;
    unsigned sid=&armcpu_irq_stray_id?armcpu_irq_stray_id:0xffffffffu;
    unsigned fuse=&armcpu_irq_fuse?armcpu_irq_fuse:0u;
    unsigned pap=&armcpu_irq_pending_after_probe?armcpu_irq_pending_after_probe:0u;
    // gic=<ready>.<stage>: 0 = ArmCpu::start() never got to the GIC (or
    // armcpu-skip-gic=1), 1 entered prepareGic, 0x21/0x22/0x23/0x24/0x25/0x26/0x27
    // mapGic() stop reasons, 3 mapped, 4 initDistributor, 5 wakeRedistributor,
    // 6 ready. dt/dn = probe declined on device_type / on logical CPU number.
    //
    // The four fields after tirq answer "where does the interrupt stop?" without
    // needing a second image:
    //   el  CurrentEL/4 at ArmCpu::start(): 1 = EL1 (physical CPU interface),
    //       2 = EL2 (ICC_*_EL1 would be the virtual interface and never fire)
    //   sg  SGIs 0..15 that the self-probe got back as Group1/Group0, so 0/0
    //       means this core's GIC delivers nothing at all, not even to itself
    //   hp  ICC_HPPIR1 sampled for the dump: 27 = the timer PPI is sitting in
    //       the CPU interface waiting to be taken, 1023 = it never got there
    //   p   GICR_ISPENDR0 bit 27: 1 = the timer PPI is pending at this core's
    //       redistributor, 0 = the timer is not even reaching the GIC
    //
    // The three fields after p describe what happens once IRQs are enabled:
    //   st  stray SGI/PPI arrivals / the last INTID that arrived with no
    //       handler. st>0 means an unhandled source is being delivered and
    //       acknowledged; before boot-irq2 the same arrival panicked in
    //       interrupt context and left the screen black.
    //   fz  1 = the rate fuse tripped: >4000 interrupts in one second, timer PPI
    //       masked at the redistributor so the panel keeps refreshing.
    //   pp  GICR_ISPENDR0 right after the self-probe was cleaned up. It should
    //       read 0; a non-zero value is the leftover set that a woken
    //       redistributor would have delivered on the first IRQ enable.
    snprintf(b,sizeof(b),"CPU pr=%u acc=%u dt=%u dn=%u num=%d reg=%u gic=%u.%x tirq=%llu el=%u sg=%x/%x hp=%x p%d st=%u/%x fz=%u pp=%x",
      pr,acc,dt,dn,num,reg,gic,stage,tirq,el,sg1,sg0,hp,(pend>>27)&1u,stray,sid,fuse,pap);
    line(4,b,0xffff8800);
  }
  unsigned latest = visible->history_count ? (visible->history_count-1)%BP_HISTORY : 0;
  snprintf(b,sizeof(b),"stage: %.106s",visible->history[latest].text); line(5,b,0xff00ffff);
  /* Scratch Data (/private/var) bring-up. kern_exec.c's
   * native_owner_data_prepare() records one number per step that can refuse on
   * its own (patches/xnu/zzzz-data-mount-standalone.patch), so this pair says
   * which end of the chain is missing instead of only that mount() said ENOENT:
   *   st   step reached: 1 seed accepted, 2 about to mount, 3 mounted,
   *       4 mounted and verified read-write APFS
   *   err  final status of the step (0 = /private/var is the Data volume)
   *   mnt  mount(2)'s own return value
   *   var  vnode_lookup("/private/var") on the eMMC root    (mount point)
   *   dev  vnode_lookup("/dev/mdN") of the Data seed       (device node)
   *   mdr  1 = mdevadd()/mdevlookup() refused the seed
   *   mg   seed's APFS NXSB superblock found (0 = not the image we think)
   *   sd   seed source: 1 = /chosen/memory-map/RAMDisk missing, 2 = bad range,
   *        3 = outside kernel-managed DRAM
   *   ro   1 = the mount came back read-only
   * The weak imports keep this row out of any build without the Data code. */
  /* Rows 14/15: r11-panel-minimal paints only rows 0..3 and 16..23 (line() drops the rest) and the console bar takes
   * 16, so the two rows just above it are the only free, visible place for the Data bring-up state. */
  if (&native_owner_data_stage) {
    /* vp = vnode_lookup("/private/var") on the boot root, pv = lookup("/private"),
     * fc/fn = the last vfs_fsadd (the apfs registration). */
    /* de = vnode_lookup(device path), mg/mdr = APFS magic and md add result,
     * fc/fn = the last vfs_fsadd (the apfs registration). */
    snprintf(b,sizeof(b),"data1 st=%d err=%d vp=%d de=%d bs=%d wt=%d fn=%.4s",
      native_owner_data_stage, native_owner_data_status,
      native_owner_data_var_error, native_owner_data_dev_error,
      &r11_block_stage ? r11_block_stage : -99,
      &r11_wd_ticks ? r11_wd_ticks : -9,
      &native_vfs_fsadd_name ? native_vfs_fsadd_name : "?");
    line(14,b,0xffffffff);
    /* The eMMC root volume, probed independently of vfs_mountroot (see
     * native_owner_data_probe_rootdev): rde = buf_meta_bread of block 0, nx = its
     * NXSB magic, rbs/rbc = container block size and count, rme = a plain
     * mount("apfs","/dev/emmcroot0","/dev"), rpv = /dev/private/var inside that
     * volume. rt is the root the kernel actually mounted (mockfs = fallback). */
    /* va/ks/ef are the kext registry at Data time: va = "apfs" in the vfs table,
     * ks/kf = its registry state and flags, ef = AppleEffaceableStorage's (apfs
     * lists it in OSBundleLibraries, so its start gates apfs). nx/rde are block
     * 0 of the root device: the container superblock the eMMC window should
     * start with. */
    /* va = "apfs" in the vfs table at Data time, ks/kf = its registry state,
     * as = the OSReturn of the explicit start bsd_init performs before
     * vfs_mountroot (found, status), rt = the root the kernel mounted. */
    /* al = strlen of the command line the kernel actually received; sk/rd = whether
     * the tail arguments (r11-emmc-skip, rd=md0) arrived at all. Measured here, in
     * the panel thread, so it is visible even when the boot stops before
     * load_init_program. va = "apfs" in the vfs table, fs = forced start. */
    {
      extern char *PE_boot_args(void);
      static int alen = -1, has_skip = -1, has_rd = -1;

      if (alen < 0) {
        const char *a = PE_boot_args();

        alen = (a && *a) ? (int)strlen(a) : 0;
        /* strstr is not in the kernel C library: plain substring scan. */
        if (a) {
          for (const char *w = a; *w; w++) {
            if (!strncmp(w, "r11-emmc-skip", 13)) { has_skip = 1; }
            if (!strncmp(w, "rd=md0", 6)) { has_rd = 1; }
          }
        }
        if (has_skip < 0) { has_skip = 0; }
        if (has_rd < 0) { has_rd = 0; }
      }
      snprintf(b,sizeof(b),"data2 pc=%d pn=%llu es=%d bd=%d/%d",
        &r11_publish_calls ? r11_publish_calls : -1,
        &r11_publish_part_n ? r11_publish_part_n : 0ULL,
        &qcom_emmc_dbg_stage ? qcom_emmc_dbg_stage : -97,
        &qcom_emmc_dbg_bmajor ? qcom_emmc_dbg_bmajor : -98,
        &qcom_emmc_dbg_cmajor ? qcom_emmc_dbg_cmajor : -98);
    }
    line(15,b,0xff88ff88);
  }
  if(!__atomic_exchange_n(&exit_lock,1,__ATOMIC_ACQUIRE)) {
    exit_snapshot=exit_records;
    __atomic_store_n(&exit_lock,0,__ATOMIC_RELEASE);
  }
  const int trace_visible=&boot_ui_trace_ready && boot_ui_trace_ready;
  if(!trace_visible) {
  unsigned first = visible->history_count > BP_HISTORY ? visible->history_count-BP_HISTORY : 0;
  for (unsigned i=0;i<BP_HISTORY;++i) {
    b[0]=0;
    if (first+i < visible->history_count) {
      const struct bp_history *h=&visible->history[(first+i)%BP_HISTORY];
      snprintf(b,sizeof(b),"%3us %.110s",h->seconds,h->text);
    }
    line(6+i,b,0xff00ffff);
  }
  first = sample_count > 8 ? sample_count-8 : 0;
  /* Minimal mode paints rows 14/15 with the Data bring-up state (see below); the PC samples keep rows 12..15 in the
   * full panel only. */
  for (unsigned i=0;i<4;++i) {
    struct pc_sample *a=&samples[(first+i*2)%8],*c=&samples[(first+i*2+1)%8];
    snprintf(b,sizeof(b),"PC %us p%d %.10s %llx/%x | %us p%d %.10s %llx/%x",a->second,a->pid,a->name,a->pc,(unsigned)a->psr,c->second,c->pid,c->name,c->pc,(unsigned)c->psr);
    if (!panel_minimal) line(12+i,b,0xffaaaaaa);
  }
  bar(16," Kernel console (latest lines; an IRQ-off hard lock stops refresh)",0xffffff00,BP_BAR_SECTION);
  {
    unsigned last=visible->logs[visible->log_row][0] ? visible->log_row : (visible->log_row+BP_LOGS-1)%BP_LOGS;
    for (unsigned i=0;i<7;++i) line(17+i,visible->logs[(last+BP_LOGS-6+i)%BP_LOGS],0xffffffff);
  }
  if(exit_snapshot.total) {
    snprintf(b,sizeof(b)," Process exits: total=%u nonzero-status-or-reason=%u dropped=%u; FAIL rows persist across normal exits",
      exit_snapshot.total,exit_snapshot.failed,__atomic_load_n(&exit_dropped,__ATOMIC_RELAXED));
    bar(16,b,0xffffff00,BP_BAR_SECTION);
    for(unsigned i=0;i<3;++i) {
      unsigned n=exit_snapshot.failed>3?exit_snapshot.failed-3:0;
      line(17+i,n+i<exit_snapshot.failed?exit_snapshot.failures[(n+i)%3]:"",0xffffaa00);
    }
    for(unsigned i=0;i<4;++i) {
      unsigned n=exit_snapshot.total>4?exit_snapshot.total-4:0;
      line(20+i,n+i<exit_snapshot.total?exit_snapshot.recent[(n+i)%4]:"",0xffffffff);
    }
  }
  }
  if(trace_visible) {
    for(unsigned i=0;i<14;++i)line(6+i,boot_ui_trace_rows[i],0xffaaffff);
    line(20,boot_ui_trace_label,0xffffff00);
    unsigned retained=exit_snapshot.crashes?exit_snapshot.crashes:exit_snapshot.failed;
    for(unsigned i=0;i<3;++i) {
      unsigned n=retained>3?retained-3:0;
      line(21+i,n+i<retained?(exit_snapshot.crashes?exit_snapshot.crash[(n+i)%3]:exit_snapshot.failures[(n+i)%3]):"No additional nonzero exit status/reason recorded",0xffffaa00);
    }
    if(&native_legacy_frame_count && native_legacy_frame_count>1) {
      // Dominant pixel values (BGRA word:count) of presented frames 2..5, two frames per row.
      for(unsigned r=0;r<2;++r) {
        char *w=b;size_t left=sizeof(b);b[0]=0;
        for(unsigned c=0;c<2;++c) {
          unsigned i=1+r*2+c;if(i>=native_legacy_frame_count || i>=8)break;
          int n=snprintf(w,left,"F%u %08x:%llu %08x:%llu o=%llu | ",i+1,(unsigned)native_legacy_frame_colors[i][0],
            native_legacy_frame_color_counts[i][0],(unsigned)native_legacy_frame_colors[i][1],
            native_legacy_frame_color_counts[i][1],native_legacy_frame_color_other[i]);
          if(n<0 || (size_t)n>=left)break;w+=n;left-=(size_t)n;
        }
        line(21+r,b,0xff00ff88);
      }
    }
  }
  if(&boot_process_rows){
    for(unsigned i=0;i<10;++i)line(i<7?24+i:38+i-7,boot_process_rows[i],0xff00ffff);
    snprintf(b,sizeof(b),"%s passes=%u seen=%u worker=%u attempt=%u busy=%u age=%us; t=sample s=state/pri W=event C=cont U=user PC +=slide",
      process_capture_age>=5?"PROC DELAY":"PROC",boot_process_passes,boot_process_seen,__atomic_load_n(&process_worker_status,__ATOMIC_ACQUIRE),
      &boot_process_attempts?__atomic_load_n(&boot_process_attempts,__ATOMIC_RELAXED):0,
      &boot_process_busy?__atomic_load_n(&boot_process_busy,__ATOMIC_ACQUIRE):0,process_capture_age);
    if(&boot_ui_trace_phase)snprintf(b,sizeof(b),
      "PROC pass%u seen%u worker%u attempt%u busy%u age%us; trace phase%u index%u; EXIT %u nonzero%u crashsig%u drop%u",
      boot_process_passes,boot_process_seen,process_worker_status,boot_process_attempts,boot_process_busy,process_capture_age,
      boot_ui_trace_phase,boot_ui_trace_index,exit_snapshot.total,exit_snapshot.failed,exit_snapshot.crashes,exit_dropped);
    line(41,b,process_capture_age>=5?0xffff6600:0xffaaaaaa);
  }
  if(&armcpu_irq_phase){
    uint64_t vct,cval,ctl,daif;
    __asm__ volatile("mrs %0,cntvct_el0" : "=r"(vct));
    __asm__ volatile("mrs %0,cntv_cval_el0" : "=r"(cval));
    __asm__ volatile("mrs %0,cntv_ctl_el0" : "=r"(ctl));
    __asm__ volatile("mrs %0,daif" : "=r"(daif));
    snprintf(b,sizeof(b),"TIMER vct=%llx cval=%llx ctl=%llx DAIF(mon)=%llx DAIF(boot)=%llx",
      vct,cval,ctl,daif,__atomic_load_n(&bp_stage_daif,__ATOMIC_RELAXED));
    if(!(&native_touch_stage_req && native_touch_stage_req))line(42,b,0xffaaaaaa);
    snprintf(b,sizeof(b),"CPU IRQ phase=%u id=%u quiesce=%u halt=%u; phase 0=exit 2=clock 4=IPI 6=EOI",
      armcpu_irq_phase,armcpu_irq_id,armcpu_quiesce_calls,armcpu_halt_calls);line(37,b,0xffffff00);
    if(&armcpu_smp_requested){
      unsigned n=(unsigned)snprintf(b,sizeof(b),"SMP req=%u run=%u cond=%u boot=%x |",
        armcpu_smp_requested,armcpu_smp_running,armcpu_smp_conduit,armcpu_boot_mpidr&0xffffff);
      for(unsigned c=1;c<8&&n<sizeof(b)-14;++c)if(armcpu_smp_step[c]||armcpu_smp_psci_rc[c])
      {
        n+=(unsigned)snprintf(b+n,sizeof(b)-n," c%u=step%u",c,armcpu_smp_step[c]);
        if(armcpu_smp_fail[c]&&n<sizeof(b)-14)n+=(unsigned)snprintf(b+n,sizeof(b)-n,"!fail%u",armcpu_smp_fail[c]);
      }
      line(38,b,0xff00ff88);
      // USB console progress (kits/sirius/sirius_usb.c). The console section above is an early
      // snapshot, so these live counters are the evidence: step walks the bring-up, txev/rxev are
      // the last bulk completion event words a non-zero value proves transfers execute, chars counts
      // bytes submitted on bulk IN, echo counts host round trips, poll counts the driver's polls.
      snprintf(b,sizeof(b),"USB step=%u txev=%08x rxev=%08x chars=%u echo=%u poll=%u",
        sirius_usb_step,sirius_usb_gcc,sirius_usb_clk,sirius_usb_smmu,sirius_usb_pll,sirius_usb_dwc);
      line(29,b,0xff00ff88);
    }
    {
      // Where the interrupt path stops, one line. ctl/typer/grp/en are what
      // enableGic() left on the boot core's own frame; wak>wak2 is GICR_WAKER
      // before and after the wake-up, and pen/act/hp0 are re-read for this dump.
      //   typer bit10 = "SecurityExtn not implemented" (DS=1). In that state the
      //     architecture makes IGROUPR0 read 0 while every interrupt is Group 1,
      //     so grp=0 is not evidence of a failed write.
      //   wak must end 0x0: bit0 ProcessorSleep, bit1 ChildrenAsleep. A 1 left in
      //     bit0 means the frame is asleep and every SGI_base write was ignored.
      //   pen bit27 = timer PPI pending at the redistributor; hp/act in the
      //     CPU line above say whether it then reached the CPU interface.
      extern volatile unsigned armcpu_gic_boot[8] __attribute__((weak_import));
      extern volatile unsigned armcpu_gic_waker[2] __attribute__((weak_import));
      extern volatile unsigned armcpu_live_pending __attribute__((weak_import));
      extern volatile unsigned armcpu_live_active __attribute__((weak_import));
      extern volatile unsigned armcpu_live_waker __attribute__((weak_import));
      extern volatile unsigned armcpu_live_hppir0 __attribute__((weak_import));
      extern volatile unsigned armcpu_live_ctlr __attribute__((weak_import));
      snprintf(b,sizeof(b),"GIC ctl=%x typer=%x grp=%x en=%x wak=%x>%x pen=%x act=%x hp0=%x",
        &armcpu_live_ctlr?armcpu_live_ctlr:0u,
        &armcpu_gic_boot?armcpu_gic_boot[3]:0u,&armcpu_gic_boot?armcpu_gic_boot[0]:0u,
        &armcpu_gic_boot?armcpu_gic_boot[1]:0u,
        &armcpu_gic_waker?armcpu_gic_waker[0]:0u,&armcpu_live_waker?armcpu_live_waker:0u,
        &armcpu_live_pending?armcpu_live_pending:0u,&armcpu_live_active?armcpu_live_active:0u,
        &armcpu_live_hppir0?armcpu_live_hppir0:0u);
      line(39,b,0xff00ff88);
    }
    {
      // eMMC (SDCC1 at 0x7c4000) probe from kits/sirius/sirius_emmc.c: step 1 means the register
      // window mapped, 2 that the SDHCI registers were read, 3 that the card reports inserted and
      // ready; halt lists the GCC branches still gated (bit0 apps, bit1 ahb, bit2 ice, bit3 bus).
      extern volatile unsigned int sirius_emmc_step, sirius_emmc_version, sirius_emmc_caps,
        sirius_emmc_state, sirius_emmc_clock, sirius_emmc_power, sirius_emmc_halts;
      snprintf(b,sizeof(b),"EMMC step=%u ver=%04x caps=%08x st=%08x clk=%04x pwr=%02x h=%x",
        sirius_emmc_step,sirius_emmc_version,sirius_emmc_caps,sirius_emmc_state,
        sirius_emmc_clock,sirius_emmc_power,sirius_emmc_halts);
      line(30,b,0xff00ddff);
    }
    {
      // sirius bring-up: why the native ArmCpu declines the /cpus nubs (AppleARMCPU panic).
      // Kernel CPU topology view of the eight MPIDR affinities, the ArmDTPlatform nub counters,
      // and the ArmCpu probe decision counters (the override in the device repository).
      extern int ml_get_cpu_number (unsigned);
      extern int ml_get_boot_cpu_number (void);
      extern int ml_get_max_cpu_number (void);
      extern volatile unsigned armdt_platform_configured, armdt_platform_cpu_count;
      extern volatile unsigned armdt_platform_device_count, armdt_platform_bus_count, armdt_platform_nvram_proxy;
      extern volatile unsigned armcpu_probe_calls, armcpu_probe_declined_type, armcpu_probe_declined_number, armcpu_probe_accepted;
      extern volatile unsigned armcpu_probe_last_reg, armcpu_probe_last_type_len, armcpu_probe_last_reg_len;
      extern volatile int armcpu_probe_last_number, armcpu_probe_boot_number;
      extern volatile unsigned armcpu_probe_smp_arg;
      static const unsigned cpu_regs[8] = {0,0x100,0x200,0x300,0x400,0x500,0x600,0x700};
      // boot_progress_init() draws the first panel frame right after PE_init_platform, while
      // ml_parse_cpu_topology() runs later in arm_init. Until it does, topology_info.boot_cpu
      // is NULL and ml_get_boot_cpu_number() would dereference it (data abort before the panel).
      // The accessor returns NULL before the topology is initialized.
      const ml_topology_info_t *topo = ml_get_topology_info();
      if(topo && topo->boot_cpu) {
        int n = (int)snprintf(b,sizeof(b),"TOPO boot=%d max=%d nums=",
          ml_get_boot_cpu_number(),ml_get_max_cpu_number());
        for(unsigned c=0;n>0&&n<(int)sizeof(b)-12&&c<8;c++)
          n+=(int)snprintf(b+n,sizeof(b)-n,"%d",ml_get_cpu_number(cpu_regs[c]));
        if(n>0&&n<(int)sizeof(b)-12)
          n+=(int)snprintf(b+n,sizeof(b)-n,"|DT cfg=%u cpu=%u dev=%u bus=%u nv=%u",
            armdt_platform_configured,armdt_platform_cpu_count,armdt_platform_device_count,
            armdt_platform_bus_count,armdt_platform_nvram_proxy);
        if(n>0&&n<(int)sizeof(b)-16) {
          extern volatile unsigned r11_dsm_all, r11_dsm_root;
          n+=(int)snprintf(b+n,sizeof(b)-n,"|DSM a=%u r=%u",r11_dsm_all,r11_dsm_root);
        }
        if(n>0 && !panel_minimal)line(2,b,0xff66ffcc);
      }
      // Rows 2-3 stay above the panic screen's clear line (height/8), so the probe decision
      // survives the AppleARMCPU panic that ends this boot.
      // The IRQ sample moved here from row 4 when that row became the ROOT
      // match counters; it is zero until the first interrupt arrives.
      // Row 3 used to carry the armcpu_probe counters, which are all zero on
      // every image since emmc1 and no longer answer anything. It now carries
      // stage B of the root-match hunt: "ROOT passes=0" (row 4) said the first
      // match pass never ran; these say where the root nub's registration
      // stopped before it. Rows below 3 are wiped by the panic screen, so this
      // had to share an existing row rather than take a new one.
      //   REG e/mb/pa/ok  -> registerService(): entered / bailed "not member" /
      //                      bailed platformAdjustService / reached startMatching
      //   REG sr          -> getServiceRoot() == this, i.e. attach(NULL) worked
      //   SM a/r          -> startMatching() calls, unfiltered vs /device-tree
      //   SM nc/sy        -> needConfig true (only then is doServiceMatch called) / sync
      //   SM in/jb        -> inline doServiceMatch() sites / queued jobs
      //   SM st1          -> __state[1] as seen there (bit1 = NeedConfigState)
      {
        extern volatile unsigned r11_reg_enter, r11_reg_member, r11_reg_adjust,
          r11_reg_ok, r11_reg_svcroot, r11_sm_all, r11_sm_root, r11_sm_needcfg,
          r11_sm_sync, r11_sm_inline, r11_sm_job, r11_sm_state1;
        // cs = ArmCpu::start() step (armcpu_start_step). The boot-irq3 photo showed
        // "stage: start ArmCpu" with gic=0.0, i.e. start() was entered and never
        // reached prepareGic(); this says which statement it died on. cl is the
        // logical CPU number start() resolved from the nub's reg property.
        extern volatile unsigned armcpu_start_step __attribute__((weak_import));
        extern volatile int armcpu_start_logical __attribute__((weak_import));
        unsigned cs=&armcpu_start_step?armcpu_start_step:0u;
        int cl=&armcpu_start_logical?armcpu_start_logical:0;
        int n=(int)snprintf(b,sizeof(b),"REG e=%u mb=%u pa=%u ok=%u sr=%u|SM a=%u r=%u nc=%u sy=%u in=%u jb=%u st1=%x|cs=%x cl=%d",
          r11_reg_enter,r11_reg_member,r11_reg_adjust,r11_reg_ok,r11_reg_svcroot,
          r11_sm_all,r11_sm_root,r11_sm_needcfg,r11_sm_sync,r11_sm_inline,r11_sm_job,
          r11_sm_state1,cs,cl);
        /* boot-irq62: the match-pass REG row used to overwrite the eMMC row on row 3;
         * move it below the stable block so the eMMC w/hc1/hc2/st/de line survives. */
        if(n>0)line(28,b,0xffff8800);
      }
    }
    if(&native_cpufreq_stage && native_cpufreq_stage>=2)line(39,native_cpufreq_row,0xff00ccff);
    {
      // The same raw counter delta converted two ways: with the device-tree timebase (what the kernel and user space use)
      // and with CNTFRQ_EL0. They agree only if the device-tree timebase matches the counter. mach_absolute_time() is
      // avoided on purpose: this path runs very early, before per-CPU data exists.
      static uint64_t count0;
      uint64_t counter=ticks(),ns=0;
      if(!count0)count0=counter;
      absolutetime_to_nanoseconds(counter-count0,&ns);
      uint64_t kms=ns/1000000,cms=boot_progress_frequency?(counter-count0)*1000/boot_progress_frequency:0;
      snprintf(b,sizeof(b),"CLK cntfrq=%llu dt-timebase=%llu dt-converted=%llums cntfrq-converted=%llums (equal if the timebase is right)",
        (unsigned long long)boot_progress_frequency,(unsigned long long)gPEClockFrequencyInfo.timebase_frequency_hz,kms,cms);
      line(40,b,0xff00ccff);
    }
    // A panic on a secondary core flashes the panic screen while this monitor keeps running and redraws over it. Keep the
    // first lines of the formatted panic log visible (XNU's debug buffer), so the cause can be read from a later photograph.
    if(&kernel_debugger_entry_count && kernel_debugger_entry_count && &debug_buf_base && debug_buf_base){
      char pb[240];unsigned k=0;
      for(unsigned i=0;i<sizeof(pb)-1&&i<400;++i){char ch=debug_buf_base[i];if(!ch)break;pb[k++]=(ch>=32&&ch<127)?ch:' ';}
      pb[k]=0;
      char l1[118],l2[118];
      unsigned n1=k<110?k:110;for(unsigned i=0;i<n1;++i)l1[i]=pb[i];l1[n1]=0;
      unsigned n2=k>110?k-110:0;if(n2>110)n2=110;for(unsigned i=0;i<n2;++i)l2[i]=pb[110+i];l2[n2]=0;
      bar(14," PANIC LOG (first bytes of the XNU debug buffer):",0xffffffff,BP_BAR_STOP);
      line(15,l1,0xffff8080);
      line(16,l2,0xffff8080);
    }
  }
  if (!visible->frozen && &native_legacy_stage) {
    extern volatile uint32_t native_legacy_surface_found __attribute__((weak_import));
    extern volatile uint32_t native_legacy_dt_attached __attribute__((weak_import));
    extern volatile uint32_t native_keyevents_stage __attribute__((weak_import));
    extern volatile uint32_t native_aks_opens __attribute__((weak_import));
    extern volatile uint32_t native_aks_calls __attribute__((weak_import));
    snprintf(b,sizeof(b),"DISPLAY st=%u PM=%u/%u/%u own=%u surf=%u dt=%u aks=%u/%u/%u",
      native_legacy_stage,native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,
      boot_progress_display_owned,
      &native_legacy_surface_found?native_legacy_surface_found:0u,
      &native_legacy_dt_attached?native_legacy_dt_attached:0u,
      &native_keyevents_stage?native_keyevents_stage:0u,
      &native_aks_opens?native_aks_opens:0u,
      &native_aks_calls?native_aks_calls:0u);line(31,b,0xffffff00);
    snprintf(b,sizeof(b),"SWAP calls=%u accepted=%u reason=%u COPY calls=%u status=%08x bytes=%llu retired=%u",
      native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      native_legacy_transfer_calls,(unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,
      native_legacy_retirement_calls);line(32,b,0xffffff00);
    if(&native_legacy_swap_rejected_count && native_legacy_swap_rejected_count) {
      snprintf(b,sizeof(b),"REJ acc=%u rej=%u r=%u s0=%llx cls=%.24s s1=%llx s2=%llx s3=%llx",
        native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason,
        native_legacy_rej_surfaces[0],native_legacy_rej_class,native_legacy_rej_surfaces[1],native_legacy_rej_surfaces[2],native_legacy_rej_surfaces[3]);line(33,b,0xffff6600);
      // The request's two rectangles were the whole display when the surface was judged (reason 4); what matters then is the surface itself.
      snprintf(b,sizeof(b),"REJ st=%x/%x/%x wh=%ux%u SURF %llux%llu fmt=%08llx pl=%llu st=%llu al=%llu ml=%llu",
        native_legacy_rej_state[0],native_legacy_rej_state[1],native_legacy_rej_state[2],
        native_legacy_rej_size[0],native_legacy_rej_size[1],
        (unsigned long long)native_legacy_rej_surface[0],(unsigned long long)native_legacy_rej_surface[1],(unsigned long long)native_legacy_rej_surface[2],
        (unsigned long long)native_legacy_rej_surface[3],(unsigned long long)native_legacy_rej_surface[4],(unsigned long long)native_legacy_rej_surface[5],
        (unsigned long long)native_legacy_rej_surface[6]);line(34,b,0xffff6600);
    } else if(&native_legacy_frame_count && native_legacy_frame_count) {
      // FRAME rows: the last six presented frames (of the first 32 kept): c = copied OS surface, B = blank fill,
      // t = seconds since the first frame, n = nonblack pixels, y = last nonblack row. Total count is in the SWAP row.
      unsigned total=native_legacy_frame_count>32?32:native_legacy_frame_count;
      unsigned first=total>6?total-6:0;
      for(unsigned r=0;r<2;++r) {
        char *w=b;size_t left=sizeof(b);b[0]=0;
        for(unsigned c=0;c<3;++c) {
          unsigned i=first+r*3+c;if(i>=total)break;
          int n=snprintf(w,left,"F%u%c t%u n=%llu y%d | ",i+1,native_legacy_frame_kind[i]?'B':'c',native_legacy_frame_time[i],
            native_legacy_frame_stats[i][0],(int)native_legacy_frame_stats[i][4]);
          if(n<0 || (size_t)n>=left)break;w+=n;left-=(size_t)n;
        }
        line(33+r,b,0xff00ff88);
      }
    } else {
    snprintf(b,sizeof(b),"HANDOFF calls=%u reason=%u attempts=%u (0=OK 1=IRQ 2=masked 3=writer timeout)",
      native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts);line(33,b,0xffffff00);
    if(&native_legacy_client_calls) {
      extern char native_legacy_client_name[32] __attribute__((weak_import));
      snprintf(b,sizeof(b),"CLIENT calls=%u pid=%d(%.12s) type=%u st=%08x cls=%.24s",
        native_legacy_client_calls,native_legacy_client_pid,
        (&native_legacy_client_name && native_legacy_client_name[0])?native_legacy_client_name:"?",
        native_legacy_client_type,
        (unsigned)native_legacy_client_status,native_legacy_client_class);line(34,b,0xffaaaaaa);
    }
    }
    if(&native_legacy_gop_virtual) {
      snprintf(b,sizeof(b),"GOP actual mapping virtual=%llx physical=%llx bytes=%llu",
        native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes);
      line(44,b,0xffaaaaaa);
    }
    // Existing passive formatter: cached software fields only, no MMIO/locks.
    char io[1300];native_ufs_progress_text(io,sizeof(io));
    const char *keys[]={"CMD ","QUEUE "};
    for(unsigned j=0;j<2;++j) {
      const char *p=strnstr(io,keys[j],sizeof(io));unsigned n=0;
      if(!p || (j==1 && &native_ufs_verify_ticks))continue;
      while(n<BP_COLS-1 && p[n] && p[n]!='\n'){b[n]=p[n];++n;}
      b[n]=0;line(45+j,b,0xffaaaaaa);
    }
  }
  snprintf(b,sizeof(b),"OBS pulse-worker=%u anchor=%u bind=%u result=%u depth=%u base=%llx (0=bound 1=invalid 2=UI owned)",
    __atomic_load_n(&pulse_worker_status,__ATOMIC_ACQUIRE),__atomic_load_n(&pulse.ready,__ATOMIC_ACQUIRE),
    bind_count,bind_result,bind_depth,(uint64_t)bind_base);
  if(&native_touch_stage_req && native_touch_stage_req && &native_touch_rows) {
    // Touch replaces the TIMER/OBS rows (42-43) while it is requested: its summary row and the HID report counters.
    line(42,native_touch_rows[0],0xff00ffcc);
    if(&native_hid_input_events) {
      snprintf(b,sizeof(b),"TOUCH HID started=%u driver=%u touch-reports=%u result=%d key-reports=%u | pad dots=%u",
        native_hid_input_events[2],native_hid_input_events[4],native_hid_input_events[6],native_hid_input_results[6],
        native_hid_input_events[5],touch_dots);
      line(43,b,0xff00ffcc);
    }
  } else line(43,b,0xffaaaaaa);
  {
    extern volatile uint32_t native_legacy_registration_calls __attribute__((weak_import));
    extern volatile uint32_t r11_ui_bb_ex, r11_ui_bb_st, r11_ui_bb_ns, r11_ui_bb_exec;
    extern volatile uint32_t r11_ui_sb_ex, r11_ui_sb_st, r11_ui_sb_ns;
    extern volatile uint64_t r11_ui_sb_code;
    extern volatile uint32_t r11_ui_ca_ex, r11_ui_ca_st;
    extern volatile uint32_t cs_text_fixup_parsed __attribute__((weak_import));
    extern volatile uint32_t cs_text_fixup_applied __attribute__((weak_import));
    extern volatile uint32_t cs_text_fixup_offhit __attribute__((weak_import));
    extern volatile uint32_t cs_text_fixup_namehit __attribute__((weak_import));
    extern volatile uint32_t cs_text_fixup_valword __attribute__((weak_import));
    snprintf(b,sizeof(b),"UI reg=%u bb=%u/%u(%x) sb=%u(%x/%u/%llx) xpc=%u fx=%u/%u(%u/%u/%x)",
      &native_legacy_registration_calls?native_legacy_registration_calls:0u,
      r11_ui_bb_exec,r11_ui_bb_ex,r11_ui_bb_st,
      r11_ui_sb_ex,r11_ui_sb_st,r11_ui_sb_ns,(unsigned long long)r11_ui_sb_code,
      xpc_fail_count,
      &cs_text_fixup_parsed?cs_text_fixup_parsed:0u,
      &cs_text_fixup_applied?cs_text_fixup_applied:0u,
      &cs_text_fixup_offhit?cs_text_fixup_offhit:0u,
      &cs_text_fixup_namehit?cs_text_fixup_namehit:0u,
      &cs_text_fixup_valword?cs_text_fixup_valword:0u);
    line(46,b,0xff66ff66);
    {
      char x1[BP_COLS], x2[BP_COLS];
      extern char r11_bb_crash[320], r11_bb_reason[200], r11_sb_crash[320], r11_sb_reason[200], r11_lsd_crash[320], r11_lsd_reason[200];
      x1[0]=0; x2[0]=0;
      if(r11_bb_crash[0] || r11_bb_reason[0]) {
        const char *btp = strnstr(r11_bb_crash, "+", sizeof(r11_bb_crash));
        const char *s = btp ? btp : r11_bb_crash;
        size_t slen = strnlen(s, sizeof(r11_bb_crash));
        snprintf(x1,sizeof(x1),"BB-BT1 %.82s",s);
        snprintf(x2,sizeof(x2),"BB-BT2 %.82s",slen > 72 ? s + 72 : (r11_bb_reason[0] ? r11_bb_reason : "-"));
        line(36,x1,0xff00ffff);
        line(37,x2,0xff00ffff);
      } else {
        extern uint32_t r11_mfb_calls, r11_mfb_errs, r11_mfb_sel[16], r11_surf_calls, r11_surf_errs;
        extern int32_t r11_mfb_rc[16];
        extern uint32_t r11_mfb_enter, r11_mfb_any, r11_mfb_s4, r11_mfb_s5, r11_mfb_s72, r11_mfb_last_sel;
        extern int32_t r11_mfb_last_rc;
        extern uint32_t r11_icm_all, r11_icm_s4, r11_icm_s5, r11_mfb_close_n, r11_icm_2c2_n, r11_icm_2c2_sel;
        extern char r11_icm_2c2_cls[24];
        extern uint32_t r11_lk_null, r11_lk_act, r11_lk_kot, r11_lk_port;
        extern uint32_t r11_icm_bad_n, r11_icm_bad_s4, r11_icm_bad_s5, r11_icm_bad_sel, r11_icm_bad_pid, r11_icm_flt_n;
        extern uint64_t r11_icm_bad_conn, r11_icm_bad_vt;
        extern char r11_icm_bad_cls[24];
        extern uint64_t r11_mfb_uc, r11_mfb_uc_vt0, r11_bad_q0, r11_bad_q1, r11_bad_q2, r11_bad_q3, r11_rel_lr;
        extern uint32_t r11_bad_eq, r11_clob_where, r11_clob_sel, r11_rel_n, r11_rel_rc, r11_freed;
        extern char native_legacy_client_log[96] __attribute__((weak_import));
        extern uint32_t r11_bb_bs_tx __attribute__((weak_import));
        extern uint32_t r11_sb_bs_tx __attribute__((weak_import));
        extern uint32_t r11_bb_bs_rerr __attribute__((weak_import));
        extern uint32_t r11_bb_bs_rbits __attribute__((weak_import));
        extern uint32_t r11_sb_bs_rerr __attribute__((weak_import));
        extern uint32_t r11_sb_bs_rbits __attribute__((weak_import));
        extern uint32_t r11_sb_cas_tx __attribute__((weak_import));
        extern uint32_t r11_sb_cas_rx __attribute__((weak_import));
        extern uint32_t r11_bb_cas_tx __attribute__((weak_import));
        extern uint32_t r11_bb_cas_rx __attribute__((weak_import));
        extern uint32_t r11_sb_cas_rc __attribute__((weak_import));
        extern uint32_t r11_sb_ca_n __attribute__((weak_import));
        extern uint32_t r11_sb_ca_last __attribute__((weak_import));
        extern uint32_t r11_bb_ca_rx __attribute__((weak_import));
        extern uint32_t r11_sb_msg_tx __attribute__((weak_import));
        extern uint32_t r11_sb_msg_rx __attribute__((weak_import));
        extern uint32_t r11_sb_main_tx __attribute__((weak_import));
        extern uint32_t r11_sb_main_rx __attribute__((weak_import));
        extern uint32_t r11_sb_main_mid __attribute__((weak_import));
        extern uint32_t r11_sb_main_in __attribute__((weak_import));
        extern uintptr_t r11_sb_main_th __attribute__((weak_import));
        extern uintptr_t r11_sb_ulock_owner __attribute__((weak_import));
        extern char r11_sb_ulock_bt[96] __attribute__((weak_import));
        extern uint32_t r11_lsd_tx __attribute__((weak_import));
        extern uint32_t r11_lsd_rx __attribute__((weak_import));
        extern uint32_t r11_lsd_opens __attribute__((weak_import));
        extern char r11_lsd_path[72] __attribute__((weak_import));
        extern char r11_lsd_svc[2][32] __attribute__((weak_import));
        extern char r11_lsd_bt[64] __attribute__((weak_import));
        extern uint32_t r11_nd_rx __attribute__((weak_import));
        extern uint64_t r11_sb_main_slide __attribute__((weak_import));
        extern void boot_progress_thread_pc(void *, uint64_t *, uint64_t *) __attribute__((weak_import));
        extern char r11_sb_main_bt[112] __attribute__((weak_import));
        extern uint32_t r11_sb_last_mid __attribute__((weak_import));
        extern char r11_sb_svc[3][32] __attribute__((weak_import));
        extern uint32_t r11_prf_tx __attribute__((weak_import));
        extern uint32_t r11_prf_rx __attribute__((weak_import));
        extern uint32_t r11_prf_sync_tx __attribute__((weak_import));
        extern uint32_t r11_prf_in __attribute__((weak_import));
        extern uint32_t r11_prf_opens __attribute__((weak_import));
        extern uint32_t r11_prf_pid __attribute__((weak_import));
        extern uint32_t r11_prf_spawns __attribute__((weak_import));
        extern uint32_t r11_prf_ulock_n __attribute__((weak_import));
        extern uint64_t r11_prf_slide __attribute__((weak_import));
        extern char r11_prf_dst[24] __attribute__((weak_import));
        extern char r11_prf_last_dst[24] __attribute__((weak_import));
        extern char r11_prf_bt[112] __attribute__((weak_import));
        extern char r11_prf_ulock_bt[112] __attribute__((weak_import));
        extern char r11_prf_path[80] __attribute__((weak_import));
        extern char r11_prf_svc[2][32] __attribute__((weak_import));
        extern volatile uint32_t r11_tcc_ex, r11_tcc_st;
        if(r11_sb_crash[0] || r11_sb_reason[0] || (&r11_bb_bs_tx && r11_bb_bs_tx) || (&r11_sb_bs_tx && r11_sb_bs_tx) || r11_mfb_calls || r11_surf_calls) {
          const char *btp = strnstr(r11_sb_crash, "+", sizeof(r11_sb_crash));
          if(r11_sb_crash[0] || r11_sb_reason[0]) {
            snprintf(x1,sizeof(x1),"CAS bs=%u/%u bb(e=%u b=%x) sb(e=%u b=%x) tx=%u/%u",
              &r11_bb_bs_tx?r11_bb_bs_tx:0u, &r11_sb_bs_tx?r11_sb_bs_tx:0u,
              &r11_bb_bs_rerr?r11_bb_bs_rerr:0u, &r11_bb_bs_rbits?r11_bb_bs_rbits:0u,
              &r11_sb_bs_rerr?r11_sb_bs_rerr:0u, &r11_sb_bs_rbits?r11_sb_bs_rbits:0u,
              &r11_sb_cas_tx?r11_sb_cas_tx:0u, &r11_sb_cas_rx?r11_sb_cas_rx:0u);
            snprintf(x2,sizeof(x2),"SB-BT %.83s",btp ? btp : r11_sb_crash);
          } else if(r11_lsd_crash[0] || r11_lsd_reason[0]) {
            snprintf(x1,sizeof(x1),"SB %u/%u m=%u/%u | LSD %u/%u ex=%u(%x) brx=%u",
              &r11_sb_msg_tx?r11_sb_msg_tx:0u, &r11_sb_msg_rx?r11_sb_msg_rx:0u,
              &r11_sb_main_tx?r11_sb_main_tx:0u, &r11_sb_main_rx?r11_sb_main_rx:0u,
              &r11_lsd_tx?r11_lsd_tx:0u, &r11_lsd_rx?r11_lsd_rx:0u,
              r11_ui_ca_ex, r11_ui_ca_st, &r11_bb_ca_rx?r11_bb_ca_rx:0u);
            snprintf(x2,sizeof(x2),"LSD-AB %.82s", r11_lsd_crash[0]?r11_lsd_crash:r11_lsd_reason);
          } else if (&r11_sb_main_tx && r11_sb_main_tx >= 400) {
            static uint32_t r11_sb_flip = 0;
            extern char r11_sb_dst_proc[24] __attribute__((weak_import));
            extern char r11_bb_open_log[128] __attribute__((weak_import));
            extern uint32_t r11_bb_open_n __attribute__((weak_import));
            extern volatile uint32_t r11_ms_ex, r11_ms_st;
            extern char r11_ms_crash[320];
            unsigned ph = ((++r11_sb_flip) >> 1) % 4;
            if (ph == 0) {
              snprintf(x1,sizeof(x1),"SB %u/%u m=%u/%u in=%u dst=%.18s brx=%u",
                &r11_sb_msg_tx?r11_sb_msg_tx:0u, &r11_sb_msg_rx?r11_sb_msg_rx:0u,
                r11_sb_main_tx, &r11_sb_main_rx?r11_sb_main_rx:0u,
                &r11_sb_main_in?r11_sb_main_in:0u,
                (&r11_sb_dst_proc && r11_sb_dst_proc[0])?r11_sb_dst_proc:"-",
                &r11_bb_ca_rx?r11_bb_ca_rx:0u);
              unsigned is_in = (&r11_sb_main_in && r11_sb_main_in);
              const char *bt = is_in
                ? ((&r11_sb_main_bt && r11_sb_main_bt[0]) ? r11_sb_main_bt : "-")
                : ((&r11_sb_ulock_bt && r11_sb_ulock_bt[0]) ? r11_sb_ulock_bt :
                   ((&r11_sb_main_bt && r11_sb_main_bt[0]) ? r11_sb_main_bt : "-"));
              snprintf(x2,sizeof(x2),"%s sl=%llx %.68s",
                is_in ? "SB-M" : "SB-U",
                (unsigned long long)(&r11_sb_main_slide?r11_sb_main_slide:0ull), bt);
            } else if (ph == 1) {
              extern volatile uint32_t native_legacy_vsync_events[6] __attribute__((weak_import));
              snprintf(x1,sizeof(x1),"BB p=%u %u/%u vs=%u/%u/%u d=%.14s/%.14s",
                &r11_prf_pid?r11_prf_pid:0u,
                &r11_prf_tx?r11_prf_tx:0u, &r11_prf_rx?r11_prf_rx:0u,
                &native_legacy_vsync_events?native_legacy_vsync_events[0]:0u,
                &native_legacy_vsync_events?native_legacy_vsync_events[1]:0u,
                &native_legacy_vsync_events?native_legacy_vsync_events[2]:0u,
                (&r11_prf_dst && r11_prf_dst[0])?r11_prf_dst:"-",
                (&r11_prf_last_dst && r11_prf_last_dst[0])?r11_prf_last_dst:"-");
              unsigned pin = (&r11_prf_in && r11_prf_in);
              const char *pbt = pin
                ? ((&r11_prf_bt && r11_prf_bt[0]) ? r11_prf_bt : "-")
                : ((&r11_prf_ulock_bt && r11_prf_ulock_bt[0]) ? r11_prf_ulock_bt :
                   ((&r11_prf_bt && r11_prf_bt[0]) ? r11_prf_bt : "-"));
              snprintf(x2,sizeof(x2),"%s %.36s | %.40s",
                pin ? "BB-M" : "BB-U", pbt,
                (&r11_prf_path && r11_prf_path[0])?r11_prf_path:"-");
            } else if (ph == 2) {
              snprintf(x1,sizeof(x1),"MFB e=%u c=%u/%u s4=%u s5=%u v=%u ls=%u:%x cl=%u:%u",
                r11_mfb_enter, r11_mfb_calls, r11_mfb_errs,
                r11_mfb_s4, r11_mfb_s5, r11_mfb_s72,
                r11_mfb_last_sel, (unsigned)r11_mfb_last_rc&0xfffu,
                r11_clob_where, r11_clob_sel);
              snprintf(x2,sizeof(x2),"BAD=%u(%u/%u) vt=%llx q0=%llx SF=%u/%u",
                r11_icm_bad_n, r11_icm_bad_s4, r11_icm_bad_s5,
                (unsigned long long)r11_mfb_uc_vt0,
                (unsigned long long)r11_bad_q0,
                r11_surf_calls, r11_surf_errs);
            } else {
              snprintf(x1,sizeof(x1),"CA 231=%u/%u 331=%u/%u(%x) o=%u %.44s",
                &r11_sb_cas_tx?r11_sb_cas_tx:0u, &r11_bb_cas_rx?r11_bb_cas_rx:0u,
                &r11_bb_cas_tx?r11_bb_cas_tx:0u, &r11_sb_cas_rx?r11_sb_cas_rx:0u,
                &r11_sb_cas_rc?r11_sb_cas_rc:0u,
                &r11_bb_open_n?r11_bb_open_n:0u,
                (&r11_bb_open_log && r11_bb_open_log[0])?r11_bb_open_log:"-");
              snprintf(x2,sizeof(x2),"MS=%u(%x) %.24s | %.42s",
                r11_ms_ex, r11_ms_st,
                (&r11_sb_svc && r11_sb_svc[0][0])?r11_sb_svc[0]:"-",
                r11_ms_crash[0]?r11_ms_crash:"-");
            }
          } else {
            snprintf(x1,sizeof(x1),"SB %u/%u m=%u/%u | LSD %u/%u ex=%u brx=%u",
              &r11_sb_msg_tx?r11_sb_msg_tx:0u, &r11_sb_msg_rx?r11_sb_msg_rx:0u,
              &r11_sb_main_tx?r11_sb_main_tx:0u, &r11_sb_main_rx?r11_sb_main_rx:0u,
              &r11_lsd_tx?r11_lsd_tx:0u, &r11_lsd_rx?r11_lsd_rx:0u,
              r11_ui_ca_ex, &r11_bb_ca_rx?r11_bb_ca_rx:0u);
            snprintf(x2,sizeof(x2),"LSD op=%u %.70s",
              &r11_lsd_opens?r11_lsd_opens:0u,
              (&r11_lsd_path && r11_lsd_path[0])?r11_lsd_path:
              ((&r11_lsd_svc && r11_lsd_svc[0][0])?r11_lsd_svc[0]:"-"));
          }
          line(36,x1,r11_sb_crash[0]?0xffffff00:0xff00ff88);
          line(37,x2,r11_sb_crash[0]?0xffffff00:0xff00ff88);
        } else {
      unsigned nxf = xpc_fail_count;
      if(nxf) {
        int bb_i = -1;
        for(unsigned i=0;i<nxf && i<BpXpcFails;++i)
          if(strnstr(xpc_fails[i].label,"backboard",64)) { bb_i=(int)i; break; }
        if(bb_i>=0) {
          snprintf(x1,sizeof(x1),"XPC-BB n=%u st=%x %.55s",
            xpc_fails[bb_i].count,(unsigned)xpc_fails[bb_i].status,
            r11_xpc_bb_regs[0]?r11_xpc_bb_regs:"-");
        } else {
          snprintf(x1,sizeof(x1),"XPC0 %.26s(%u:%x) | %.26s(%u:%x)",
            xpc_fails[0].label,xpc_fails[0].count,(unsigned)xpc_fails[0].status,
            nxf>1?xpc_fails[1].label:"-",nxf>1?xpc_fails[1].count:0u,nxf>1?(unsigned)xpc_fails[1].status:0u);
        }
        if(&r11_spawn_eacces && r11_spawn_eacces[0]) {
          snprintf(x2,sizeof(x2),"SPAWN13 %.70s",r11_spawn_eacces);
        } else {
          snprintf(x2,sizeof(x2),"XPC2 %.26s(%u:%x) | %.26s(%u:%x)",
            nxf>2?xpc_fails[2].label:"-",nxf>2?xpc_fails[2].count:0u,nxf>2?(unsigned)xpc_fails[2].status:0u,
            nxf>3?xpc_fails[3].label:"-",nxf>3?xpc_fails[3].count:0u,nxf>3?(unsigned)xpc_fails[3].status:0u);
        }
        line(36,x1,0xff00ffff);
        line(37,x2,0xff00ffff);
      }
      }
      }
    }
  }
  if(0 && &native_ufs_verify_ticks && &native_ufs_read_ticks) {
    uint64_t freq;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(freq));if(!freq)freq=1;
    uint64_t vt=__atomic_load_n(&native_ufs_verify_ticks,__ATOMIC_RELAXED),rt=__atomic_load_n(&native_ufs_read_ticks,__ATOMIC_RELAXED);
    uint64_t blocks=__atomic_load_n(&native_ufs_verified_blocks,__ATOMIC_RELAXED);
    snprintf(b,sizeof(b),"UFS TIME verify=%llu ms read=%llu ms verified=%llu blocks (%llu MiB) requests=%llu",
      vt*1000/freq,rt*1000/freq,blocks,blocks*4096>>20,__atomic_load_n(&native_ufs_block_reads,__ATOMIC_RELAXED));
    line(46,b,0xffffaa00);
  }
  snprintf(b,sizeof(b),"MEM totalMiB=%llu free4K=%u active=%u inactive=%u wired=%u speculative=%u",
    max_mem>>20,vm_page_free_count,vm_page_active_count,vm_page_inactive_count,
    vm_page_wire_count,vm_page_speculative_count);line(35,b,0xffffff00);
  if(0 && &native_ram_block_sparse){
    snprintf(b,sizeof(b),"RAMDISK sparse=%u capacityMiB=%llu residentKiB=%llu; free min/reserved/target=%u/%u/%u",
      native_ram_block_sparse,native_ram_block_bytes>>20,native_ram_block_resident_bytes>>10,
      vm_page_free_min,vm_page_free_reserved,vm_page_free_target);line(36,b,0xffffff00);
  }
  if (visible->frozen) {
    // Capture without touching the controller, including when an interrupted
    // transfer owns its DMA buffer. Keep cached vs live evidence distinct.
    char cached[2500]; native_ufs_progress_text(cached,sizeof(cached));
    unsigned row=31, col=0;
    for(unsigned i=0;cached[i] && row<48;++i) {
      if(cached[i]=='\n' || col==BP_COLS-1) {
        b[col]=0;line(row++,b,0xffaaaaaa);col=0;
        if(cached[i]=='\n') continue;
      }
      b[col++]=cached[i];
    }
    if(col && row<48) { b[col]=0;line(row,b,0xffaaaaaa); }
  }
  __asm__ volatile("dsb sy" ::: "memory");
  last_draw=now;
}

// A framebuffer write must never delay timer acknowledgement. The monitor
// renders a bounded snapshot without holding the recorder lock across pixels.
static void refresh(unsigned now) {
  if (__atomic_exchange_n(&render_busy,1,__ATOMIC_ACQUIRE)) return;
  // The USB console poller runs off this refresh: it is the one kernel path that keeps being
  // scheduled even when a freshly started thread never gets a turn.
  {
    extern void sirius_usb_poll(void);
    sirius_usb_poll();
  }
  if (resume_after && boot_progress_display_owned && !display.bound && display.frame &&
      now >= __atomic_load_n(&last_scanout_at,__ATOMIC_RELAXED)+resume_after) {
    display.bound=1;
    memset(display.previous,0xff,sizeof(display.previous));
    for(unsigned i=0;i<48;++i) display.previous[i][BP_COLS-1]=0;
    bp_clear(&display);
  }
  if (take()) {
    render_snapshot=state;
    release();
    // Rows redraw only their changed cells, so anything else painted over the page (the kernel's early stage bars) would stay;
    // every 15 s each row is repainted whole (a colour reset forces it).
    static unsigned repainted_at;
    if (now-repainted_at>=15) {
      for(unsigned i=0;i<48;++i) display.colors[i][0]=0;
      repainted_at=now;
    }
    draw(now);
  }
  __atomic_store_n(&render_busy,0,__ATOMIC_RELEASE);
}

// Draw one frame from a context that does not own the monitor timer. The panic screen calls this
// before it clears the lower screen, so the TOPO/PROBE rows carry the state at panic time even
// though the monitor thread is asleep on the (ArmCpu-owned) timer interrupt.
void boot_progress_refresh_now(void) {
  if (enabled) refresh(seconds());
}

// Same goal as refresh_now(), but for the recording paths themselves: the caller has just stored a
// stage (or a console line) and the frame must show it even if the monitor never gets its timer
// again. Throttled to 50 ms so a burst of stages cannot stall the boot thread, and every lock here is
// try-locked or owned by this thread, so it can never deadlock against the monitor.
// boot-progress-sync=2 removes the throttle: a burst then paints every record, which is the only way
// to be certain the frame on screen is the literal last stage rather than one from 50 ms earlier.
static void sync_paint(void) {
  if (!sync_draw || !display.bound) return;
  if (sync_draw < 2) {
    uint64_t now = ticks();
    if (sync_last_tick && boot_progress_frequency &&
        now - sync_last_tick < boot_progress_frequency / 20) return;
    sync_last_tick = now;
  }
  if (__atomic_exchange_n(&render_busy,1,__ATOMIC_ACQUIRE)) return;
  if (take()) {
    render_snapshot=state;
    release();
    draw(seconds());
  }
  __atomic_store_n(&render_busy,0,__ATOMIC_RELEASE);
}

int boot_progress_active(void) { return enabled != 0; }
int boot_progress_pulse_anchor(uintptr_t base,uint64_t bytes,unsigned w,unsigned h,unsigned rb) {
  int accepted=enabled && bp_pulse_register(&pulse,base,bytes,w,h,rb);
  if(accepted)bp_panic_bind(&boot_progress_panic_vinfo,base,w,h,rb);
  return accepted;
}
// Called before a validated scanout copy, in thread context. A busy writer
// must finish before the display is released. Recording remains active so
// console fallback cannot start drawing over the system frame.
int boot_progress_prepare_scanout(void) {
  if (!enabled) return 1;
  __atomic_store_n(&display.yield_requested,1,__ATOMIC_RELEASE);
  if (__atomic_exchange_n(&render_busy,1,__ATOMIC_ACQUIRE)) return 0;
  if(!bp_pulse_enter(&pulse)) {
    __atomic_store_n(&render_busy,0,__ATOMIC_RELEASE);return 0;
  }
  __atomic_store_n(&display.yield_requested,0,__ATOMIC_RELEASE);
  if (!boot_progress_display_owned) {
    line(0,"DISPLAY HANDOFF: CPU scanout copy pending; diagnostic renderer yielding",0xffffff00);
    __asm__ volatile("dsb sy" ::: "memory");
  }
  boot_progress_display_owned=1;
  __atomic_store_n(&last_scanout_at,seconds(),__ATOMIC_RELAXED);
  display.bound=0;
  bp_pulse_close(&pulse);
  bp_pulse_leave(&pulse);
  __atomic_store_n(&render_busy,0,__ATOMIC_RELEASE);
  return 1;
}
void boot_progress_cancel_scanout(void) {
  __atomic_store_n(&display.yield_requested,0,__ATOMIC_RELEASE);
}
void boot_progress_init(void) {
  unsigned opt=0;
  if (!PE_parse_boot_argn("boot-progress",&opt,sizeof(opt)) || (opt != 1 && opt != 2)) return;
  __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(boot_progress_frequency));
  if (!boot_progress_frequency) return;
  boot_progress_epoch=ticks(); state.limit=120; state.stall=30;
  state.continuous=opt==2; enabled=opt;
  PE_parse_boot_argn("boot-progress-sync",&sync_draw,sizeof(sync_draw));
  PE_parse_boot_argn("sheng-build-tag",build_tag,sizeof(build_tag));build_tag[sizeof(build_tag)-1]=0;
  {
    unsigned v = 0;
    if (PE_parse_boot_argn("r11-panel-minimal", &v, sizeof(v))) panel_minimal = v != 0;
  }
  if (PE_parse_boot_argn("boot-diag-resume",&resume_after,sizeof(resume_after)) && (resume_after<5 || resume_after>3600)) resume_after=0;
  boot_progress_stage("PE initialized; early native mappings");
  /*
   * Mi 6X (UniXNU-wayne) publishes its eMMC storage device here, in the platform hook
   * that runs before Mach IPC: package/ShengPlatformPower.cpp's sheng_pmgr_run() does
   * "wayne_emmc_run(); wayne_block_run();" as its first two statements, and the block
   * driver records that the storage class registration is only legal in this phase --
   * later it hangs inside the device's base constructor chain. Gate it so a bad early
   * probe cannot cost the boot its panel: r11-early-emmc=1.
   */
  {
    extern int qcom_emmc_early_probe(void) __attribute__((weak_import));
    extern int r11_block_publish(void) __attribute__((weak_import));
    extern int PE_parse_boot_argn(const char *, void *, int);
    int early = 0;

    if (PE_parse_boot_argn("r11-early-emmc", &early, sizeof(early)) && early &&
        qcom_emmc_early_probe && r11_block_publish) {
      boot_progress_stage("r11: early eMMC probe");
      (void)qcom_emmc_early_probe();
      boot_progress_stage("r11: early storage publish");
      (void)r11_block_publish();
      boot_progress_stage("r11: early storage publish returned");
    }
  }
}
void boot_progress_bind(uintptr_t base,unsigned w,unsigned h,unsigned rb,unsigned depth) {
  if (!enabled || !take()) return;
  ++bind_count;bind_base=base;bind_depth=depth;bind_result=1;
  if (boot_progress_display_owned) { bind_result=2;release(); return; }
  display.bound=0;
  // The caller passes vinfo only AFTER XNU established its own mapping.
  if (base >= 0xffff000000000000ULL && depth == 32 && w >= 720 && w <= 4096 &&
      h >= 560 && h <= 4096 && rb >= w*4 && rb <= 65536 &&
      base <= UINTPTR_MAX-(uint64_t)h*rb) {
    display.frame=base;display.width=w;display.height=h;display.stride=rb;
    // Readable at arm's length on a 1080-wide phone panel: one pixel per font pixel is unreadable
    // there, and two still leaves 90 columns.
    display.scale=w>=2160 && h>=1400?3:(w>=1000?2:1);
    memset(display.previous,0xff,sizeof(display.previous));
    // Terminate the sentinels before strcmp.
    for(unsigned i=0;i<48;++i) display.previous[i][BP_COLS-1]=0;
    display.bound=1;
    bind_result=0;
    if(!__atomic_load_n(&pulse.ready,__ATOMIC_ACQUIRE))
      bp_panic_bind(&boot_progress_panic_vinfo,base,w,h,rb);
    bp_clear(&display);
    draw(seconds());
  }
  release();
}
void boot_progress_putc(char c) {
  // The kernel console sends every character here while this panel is active (serial_console.c
  // returns before its own mirror hook), so the USB console mirror is fed from this path too.
  {
    extern void sirius_usb_log_char(char);
    extern void r11_usb_console_putc(int) __attribute__((weak_import));
    sirius_usb_log_char(c);
    if (r11_usb_console_putc) r11_usb_console_putc((unsigned char)c);
  }
  if (!enabled || !take()) return;
  bp_char(&state,c);
  unsigned now=seconds();
  if (!started && !state.frozen && c=='\n' && now!=last_draw) draw(now);
  release();
  if (c=='\n') sync_paint();
}
void boot_progress_stage(const char *text) {
  if (!enabled || !take()) return;
  // PSTATE of the thread that produced the last stage change. Every stage after
  // kernel_bootstrap comes from the boot thread, so this is the only way to see
  // whether bsd_init() is running with IRQs masked -- which looks exactly like a
  // dead GIC on the panel (timer asserted, IRQ=0) but needs a different fix.
  { uint64_t daif; __asm__ volatile("mrs %0,daif" : "=r"(daif));
    __atomic_store_n(&bp_stage_daif,daif,__ATOMIC_RELAXED); }
  unsigned now=seconds();
  char stamped[BP_COLS], name[32]={0};
  if (started && !ml_at_interrupt_context()) {
    proc_selfname(name,sizeof(name));
    snprintf(stamped,sizeof(stamped),"pid=%d %.31s %.70s",proc_selfpid(),name,text);
    text=stamped;
  }
  bp_stage(&state,text,now);
  if (!started && !state.frozen) draw(now);
  release();
  sync_paint();
}
void boot_progress_process_stage(int pid,const char *name,const char *text) {
  if(!enabled)return;
  if(pid==1 && !ml_at_interrupt_context()) {
    while(!take()) __asm__ volatile("yield");
  } else if(!take()) {
    return;
  }
  char stamped[BP_COLS];unsigned now=seconds();
  if(!strncmp(text,"exec process signature",22)) {
    census_note(name,0);
    if(name && !strncmp(name,"backboard",9)) { extern volatile uint32_t r11_ui_bb_exec; r11_ui_bb_exec++; }
  }
  snprintf(stamped,sizeof(stamped),"target pid=%d %.24s %.70s",pid,name,text);
  bp_stage(&state,stamped,now);
  if((!started || pid==1) && !state.frozen)draw(now);
  release();
  sync_paint();
}
volatile uint32_t r11_ui_bb_ex, r11_ui_bb_st, r11_ui_bb_ns, r11_ui_bb_exec;
volatile uint32_t r11_ui_sb_ex, r11_ui_sb_st, r11_ui_sb_ns;
volatile uint64_t r11_ui_sb_code;
volatile uint32_t r11_ui_ca_ex, r11_ui_ca_st;
volatile uint32_t r11_tcc_ex, r11_tcc_st;
volatile uint32_t r11_ms_ex, r11_ms_st;
char r11_ms_crash[320];
char r11_sb_crash[320];
char r11_sb_reason[200];
char r11_bb_crash[320];
char r11_bb_reason[200];
char r11_lsd_crash[320];
char r11_lsd_reason[200];
char r11_pref_crash[320];
char r11_pref_reason[200];
void boot_progress_exit(int pid,const char *name,int status,unsigned ns,uint64_t code) {
  if(!enabled)return;
  if(name) {
    if(!strncmp(name,"backboard",9)) {
      r11_ui_bb_ex++; r11_ui_bb_st=(uint32_t)status; r11_ui_bb_ns=ns;
      unsigned sig=(unsigned)status&127;
      if(sig && boot_progress_exit_fault && !r11_bb_crash[0])
        boot_progress_exit_fault(pid,sig,r11_bb_crash,sizeof(r11_bb_crash));
      if(sig==6 && boot_progress_exit_reason && !r11_bb_reason[0]) {
        if(&boot_progress_throw_text) boot_progress_throw_text[0]=0;
        boot_progress_exit_reason(pid,sig,r11_bb_reason,sizeof(r11_bb_reason));
        if(&boot_progress_throw_text && boot_progress_throw_text[0])
          strlcpy(r11_bb_reason,boot_progress_throw_text,sizeof(r11_bb_reason));
      }
    }
    else if(!strncmp(name,"SpringBoar",10)) {
      r11_ui_sb_ex++; r11_ui_sb_st=(uint32_t)status; r11_ui_sb_ns=ns; r11_ui_sb_code=code;
      unsigned sig=(unsigned)status&127;
      if(sig && boot_progress_exit_fault && !r11_sb_crash[0])
        boot_progress_exit_fault(pid,sig,r11_sb_crash,sizeof(r11_sb_crash));
      if((sig==5 || sig==6) && boot_progress_exit_reason && !r11_sb_reason[0]) {
        if(&boot_progress_throw_text) boot_progress_throw_text[0]=0;
        boot_progress_exit_reason(pid,sig,r11_sb_reason,sizeof(r11_sb_reason));
        if(&boot_progress_throw_text && boot_progress_throw_text[0])
          strlcpy(r11_sb_reason,boot_progress_throw_text,sizeof(r11_sb_reason));
      }
    }
    else if(!strcmp(name,"lsd")) {
      extern void boot_progress_capture_bt(char *, unsigned long) __attribute__((weak_import));
      r11_ui_ca_ex++; r11_ui_ca_st=(uint32_t)status;
      unsigned sig=(unsigned)status&127;
      if(sig && pid==proc_selfpid() && boot_progress_capture_bt && !r11_lsd_crash[0])
        boot_progress_capture_bt(r11_lsd_crash,sizeof(r11_lsd_crash));
    }
    else if(!strcmp(name,"tccd")) {
      r11_tcc_ex++; r11_tcc_st=(uint32_t)status;
    }
    else if(!strncmp(name,"mediaserverd",12)) {
      r11_ms_ex++; r11_ms_st=(uint32_t)status;
      unsigned sig=(unsigned)status&127;
      if(sig && boot_progress_exit_fault && !r11_ms_crash[0])
        boot_progress_exit_fault(pid,sig,r11_ms_crash,sizeof(r11_ms_crash));
    }
    else if(!strncmp(name,"Preferences",11)) {
      /* 独立留存 Settings(Preferences) 崩溃栈与异常文本，避免被后台 dmd/watchdogd 循环崩溃冲掉 */
      unsigned sig=(unsigned)status&127;
      if(sig && boot_progress_exit_fault && !r11_pref_crash[0])
        boot_progress_exit_fault(pid,sig,r11_pref_crash,sizeof(r11_pref_crash));
      if((sig==5 || sig==6) && boot_progress_exit_reason && !r11_pref_reason[0]) {
        if(&boot_progress_throw_text) boot_progress_throw_text[0]=0;
        boot_progress_exit_reason(pid,sig,r11_pref_reason,sizeof(r11_pref_reason));
        if(&boot_progress_throw_text && boot_progress_throw_text[0])
          strlcpy(r11_pref_reason,boot_progress_throw_text,sizeof(r11_pref_reason));
      }
    }
  }
  census_note(name,1);
  if(name && !strcmp(name,"xpcproxy") && pid==proc_selfpid())xpc_fail_note(status,ns,code);
  if(__atomic_exchange_n(&exit_lock,1,__ATOMIC_ACQUIRE)) {
    __atomic_fetch_add(&exit_dropped,1,__ATOMIC_RELAXED);return;
  }
  bp_exit_add(&exit_records,pid,name,status,ns,code);
  unsigned signal=(unsigned)status&127;
  if(signal>=3 && signal<=12 && signal!=9 && boot_progress_exit_fault)
    boot_progress_exit_fault(pid,signal,exit_records.crash[(exit_records.crashes-1)%3],400);
  if(signal==6 && boot_progress_exit_reason) {
    if(&boot_progress_throw_text)boot_progress_throw_text[0]=0;
    boot_progress_exit_reason(pid,signal,exit_records.reason,sizeof(exit_records.reason));
    if(&boot_progress_throw_text && boot_progress_throw_text[0])strlcpy(exit_records.thrown,boot_progress_throw_text,sizeof(exit_records.thrown));
  }
  __atomic_store_n(&exit_lock,0,__ATOMIC_RELEASE);
  if(pid==1 && !state.frozen && !ml_at_interrupt_context()) {
    while(!take()) __asm__ volatile("yield");
    draw(seconds());
    release();
  }
}
// The log's [spawn] section (BootLog.c): the throw site of the last uncaught exception, then the census as name starts/exits@second of the first
// start, three to a row.
size_t boot_progress_spawn_rows(char *out,size_t cap) {
  size_t at=0;
#define SP_ROW(...) do{int w=snprintf(out+at,cap>at?cap-at:0,__VA_ARGS__);if(w>0)at+=(size_t)w;if(at>=cap)at=cap?cap-1:0;}while(0)
  if(cap<256)return 0;
  if(!__atomic_exchange_n(&exit_lock,1,__ATOMIC_ACQUIRE)) {
    SP_ROW("BB_STAT exec=%u ex=%u st=%x ns=%u | SB ex=%u st=%x ns=%u code=%llx | MS ex=%u st=%x\n",
           r11_ui_bb_exec,r11_ui_bb_ex,r11_ui_bb_st,r11_ui_bb_ns,
           r11_ui_sb_ex,r11_ui_sb_st,r11_ui_sb_ns,(unsigned long long)r11_ui_sb_code,
           r11_ms_ex,r11_ms_st);
    {
      extern volatile uint32_t r11_align_cnt __attribute__((weak_import));
      extern volatile uint64_t r11_align_far __attribute__((weak_import));
      extern volatile uint64_t r11_align_par __attribute__((weak_import));
      extern volatile uint32_t r11_align_insn __attribute__((weak_import));
      extern volatile uint32_t r11_align_esr __attribute__((weak_import));
      extern volatile uint32_t r11_dczva_emul_cnt __attribute__((weak_import));
      if(&r11_align_cnt && r11_align_cnt)
        SP_ROW("ALIGN cnt=%u dczva=%u far=%llx par=%llx insn=%08x esr=%08x\n",
               r11_align_cnt,(&r11_dczva_emul_cnt?r11_dczva_emul_cnt:0u),
               (unsigned long long)(&r11_align_far?r11_align_far:0ULL),
               (unsigned long long)(&r11_align_par?r11_align_par:0ULL),
               (&r11_align_insn?r11_align_insn:0u),
               (&r11_align_esr?r11_align_esr:0u));
    }
    if(r11_bb_crash[0])SP_ROW("BB_CRASH %.319s\n",r11_bb_crash);
    if(r11_bb_reason[0])SP_ROW("BB_REASON %.199s\n",r11_bb_reason);
    if(r11_sb_crash[0])SP_ROW("SB_CRASH %.319s\n",r11_sb_crash);
    if(r11_sb_reason[0])SP_ROW("SB_REASON %.199s\n",r11_sb_reason);
    if(r11_ms_crash[0])SP_ROW("MS_CRASH %.319s\n",r11_ms_crash);
    if(r11_lsd_crash[0])SP_ROW("LSD_CRASH %.319s\n",r11_lsd_crash);
    if(r11_pref_crash[0])SP_ROW("PREF_CRASH %.319s\n",r11_pref_crash);
    if(r11_pref_reason[0])SP_ROW("PREF_REASON %.199s\n",r11_pref_reason);
    if(exit_records.thrown[0])SP_ROW("THROW %.330s\n",exit_records.thrown);
    // The latest abort's reason text from the dying process's heap (the uncaught-exception line), which only the banner showed before.
    if(exit_records.reason[0])SP_ROW("REASON %.330s\n",exit_records.reason);
    // The crash records (fault registers, shared-cache slide, image base and backtrace of the signalled process), newest first: the log has no
    // other place for them while the banner is off, and the slide is what turns the THROW addresses into symbols.
    for(unsigned i=0;i<3 && i<exit_records.crashes;++i)SP_ROW("CRASH %.400s\n",exit_records.crash[(exit_records.crashes-1-i)%3]);
    __atomic_store_n(&exit_lock,0,__ATOMIC_RELEASE);
  }
  if(!__atomic_exchange_n(&xpc_fail_lock,1,__ATOMIC_ACQUIRE)) {
    if(xpc_fail_count)SP_ROW("xpcproxy exits: labels=%u dropped=%u\n",xpc_fail_count,xpc_fail_dropped);
    for(unsigned i=0;i<xpc_fail_count;++i)
      SP_ROW("XPC %.63s n=%u st=%x ns=%u code=%llx\n",xpc_fails[i].label,xpc_fails[i].count,(unsigned)xpc_fails[i].status,xpc_fails[i].ns,
             (unsigned long long)xpc_fails[i].code);
    __atomic_store_n(&xpc_fail_lock,0,__ATOMIC_RELEASE);
  }
  if(!__atomic_exchange_n(&census_lock,1,__ATOMIC_ACQUIRE)) {
    SP_ROW("names=%u dropped=%u\n",census_count,census_dropped);
    for(unsigned i=0;i<census_count;i+=3) {
      for(unsigned j=i;j<i+3 && j<census_count;++j)SP_ROW("%s%.23s %u/%u@%u",j==i?"":"  ",census[j].name,census[j].started,census[j].exited,census[j].first);
      SP_ROW("\n");
    }
    __atomic_store_n(&census_lock,0,__ATOMIC_RELEASE);
  }
#undef SP_ROW
  return at;
}
// Sampling profile (int-146): every interrupt that lands in a process records that process's interrupted PC, user (EL0) or kernel, in a
// ring of the last 64K samples; boot_progress_profile_rows ranks them per process for the UFS log. One packed word per sample:
// pid << 48 | kernel << 47 | pc & (2^47 - 1) (a kernel PC is rebuilt by setting the top 17 bits).
enum {BpProfSamples = 65536};
static uint64_t bp_prof[BpProfSamples];
static uint32_t bp_prof_head;
// Kernel samples also keep the interrupted frame chain (int-147): int-146's hottest kernel PC was the instruction after DAIFClr in
// ml_set_interrupts_enabled, i.e. timer interrupts held pending by an interrupts-masked section, which only its callers can name.
// Per sample: pc and three return addresses, each as its low 32 bits (kernel text lies in one 4 GiB window); 0 = frame not inside the
// interrupted thread's kernel stack.
enum {BpKernSamples = 32768};
static uint32_t bp_kern[BpKernSamples][4];
static uint32_t bp_kern_head;
static void bp_kernel_chain(uint64_t pc) {
  uint32_t *e=bp_kern[__atomic_fetch_add(&bp_kern_head,1,__ATOMIC_RELAXED)%BpKernSamples];
  e[0]=(uint32_t)pc;e[1]=e[2]=e[3]=0;
  const arm_saved_state_t *s=getCpuDatap()->cpu_int_state;thread_t thread=current_thread();
  if(!s || !thread || !thread->kernel_stack)return;
  const uint64_t low=(uint64_t)thread->kernel_stack,high=low+(uint64_t)kernel_stack_size;
  uint64_t fp=(uint64_t)get_saved_state_fp(s);
  for(unsigned i=1;i<4 && fp>=low && fp+16<=high && !(fp&15);++i) {
    const uint64_t *frame=(const uint64_t *)fp;e[i]=(uint32_t)frame[1];
    const uint64_t next=frame[0];if(next<=fp)break;fp=next;
  }
}
// Per CPU, the last interrupted context of every timer/IRQ entry (any pid, kernel_task included): pc, psr, mach_absolute_time, pid and
// the first two return addresses of a kernel stack. fajita's watchdog bark handler prints them from a live CPU when another froze.
struct bp_cpu_last { uint64_t pc, psr, when, lr[2]; int pid; };
static struct bp_cpu_last bp_cpu_last[8][4];
static uint32_t bp_cpu_last_head[8];
extern int cpu_number(void);
static void bp_cpu_record(uint64_t pc,uint64_t psr) {
  const int cpu=cpu_number()&7;
  struct bp_cpu_last *e=&bp_cpu_last[cpu][bp_cpu_last_head[cpu]++&3];
  e->pc=pc;e->psr=psr;e->when=mach_absolute_time();e->lr[0]=e->lr[1]=0;
  e->pid=started && nprocs>0 ? proc_selfpid() : -1;
  const arm_saved_state_t *s=getCpuDatap()->cpu_int_state;thread_t thread=current_thread();
  if((psr&0x1f)==0 || !s || !thread || !thread->kernel_stack)return;
  const uint64_t low=(uint64_t)thread->kernel_stack,high=low+(uint64_t)kernel_stack_size;
  uint64_t fp=(uint64_t)get_saved_state_fp(s);
  for(unsigned i=0;i<2 && fp>=low && fp+16<=high && !(fp&15);++i){const uint64_t *f=(const uint64_t *)fp;e->lr[i]=f[1];if(f[0]<=fp)break;fp=f[0];}
}
size_t boot_progress_cpu_tail(int cpu,char *out,size_t cap) {
  size_t at=0;if(!cap)return 0;out[0]=0;cpu&=7;
  const uint32_t head=bp_cpu_last_head[cpu];
  for(unsigned k=0;k<4 && k<head;k++){
    const struct bp_cpu_last *e=&bp_cpu_last[cpu][(head-1-k)&3];
    int w=snprintf(out+at,cap-at,"%s%c%llx<%llx<%llx p%d t%llx",k?" ":"",(e->psr&0x1f)?'k':'u',(unsigned long long)e->pc,
                   (unsigned long long)e->lr[0],(unsigned long long)e->lr[1],e->pid,(unsigned long long)e->when);
    if(w<0)break;at+=(size_t)w;if(at>=cap){at=cap-1;break;}
  }
  return at;
}
void boot_progress_irq(uint64_t pc,uint64_t psr,uint64_t sp) {
  // Painted before anything else in this function, and before the `enabled`
  // test: the panel's own counters are only updated when it repaints, so a photo
  // taken after a hang shows IRQ=0 either way. This square is the only thing that
  // separates "no interrupt" from "interrupt arrived and the body never returned".
  {
    static unsigned entrySeq = 0;
    entrySeq = entrySeq + 1;
    if(entrySeq <= 8u) boot_progress_irq_entry_blip(entrySeq);
  }
  // Independent of the recorder lock (the square above is the only pixel store).
  if(enabled) {
    __atomic_fetch_add(&irq_entries,1,__ATOMIC_RELAXED);
    __atomic_store_n(&irq_entry_pc,pc,__ATOMIC_RELAXED);
    bp_cpu_record(pc,psr);
    if(started && nprocs>0) {
      const int pid=proc_selfpid();
      if(pid>0) {
        const uint64_t kernel=(psr&0x1f)!=0;
        const uint32_t at=__atomic_fetch_add(&bp_prof_head,1,__ATOMIC_RELAXED);
        bp_prof[at%BpProfSamples]=((uint64_t)(pid&0xffff)<<48)|(kernel<<47)|(pc&((1ull<<47)-1));
        if(kernel)bp_kernel_chain(pc);
      }
    }
  }
  if (!enabled || state.frozen || !take()) return;
  ++irq_count;last_pc=pc;last_psr=psr;last_sp=sp;boot_progress_last_pc=pc;
  unsigned now=seconds();
  if(now!=sample_second) {
    struct pc_sample *sample=&samples[sample_count++%8];
    sample->pc=pc;sample->psr=psr;sample->second=now;sample->pid=0;sample->name[0]=0;
    if(started && nprocs>0){
      sample->pid=proc_selfpid();
      if(sample->pid)proc_selfname(sample->name,sizeof(sample->name));
      else thread_get_thread_name(current_thread(),sample->name);
      sample->name[sizeof(sample->name)-1]=0;
    }
    sample_second=now;
  }
  release();
  boot_progress_poll();
}
void boot_progress_poll(void) {
  if (!enabled || state.frozen || !take()) return;
  unsigned now=seconds();
  unsigned offline=native_virtio_ready && !native_ufs_blocks_published;
  unsigned reason=bp_poll(&state,now,
    offline ? native_virtio_read_requests : __atomic_load_n(&native_ufs_block_reads,__ATOMIC_RELAXED),
    offline ? native_virtio_verified_blocks : __atomic_load_n(&native_ufs_verified_blocks,__ATOMIC_RELAXED),
    offline ? native_virtio_read_failures : __atomic_load_n(&native_ufs_block_failures,__ATOMIC_RELAXED));
  if (state.frozen) {
    // Do NOT take a live GIC sample here. This dump exists to hold the evidence
    // on screen, so it must not call anything that can stop the CPU: boot-irq7
    // (T=0x24) and boot-irq10 (T=0x26) both stopped inside the only two readers
    // of ICC_HPPIR0/1_EL1 -- the SGI self-probe and the snapshot. A 30 s idle
    // freeze that called the snapshot would hang before draw() and leave an
    // older frame on screen, which reads exactly like a kernel hang it is not.
    // The GIC row keeps whatever ArmCpu last stored; ArmCpu owns those registers.
    render_snapshot=state;draw(now);
  }
  boot_progress_reason=reason;
  if(state.frozen) {
    boot_progress_reason=reason;boot_progress_frozen=1;
    boot_progress_stop_checkpoint();
    // Intentionally retain the complete screen. No reset, storage writes,
    // unsafe MMIO snapshot, panic lock, or resubmission of in-flight I/O.
    __asm__ volatile("msr daifset,#15\n\tdsb sy" ::: "memory");
    for (;;) __asm__ volatile("wfe");
  }
  release();
}
static void pulse_monitor(void *arg, wait_result_t result) {
  (void)arg;(void)result;
  // No thread-name allocation or BSD dependency on this heartbeat path.
  __atomic_store_n(&pulse_worker_status,2,__ATOMIC_RELEASE);
  unsigned turns=0,last_bind=0,last_result=3,last_depth=0,seen_at=0;
  uint64_t last_monitor=~0ULL,last_base=0;
  for(;;) {
    unsigned now=seconds();uint64_t mon=__atomic_load_n(&thread_count,__ATOMIC_RELAXED);
    if(mon!=last_monitor){last_monitor=mon;seen_at=now;}
    if(take()) {
      last_bind=bind_count;last_result=bind_result;last_depth=bind_depth;last_base=bind_base;release();
    }
    if(bp_pulse_enter(&pulse)) {
      if(pulse.ready && !pulse.closed) {
        char text[BP_COLS];
        snprintf(text,sizeof(text),"P%u I%llu M%llu/%us B%u:%u d%u @%llx lock%u/%u PC%llx",
          ++turns,__atomic_load_n(&irq_entries,__ATOMIC_RELAXED),mon,now-seen_at,
          last_bind,last_result,last_depth,last_base,
          __atomic_load_n(&busy,__ATOMIC_RELAXED),__atomic_load_n(&render_busy,__ATOMIC_RELAXED),
          __atomic_load_n(&irq_entry_pc,__ATOMIC_RELAXED));
        bp_line(&pulse.screen,0,text,0xff00ff00);
      }
      bp_pulse_leave(&pulse);
    }
    assert_wait_timeout((event_t)&pulse_worker_status,THREAD_UNINT,1000,NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
  }
}
static void process_monitor(void *arg, wait_result_t result) {
  (void)arg;(void)result;
  unsigned named=0;
  __atomic_store_n(&process_worker_status,2,__ATOMIC_RELEASE);
  for (;;) {
    if(nprocs>0) {
      if(!named){thread_set_thread_name(current_thread(),"boot_process_probe");named=1;}
      boot_process_capture();
    }
    assert_wait_timeout((event_t)&process_worker_status,THREAD_UNINT,2000,NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
  }
}
// Visual touch check on the diagnostic page. The text renderer repaints whole rows up to column BP_COLS-1 about once a
// second, so anything drawn there is wiped again; the strip to the right of the text (x >= 120 columns) is never touched
// by it. A scaled copy of the panel (the 30480x20320 touch axes) is kept there: a frame, coloured corner markers inside
// it (top-left red, top-right green, bottom-left blue, bottom-right yellow, on the touch controller's own axes) and a
// persistent dot trail for every contact, so a photograph taken after the finger is gone still shows where it went.
static void touch_fill(unsigned x0,unsigned y0,unsigned x1,unsigned y1,uint32_t color) {
  if(!display.bound || !display.frame)return;
  if(x1>=display.width)x1=display.width-1;
  if(y1>=display.height)y1=display.height-1;
  for(unsigned y=y0;y<=y1;++y)
    for(unsigned x=x0;x<=x1;++x) {
      if(__atomic_load_n(&display.yield_requested,__ATOMIC_ACQUIRE))return;
      *(volatile uint32_t *)(display.frame+(uintptr_t)y*display.stride+x*4)=color;
    }
}
// Session status rows. The 47 text rows are full, so other kits publish short status strings into this array instead: slots 0-3
// belong to the keystore/Data work, slots 4-7 to the GPU work (docs/parallel-development.md). They are drawn right of the page text
// (47 columns, rows 13-20), 30 ms polling, only when the text changed; a redraw of the whole screen (diagnostic resume) repaints them.
char boot_progress_ext[8][48];
// Two wider GPU rows (GPU7, GPU8) for result lines that do not fit 47 columns; the live banner only.
char boot_progress_ext_wide[2][112];
// Data persistence counters (NativeRamBlock): ext slots 2-3 are formatted here from them. State: 0 off, 1 blank probe, 2 resumed,
// 3 fresh, 4 refused/failed, 5 degraded by an I/O error, 6 resumed read-only probe.
extern volatile uint32_t native_data_persist_state __attribute__((weak_import));
extern volatile uint32_t native_data_persist_header __attribute__((weak_import));
extern volatile uint32_t native_data_persist_gpt __attribute__((weak_import));
extern volatile uint32_t native_data_persist_gpt_after __attribute__((weak_import));
extern volatile uint64_t native_data_persist_pages __attribute__((weak_import));
extern volatile uint64_t native_data_persist_loaded __attribute__((weak_import));
extern volatile uint64_t native_data_persist_writes __attribute__((weak_import));
extern volatile uint64_t native_data_persist_syncs __attribute__((weak_import));
extern volatile uint64_t native_data_persist_errors __attribute__((weak_import));
extern volatile uint64_t native_data_persist_first_lba __attribute__((weak_import));
extern volatile uint64_t native_data_persist_present __attribute__((weak_import));
static void ext_data_rows(void) {
  if(!&native_data_persist_state || !native_data_persist_state)return;
  char a[48],b[48];
  snprintf(a,sizeof a,"DATA st=%u hdr=%u gpt=%x/%x lba=%llx",native_data_persist_state,native_data_persist_header,
    native_data_persist_gpt,native_data_persist_gpt_after,(unsigned long long)native_data_persist_first_lba);
  snprintf(b,sizeof b,"pres=%llu ld=%llu wr=%llu sy=%llu er=%llu",(unsigned long long)native_data_persist_present,
    (unsigned long long)native_data_persist_loaded,(unsigned long long)native_data_persist_writes,
    (unsigned long long)native_data_persist_syncs,(unsigned long long)native_data_persist_errors);
  for(unsigned i=0;i<47;++i){boot_progress_ext[2][i]=a[i]?a[i]:' ';boot_progress_ext[3][i]=b[i]?b[i]:' ';}
  boot_progress_ext[2][47]=boot_progress_ext[3][47]=0;
}
static char ext_drawn[8][48];
static unsigned ext_bound_seen;
static void ext_overlay_locked(void) {
  ext_data_rows();
  if(!display.bound){ext_bound_seen=0;return;}
  if(!ext_bound_seen){memset(ext_drawn,0,sizeof(ext_drawn));ext_bound_seen=1;}
  unsigned x0=BP_COLS*6*display.scale+8;
  if(display.width<x0+6*display.scale*8)return;
  unsigned cols=(display.width-x0-8)/(6*display.scale);if(cols>47)cols=47;
  for(unsigned slot=0;slot<8;++slot) {
    char text[48];
    for(unsigned i=0;i<47;++i)text[i]=boot_progress_ext[slot][i];text[47]=0;
    if(!strcmp(text,ext_drawn[slot]))continue;
    unsigned top=(13+slot)*14*display.scale;
    if(top+14*display.scale>=display.height)continue;
    uint32_t color=slot<4?0xff80ffff:0xffffa0ff;
    unsigned len=(unsigned)strlen(text);
    for(unsigned x=0;x<cols;++x) {
      unsigned c=x<len?(unsigned char)text[x]:' ';if(c<32||c>126)c='?';
      uint64_t glyph=font[c-32];
      for(unsigned y=0;y<14;++y) {
        unsigned bits=y<6?(unsigned)(glyph>>(32+y*5)):y<12?(unsigned)(glyph>>((y-6)*5)):0;
        for(unsigned dx=0;dx<6;++dx)
          for(unsigned sy=0;sy<display.scale;++sy)
            for(unsigned sx=0;sx<display.scale;++sx) {
              if(__atomic_load_n(&display.yield_requested,__ATOMIC_ACQUIRE))return;
              *(volatile uint32_t *)(display.frame+(uintptr_t)(top+y*display.scale+sy)*display.stride+(x0+(x*6+dx)*display.scale+sx)*4)=
                dx<5&&((bits>>dx)&1)?color:0;
            }
      }
    }
    memcpy(ext_drawn[slot],text,sizeof(text));
  }
}
// Crash banner: the last non-zero process exits and signal crashes (name, exit-reason namespace, subcode, and for signals the
// fault PC/LR/ESR/FAR) drawn at the bottom of the screen once the OS owns the display, repainted every second, so a restart of
// SpringBoard or backboardd leaves its cause readable on the live screen without waiting for the diagnostic page.
static void px_text(unsigned x0,unsigned top,const char *text,unsigned cols,uint32_t color,uint32_t background) {
  unsigned len=(unsigned)strlen(text);
  for(unsigned x=0;x<cols;++x) {
    unsigned c=x<len?(unsigned char)text[x]:' ';if(c<32||c>126)c='?';
    uint64_t glyph=font[c-32];
    for(unsigned y=0;y<14;++y) {
      unsigned bits=y<6?(unsigned)(glyph>>(32+y*5)):y<12?(unsigned)(glyph>>((y-6)*5)):0;
      for(unsigned dx=0;dx<6;++dx)
        for(unsigned sy=0;sy<display.scale;++sy)
          for(unsigned sx=0;sx<display.scale;++sx)
            *(volatile uint32_t *)(display.frame+(uintptr_t)(top+y*display.scale+sy)*display.stride+(x0+(x*6+dx)*display.scale+sx)*4)=
              dx<5&&((bits>>dx)&1)?color:background;
    }
  }
}
// The same step number as the blocks below, but as literal hex: one block is
// about seven photo pixels wide on a 1080-wide panel and perspective across the
// frame is worth half a cell, so counting blocks genuinely cannot separate step
// 9 from step 10. Text cannot be miscounted. Same font, same no-lock rule, drawn
// just above the block strip where no page row reaches.
void boot_progress_step_text(unsigned step) {
  if(!display.bound || !display.frame || !display.stride || !display.scale) return;
  if(display.height < 160 || display.width < 160) return;
  const unsigned top = display.height - 46u - 14u * display.scale - 12u;
  static const char hex[]="0123456789abcdef";
  char b[8];
  b[0]='S'; b[1]='='; b[2]='0'; b[3]='x';
  b[4]=hex[(step>>4)&0xFu]; b[5]=hex[step&0xFu]; b[6]=0;
  px_text(16u, top, b, 6u, step>=0xE0u ? 0xffff3030u : 0xffffff40u, 0u);
}
// Sub-step inside ArmCpu::initCPU(), drawn next to the S= text on the same
// line. initCPU is where the first timer interrupt can land, so the interesting
// question is not "how far did start() get" but "which call inside initCPU
// never returned"; one extra two-digit number answers that from a photograph.
// Like the S= text this is a direct scanout write with no locks, so it survives
// whatever hangs next.
void boot_progress_substep_text(unsigned step) {
  if(!display.bound || !display.frame || !display.stride || !display.scale) return;
  if(display.height < 160 || display.width < 160) return;
  const unsigned top = display.height - 46u - 14u * display.scale - 12u;
  const unsigned x0 = 16u + 6u * 6u * display.scale + 12u;
  static const char hex[]="0123456789abcdef";
  char b[8];
  b[0]='T'; b[1]='='; b[2]='0'; b[3]='x';
  b[4]=hex[(step>>4)&0xFu]; b[5]=hex[step&0xFu]; b[6]=0;
  px_text(x0, top, b, 6u, 0xff40e0ffu, 0u);
}
extern volatile uint64_t native_legacy_copy_n __attribute__((weak_import));
extern volatile uint64_t native_gop_gpu_offers __attribute__((weak_import)),native_gop_gpu_completions __attribute__((weak_import)),
  native_gop_gpu_failures __attribute__((weak_import)),native_gop_gpu_abandoned __attribute__((weak_import));
extern volatile uint32_t native_legacy_gpu_fallbacks __attribute__((weak_import)),native_legacy_gpu_last_status __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_last __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_max __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_sum __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_bytes_last __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_bytes_sum __attribute__((weak_import));
extern char native_cpufreq_row[120] __attribute__((weak_import));
extern char native_wi_log[4][100] __attribute__((weak_import));
extern volatile unsigned native_wi_count __attribute__((weak_import));
extern volatile uint64_t armcpu_timer_interrupts __attribute__((weak_import));
extern volatile uint64_t native_adreno_cache_stats[5] __attribute__((weak_import));
extern volatile uint32_t native_adreno_coherence[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_wc_distrusted __attribute__((weak_import));
extern volatile uint32_t native_adreno_wc_audit[6] __attribute__((weak_import));
extern volatile uint64_t native_adreno_reassert_ticks __attribute__((weak_import));
extern volatile uint64_t native_adreno_audit_ticks __attribute__((weak_import));
extern volatile uint32_t native_adreno_audit_attr __attribute__((weak_import));
static uint64_t banner_cache_ticks,banner_cache_bytes,banner_submits;
extern volatile uint64_t armcpu_ipi_interrupts __attribute__((weak_import));
static volatile uint64_t sleep_n,sleep_over_sum,sleep_over_max,sleep_late50;
static uint64_t banner_sleep_n,banner_sleep_sum,banner_sleep_late,banner_tint,banner_ipi;
static unsigned banner_second,banner_top;
static uint64_t banner_copy_n,banner_signature,banner_ufs_v,banner_ufs_r,banner_ufs_n,banner_ufs_b;
static uint32_t banner_load[4];
static void crash_banner(unsigned now) {
  if(!boot_progress_display_owned || display.bound || !display.frame || !display.scale || now-banner_second<2)return;
  // Each repaint is about a million device stores. A swap overwrites the whole frame, so repaint only when a swap has happened
  // since the last paint or the crash records changed; an idle screen keeps the banner.
  uint64_t gpu_sig=0;
  for(unsigned i=4;i<8;++i)for(unsigned k=0;k<47;++k)gpu_sig=gpu_sig*131ULL+(unsigned char)boot_progress_ext[i][k];
  for(unsigned i=0;i<2;++i)for(unsigned k=0;k<111;++k)gpu_sig=gpu_sig*131ULL+(unsigned char)boot_progress_ext_wide[i][k];
  for(unsigned k=0;k<255;++k)gpu_sig=gpu_sig*131ULL+(unsigned char)boot_progress_panic_text[k];
  uint64_t swaps=(&native_legacy_swap_validation_calls?native_legacy_swap_validation_calls:0)*31ULL+(&native_gop_gpu_offers?native_gop_gpu_offers+native_gop_gpu_completions*3:0);
  uint64_t signature=(&native_legacy_copy_n?native_legacy_copy_n:0)*1000003ULL+swaps*1009ULL+(now/10)*977ULL+(&native_wi_count?native_wi_count:0)*7919ULL+exit_records.crashes*131ULL+exit_records.failed+gpu_sig*17ULL;
  if(signature==banner_signature)return;
  banner_signature=signature;banner_second=now;
  char rows[48][120];unsigned n=0;
  if(__atomic_exchange_n(&exit_lock,1,__ATOMIC_ACQUIRE))return;
  unsigned crashes=exit_records.crashes,failed=exit_records.failed;
  // The two latest crash records, each wrapped over up to four rows (header, then the frame-pointer backtrace); then the last exits.
  for(unsigned i=0;i<2 && i<crashes;++i) {
    const char *text=exit_records.crash[(crashes-1-i)%3];
    for(unsigned part=0;part<4 && text[part*108] && n<10;++part)
      snprintf(rows[n++],120,"%s%.108s",part?"      ":"CRASH ",text+part*108);
  }
  for(unsigned part=0;part<3 && exit_records.reason[part*108] && n<12;++part)
    snprintf(rows[n++],120,"%s%.108s",part?"       ":"REASON ",exit_records.reason+part*108);
  for(unsigned i=0;i<3 && i<failed;++i)snprintf(rows[n++],120,"EXIT  %.100s",exit_records.failures[(failed-1-i)%3]);
  __atomic_store_n(&exit_lock,0,__ATOMIC_RELEASE);
  // Presentation cost: swaps in the last second and the time of the pixel copy (last / mean / maximum, microseconds).
  if(&native_legacy_copy_n && native_legacy_copy_n) {
    uint64_t f=0,c=native_legacy_copy_n;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(f));if(!f)f=19200000;
    snprintf(rows[n++],120,"FB    swaps/s=%llu total=%llu copy_us last=%llu mean=%llu max=%llu stored_KiB last=%llu mean=%llu",(unsigned long long)(c-banner_copy_n),
      (unsigned long long)c,(unsigned long long)(native_legacy_copy_last*1000000/f),
      (unsigned long long)(native_legacy_copy_sum/c*1000000/f),(unsigned long long)(native_legacy_copy_max*1000000/f),
      (unsigned long long)(native_legacy_copy_bytes_last>>10),(unsigned long long)((native_legacy_copy_bytes_sum/c)>>10));
    banner_copy_n=c;
  }
  // The display path's counters (the GPU hand-off hides the CPU copy row): swaps the driver validated and how many it took, and the GPU
  // client's offers, completions, failures, abandoned frames, CPU fallbacks and the last fallback status.
  if(&native_legacy_swap_validation_calls && native_legacy_swap_validation_calls) {
    snprintf(rows[n++],120,"SWAP  c=%u ok=%u rej=%u r=%u %ux%u tf=%u/%x ret=%u",
      native_legacy_swap_validation_calls,&native_legacy_swap_accepted_count?native_legacy_swap_accepted_count:0,
      &native_legacy_swap_rejected_count?native_legacy_swap_rejected_count:0,
      &native_legacy_rej_reason?native_legacy_rej_reason:0,
      &native_legacy_rej_size?native_legacy_rej_size[0]:0,&native_legacy_rej_size?native_legacy_rej_size[1]:0,
      &native_legacy_transfer_calls?native_legacy_transfer_calls:0,
      &native_legacy_transfer_status?(unsigned)native_legacy_transfer_status&0xfffu:0u,
      &native_legacy_retirement_calls?native_legacy_retirement_calls:0);
    if(&native_legacy_swap_rejected_count && native_legacy_swap_rejected_count) {
      uint32_t fmt=&native_legacy_rej_surface?(uint32_t)native_legacy_rej_surface[2]:0u;
      unsigned f0=(fmt>>24)&255,f1=(fmt>>16)&255,f2=(fmt>>8)&255,f3=fmt&255;
      snprintf(rows[n++],120,"REJ   s=%llx/%llx cls=%.14s %llux%llu",
        (unsigned long long)(&native_legacy_rej_surfaces?native_legacy_rej_surfaces[0]:0),
        (unsigned long long)(&native_legacy_rej_surfaces?native_legacy_rej_surfaces[1]:0),
        (&native_legacy_rej_class && native_legacy_rej_class[0])?native_legacy_rej_class:"-",
        (unsigned long long)(&native_legacy_rej_surface?native_legacy_rej_surface[0]:0),
        (unsigned long long)(&native_legacy_rej_surface?native_legacy_rej_surface[1]:0));
      snprintf(rows[n++],120,"SF    fmt=%x(%c%c%c%c) p=%llu st=%llu al=%llu m=%llu",
        fmt,(f0>=32&&f0<127)?f0:'?',(f1>=32&&f1<127)?f1:'?',(f2>=32&&f2<127)?f2:'?',(f3>=32&&f3<127)?f3:'?',
        (unsigned long long)(&native_legacy_rej_surface?native_legacy_rej_surface[3]:0),
        (unsigned long long)(&native_legacy_rej_surface?native_legacy_rej_surface[4]:0),
        (unsigned long long)(&native_legacy_rej_surface?native_legacy_rej_surface[5]:0),
        (unsigned long long)(&native_legacy_rej_surface?native_legacy_rej_surface[6]:0));
    }
    if(&native_legacy_frame_count && native_legacy_frame_count) {
      unsigned fi=native_legacy_frame_count-1;if(fi>=32)fi=31;
      unsigned ci=native_legacy_frame_count-1;if(ci>=8)ci=7;
      snprintf(rows[n++],120,"COL   n=%u nz=%llu %x:%llu %x:%llu o=%llu",
        native_legacy_frame_count,
        (unsigned long long)(&native_legacy_frame_stats?native_legacy_frame_stats[fi][0]:0),
        &native_legacy_frame_colors?native_legacy_frame_colors[ci][0]:0u,
        (unsigned long long)(&native_legacy_frame_color_counts?native_legacy_frame_color_counts[ci][0]:0),
        &native_legacy_frame_colors?native_legacy_frame_colors[ci][1]:0u,
        (unsigned long long)(&native_legacy_frame_color_counts?native_legacy_frame_color_counts[ci][1]:0),
        (unsigned long long)(&native_legacy_frame_color_other?native_legacy_frame_color_other[ci]:0));
    }
  }
  if(&gR11TouchTelemetry) {
    const volatile struct BootR11TouchTelemetry *tt=&gR11TouchTelemetry;
    snprintf(rows[n++],120,"TOUCH st=%x p=%u q=%x/%x f01=%x/%x f12=%x/%x d1=%x fw=%x n=%u t=%u e=%x/%x",
      tt->touch_state,tt->power_step,tt->touch_gpio_irq_rst>>16,tt->irq_asserts,
      tt->f01_ctrl,tt->f01_data,tt->f12_ctrl,tt->f12_data,tt->d1_addr,tt->fw_id,
      tt->touch_i2c_nacks,tt->touch_i2c_timeouts,tt->touch_fail_step,tt->touch_last_err);
    snprintf(rows[n++],120,"TCH2  pc=%u s=%04x c=%04x q8=%08x f0=%08x/%08x",
      tt->touch_polls,tt->f01_status,tt->f01_ctrl_rb,tt->d1_present,
      tt->touch_last_raw0,tt->touch_last_raw1);
    snprintf(rows[n++],120,"HID   m=%x b=%u t=%u/%u e=%u d=%u u=%u q=%u/%u ef=%u xy=%u,%u r=%x",
      tt->hid_meta_status,tt->hid_btn_opens,tt->hid_touch_opens,tt->hid_touch_open_now,
      tt->hid_touch_events,tt->hid_touch_downs,tt->hid_touch_ups,
      tt->hid_queue_enqueued,tt->hid_queue_dropped,tt->hid_ent_fail,
      tt->hid_last_xy>>16,tt->hid_last_xy&0xffffu,tt->touch_last_raw0);
  }
  if(&gR11UsbTelemetry) {
    const volatile struct BootR11UsbTelemetry *ut=&gR11UsbTelemetry;
    uint32_t sc=ut->setups;
    snprintf(rows[n++],120,"USB2  st=%x cfg=%u ev=%u s=%u ce=%u/%u sl=%x mx=v%u/%u/%u sy=%u/%u/%u dp=%u/%u",
      ut->state,ut->configured,ut->events_total,sc,
      ut->cmd_errors,ut->stalls,ut->last_setup_lo,
      ut->mux_version,ut->mux_rx_pkts,ut->mux_tx_pkts,
      ut->mux_syns,ut->mux_connects,ut->mux_rsts,
      ut->mux_last_dport,ut->mux_last_err);
    if(sc) {
      uint32_t i0=(sc-1u)&7u,i1=(sc-2u)&7u,i2=(sc-3u)&7u,i3=(sc-4u)&7u;
      snprintf(rows[n++],120,"USBS  %08x/%08x %08x/%08x %08x/%08x %08x/%08x",
        ut->setup_hist_lo[i0],ut->setup_hist_hi[i0],
        ut->setup_hist_lo[i1],ut->setup_hist_hi[i1],
        ut->setup_hist_lo[i2],ut->setup_hist_hi[i2],
        ut->setup_hist_lo[i3],ut->setup_hist_hi[i3]);
    }
    snprintf(rows[n++],120,"USBM  dp=%u rb=%u tb=%u se=%u re=%u fl=%x pl=%u cn=%u",
      ut->mux_data_pkts,ut->mux_rx_bytes,ut->mux_tx_bytes,
      ut->mux_last_send_err,ut->mux_last_recv_err,
      ut->mux_last_flags,ut->mux_last_paylen,ut->mux_last_conn);
  }
  if(&gR11BatteryTelemetry) {
    const volatile struct BootR11BatteryTelemetry *bt=&gR11BatteryTelemetry;
    snprintf(rows[n++],120,"BTN   p=%x/%02x g5=%x/%02x g8=%x/%02x st=%x ev=%u l=%06x c=%08x/%08x",
      bt->btn_apid_pon,bt->btn_raw_pon,
      bt->btn_apid_g5,bt->btn_raw_g5,
      bt->btn_apid_g8,bt->btn_raw_g8,
      bt->btn_state,bt->btn_events,
      bt->btn_latch,bt->btn_cfg_g5,bt->btn_cfg_g8);
  }
  // GPU CPU-cache maintenance (all passes: submissions, completions, allocations) since the last paint and in total, per submission,
  // the longest single pass and how much memory user BOs hold write-combined.
  if(&native_adreno_cache_stats && &native_adreno_coherence && native_adreno_coherence[0]) {
    uint64_t f=0;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(f));if(!f)f=19200000;
    uint64_t t=native_adreno_cache_stats[0],b=native_adreno_cache_stats[1],sub=native_adreno_coherence[0];
    uint64_t dt=t-banner_cache_ticks,db=b-banner_cache_bytes,ds=sub-banner_submits;
    snprintf(rows[n++],120,"GPUC  last: subs=%llu cache_ms=%llu MB=%llu per_sub_us=%llu | all: subs=%llu ms=%llu max_us=%llu wc_MB=%llu off@%u",
      (unsigned long long)ds,(unsigned long long)(dt*1000/f),(unsigned long long)(db>>20),(unsigned long long)(ds?dt*1000000/f/ds:0),
      (unsigned long long)sub,(unsigned long long)(t*1000/f),(unsigned long long)(native_adreno_cache_stats[2]*1000000/f),
      (unsigned long long)(native_adreno_cache_stats[4]>>8),&native_adreno_wc_distrusted?native_adreno_wc_distrusted:0);
    banner_cache_ticks=t;banner_cache_bytes=b;banner_submits=sub;
    // The write-combine audit (int-100): submissions and IB lines compared, lines a CPU cache held dirty or stale, the first dirty page's
    // XNU attribute (1xx; 106 = write-combined, 102 = cacheable) and the last failure; int-101: pages XNU had set back to cacheable and
    // that were write-combined again, and the cost of audit and re-assertion. off@ above ends the trust.
    if(&native_adreno_wc_audit && native_adreno_wc_audit[0])
      snprintf(rows[n++],120,"GPUW  audited=%u lines=%u dirty=%u stale=%u attr=%x fail=%x reset=%u audit_us=%llu reassert_us=%llu",
        native_adreno_wc_audit[0],native_adreno_wc_audit[1],native_adreno_wc_audit[2],native_adreno_wc_audit[3],
        &native_adreno_audit_attr?native_adreno_audit_attr:0,native_adreno_wc_audit[4],native_adreno_wc_audit[5],
        (unsigned long long)(&native_adreno_audit_ticks?native_adreno_audit_ticks*1000000/f:0),
        (unsigned long long)(&native_adreno_reassert_ticks?native_adreno_reassert_ticks*1000000/f:0));
  }
  // SpringBoard and backboardd as the process probe last saw them (threads, run state, wired/user counters), when they exist.
  if(&boot_process_rows)
    for(unsigned i=0;i<10 && n<22;++i)
      if((!strncmp(boot_process_rows[i],"SpringBoard p",13) || !strncmp(boot_process_rows[i],"backboardd p",12)))
        snprintf(rows[n++],120,"PROC  %.100s",boot_process_rows[i]);
  // SpringBoard's threads as the stack tracer last saw them (main thread registers and 24 return addresses, then the other threads), then
  // the wait chain boot-ui-follow traces: the process SpringBoard sends to (role U) and the one that process sends to (role B).
  // They take only what the panel's height leaves after the rows below (load, UFS, scheduler, CPU, eight GPU rows, three panic rows).
  unsigned stack_rows=0;
  if(&boot_ui_trace_role_rows) {
    unsigned fit=(display.height-8)/(14*display.scale),cap=fit>2?fit-2:0;if(cap>48)cap=48;
    static const unsigned roles[3]={1,3,0},limit[3]={8,7,6};
    for(unsigned k=0;k<3 && n+15+6<=cap;++k){unsigned room=cap-15-n;unsigned got=boot_ui_trace_role_rows(roles[k],rows+n,room<limit[k]?room:limit[k],k==0);n+=got;stack_rows+=got;}
  }
  // Where the time goes: scheduler ticks since the last paint (user/system/idle percent over all cores) and UFS work since then
  // (hashing/verification ms, transport read ms, 4 KiB blocks verified, read requests).
  {
    host_cpu_load_info_data_t load;mach_msg_type_number_t count=HOST_CPU_LOAD_INFO_COUNT;
    if(host_statistics64(&realhost,HOST_CPU_LOAD_INFO,(host_info_t)&load,&count)==KERN_SUCCESS) {
      uint32_t d[4]={load.cpu_ticks[CPU_STATE_USER]-banner_load[0],load.cpu_ticks[CPU_STATE_SYSTEM]-banner_load[1],
                     load.cpu_ticks[CPU_STATE_IDLE]-banner_load[2],load.cpu_ticks[CPU_STATE_NICE]-banner_load[3]};
      uint64_t sum=(uint64_t)d[0]+d[1]+d[2]+d[3];if(!sum)sum=1;
      for(unsigned i=0;i<4;++i)banner_load[i]=((uint32_t *)&load.cpu_ticks)[i];
      snprintf(rows[n++],120,"LOAD  user=%llu%% sys=%llu%% idle=%llu%% (ticks %llu)",(unsigned long long)(d[0]*100ULL/sum),
        (unsigned long long)(d[1]*100ULL/sum),(unsigned long long)(d[2]*100ULL/sum),(unsigned long long)sum);
    }
    if(&native_ufs_verify_ticks && &native_ufs_read_ticks) {
      uint64_t f=0;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(f));if(!f)f=19200000;
      uint64_t v=native_ufs_verify_ticks,r=native_ufs_read_ticks,b=native_ufs_verified_blocks,q=native_ufs_block_reads;
      snprintf(rows[n++],120,"UFS   since last: verify=%llums read=%llums blocks=%llu reqs=%llu | total verify=%llums read=%llums reqs=%llu",
        (unsigned long long)((v-banner_ufs_v)*1000/f),(unsigned long long)((r-banner_ufs_r)*1000/f),(unsigned long long)(b-banner_ufs_b),
        (unsigned long long)(q-banner_ufs_n),(unsigned long long)(v*1000/f),(unsigned long long)(r*1000/f),(unsigned long long)q);
      banner_ufs_v=v;banner_ufs_r=r;banner_ufs_b=b;banner_ufs_n=q;
    }
  }
  {
    uint64_t sn=sleep_n,ss=sleep_over_sum,sl=sleep_late50,sm=__atomic_exchange_n(&sleep_over_max,0,__ATOMIC_RELAXED);
    uint64_t ti=&armcpu_timer_interrupts?armcpu_timer_interrupts:0,ip=&armcpu_ipi_interrupts?armcpu_ipi_interrupts:0;
    uint64_t dn=sn-banner_sleep_n;if(!dn)dn=1;
    snprintf(rows[n++],120,"SCHED 30ms sleeps since last: n=%llu mean_late_us=%llu max_late_us=%llu >50ms=%llu | irq timer=%llu ipi=%llu",
      (unsigned long long)(sn-banner_sleep_n),(unsigned long long)((ss-banner_sleep_sum)/dn),(unsigned long long)sm,
      (unsigned long long)(sl-banner_sleep_late),(unsigned long long)(ti-banner_tint),(unsigned long long)(ip-banner_ipi));
    banner_sleep_n=sn;banner_sleep_sum=ss;banner_sleep_late=sl;banner_tint=ti;banner_ipi=ip;
  }
  // The work-interval log gives its rows to the stack rows (the banner must fit the panel's height).
  if(!stack_rows && &native_wi_count && native_wi_count) {
    unsigned c=native_wi_count;
    for(unsigned i=0;i<3 && i<c;++i)snprintf(rows[n++],120,"%s",native_wi_log[(c-1-i)%4]);
  }
  if(&native_cpufreq_row && native_cpufreq_row[0])snprintf(rows[n++],120,"CPU   %.110s",native_cpufreq_row);
  // The extension slots are drawn only on the boot page (display bound); the GPU slots 2-7 also go to the live banner.
  // Slots 2 and 3 carry the IPI self-test and the exec observer from the GPU probe once it has run (before that they hold the early
  // zap/interrupt lines, which are worth seeing too), so the banner shows slots 2-7 as GPU1-GPU6.
  for(unsigned i=2;i<8 && n<48;++i)if(boot_progress_ext[i][0] && boot_progress_ext[i][0]!=' ')snprintf(rows[n++],120,"GPU%u  %.47s",i-1,boot_progress_ext[i]);
  for(unsigned i=0;i<2 && n<48;++i)if(boot_progress_ext_wide[i][0])snprintf(rows[n++],120,"GPU%u  %.111s",i+7,boot_progress_ext_wide[i]);
  // A panic that drew the panic screen and was then painted over: its message, wrapped over up to three rows.
  for(unsigned part=0;part<3 && boot_progress_panic_text[part*108] && n<48;++part) {
    char piece[109];unsigned k=0;
    for(;k<108 && part*108+k<255 && boot_progress_panic_text[part*108+k];++k){char ch=boot_progress_panic_text[part*108+k];piece[k]=(ch>=32&&ch<127)?ch:' ';}
    piece[k]=0;
    snprintf(rows[n++],120,"%s%s",part?"      ":"PANIC ",piece);
  }
  if(!n)return;
  unsigned cell=14*display.scale,cols=display.width/(6*display.scale);if(cols>119)cols=119;
  if(display.height<(n+2)*cell+8)return;
  // A title row above the panel; the panel grows upwards from the bottom edge. When it shrank since the last paint, the rows it
  // left behind are cleared so no stale line stays above the new title.
  unsigned top=display.height-(n+1)*cell-8,title=top-cell;
  if(banner_top && banner_top<title && banner_top<display.height)
    for(unsigned y=banner_top;y<title;++y) {
      if(__atomic_load_n(&display.yield_requested,__ATOMIC_ACQUIRE))return;
      for(unsigned x=0;x<cols*6*display.scale;++x)*(volatile uint32_t *)(display.frame+(uintptr_t)y*display.stride+x*4)=0xff000000;
    }
  banner_top=title;
  char head[120];
  snprintf(head,sizeof head," UniXNU live diagnostics%s%s%s  t=%us  crashes=%u exits=%u",build_tag[0]?"  [":"",build_tag,
    build_tag[0]?"]":"",now,crashes,failed);
  px_text(0,title,head,cols,0xffffffff,BP_BAR_LIVE);
  memcpy(boot_progress_banner_text[0],head,120);
  for(unsigned i=0;i<n;++i)memcpy(boot_progress_banner_text[i+1],rows[i],120);
  boot_progress_banner_rows=n+1;
  for(unsigned i=0;i<n;++i) {
    if(__atomic_load_n(&display.yield_requested,__ATOMIC_ACQUIRE))return;
    const char *r=rows[i];
    // Colour by row kind: failures red, exit records yellow, GPU results cyan, timing and load rows grey.
    uint32_t color=!strncmp(r,"CRASH",5)||!strncmp(r,"PANIC",5)?0xffff5a5a:!strncmp(r,"REASON",6)?0xffff9a70:
      !strncmp(r,"EXIT",4)?0xffffe066:!strncmp(r,"GPU",3)?0xff66e0ff:r[0]==' '?0xffff8a8a:0xffb4bcc6;
    px_text(0,top+i*cell,r,cols,color,0xff0d1117);
  }
}
static void touch_overlay_locked(void);
static void touch_overlay(void) {
  // sheng-banner=0 switches every on-screen diagnostic painting off once the system owns the display (the UFS log carries the same rows):
  // the painters hold render_busy for about a million uncached stores, which a swap's scanout hand-off has to wait for.
  static int banner_off=-1;
  if(banner_off<0){unsigned v=1;PE_parse_boot_argn("sheng-banner",&v,sizeof(v));banner_off=v==0;}
  if(banner_off)return;
  __atomic_fetch_add(&touch_passes,1,__ATOMIC_RELAXED);
  // Same rule as the text renderer: draw only while holding render_busy, so a display handoff (which takes it before
  // retiring the mapping) can never overlap these stores. A pass that finds it taken is simply skipped.
  if(__atomic_exchange_n(&render_busy,1,__ATOMIC_ACQUIRE))return;
  ext_overlay_locked();
  crash_banner(seconds());
  if(&native_touch_stage_req && native_touch_stage_req)touch_overlay_locked();
  __atomic_store_n(&render_busy,0,__ATOMIC_RELEASE);
}
static void touch_overlay_locked(void) {
  if(!display.bound || __atomic_load_n(&display.yield_requested,__ATOMIC_ACQUIRE))return;
  static const uint32_t palette[4]={0xffff4040,0xff40ff40,0xff4080ff,0xffffff40};
  static unsigned frame_drawn;
  unsigned textEnd=(BP_COLS)*6*display.scale+8;
  unsigned padX=textEnd,padW=display.width>textEnd+40?display.width-textEnd-24:0;
  touch_pad_w=padW;
  if(padW<200)return;
  unsigned padH=(unsigned)((uint64_t)padW*20320/30480),padY=display.height*45/100;
  if(padY+padH+8>=display.height)return;
  // Frame, corner markers and heartbeat about once a second (they are tens of thousands of uncached stores, far too much
  // for every 30 ms pass); dots are never erased, so the trail persists in between.
  static unsigned decor_pass;
  if((decor_pass++&31)==0) {
  touch_fill(padX-4,padY-4,padX+padW+3,padY-1,0xffffffff);touch_fill(padX-4,padY+padH,padX+padW+3,padY+padH+3,0xffffffff);
  touch_fill(padX-4,padY,padX-1,padY+padH-1,0xffffffff);touch_fill(padX+padW,padY,padX+padW+3,padY+padH-1,0xffffffff);
  touch_fill(padX,padY,padX+30,padY+30,palette[0]);touch_fill(padX+padW-31,padY,padX+padW-1,padY+30,palette[1]);
  touch_fill(padX,padY+padH-31,padX+30,padY+padH-1,palette[2]);touch_fill(padX+padW-31,padY+padH-31,padX+padW-1,padY+padH-1,palette[3]);
  (void)frame_drawn;
  touch_fill(padX,padY-30,padX+19,padY-11,(decor_pass>>5)&1?0xff00ff00:0xffff00ff);   // heartbeat: the overlay thread is running
  }
  uint32_t seq=__atomic_load_n(&native_touch_seq,__ATOMIC_ACQUIRE);
  if(seq&1)return;
  unsigned n=native_touch_count;if(n>12)n=12;
  int xs[12],ys[12];
  for(unsigned i=0;i<n;++i){xs[i]=native_touch_xs[i];ys[i]=native_touch_ys[i];}
  __asm__ volatile("dmb ish" ::: "memory");
  if(__atomic_load_n(&native_touch_seq,__ATOMIC_ACQUIRE)!=seq)return;
  for(unsigned i=0;i<n;++i) {
    if(xs[i]<0||ys[i]<0)continue;
    unsigned px=padX+(unsigned)((uint64_t)xs[i]*padW/30480),py=padY+(unsigned)((uint64_t)ys[i]*padH/20320);
    if(px<padX+4||py<padY+4||px+4>=padX+padW||py+4>=padY+padH)continue;
    // One colour per contact slot; the newest dot gets a white centre so the direction of a swipe is visible.
    touch_fill(px-4,py-4,px+4,py+4,i<4?palette[i]:0xffffffff);
    touch_fill(px-1,py-1,px+1,py+1,0xffffffff);
    __atomic_fetch_add(&touch_dots,1,__ATOMIC_RELAXED);
  }
}
// Scheduler/timer latency probe: the 30 ms sleep of this thread, measured with the architectural counter. A sleep that returns
// much later than asked means timers or wakeups reach an idle core late, which looks like a slow system with idle CPUs.
static void touch_monitor(void *arg, wait_result_t result) {
  (void)arg;(void)result;
  for(;;) {
    touch_overlay();
    uint64_t f,t0,t1;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(f));if(!f)f=19200000;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(t0));
    assert_wait_timeout((event_t)&touch_monitor,THREAD_UNINT,30,NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(t1));
    uint64_t want=f*30/1000,got=t1-t0,over=got>want?got-want:0;
    uint64_t over_us=over*1000000/f;
    __atomic_fetch_add(&sleep_n,1,__ATOMIC_RELAXED);__atomic_fetch_add(&sleep_over_sum,over_us,__ATOMIC_RELAXED);
    if(over_us>__atomic_load_n(&sleep_over_max,__ATOMIC_RELAXED))__atomic_store_n(&sleep_over_max,over_us,__ATOMIC_RELAXED);
    if(over_us>50000)__atomic_fetch_add(&sleep_late50,1,__ATOMIC_RELAXED);
  }
}
static void monitor(void *arg, wait_result_t result) {
  (void)arg;(void)result;
  // pcpu=/rcpu= (patches/xnu/fajita-pcpu.patch) steer threads away from CPU0, but the watchdog pet of boot_log_tick only counts
  // on the boot CPU (ArmCpu armcpu_wdog_pet): keep this thread there. A bound thread runs even on a CPU that is not recommended.
  if(sched_pcpu_mask||sched_rcpu_mask){thread_bind(master_processor);thread_block(THREAD_CONTINUE_NULL);}
  unsigned capture_at=0,capture_attempt=~0U,named=0;
  for (;;) {
    __atomic_fetch_add(&thread_count,1,__ATOMIC_RELAXED);
    boot_progress_poll();
    unsigned now=seconds();
    if(nprocs>0 && !named){thread_set_thread_name(current_thread(),"boot_progress");named=1;}
    if(boot_process_snapshot)boot_process_snapshot();
    if(boot_log_tick)boot_log_tick(now);
    if(sheng_cpufreq_poll)sheng_cpufreq_poll();
    if(native_touch_probe)native_touch_probe();
    if(boot_ui_trace_snapshot)boot_ui_trace_snapshot(now);
    if(&boot_process_attempts && &boot_process_busy) {
      unsigned attempt=__atomic_load_n(&boot_process_attempts,__ATOMIC_RELAXED);
      unsigned capturing=__atomic_load_n(&boot_process_busy,__ATOMIC_ACQUIRE);
      if(attempt!=capture_attempt || !capturing)capture_at=now;
      capture_attempt=attempt;process_capture_age=capturing?now-capture_at:0;
    }
    /*
     * Publish the eMMC APFS container media from here, once, as soon as the driver
     * has its partition window. This thread is demonstrably running (the panel's
     * time= advances), whereas the bsd_init watchdog thread stops making progress
     * after its first IOSleep and never sees the window.
     */
    {
      static int publish_done;
      extern int r11_block_publish(void) __attribute__((weak_import));

      if (!publish_done && r11_block_publish && &qcom_emmc_part_n && qcom_emmc_part_n) {
        publish_done = 1;
        (void)r11_block_publish();
      }
    }
    refresh(seconds());
    assert_wait_timeout((event_t)&thread_count,THREAD_UNINT,1000,NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
  }
}
void boot_progress_start(void) {
  if (!enabled || started) return;
  started=1;thread_t thread;
  if(kernel_thread_start_priority(monitor,0,BASEPRI_PREEMPT,&thread)!=KERN_SUCCESS) {
    boot_progress_stage("monitor thread creation FAILED; IRQ sampling remains"); return;
  }
  thread_deallocate(thread);
  __atomic_store_n(&pulse_worker_status,1,__ATOMIC_RELEASE);
  if(kernel_thread_start_priority(pulse_monitor,0,BASEPRI_PREEMPT_HIGH,&thread)==KERN_SUCCESS)thread_deallocate(thread);
  else __atomic_store_n(&pulse_worker_status,3,__ATOMIC_RELEASE);
  if(boot_process_capture && boot_process_snapshot) {
    __atomic_store_n(&process_worker_status,1,__ATOMIC_RELEASE);
    if(kernel_thread_start_priority(process_monitor,0,BASEPRI_KERNEL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
    else __atomic_store_n(&process_worker_status,3,__ATOMIC_RELEASE);
  }
  if(kernel_thread_start_priority(touch_monitor,0,BASEPRI_KERNEL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
  boot_progress_stage(state.continuous ?
    "monitor continuous: deadlines warn only; OS remains running" :
    "monitor armed: idle 30s / total 120s; IRQs required for hard stalls");
}

// The profile rows (the log writer's thread, every round): sample count per process (top eight), then for the two busiest processes their
// hottest 1 MiB regions and hottest PCs (u = user, k = kernel PC, low 40 bits; offsets are resolved offline against the images' bases).
static void bp_heap_sort(uint64_t *v,size_t n) {
  for(size_t start=n/2;start-->0;)for(size_t root=start;;){size_t c=2*root+1;if(c>=n)break;if(c+1<n && v[c+1]>v[c])++c;if(v[root]>=v[c])break;uint64_t t=v[root];v[root]=v[c];v[c]=t;root=c;}
  for(size_t end=n;end>1;){--end;uint64_t t=v[0];v[0]=v[end];v[end]=t;
    for(size_t root=0;;){size_t c=2*root+1;if(c>=end)break;if(c+1<end && v[c+1]>v[c])++c;if(v[root]>=v[c])break;t=v[root];v[root]=v[c];v[c]=t;root=c;}}
}
static uint64_t bp_prof_snap[BpProfSamples],bp_prof_rank[BpProfSamples];
size_t boot_progress_profile_rows(char *out,size_t cap) {
  const uint32_t head=__atomic_load_n(&bp_prof_head,__ATOMIC_RELAXED);
  const size_t n=head<BpProfSamples?head:BpProfSamples;
  size_t at=0;
#define BP_ROW(...) do{int w=snprintf(out+at,cap>at?cap-at:0,__VA_ARGS__);if(w>0)at+=(size_t)w;if(at>=cap)at=cap?cap-1:0;}while(0)
  if(!n || cap<64)return 0;
  memcpy(bp_prof_snap,bp_prof,n*sizeof(uint64_t));
  bp_heap_sort(bp_prof_snap,n);
  // per process: (count << 16 | pid), ranked
  size_t procs=0;
  for(size_t i=0;i<n;){size_t j=i;const uint64_t pid=bp_prof_snap[i]>>48;while(j<n && bp_prof_snap[j]>>48==pid)++j;bp_prof_rank[procs++]=((uint64_t)(j-i)<<16)|pid;i=j;}
  bp_heap_sort(bp_prof_rank,procs);
  BP_ROW("PS samples=%u kept=%lu |",head,(unsigned long)n);
  for(size_t k=0;k<8 && k<procs;k++)BP_ROW(" p%llu:%llu",bp_prof_rank[procs-1-k]&0xffff,bp_prof_rank[procs-1-k]>>16);
  BP_ROW("\n");
  uint64_t top[2]={procs?bp_prof_rank[procs-1]&0xffff:0,procs>1?bp_prof_rank[procs-2]&0xffff:0};
  for(unsigned t=0;t<2 && t<procs;t++) {
    const uint64_t pid=top[t];
    size_t first=0;while(first<n && bp_prof_snap[first]>>48!=pid)++first;
    size_t last=first;while(last<n && bp_prof_snap[last]>>48==pid)++last;
    size_t kernel=0;for(size_t i=first;i<last;i++)kernel+=(bp_prof_snap[i]>>47)&1;
    BP_ROW("PF p%llu n=%lu kernel=%lu\n",pid,(unsigned long)(last-first),(unsigned long)kernel);
    // regions of 1 MiB: (count << 32 | kernel << 27 | pc >> 20 (27 bits)), ranked; a region prints as its MiB number (pc >> 20)
    size_t m=0;
    for(size_t i=first;i<last;){const uint64_t key=(bp_prof_snap[i]>>20)&0xfffffff;size_t j=i;while(j<last && ((bp_prof_snap[j]>>20)&0xfffffff)==key)++j;
      bp_prof_rank[m++]=((uint64_t)(j-i)<<32)|key;i=j;}
    bp_heap_sort(bp_prof_rank,m);
    BP_ROW("PR");
    for(size_t k=0;k<24 && k<m;k++){const uint64_t e=bp_prof_rank[m-1-k];BP_ROW(" %c%llx:%llu",(e>>27)&1?'k':'u',e&0x7ffffff,e>>32);if(k%8==7 && k+1<24 && k+1<m)BP_ROW("\nPR");}
    BP_ROW("\n");
    // PCs: (count << 40 | kernel << 39 | pc low 39 bits), ranked
    m=0;
    for(size_t i=first;i<last;){const uint64_t key=bp_prof_snap[i]&((1ull<<48)-1);size_t j=i;while(j<last && (bp_prof_snap[j]&((1ull<<48)-1))==key)++j;
      const uint64_t count=(j-i)>0xffffff?0xffffff:(j-i);bp_prof_rank[m++]=(count<<40)|(((key>>47)&1)<<39)|(key&((1ull<<39)-1));i=j;}
    bp_heap_sort(bp_prof_rank,m);
    const size_t want=t?40:80;
    for(size_t k=0;k<want && k<m;k++){const uint64_t e=bp_prof_rank[m-1-k];if(k%7==0)BP_ROW(k?"\nPP":"PP");
      BP_ROW(" %c%llx:%llu",(e>>39)&1?'k':'u',e&((1ull<<39)-1),e>>40);}
    BP_ROW("\n");
  }
  // Kernel callers: the four hottest kernel PCs of all processes, each with its six most frequent (return 1, return 2) pairs and the
  // third return address of one such sample. PK <pc low 32 bits>:<samples> then <r1>/<r2>/<r3>:<samples>.
  {
    const uint32_t khead=__atomic_load_n(&bp_kern_head,__ATOMIC_RELAXED);
    const size_t kn=khead<BpKernSamples?khead:BpKernSamples;
    for(size_t i=0;i<kn;i++)bp_prof_snap[i]=((uint64_t)bp_kern[i][0]<<32)|i;
    bp_heap_sort(bp_prof_snap,kn);
    size_t m=0;
    for(size_t i=0;i<kn;){size_t j=i;while(j<kn && bp_prof_snap[j]>>32==bp_prof_snap[i]>>32)++j;bp_prof_rank[m++]=((uint64_t)(j-i)<<32)|(uint64_t)i;i=j;}
    bp_heap_sort(bp_prof_rank,m);
    for(size_t k=0;k<4 && k<m;k++) {
      const uint64_t e=bp_prof_rank[m-1-k];const size_t first=(size_t)(e&0xffffffff),count=(size_t)(e>>32);
      BP_ROW("PK %x:%lu",(unsigned)(bp_prof_snap[first]>>32),(unsigned long)count);
      // chains of this PC into the free tail of bp_prof_rank (above the m ranked PCs): (r1 << 32 | r2), sorted, grouped
      uint64_t *chain=bp_prof_rank+m;size_t c=0;
      for(size_t i=first;i<first+count && m+c<BpProfSamples;i++){const uint32_t *x=bp_kern[bp_prof_snap[i]&0xffffffff];chain[c++]=((uint64_t)x[1]<<32)|x[2];}
      bp_heap_sort(chain,c);
      // groups as (count << 40 | first index); the 64 largest are kept
      uint64_t groups[64];size_t g=0;
      for(size_t i=0;i<c;){size_t j=i;while(j<c && chain[j]==chain[i])++j;
        const uint64_t key=((uint64_t)(j-i)<<40)|i;
        if(g<64)groups[g++]=key;else{size_t lo=0;for(size_t q=1;q<64;q++)if(groups[q]<groups[lo])lo=q;if(key>groups[lo])groups[lo]=key;}
        i=j;}
      bp_heap_sort(groups,g);
      for(size_t q=0;q<6 && q<g;q++){const uint64_t ge=groups[g-1-q];const uint64_t pair=chain[ge&0xffffffffff];
        uint32_t r3=0;for(size_t i=first;i<first+count;i++){const uint32_t *x=bp_kern[bp_prof_snap[i]&0xffffffff];if(x[1]==(uint32_t)(pair>>32) && x[2]==(uint32_t)pair){r3=x[3];break;}}
        BP_ROW(" %x/%x/%x:%llu",(unsigned)(pair>>32),(unsigned)pair,r3,ge>>40);}
      BP_ROW("\n");
    }
  }
#undef BP_ROW
  return at;
}

// BootLog.c reaches the diagnostic file export (BootDiagExport.c) only through weak references, which do not pull an archive member into
// the link; this table does.
extern uint64_t boot_diag_scan(uint64_t);
extern int boot_diag_stream(int (*)(const void *, uint32_t, void *), void *);
__attribute__((used)) void *const boot_diag_export_anchor[] = {(void *)boot_diag_scan, (void *)boot_diag_stream};
