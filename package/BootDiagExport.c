// SPDX-License-Identifier: MIT
// Diagnostic file export (int-217): the unified log that logd persisted (/private/var/db/diagnostics, with the format strings in
// /private/var/db/uuidtext) and the crash reports, read by the kernel itself, so neither a sandbox nor a launchd job that never runs
// (adrenoprobed) stands in the way. BootLog.c asks for the stream once (sheng-diag-export=<seconds>) and writes it into the half of the
// export region the pipeline-cache blob does not hold; scripts/read-sheng-log.py unpacks it into the run's diag/ directory.
// Stream: "SHEXR001", u32 stream bytes, u32 0, then the cache export's stream (drivers/NativeMetal/CacheExport.h, "M2VCACH1") with root
// "/" and every path relative to it. The scan lists every file first and spends the budget in the order of worth (the log newest file
// first, then its format strings, then the crash reports), so an older boot's large log files never push out this boot's. The format
// strings come last among the log's files because they only change with the binaries: the host keeps those of earlier runs.
// screen.bgrx is the panel's scanout at half resolution (16-byte header "SHOT", u32 width, height, stride, then BGRX rows), so the
// run shows what was on the screen. Files that do not fit the budget are named in diag-skipped.txt, the stream's last file.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

enum {DiagMaxFiles = 6144, DiagPath = 192, DiagDepth = 6, DiagChunk = 256 * 1024, DiagNote = 32768};
struct diag_file {char path[DiagPath]; uint64_t size; uint32_t mode, uid, gid, root, keep;};
static struct diag_file *diag_files;
static uint32_t diag_count, diag_skipped_count;
static char *diag_note;   // diag-skipped.txt
static size_t diag_note_used;
volatile uint32_t boot_diag_files, boot_diag_skipped, boot_diag_errors;

// In the order of their worth: the format strings of earlier runs are on the host already, and the crash reports are rarely needed.
static const char *const diag_roots[] = {
  "/private/var/db/diagnostics",
  "/private/var/db/uuidtext",
  "/private/var/mobile/Library/Logs/CrashReporter",
};
extern volatile uint64_t native_gop_virtual __attribute__((weak_import));
extern uint64_t armcpu_map_physical(uint64_t physical, uint64_t length) __attribute__((weak_import));
// The scanout to read: sheng's GOP presenter mapping, or else (fajita: NativeLegacyDisplay copies each frame into the boot framebuffer
// at the console's physical address) a mapping of that framebuffer made here once.
static uint64_t shot_scanout(const PE_Video *video) {
  if (&native_gop_virtual && native_gop_virtual) return native_gop_virtual;
  static uint64_t mapped, mapped_phys;
  // Not ml_io_map: its submap has no room for a 10 MB panel ("kmem_alloc failed with 3", fajita).
  if ((!mapped || mapped_phys != video->v_baseAddr) && &armcpu_map_physical) {
    mapped = armcpu_map_physical(video->v_baseAddr, (uint64_t)video->v_rowBytes * video->v_height);
    mapped_phys = video->v_baseAddr;
  }
  return mapped;
}
extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
static uint32_t shot_width, shot_height;   // the half-resolution screenshot; 0 when there is no scanout

static void note(const char *text, const char *path, int error) {
  if (!diag_note) return;
  int n = snprintf(diag_note + diag_note_used, DiagNote - diag_note_used, "%s %s %d\n", text, path, error);
  if (n > 0 && diag_note_used + (size_t)n < DiagNote) diag_note_used += (size_t)n;
}

static void scan(const char *path, unsigned depth, uint32_t root, vfs_context_t ctx) {
  vnode_t dir = NULLVP;
  int error = vnode_lookup(path, 0, &dir, ctx);
  if (error) {note("lookup", path, error); ++boot_diag_errors; return;}
  if (vnode_vtype(dir) != VDIR) {vnode_put(dir); return;}
  char *buffer = IOMallocData(8192);
  char *child = IOMallocData(DiagPath);
  if (!buffer || !child) {vnode_put(dir); if (buffer) IOFreeData(buffer, 8192); if (child) IOFreeData(child, DiagPath); return;}
  off_t offset = 0;
  for (int eof = 0; !eof;) {
    uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
    if (!uio) break;
    uio_addiov(uio, CAST_USER_ADDR_T(buffer), 8192);
    int count = 0;
    error = VNOP_READDIR(dir, uio, 0, &eof, &count, ctx);
    const size_t got = 8192 - (size_t)uio_resid(uio);
    offset = uio_offset(uio);
    uio_free(uio);
    if (error) {note("readdir", path, error); ++boot_diag_errors; break;}
    if (!got) break;
    for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
      const struct dirent *d = (const struct dirent *)(buffer + at);
      if (!d->d_reclen) {eof = 1; break;}
      at += d->d_reclen;
      if (!d->d_ino || (d->d_namlen == 1 && d->d_name[0] == '.') || (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
      if ((size_t)snprintf(child, DiagPath, "%s/%.*s", path, (int)d->d_namlen, d->d_name) >= DiagPath) {note("long", path, 0); continue;}
      if (d->d_type == DT_DIR) {
        if (depth < DiagDepth) scan(child, depth + 1, root, ctx);
        continue;
      }
      if (d->d_type != DT_REG) continue;
      vnode_t file = NULLVP;
      if ((error = vnode_lookup(child, 0, &file, ctx))) {note("lookup", child, error); ++boot_diag_errors; continue;}
      struct vnode_attr va;
      VATTR_INIT(&va);
      VATTR_WANTED(&va, va_data_size);
      VATTR_WANTED(&va, va_mode);
      VATTR_WANTED(&va, va_uid);
      VATTR_WANTED(&va, va_gid);
      error = vnode_getattr(file, &va, ctx);
      vnode_put(file);
      if (error) {note("getattr", child, error); ++boot_diag_errors; continue;}
      if (diag_count >= DiagMaxFiles) {note("unlisted", child, (int)(va.va_data_size >> 10)); ++diag_skipped_count; continue;}
      struct diag_file *f = &diag_files[diag_count++];
      strlcpy(f->path, child, sizeof f->path);
      f->size = va.va_data_size; f->mode = va.va_mode; f->uid = va.va_uid; f->gid = va.va_gid; f->root = root; f->keep = 0;
    }
  }
  IOFreeData(child, DiagPath);
  IOFreeData(buffer, 8192);
  vnode_put(dir);
}

// Root order first; inside a root the later name first (log files are numbered upward, so the newest comes first).
static int worth(const void *a, const void *b) {
  const struct diag_file *x = a, *y = b;
  if (x->root != y->root) return x->root < y->root ? -1 : 1;
  return -strcmp(x->path, y->path);
}

// The stream's length (without the 16-byte blob header) for at most budget bytes, after scanning the roots; 0 when nothing could be read.
uint64_t boot_diag_scan(uint64_t budget) {
  if (!diag_files) diag_files = IOMallocData(sizeof(struct diag_file) * DiagMaxFiles);
  if (!diag_note) diag_note = IOMallocData(DiagNote);
  if (!diag_files || !diag_note) return 0;
  diag_count = diag_skipped_count = 0; diag_note_used = 0; diag_note[0] = 0;
  const char *note_name = "diag-skipped.txt";
  uint64_t used = 8 + 4 + 1 + 4 + 24 + strlen(note_name) + DiagNote;   // head with root "/", the note file at its full size
  PE_Video video = {};
  shot_width = shot_height = 0;
  if (!PE_current_console(&video) && video.v_baseAddr && shot_scanout(&video) && video.v_depth == 32 && video.v_width >= 2 && video.v_height >= 2 &&
      video.v_width <= 16384 && video.v_height <= 16384 && video.v_rowBytes >= video.v_width * 4) {
    const uint64_t cost = 24 + strlen("screen.bgrx") + 16 + (uint64_t)(video.v_width / 2) * (video.v_height / 2) * 4;
    if (used + cost <= budget) {shot_width = (uint32_t)video.v_width / 2; shot_height = (uint32_t)video.v_height / 2; used += cost;}
  }
  vfs_context_t ctx = vfs_context_kernel();
  for (unsigned i = 0; i < sizeof diag_roots / sizeof diag_roots[0]; ++i) scan(diag_roots[i], 0, i, ctx);
  qsort(diag_files, diag_count, sizeof diag_files[0], worth);
  uint32_t kept = 0;
  for (uint32_t i = 0; i < diag_count; ++i) {
    struct diag_file *f = &diag_files[i];
    const uint64_t cost = 24 + strlen(f->path) - 1 + f->size;
    if (used + cost > budget) {note("skipped", f->path, (int)(f->size >> 10)); ++diag_skipped_count; continue;}
    f->keep = 1; used += cost; ++kept;
  }
  boot_diag_files = kept; boot_diag_skipped = diag_skipped_count;
  return used;
}

typedef int (*boot_diag_emit_t)(const void *, uint32_t, void *);
static int put_head(boot_diag_emit_t emit, void *arg, const char *path, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t size) {
  uint8_t head[24];
  const uint32_t plen = (uint32_t)strlen(path), fields[4] = {plen, mode, uid, gid};
  memcpy(head, fields, 16); memcpy(head + 16, &size, 8);
  return emit(head, sizeof head, arg) || emit(path, plen, arg);
}

// Emits the stream the last scan measured; each file goes out at its scanned size (zero-filled when it shrank or could not be read, cut
// when it grew), so the length always equals boot_diag_scan's. Returns the first nonzero emit result.
int boot_diag_stream(boot_diag_emit_t emit, void *arg) {
  uint8_t *chunk = IOMallocData(DiagChunk);
  if (!chunk) return -1;
  vfs_context_t ctx = vfs_context_kernel();
  int rc = emit("M2VCACH1", 8, arg);
  const uint32_t root_len = 1, count = boot_diag_files + 1 + (shot_width ? 1 : 0);
  if (!rc) rc = emit(&root_len, 4, arg);
  if (!rc) rc = emit("/", 1, arg);
  if (!rc) rc = emit(&count, 4, arg);
  if (!rc && shot_width) {
    // Every second pixel of every second row, read from the scanout mapping the display presenter set up.
    PE_Video video = {};
    const uint32_t row = shot_width * 4, head[4] = {'S' | 'H' << 8 | 'O' << 16 | (uint32_t)'T' << 24, shot_width, shot_height, row};
    const bool live = !PE_current_console(&video) && video.v_width / 2 == shot_width && video.v_height / 2 == shot_height;
    rc = put_head(emit, arg, "screen.bgrx", 0100644, 0, 0, 16 + (uint64_t)row * shot_height);
    if (!rc) rc = emit(head, sizeof head, arg);
    for (uint32_t y = 0; !rc && y < shot_height; ++y) {
      uint32_t *out = (uint32_t *)chunk;
      const uint32_t *in = (const uint32_t *)(uintptr_t)(shot_scanout(&video) + (uint64_t)y * 2 * video.v_rowBytes);
      for (uint32_t x = 0; x < shot_width; ++x) out[x] = live ? in[x * 2] : 0;
      rc = emit(chunk, row, arg);
    }
  }
  for (uint32_t i = 0; !rc && i < diag_count; ++i) {
    const struct diag_file *f = &diag_files[i];
    if (!f->keep) continue;
    rc = put_head(emit, arg, f->path + 1, f->mode, f->uid, f->gid, f->size);
    vnode_t vp = NULLVP;
    int error = rc ? 0 : vnode_open(f->path, FREAD, 0, 0, &vp, ctx);
    if (error) {note("open", f->path, error); ++boot_diag_errors; vp = NULLVP;}
    for (uint64_t at = 0; !rc && at < f->size;) {
      const uint32_t want = f->size - at < DiagChunk ? (uint32_t)(f->size - at) : DiagChunk;
      int resid = (int)want;
      memset(chunk, 0, want);
      if (vp && (error = vn_rdwr(UIO_READ, vp, (caddr_t)chunk, (int)want, (off_t)at, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
                                 vfs_context_proc(ctx)))) {
        note("read", f->path, error); ++boot_diag_errors;
        vnode_close(vp, FREAD, ctx); vp = NULLVP;
      }
      rc = emit(chunk, want, arg);
      at += want;
    }
    if (vp) vnode_close(vp, FREAD, ctx);
  }
  // The note last, at the size the scan reserved.
  if (!rc) rc = put_head(emit, arg, "diag-skipped.txt", 0100644, 0, 0, DiagNote);
  if (!rc) {memset(diag_note + diag_note_used, 0, DiagNote - diag_note_used); rc = emit(diag_note, DiagNote, arg);}
  IOFreeData(chunk, DiagChunk);
  return rc;
}

/* 只读读取设备端日志文件末尾切片（供 62099 诊断口 L/K/P 使用） */
size_t r11_read_file_tail(const char *path, uint32_t page, char *out, size_t cap) {
  if (!path || !out || cap < 64) return 0;
  vfs_context_t ctx = vfs_context_kernel();
  vnode_t vp = NULLVP;
  int error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
  if (error || !vp) {
    int n = snprintf(out, cap, "open %s err=%d\n", path, error);
    return n > 0 ? (size_t)n : 0;
  }
  struct vnode_attr va;
  VATTR_INIT(&va);
  VATTR_WANTED(&va, va_data_size);
  error = vnode_getattr(vp, &va, ctx);
  if (error) {
    vnode_close(vp, FREAD, ctx);
    int n = snprintf(out, cap, "getattr %s err=%d\n", path, error);
    return n > 0 ? (size_t)n : 0;
  }
  uint64_t fsize = va.va_data_size;
  uint64_t chunk = 3500ull;
  if (chunk > cap - 1) chunk = cap - 1;
  uint64_t end = (page * chunk < fsize) ? (fsize - page * chunk) : 0ull;
  if (end == 0ull) {
    vnode_close(vp, FREAD, ctx);
    int n = snprintf(out, cap, "<END size=%llu>\n", (unsigned long long)fsize);
    return n > 0 ? (size_t)n : 0;
  }
  uint64_t off = (end > chunk) ? (end - chunk) : 0ull;
  int want = (int)(end - off);
  int resid = want;
  error = vn_rdwr(UIO_READ, vp, (caddr_t)out, want, (off_t)off, UIO_SYSSPACE,
                  IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
  vnode_close(vp, FREAD, ctx);
  if (error) {
    int n = snprintf(out, cap, "read %s off=%llu err=%d\n", path, (unsigned long long)off, error);
    return n > 0 ? (size_t)n : 0;
  }
  size_t got = (size_t)(want - resid);
  out[got] = 0;
  return got;
}

/* 查询 Lockdown / Preferences 关键目录与文件的权限与属主（供 62099 'd' 使用） */
size_t r11_stat_paths(char *out, size_t cap) {
  if (!out || cap < 64) return 0;
  static const char *const paths[] = {
    "/private/var/root",
    "/private/var/root/Library",
    "/private/var/root/Library/Preferences",
    "/private/var/root/Library/Preferences/com.apple.mobile.ldpair.plist",
    "/private/var/root/Library/Lockdown",
    "/private/var/root/Library/Lockdown/pair_records",
    "/private/var/root/Library/Lockdown/escrow_records",
    "/private/var/preferences",
    "/private/var/db/lockdown",
    "/private/var/mobile",
    "/private/var/mobile/Library",
    "/private/var/mobile/Library/Preferences",
    "/private/var/mobile/Library/Preferences/com.apple.mobile.ldpair.plist",
    "/private/var/db/com.apple.xpc.launchd",
  };
  vfs_context_t ctx = vfs_context_kernel();
  size_t pos = 0;
  for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]) && pos + 96 < cap; ++i) {
    vnode_t vp = NULLVP;
    int err = vnode_lookup(paths[i], 0, &vp, ctx);
    if (err || !vp) {
      int n = snprintf(out + pos, cap - pos, "%s: err=%d\n", paths[i], err);
      if (n > 0) pos += (size_t)n < (cap - pos) ? (size_t)n : (cap - pos - 1);
      continue;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_data_size);
    err = vnode_getattr(vp, &va, ctx);
    vnode_put(vp);
    if (err) {
      int n = snprintf(out + pos, cap - pos, "%s: getattr=%d\n", paths[i], err);
      if (n > 0) pos += (size_t)n < (cap - pos) ? (size_t)n : (cap - pos - 1);
    } else {
      int n = snprintf(out + pos, cap - pos, "%s: mode=%o uid=%u gid=%u sz=%llu\n",
                       paths[i], (unsigned)va.va_mode, (unsigned)va.va_uid,
                       (unsigned)va.va_gid, (unsigned long long)va.va_data_size);
      if (n > 0) pos += (size_t)n < (cap - pos) ? (size_t)n : (cap - pos - 1);
    }
  }
  return pos;
}

static int has_substr(const char *hay, const char *needle) {
  if (!hay || !needle || !needle[0]) return 0;
  size_t nlen = strlen(needle);
  for (const char *p = hay; *p; ++p) {
    if (strncmp(p, needle, nlen) == 0) return 1;
  }
  return 0;
}

static size_t diag_append(char *out, size_t cap, size_t pos, const char *fmt, ...) {
  if (pos + 1 >= cap) return pos;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(out + pos, cap - pos, fmt, ap);
  va_end(ap);
  if (n > 0) {
    size_t add = (size_t)n;
    if (add >= cap - pos) add = cap - pos - 1;
    pos += add;
  }
  return pos;
}

/* 枚举 /private/var/mobile/Library/Preferences 属主/关键文件与 CrashReporter 中 Preferences 报告（供 62099 'Y' 使用） */
size_t r11_dump_prefs_and_crashes(char *out, size_t cap) {
  if (!out || cap < 128) return 0;
  vfs_context_t ctx = vfs_context_kernel();
  size_t pos = 0;
  const char *pdir = "/private/var/mobile/Library/Preferences";
  vnode_t dir = NULLVP;
  char *buf = IOMallocData(4096);
  char *child = IOMallocData(256);
  if (!buf || !child) {
    if (buf) IOFreeData(buf, 4096);
    if (child) IOFreeData(child, 256);
    return diag_append(out, cap, 0, "nomem\n");
  }
  uint32_t pref_total = 0, bad_uid = 0;
  if (!vnode_lookup(pdir, 0, &dir, ctx) && vnode_vtype(dir) == VDIR) {
    off_t off = 0;
    for (int eof = 0; !eof;) {
      uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
      if (!uio) break;
      uio_addiov(uio, CAST_USER_ADDR_T(buf), 4096);
      int cnt = 0;
      int err = VNOP_READDIR(dir, uio, 0, &eof, &cnt, ctx);
      size_t got = 4096 - (size_t)uio_resid(uio);
      off = uio_offset(uio);
      uio_free(uio);
      if (err || !got) break;
      for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
        const struct dirent *d = (const struct dirent *)(buf + at);
        if (!d->d_reclen) { eof = 1; break; }
        at += d->d_reclen;
        if (!d->d_ino || (d->d_namlen == 1 && d->d_name[0] == '.') || (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
        ++pref_total;
        snprintf(child, 256, "%s/%.*s", pdir, (int)d->d_namlen, d->d_name);
        vnode_t vp = NULLVP;
        if (vnode_lookup(child, 0, &vp, ctx)) continue;
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_mode);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_gid);
        VATTR_WANTED(&va, va_data_size);
        int gerr = vnode_getattr(vp, &va, ctx);
        vnode_put(vp);
        if (gerr) continue;
        int is_bad = (va.va_uid != 501);
        if (is_bad) ++bad_uid;
        int is_key = (has_substr(child, "GlobalPreferences") || has_substr(child, "Accessibility") ||
                      has_substr(child, "UIKit") || has_substr(child, "CoreBrightness") ||
                      has_substr(child, "Preferences.plist") || has_substr(child, "springboard") ||
                      has_substr(child, "uikit"));
        if (is_bad || is_key) {
          pos = diag_append(out, cap, pos, "%s%.*s m=%o u=%u:%u sz=%llu\n",
                            is_bad ? "BAD " : "KEY ",
                            (int)d->d_namlen, d->d_name,
                            (unsigned)(va.va_mode & 07777),
                            (unsigned)va.va_uid, (unsigned)va.va_gid,
                            (unsigned long long)va.va_data_size);
        }
      }
    }
    vnode_put(dir);
    pos = diag_append(out, cap, pos, "PREFS total=%u bad_uid=%u\n", pref_total, bad_uid);
  } else {
    pos = diag_append(out, cap, pos, "PREFS open failed\n");
  }

  /* 列出 CrashReporter 中 Preferences / Accessibility 相关报告并预览最新 Preferences 报告头部 */
  const char *cdir = "/private/var/mobile/Library/Logs/CrashReporter";
  char latest_pref[256] = {0};
  dir = NULLVP;
  if (!vnode_lookup(cdir, 0, &dir, ctx) && vnode_vtype(dir) == VDIR) {
    off_t off = 0;
    uint32_t ctotal = 0;
    for (int eof = 0; !eof;) {
      uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
      if (!uio) break;
      uio_addiov(uio, CAST_USER_ADDR_T(buf), 4096);
      int cnt = 0;
      int err = VNOP_READDIR(dir, uio, 0, &eof, &cnt, ctx);
      size_t got = 4096 - (size_t)uio_resid(uio);
      off = uio_offset(uio);
      uio_free(uio);
      if (err || !got) break;
      for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
        const struct dirent *d = (const struct dirent *)(buf + at);
        if (!d->d_reclen) { eof = 1; break; }
        at += d->d_reclen;
        if (!d->d_ino || (d->d_namlen == 1 && d->d_name[0] == '.') || (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) continue;
        ++ctotal;
        snprintf(child, 256, "%.*s", (int)d->d_namlen, d->d_name);
        if (has_substr(child, "Preferences") || has_substr(child, "Accessibility") || has_substr(child, "SpringBoard")) {
          pos = diag_append(out, cap, pos, "CR %s\n", child);
          if (has_substr(child, "Preferences") && strcmp(child, latest_pref) > 0) {
            strlcpy(latest_pref, child, sizeof(latest_pref));
          }
        }
      }
    }
    vnode_put(dir);
    pos = diag_append(out, cap, pos, "CR_TOTAL=%u\n", ctotal);
  } else {
    pos = diag_append(out, cap, pos, "CR open failed\n");
  }
  if (latest_pref[0] && pos + 200 < cap) {
    snprintf(child, 256, "%s/%s", cdir, latest_pref);
    vnode_t vp = NULLVP;
    if (!vnode_open(child, FREAD, 0, 0, &vp, ctx) && vp) {
      int want = (int)((cap - pos - 64 > 1200) ? 1200 : (cap - pos - 64));
      int resid = want;
      pos = diag_append(out, cap, pos, "--- %s ---\n", latest_pref);
      int rerr = vn_rdwr(UIO_READ, vp, (caddr_t)(out + pos), want, 0, UIO_SYSSPACE,
                         IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
      vnode_close(vp, FREAD, ctx);
      if (!rerr) {
        size_t got = (size_t)(want - resid);
        pos += got;
        out[pos] = 0;
      }
    }
  }
  IOFreeData(child, 256);
  IOFreeData(buf, 4096);
  return pos;
}
