/* WayneBlock -- publishes the eMMC window drivers/WayneSdhci identified as a
 * storage device, so XNU's own IOBlockStorageDriver, IOMedia and the filesystem
 * above it can reach the card.
 *
 * Why the class is hand-written: IOBlockStorageDevice lives in IOStorageFamily,
 * which is loaded at runtime from the boot kext collection, so the kernel exports
 * no such symbol and cannot inherit from it at link time. The class is therefore
 * registered against the superclass only after IOStorageFamily has loaded, and
 * its storage is pinned to the base's own size (the static_assert below) because
 * every override sits on a slot of that base. Two compiler-emitted base lifecycle
 * symbols (IOBlockStorageDevice's constructor and destructor) are aliased to
 * IOService's by the build script -- the constructor only forwards its metaclass
 * and the destructor is empty, and init() is reproduced here.
 *
 * What it claims: the GPT window the boot measured (entry 64, userdata), and
 * nothing else. A device published on a guess would let APFS mount bytes that are
 * not the partition it named, so every geometry number here comes from a read
 * this boot performed.
 *
 * Data writes require the Sdhci driver's current-boot qualification: the
 * measured Data extent and card identity, strictly completed CMD24 transfers,
 * and a verified disabled card cache. The complete request is admitted before
 * any write, so OS, SystemOS and the GPT remain outside the write interface.
 * Reads, writes and synchronization share one lock and bounce buffer.
 *
 * Everything a failure reports goes through `fail`, which panics with one short
 * line naming the step: on this board silence is not a reading.
 */
#define IOKIT_ENABLE_SHARED_PTR 1
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOMedia.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include "../WayneBootLog.h"

/* Two calls this driver needs are deprecated in this SDK: OSSymbol::withCString
 * (the metaclass lookup takes an OSSymbol) and IORegistryEntry::getProperty
 * under the shared-pointer API. Their replacements do not exist for a
 * prelinked archive, and the -Werror build would otherwise refuse them. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier (const char *);
/* The compiler emits this translation unit's static initialiser as
 * __GLOBAL__sub_I_WayneBlock.cpp and files it under __DATA,__mod_init_func, which
 * the kernel would run at boot -- before IOStorageFamily exists, i.e. with a null
 * superclass. scripts/strip-mod-init.py takes the section out of the object and
 * globalises this symbol, and the driver calls it itself after the superclass is
 * looked up. The mangled name is a fact of the toolchain, which is why the
 * build script checks the section and the symbol together. */
void wayne_block_static_init (void) __asm__ ("__GLOBAL__sub_I_WayneBlock.cpp");

/* The stage-word pointers, written once by the driver before it calls in (see the comment at
 * wayne_block_stage_words). */
static volatile uint32_t *gStageWordOut = nullptr;
static volatile uint32_t *gDetailWordOut = nullptr;

/* drivers/WayneSdhci. `ready` is false until a boot has brought the controller up,
 * identified the card and read its GPT entry 64, so this device can never claim a
 * geometry the partition table does not describe. */
bool wayne_emmc_ready (void);
uint64_t wayne_emmc_window_first (void);
uint64_t wayne_emmc_window_count (void);
bool wayne_emmc_read (uint64_t lba, uint32_t blocks, void *buffer);
bool wayne_emmc_writable (void);
bool wayne_emmc_write_allowed (uint64_t lba, uint64_t blocks);
uint32_t wayne_emmc_write (uint64_t lba, uint32_t blocks, const void *buffer);
bool wayne_emmc_synchronize (void);
bool wayne_emmc_cache_known_disabled (void);
void wayne_io_trace_event (uint32_t kind, uint32_t request, uint32_t phase,
                           uint32_t flags, uint64_t block, uint32_t blockCount,
                           uint32_t value0, uint32_t value1);
/* The progress words live in drivers/WayneSdhci and the panic screen samples them, but this
 * archive must not bind them: scripts/build-wayne-block.py audits every kernel symbol this object
 * imports and a stage word is not a driver entry point, so referencing the globals directly makes
 * the build fail closed ("Unresolved imports outside the audited bindings"). The driver therefore
 * hands the two addresses over before it calls in, and both files write the same ladder --
 * this archive continues it from 20, so a panic anywhere in the publish says which call it was
 * inside without widening the audit. */
void wayne_block_stage_words (volatile uint32_t *stage, volatile uint32_t *detail);
void wayne_block_stage_words (volatile uint32_t *stage, volatile uint32_t *detail)
{
  gStageWordOut = stage;
  gDetailWordOut = detail;
}
}

/* The watchdog re-arm entry point is defined in the Sdhci driver (C), so it needs C linkage and a
 * file-scope declaration: a linkage specifier inside a block is not legal C++. */
extern "C" int wayne_log_watchdog_rearm (unsigned int seconds);
extern "C" int wayneLogCaptureCpp (uint32_t offset, uint32_t stage_word);

/* The media-only outcome, printed on the frontier line in bsd_init so it is
 * visible without scrolling. 0 not attempted, 58 no metaclass, 60 alloc,
 * 61 init, 62 attach, 59 registered. */
extern "C" unsigned int wayneMediaResult;
extern "C" unsigned int wayneMediaResult = 0u;


extern "C" void r11_block_paint (uint32_t stage);

static void markStage (uint32_t stage, uint32_t detail = 0)
{
  if (gDetailWordOut) {
    *gDetailWordOut = detail;
  }
  if (gStageWordOut) {
    *gStageWordOut = stage;
  }
  r11_block_paint (stage);
  /* Also say it on the console: publishWindow marks every IOKit call, so the last line names the
   * call that did not return. */
  IOLog ("[wayne-mark] stage=%u detail=%u\n", stage, detail);
}

static uint32_t gIokitTraceCallId = 0u;

static uint32_t iokitTraceBegin (uint32_t phase, uint32_t value0 = 0u, uint32_t value1 = 0u)
{
  const uint32_t callId = __atomic_add_fetch (&gIokitTraceCallId, 1u, __ATOMIC_RELAXED);
  wayne_io_trace_event (WAYNE_IO_TRACE_IOKIT_BEGIN, callId, phase, 0u, 0ull, 0u,
                        value0, value1);
  return callId;
}

static void iokitTraceEnd (uint32_t callId, uint32_t phase, bool success,
                           uint32_t value0 = 0u, uint32_t value1 = 0u)
{
  wayne_io_trace_event (WAYNE_IO_TRACE_IOKIT_END, callId, phase, success ? 1u : 0u,
                        0ull, 0u, value0, value1);
}


static const uint32_t kBlockBytes = 512;static const uint32_t kBlockWords = 128;
/* What the published media announces (Stage C). Read out of the built kernel's __PRELINK_INFO,
 * not guessed: the AppleAPFSContainerScheme personality in com.apple.filesystems.apfs is
 * { IOProviderClass = IOMedia, IOMatchCategory = IOStorage,
 *   Content Hint = 7C3457EF-0000-11AA-AA11-00306543ECAC } (with a Whole variant), and the key is
 * the property name every IOStorage scheme matches on. */
static const char *kApfsContentHint = "7C3457EF-0000-11AA-AA11-00306543ECAC";
static const char *kApfsContainerContentHint = "EF57347C-0000-11AA-AA11-00306543ECAC";
static const char *kContentHintKey = "Content Hint";
static const char *kMockfsMediaUUID = "22222222-2222-2222-2222-222222222222";
static const char *kExpectedRootVolumeUuid = "B07DF049-7AD9-47B5-9F8F-9EE728056398";
static const uint32_t kApfsMaxChildren = 16u;
static const uint32_t kApfsSchemeProbeScore = 2000u;
static const uint32_t kApfsContainerProbeScore = 1000u;
/* 8 blocks per card call: the PIO path costs one command and one response wait
 * per block, and 4 KiB is small enough to be a static buffer rather than a
 * kernel-stack array. */
static const uint32_t kChunkReadBlocks = 512;
static const uint32_t kChunkWriteBlocks = 256;
static uint32_t gChunk[kChunkReadBlocks * kBlockWords];
static uint32_t gWriteChunk[kChunkWriteBlocks * kBlockWords];
/* Lock order: gWriteLock -> gIoLock.
 * gWriteLock serializes multi-chunk writes and synchronize/cache calls with
 * each other and owns gWriteChunk. gIoLock owns gChunk and one card command
 * window (up to 32 KiB @ 50 MHz for reads, or 4 KiB @ 400 kHz for writes),
 * allowing sub-millisecond reads to drain between 4 KiB write chunks. */
static IOLock *gIoLock = nullptr;
static IOLock *gWriteLock = nullptr;
static volatile uint32_t gPendingReaders = 0u;

#include "WayneStorageTiming.h"
static WayneStorageMetric gWriteSpans, gReadLockWaits;
static uint64_t gWriteSpanStart;

extern "C" void wayne_block_io_snapshot(WayneStorageMetric *write, WayneStorageMetric *reader,
                                        uint64_t *activeWrite, uint32_t *pendingReaders)
{
  *write = gWriteSpans;
  *reader = gReadLockWaits;
  *activeWrite = gWriteSpanStart;
  *pendingReaders = __atomic_load_n(&gPendingReaders, __ATOMIC_RELAXED);
}

/* The media this boot published, kept so a later hook can ask whether it ever received a BSD
 * name. v57 got all the way to load_init_program with the device published, and the name is what
 * Stage C needs: APFS can only mount a /dev node. Asking here -- after vfs_mountroot, i.e. after
 * the BSD side is up and IOKit matching had its chance -- distinguishes "the name appears later
 * than bsd_init" from "the name never appears", and those two need different fixes. */
static IOMedia *gWholeMedia = nullptr;
static IOService *gPartitionScheme = nullptr;
extern "C" unsigned int wayneCtorTrace = 0u;

static const OSMetaClass *lookupMetaClass (const char *text);
static bool setDictionaryString (OSDictionary *dictionary, const char *key, const char *value);
static void logApfsEntry (const char *stage, uint32_t index, IOService *entry);
static void logApfsChildren (const char *stage, IOService *parent);

struct WayneApfsContainerJob {
  uint32_t providerIndex;
  IOService *scheme;
  IOService *media;
};

static WayneApfsContainerJob gApfsContainerJob = {0u, nullptr, nullptr};
static thread_call_t gApfsContainerCall = nullptr;
static WayneApfsContainerJob gRamApfsJob = {0u, nullptr, nullptr};
static thread_call_t gRamApfsCall = nullptr;
static WayneApfsContainerJob gSysOsApfsJob = {0u, nullptr, nullptr};
static thread_call_t gSysOsApfsCall = nullptr;

/* AppleAPFSContainer::probe may synchronously wait for APFS I/O and matching. Keep that work
 * off the bsd_init thread so the root-volume wait can continue while the container is built. */
extern "C" void r11_report_media_row (const char *text);

static volatile int gApfsContainerDone = 0;
static volatile int gRamApfsDone = 0;
static IOService *gRamApfsContainer = nullptr;
static volatile int gSysOsApfsDone = 0;
static IOService *gSysOsApfsContainer = nullptr;

static void runApfsContainerProbe (uint32_t providerIndex, IOService *scheme, IOService *apfsMedia)
{
  r11_report_media_row ("apfsC: lookupMeta");
  const OSMetaClass *containerMeta = lookupMetaClass ("AppleAPFSContainer");
  if (!containerMeta) {
    r11_report_media_row ("apfsC: noMeta");
    IOLog ("[wayne-apfs] container metaclass unavailable partition=%u\n", providerIndex);
    return;
  }

  logApfsEntry ("container-provider", 1u, apfsMedia);
  IOLog ("[wayne-apfs] container alloc begin partition=%u\n", providerIndex);
  IOService *container = static_cast<IOService *> (containerMeta->alloc ());
  IOLog ("[wayne-apfs] container alloc end partition=%u result=%u\n", providerIndex,
         container ? 1u : 0u);
  if (!container) {
    r11_report_media_row ("apfsC: noAlloc");
    return;
  }

  OSSharedPtr<OSDictionary> containerProperties = OSDictionary::withCapacity (7u);
  const bool propertiesSet =
      containerProperties &&
      setDictionaryString (containerProperties.get (), "IOClass", "AppleAPFSContainer") &&
      setDictionaryString (containerProperties.get (), "IOMatchCategory", "IOStorage") &&
      setDictionaryString (containerProperties.get (), "IOProviderClass", "IOMedia") &&
      setDictionaryString (containerProperties.get (), "IOUserClientClass", "AppleAPFSUserClient") &&
      setDictionaryString (containerProperties.get (), "CFBundleIdentifier", "com.apple.filesystems.apfs") &&
      setDictionaryString (containerProperties.get (), kContentHintKey,
                           kApfsContainerContentHint);
  OSSharedPtr<OSNumber> containerProbeScore =
      OSNumber::withNumber (kApfsContainerProbeScore, 32);
  const bool scoreSet = containerProbeScore &&
      containerProperties->setObject ("IOProbeScore", containerProbeScore.get ());
  if (!propertiesSet || !scoreSet) {
    r11_report_media_row ("apfsC: noProps");
    IOLog ("[wayne-apfs] container properties incomplete partition=%u\n", providerIndex);
    return;
  }

  r11_report_media_row ("apfsC: init");
  IOLog ("[wayne-apfs] container init begin partition=%u\n", providerIndex);
  const bool containerInitialized = container->init (containerProperties.get ());
  IOLog ("[wayne-apfs] container init end partition=%u result=%u\n", providerIndex,
         containerInitialized ? 1u : 0u);
  if (!containerInitialized) {
    r11_report_media_row ("apfsC: init0");
    return;
  }

  r11_report_media_row ("apfsC: attach");
  IOLog ("[wayne-apfs] container attach begin partition=%u\n", providerIndex);
  const bool containerAttached = container->attach (apfsMedia);
  IOLog ("[wayne-apfs] container attach end partition=%u result=%u\n", providerIndex,
         containerAttached ? 1u : 0u);
  if (!containerAttached) {
    r11_report_media_row ("apfsC: att0");
    return;
  }

  SInt32 containerScore = static_cast<SInt32> (kApfsContainerProbeScore);
  r11_report_media_row ("apfsC: probe");
  IOLog ("[wayne-apfs] container probe begin partition=%u score-seed=%d\n",
         providerIndex, static_cast<int> (containerScore));
  const uint32_t containerProbeCall =
      iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_CONTAINER_PROBE,
                       static_cast<uint32_t> (containerScore), providerIndex);
  IOService *containerMatch = container->probe (apfsMedia, &containerScore);
  iokitTraceEnd (containerProbeCall, WAYNE_IO_TRACE_CALL_APFS_CONTAINER_PROBE,
                 containerMatch != nullptr, static_cast<uint32_t> (containerScore), providerIndex);
  IOLog ("[wayne-apfs] container probe end partition=%u match=%p score=%d\n",
         providerIndex, containerMatch, static_cast<int> (containerScore));
  if (!containerMatch) {
    r11_report_media_row ("apfsC: probe0");
    return;
  }

  r11_report_media_row ("apfsC: start");
  const uint32_t containerStartCall =
      iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_CONTAINER_START, providerIndex);
  const bool containerStarted = container->start (apfsMedia);
  iokitTraceEnd (containerStartCall, WAYNE_IO_TRACE_CALL_APFS_CONTAINER_START,
                 containerStarted, providerIndex);
  IOLog ("[wayne-apfs] container start partition=%u result=%u\n", providerIndex,
         containerStarted ? 1u : 0u);
  if (!containerStarted) {
    r11_report_media_row ("apfsC: start0");
    return;
  }

  r11_report_media_row ("apfsC: register");
  const uint32_t containerRegisterCall =
      iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_CONTAINER_REGISTER, providerIndex);
  container->registerService ();
  iokitTraceEnd (containerRegisterCall, WAYNE_IO_TRACE_CALL_APFS_CONTAINER_REGISTER,
                 true, container->getState (), providerIndex);
  IOLog ("[wayne-apfs] container register-called partition=%u state=%x\n",
         providerIndex, container->getState ());
  logApfsChildren ("container-child", container);
  {
    IOSleep (500);
    char row[256];
    size_t pos = 0;
    int w = snprintf (row, sizeof (row), "apfsC:DONE media:");
    if (w > 0) pos = static_cast<size_t> (w);
    OSSharedPtr<OSDictionary> m = IOService::serviceMatching ("IOMedia");
    OSSharedPtr<OSIterator> it = m ? IOService::getMatchingServices (m.get ()) : nullptr;
    if (it) {
      uint32_t c = 0;
      while (OSObject *o = it->getNextObject ()) {
        if (++c > 32u) break;
        IOService *s = OSDynamicCast (IOService, o);
        if (!s) continue;
        OSSharedPtr<OSObject> b = s->copyProperty ("BSD Name");
        OSString *bs = OSDynamicCast (OSString, b.get ());
        const char *bn = bs ? bs->getCStringNoCopy () : s->getName ();
        if (pos + 2 < sizeof (row)) {
          int n = snprintf (row + pos, sizeof (row) - pos, " %s", bn ? bn : "?");
          if (n > 0) { pos += static_cast<size_t> (n); if (pos >= sizeof (row)) pos = sizeof (row) - 1; }
        }
      }
    }
    r11_report_media_row (row);
  }
  if (providerIndex == 2u) {
    gRamApfsContainer = container;
    gRamApfsDone = 1;
  } else if (providerIndex == 3u) {
    gSysOsApfsContainer = container;
    gSysOsApfsDone = 1;
  } else {
    gApfsContainerDone = 1;
  }
  (void)scheme;
}

static void wayneApfsContainerCall (thread_call_param_t parameter,
                                    __unused thread_call_param_t unused)
{
  WayneApfsContainerJob *job = static_cast<WayneApfsContainerJob *> (parameter);
  IOLog ("[wayne-apfs] async container worker begin partition=%u\n", job->providerIndex);
  runApfsContainerProbe (job->providerIndex, job->scheme, job->media);
  IOLog ("[wayne-apfs] async container worker end partition=%u\n", job->providerIndex);
  if (job->scheme) {
    job->scheme->release ();
    job->scheme = nullptr;
  }
  if (job->media) {
    job->media->release ();
    job->media = nullptr;
  }
}


/* The cheapest possible call into this archive. v43, v44 and v46 all asserted -- and printed no
 * line of this file at all -- while the driver's own code up to the call site booted clean, so
 * the first question about the publish is not what it does but whether code linked from a second
 * static archive runs at all in this prelinked kernel. This returns a constant and touches
 * nothing: a "ping=66" line on the panel means the archive is reachable and everything after it
 * is about the publish, and a crash here means the archive's text is not where the linker said. */
extern "C" int wayne_block_ping (void)
{
  return 0x42;
}


/* ------------------------------------------------------------------ the class */
class WayneBlockDevice : public IOBlockStorageDevice {
public:
  /* The base's metaclass constructor is the only place that can name a runtime
   * superclass, so the class carries its own. */
  class MetaClass : public OSMetaClass {
  public:
    MetaClass ();
    virtual OSObject *alloc () const APPLE_KEXT_OVERRIDE;
  };

  static const OSMetaClass *superClass;   /* set after IOStorageFamily is loaded */
  static MetaClass gMetaClass;

  virtual const OSMetaClass *getMetaClass () const APPLE_KEXT_OVERRIDE { return &gMetaClass; }

  WayneBlockDevice ();
  virtual ~WayneBlockDevice () APPLE_KEXT_OVERRIDE;

  /* The panel stops at stage 40 (publishWindow entered) without reaching 44, which is inside the
   * constructor, so this splits the two halves of `new`: 46/47 say whether the allocation itself
   * returns, and 44/45 (in the constructor) say whether the base constructor chain does. */
  static void *operator new (size_t size)
  {
    markStage (46u);
    void *memory = OSObject::operator new (size);
    markStage (47u, memory ? 1u : 0u);
    return memory;
  }
  static void operator delete (void *memory, size_t size) { OSObject::operator delete (memory, size); }

  virtual bool init (OSDictionary *properties) APPLE_KEXT_OVERRIDE;
  virtual OSObject *getProperty (const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
  virtual IOReturn setProperties (OSObject *properties) APPLE_KEXT_OVERRIDE;

  virtual IOReturn doEjectMedia (void) APPLE_KEXT_OVERRIDE;
  virtual IOReturn doFormatMedia (UInt64 byteCapacity) APPLE_KEXT_OVERRIDE;
  virtual UInt32 doGetFormatCapacities (UInt64 *capacities,
                                        UInt32 capacitiesMaxCount) const APPLE_KEXT_OVERRIDE;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  virtual IOReturn doSynchronizeCache (void) APPLE_KEXT_OVERRIDE;
#pragma clang diagnostic pop

  virtual char *getVendorString (void) APPLE_KEXT_OVERRIDE;
  virtual char *getProductString (void) APPLE_KEXT_OVERRIDE;
  virtual char *getRevisionString (void) APPLE_KEXT_OVERRIDE;
  virtual char *getAdditionalDeviceInfoString (void) APPLE_KEXT_OVERRIDE;

  virtual IOReturn reportBlockSize (UInt64 *blockSize) APPLE_KEXT_OVERRIDE;
  virtual IOReturn reportEjectability (bool *isEjectable) APPLE_KEXT_OVERRIDE;
  virtual IOReturn reportMaxValidBlock (UInt64 *maxBlock) APPLE_KEXT_OVERRIDE;
  virtual IOReturn reportMediaState (bool *mediaPresent,
                                     bool *changedState = 0) APPLE_KEXT_OVERRIDE;
  virtual IOReturn reportRemovability (bool *isRemovable) APPLE_KEXT_OVERRIDE;
  virtual IOReturn reportWriteProtection (bool *isWriteProtected) APPLE_KEXT_OVERRIDE;
  virtual IOReturn getWriteCacheState (bool *enabled) APPLE_KEXT_OVERRIDE;
  virtual IOReturn setWriteCacheState (bool enabled) APPLE_KEXT_OVERRIDE;

  virtual IOReturn doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                                     IOStorageAttributes *attributes,
                                     IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE;

  virtual IOReturn requestIdle (void) APPLE_KEXT_OVERRIDE;
  virtual IOReturn doUnmap (IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
                            IOStorageUnmapOptions options = 0) APPLE_KEXT_OVERRIDE;
  virtual IOReturn doSetPriority (IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
                                  IOStoragePriority priority) APPLE_KEXT_OVERRIDE;
  virtual IOReturn doSynchronize (UInt64 block, UInt64 nblks,
                                  IOStorageSynchronizeOptions options = 0) APPLE_KEXT_OVERRIDE;
  virtual IOReturn doGetProvisionStatus (UInt64 block, UInt64 nblks, UInt32 *extentsCount,
                                         IOBlockStorageProvisionDeviceExtent *extents,
                                         IOStorageGetProvisionStatusOptions options = 0)
                                         APPLE_KEXT_OVERRIDE;
};

const OSMetaClass *WayneBlockDevice::superClass = nullptr;
WayneBlockDevice::MetaClass WayneBlockDevice::gMetaClass;

WayneBlockDevice::MetaClass::MetaClass ()
  : OSMetaClass ("WayneBlockDevice", WayneBlockDevice::superClass, sizeof (WayneBlockDevice))
{
}

OSObject *WayneBlockDevice::MetaClass::alloc () const
{
  return new WayneBlockDevice;
}

WayneBlockDevice::WayneBlockDevice ()
  : IOBlockStorageDevice (&gMetaClass)
{
  /* v53's panel read stage=0x0000002800000000 -- 40 was written and 41 never was, so the panic
   * is inside `new WayneBlockDevice`. These two marks split that: 44 proves operator new and the
   * whole base constructor chain returned, 45 proves this body returned. A photograph that shows
   * 40 but not 44 puts the fault in allocation or in a base constructor; 44 without 45 puts it in
   * the two statements below. */
  markStage (44u);                                     /* 44: the base constructor chain is done */
  /* The aliased base constructor is the only place that would own this pointer;
   * every base method that could read it is overridden here. */
  _expansionData = nullptr;
  gMetaClass.instanceConstructed ();
  markStage (45u);                                     /* 45: the constructor body is done */
}

WayneBlockDevice::~WayneBlockDevice ()
{
}

static_assert (sizeof (WayneBlockDevice) == 0x90, "Exact IOBlockStorageDevice-derived storage");

/* ------------------------------------------------------------- the window table
 *
 * The class layout is pinned to the base, so the geometry lives beside the object
 * in this table rather than inside it. One device, one slot; the lookup runs on
 * every request and never allocates.
 */
struct DeviceWindow {
  const void *device;
  uint32_t first;
  uint32_t sectors;
};

static DeviceWindow gWindow = {nullptr, 0, 0};
static DeviceWindow gSysOsWindow = {nullptr, 0, 0};
static DeviceWindow gPersistWindow = {nullptr, 0, 0};
static const void *gRamDevice = nullptr;
static uint8_t *gRamBase = nullptr;
static uint32_t gRamSectors = 0u;

extern "C" {
int qcom_emmc_write_blocks_locked (uint64_t lba, uint32_t count, const uint8_t *buf);
int qcom_emmc_flush_cache (void);
int qcom_emmc_cache_disabled (void);
extern volatile uint32_t r11_rw_ok;
}

static void registerWindow (const void *device, uint32_t first, uint32_t sectors)
{
  gWindow.device = device;
  gWindow.first = first;
  gWindow.sectors = sectors;
}

static const DeviceWindow *windowFor (const void *device)
{
  if (gWindow.device == device) return &gWindow;
  if (gSysOsWindow.device == device) return &gSysOsWindow;
  if (gPersistWindow.device == device) return &gPersistWindow;
  return nullptr;
}

static uint32_t mediaSectors (const WayneBlockDevice *device)
{
  if (device && device == gRamDevice) {
    return gRamSectors;
  }
  const DeviceWindow *window = windowFor (device);
  return window ? window->sectors : 0;
}

/* ---------------------------------------------------------------- the methods */
bool WayneBlockDevice::init (OSDictionary *properties)
{
  /* The base init only adds the Generic device type, which is what
   * IOBlockStorageDriver's personality matches on, and it does not touch
   * _expansionData; calling IOService::init directly is the same thing. */
  if (!IOService::init (properties)) {
    return false;
  }
  if (gIoLock == nullptr) {
    gIoLock = IOLockAlloc ();
  }
  if (gWriteLock == nullptr) {
    gWriteLock = IOLockAlloc ();
  }
  if (gIoLock == nullptr || gWriteLock == nullptr) {
    return false;
  }
  return setProperty (kIOBlockStorageDeviceTypeKey, kIOBlockStorageDeviceTypeGeneric);
}

OSObject *WayneBlockDevice::getProperty (const OSSymbol *key) const
{
  return IOService::getProperty (key);
}

IOReturn WayneBlockDevice::setProperties (OSObject *properties)
{
  return kIOReturnUnsupported;
}

IOReturn WayneBlockDevice::doEjectMedia (void)
{
  return kIOReturnUnsupported;
}

IOReturn WayneBlockDevice::doFormatMedia (UInt64 byteCapacity)
{
  return kIOReturnUnsupported;
}

UInt32 WayneBlockDevice::doGetFormatCapacities (UInt64 *capacities,
                                                UInt32 capacitiesMaxCount) const
{
  /* A capacity list of zero entries says "no formats", which is the truth for a
   * device that cannot be formatted by this driver. */
  (void) capacities;
  (void) capacitiesMaxCount;
  return 0;
}

static IOReturn synchronizeIo (void)
{
  IOLock *lock = gIoLock;
  IOLock *writeLock = gWriteLock;
  if (!lock || !writeLock) {
    return kIOReturnNotReady;
  }
  IOLockLock (writeLock);
  IOLockLock (lock);
  const bool synchronized = wayne_emmc_synchronize ();
  IOLockUnlock (lock);
  IOLockUnlock (writeLock);
  return synchronized ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn WayneBlockDevice::doSynchronizeCache (void)
{
  if (this == gRamDevice) {
    return kIOReturnSuccess;
  }
  if (this == gPersistWindow.device) {
    IOLock *lock = gIoLock;
    IOLock *writeLock = gWriteLock;
    if (!lock || !writeLock) return kIOReturnNotReady;
    IOLockLock (writeLock);
    IOLockLock (lock);
    const int err = qcom_emmc_flush_cache ();
    IOLockUnlock (lock);
    IOLockUnlock (writeLock);
    return err == 0 ? kIOReturnSuccess : kIOReturnIOError;
  }
  return synchronizeIo ();
}

char *WayneBlockDevice::getVendorString (void)
{
  return const_cast<char *> ("Xiaomi");
}

char *WayneBlockDevice::getProductString (void)
{
  return const_cast<char *> ("Mi 6X eMMC");
}

char *WayneBlockDevice::getRevisionString (void)
{
  return const_cast<char *> ("wayne");
}

char *WayneBlockDevice::getAdditionalDeviceInfoString (void)
{
  return const_cast<char *> ("SDCC1 PIO, 400 kHz identification");
}

IOReturn WayneBlockDevice::reportBlockSize (UInt64 *blockSize)
{
  markStage (72u);
  if (!blockSize) {
    return kIOReturnBadArgument;
  }
  *blockSize = kBlockBytes;
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::reportEjectability (bool *isEjectable)
{
  if (!isEjectable) {
    return kIOReturnBadArgument;
  }
  *isEjectable = false;
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::reportMaxValidBlock (UInt64 *maxBlock)
{
  markStage (73u);
  if (!maxBlock) {
    return kIOReturnBadArgument;
  }
  const uint32_t sectors = mediaSectors (this);
  if (!sectors) {
    return kIOReturnNotReady;
  }
  *maxBlock = static_cast<UInt64> (sectors - 1);
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::reportMediaState (bool *mediaPresent, bool *changedState)
{
  markStage (71u);
  if (!mediaPresent) {
    return kIOReturnBadArgument;
  }
  *mediaPresent = true;
  if (changedState) {
    *changedState = false;
  }
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::reportRemovability (bool *isRemovable)
{
  markStage (70u);
  if (!isRemovable) {
    return kIOReturnBadArgument;
  }
  *isRemovable = false;
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::reportWriteProtection (bool *isWriteProtected)
{
  if (!isWriteProtected) {
    return kIOReturnBadArgument;
  }
  if (this == gRamDevice) {
    *isWriteProtected = false;
    return kIOReturnSuccess;
  }
  if (this == gPersistWindow.device) {
    *isWriteProtected = (r11_rw_ok == 0u);
    return kIOReturnSuccess;
  }
  *isWriteProtected = !wayne_emmc_writable ();
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::getWriteCacheState (bool *enabled)
{
  if (!enabled) {
    return kIOReturnBadArgument;
  }
  if (this == gRamDevice) {
    *enabled = false;
    return kIOReturnSuccess;
  }
  if (this == gPersistWindow.device) {
    *enabled = (qcom_emmc_cache_disabled () == 0);
    return kIOReturnSuccess;
  }
  IOLock *lock = gIoLock;
  if (!lock) {
    return kIOReturnNotReady;
  }
  IOLockLock (lock);
  const bool disabled = wayne_emmc_cache_known_disabled ();
  IOLockUnlock (lock);
  if (!disabled) {
    return kIOReturnNotReady;  /* Unknown state must not look like write-through. */
  }
  *enabled = false;
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::setWriteCacheState (bool enabled)
{
  if (this == gRamDevice) {
    return enabled ? kIOReturnUnsupported : kIOReturnSuccess;
  }
  if (this == gPersistWindow.device) {
    if (enabled) return kIOReturnUnsupported;
    return doSynchronizeCache ();
  }
  if (enabled) {
    return kIOReturnUnsupported;
  }
  IOLock *lock = gIoLock;
  IOLock *writeLock = gWriteLock;
  if (!lock || !writeLock) {
    return kIOReturnNotReady;
  }
  IOLockLock (writeLock);
  IOLockLock (lock);
  /* Cache disable is established and read back by the Sdhci qualification.
   * This interface may confirm that state, but never enables an unknown cache. */
  const bool disabled = wayne_emmc_cache_known_disabled ();
  const bool synchronized = disabled && wayne_emmc_synchronize ();
  IOLockUnlock (lock);
  IOLockUnlock (writeLock);
  return !disabled ? kIOReturnNotReady :
      (synchronized ? kIOReturnSuccess : kIOReturnIOError);
}

IOReturn WayneBlockDevice::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block,
                                            UInt64 nblks, IOStorageAttributes *attributes,
                                            IOStorageCompletion *completion)
{
  /* No transfer is accepted without a completion. Once accepted, every result,
   * including an error after a partial write, completes here exactly once. */
  if (!completion || !completion->action) {
    return kIOReturnBadArgument;
  }
  const IOStorageCompletion callback = *completion;
  static unsigned requests = 0;
  const unsigned request = __atomic_add_fetch (&requests, 1u, __ATOMIC_RELAXED);
  const IODirection direction = buffer ? buffer->getDirection () : kIODirectionNone;
  const bool writing = direction == kIODirectionOut;
  const uint32_t ioFlags = writing ? 2u : 0u;
  const bool traceConsole = request <= 64u;
  if (traceConsole) {
    IOLog ("[wayne-io] request=%u write=%u block=%llu count=%llu length=%llu\n",
           request, writing ? 1u : 0u, block, nblks,
           buffer ? buffer->getLength () : 0ull);
  }
  wayne_io_trace_event (WAYNE_IO_TRACE_REQUEST_ENTER, request, 0u, ioFlags, block,
                        static_cast<uint32_t> (nblks),
                        buffer ? static_cast<uint32_t> (buffer->getLength ()) : 0u, 0u);
  /* FUA is already satisfied by the qualified write-through card path. Static
   * and encrypted flags are hints; this layer moves the supplied bytes intact. */
  (void) attributes;
  IOReturn status = kIOReturnSuccess;
  UInt64 done = 0;
  UInt64 actualByteCount = 0;

  if (this == gRamDevice) {
    if (!buffer || (direction != kIODirectionIn && direction != kIODirectionOut)) {
      status = kIOReturnBadArgument;
    } else if (!gRamBase || !gRamSectors) {
      status = kIOReturnNotReady;
    } else if (block > gRamSectors || nblks > gRamSectors - block ||
               nblks > buffer->getLength () / kBlockBytes) {
      status = kIOReturnBadArgument;
    } else {
      const UInt64 byteOff = block * kBlockBytes;
      const UInt64 byteLen = nblks * kBlockBytes;
      if (!writing) {
        actualByteCount = buffer->writeBytes (0, gRamBase + byteOff, byteLen);
        if (actualByteCount != byteLen) {
          status = kIOReturnNoSpace;
        } else {
          done = nblks;
        }
      } else {
        actualByteCount = buffer->readBytes (0, gRamBase + byteOff, byteLen);
        if (actualByteCount != byteLen) {
          status = kIOReturnUnderrun;
        } else {
          done = nblks;
        }
      }
    }
    callback.action (callback.target, callback.parameter, status, actualByteCount);
    return kIOReturnSuccess;
  }

  const DeviceWindow *window = windowFor (this);
  const uint32_t sectors = window ? window->sectors : 0;
  const uint32_t windowFirst = window ? window->first : 0;

  if (!buffer || (direction != kIODirectionIn && direction != kIODirectionOut)) {
    status = kIOReturnBadArgument;
  } else if (!sectors) {
    status = kIOReturnNotReady;
  } else if (block > sectors || nblks > sectors - block ||
             nblks > buffer->getLength () / kBlockBytes) {
    status = kIOReturnBadArgument;
  } else {
    IOLock *lock = gIoLock;
    IOLock *writeLock = gWriteLock;
    if (!lock || !writeLock) {
      status = kIOReturnNoMemory;
    } else if (!writing) {
      __atomic_add_fetch (&gPendingReaders, 1u, __ATOMIC_ACQ_REL);
      const uint64_t waitingSince = wayneStorageTicks();
      IOLockLock (lock);
      const uint64_t acquiredAt = wayneStorageTicks();
      __atomic_sub_fetch (&gPendingReaders, 1u, __ATOMIC_ACQ_REL);
      wayneStorageFinish(gReadLockWaits, acquiredAt - waitingSince);
      wayne_io_trace_event (WAYNE_IO_TRACE_LOCK_ACQUIRED, request, 0u, ioFlags, block,
                            static_cast<uint32_t> (nblks), 0u, 0u);
      while (status == kIOReturnSuccess && done < nblks) {
        const uint32_t chunk = nblks - done > kChunkReadBlocks ? kChunkReadBlocks :
            static_cast<uint32_t> (nblks - done);
        const uint32_t bytes = chunk * kBlockBytes;
        const UInt64 offset = done * kBlockBytes;
        const UInt64 cardBlock = static_cast<UInt64> (windowFirst) + block + done;
        wayne_io_trace_event (WAYNE_IO_TRACE_CARD_BEGIN, request,
                              static_cast<uint32_t> (done), ioFlags, cardBlock, chunk, bytes, 0u);
        if (!wayne_emmc_read (cardBlock, chunk, gChunk)) {
          status = kIOReturnIOError;
        } else {
          const UInt64 copied = buffer->writeBytes (offset, gChunk, bytes);
          if (copied <= bytes) {
            actualByteCount += copied;
          }
          if (copied != bytes) {
            status = kIOReturnNoSpace;
          } else {
            done += chunk;
          }
        }
        wayne_io_trace_event (WAYNE_IO_TRACE_CARD_END, request,
                              static_cast<uint32_t> (done),
                              ioFlags | (status == kIOReturnSuccess ? 1u : 0u),
                              cardBlock, chunk, static_cast<uint32_t> (status), 0u);
      }
      IOLockUnlock (lock);
    } else {
      IOLockLock (writeLock);
      wayne_io_trace_event (WAYNE_IO_TRACE_LOCK_ACQUIRED, request, 0u, ioFlags, block,
                            static_cast<uint32_t> (nblks), 0u, 0u);
      /* Admit the entire request before copying or issuing any write. A request
       * straddling Data's end must not write its legal prefix. The controller
       * rechecks admission for each chunk, including current write readiness. */
      const bool isPersist = (this == gPersistWindow.device);
      IOLockLock (lock);
      const bool allowed = (nblks == 0u) ||
          (isPersist ? (r11_rw_ok > 0u) :
           wayne_emmc_write_allowed (static_cast<UInt64> (windowFirst) + block, nblks));
      IOLockUnlock (lock);
      if (!allowed) {
        status = kIOReturnNotWritable;
      }
      while (status == kIOReturnSuccess && done < nblks) {
        const uint32_t chunk = nblks - done > kChunkWriteBlocks ? kChunkWriteBlocks :
            static_cast<uint32_t> (nblks - done);
        const uint32_t bytes = chunk * kBlockBytes;
        const UInt64 offset = done * kBlockBytes;
        const UInt64 cardBlock = static_cast<UInt64> (windowFirst) + block + done;
        if (buffer->readBytes (offset, gWriteChunk, bytes) != bytes) {
          status = kIOReturnUnderrun;
          break;  /* A partially filled bounce buffer is never sent to the card. */
        }
        /* Fast 50 MHz 8-bit CMD23+CMD25 writes: no artificial 1 ms sleep per chunk */
        IOLockLock (lock);
        const uint64_t writeStart = wayneStorageTicks();
        gWriteSpanStart = writeStart;
        wayne_io_trace_event (WAYNE_IO_TRACE_CARD_BEGIN, request,
                              static_cast<uint32_t> (done), ioFlags, cardBlock, chunk, bytes, 0u);
        if (isPersist) {
          const int werr = qcom_emmc_write_blocks_locked (
              cardBlock, chunk, reinterpret_cast<const uint8_t *> (gWriteChunk));
          if (werr == 0) {
            done += chunk;
            actualByteCount += static_cast<UInt64> (chunk) * kBlockBytes;
          } else {
            status = kIOReturnIOError;
          }
        } else {
          const uint32_t written = wayne_emmc_write (cardBlock, chunk, gWriteChunk);
          if (written <= chunk) {
            done += written;
            actualByteCount += static_cast<UInt64> (written) * kBlockBytes;
          }
          /* The card may have committed all blocks before a subsequent clock
           * restore/recovery failure revoked the write path. Preserve the byte
           * count, but report that failure and stop before another chunk. */
          if (written != chunk || !wayne_emmc_writable ()) {
            status = kIOReturnIOError;
          }
        }
        wayne_io_trace_event (WAYNE_IO_TRACE_CARD_END, request,
                              static_cast<uint32_t> (done),
                              ioFlags | (status == kIOReturnSuccess ? 1u : 0u),
                              cardBlock, chunk, static_cast<uint32_t> (status), 0u);
        wayneStorageFinish(gWriteSpans, wayneStorageTicks() - writeStart, &gWriteSpanStart);
        IOLockUnlock (lock);
      }
      IOLockUnlock (writeLock);
    }
  }

  wayne_io_trace_event (WAYNE_IO_TRACE_REQUEST_DONE, request, static_cast<uint32_t> (done),
                        ioFlags, block, static_cast<uint32_t> (nblks),
                        static_cast<uint32_t> (status), static_cast<uint32_t> (done));
  if (traceConsole) {
    IOLog ("[wayne-io] result=%08x blocks=%llu bytes=%llu\n",
           static_cast<unsigned> (status), done, actualByteCount);
  }
  /* IOBlockStorageDriver::executeRequest completes again on a non-success return.
   * Returning success here means the request was accepted; callback carries its
   * real result and committed/copied byte count. The lock is released first so
   * a completion may submit another operation without deadlocking. */
  callback.action (callback.target, callback.parameter, status, actualByteCount);
  wayne_io_trace_event (WAYNE_IO_TRACE_COMPLETION_END, request,
                        static_cast<uint32_t> (done), ioFlags, block,
                        static_cast<uint32_t> (nblks), static_cast<uint32_t> (status), 0u);
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::requestIdle (void)
{
  return kIOReturnSuccess;
}

IOReturn WayneBlockDevice::doUnmap (IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
                                    IOStorageUnmapOptions options)
{
  (void) extents;
  (void) extentsCount;
  (void) options;
  return kIOReturnUnsupported;
}

IOReturn WayneBlockDevice::doSetPriority (IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
                                          IOStoragePriority priority)
{
  (void) extents;
  (void) extentsCount;
  (void) priority;
  return kIOReturnUnsupported;
}

IOReturn WayneBlockDevice::doSynchronize (UInt64 block, UInt64 nblks,
                                          IOStorageSynchronizeOptions options)
{
  if (this == gRamDevice) {
    return kIOReturnSuccess;
  }
  const UInt64 sectors = mediaSectors (this);
  if (!sectors) {
    return kIOReturnNotReady;
  }
  if ((options & kIOStorageSynchronizeOptionReserved) != 0u ||
      block > sectors || nblks > sectors - block) {
    return kIOReturnBadArgument;
  }
  /* Flushing the card also satisfies a barrier-only request, and includes all
   * prior requests even when the caller gives a restricted range. */
  if (this == gPersistWindow.device) {
    return doSynchronizeCache ();
  }
  return synchronizeIo ();
}

IOReturn WayneBlockDevice::doGetProvisionStatus (UInt64 block, UInt64 nblks,
                                                 UInt32 *extentsCount,
                                                 IOBlockStorageProvisionDeviceExtent *extents,
                                                 IOStorageGetProvisionStatusOptions options)
{
  (void) block;
  (void) nblks;
  (void) options;
  if (extentsCount) {
    *extentsCount = 0;
  }
  (void) extents;
  return kIOReturnUnsupported;
}

/* ------------------------------------------------------------------ publishing */
static const OSMetaClass *lookupMetaClass (const char *text)
{
  /* withCString hands back an OSPtr under this SDK, so the lookup is written the
   * way the kernel's own drivers write it. */
  OSSharedPtr<const OSSymbol> name = OSSymbol::withCString (text);
  return name ? OSMetaClass::getMetaClassWithName (name.get ()) : nullptr;
}

static bool setDictionaryString (OSDictionary *dictionary, const char *key, const char *value)
{
  OSSharedPtr<OSString> text = OSString::withCString (value);
  return text && dictionary->setObject (key, text.get ());
}

static bool uuidTextEqualsIgnoreCase (const char *actual, const char *expected)
{
  if (!actual || !expected) {
    return false;
  }
  for (uint32_t index = 0u; index <= 36u; index++) {
    unsigned char left = static_cast<unsigned char> (actual[index]);
    unsigned char right = static_cast<unsigned char> (expected[index]);
    if (left >= 'a' && left <= 'z') { left = static_cast<unsigned char> (left - ('a' - 'A')); }
    if (right >= 'a' && right <= 'z') { right = static_cast<unsigned char> (right - ('a' - 'A')); }
    if (left != right) {
      return false;
    }
    if (left == '\0') {
      return true;
    }
  }
  return false;
}

static bool classNameMatches (const char *actual, const char *expected)
{
  if (!actual || !expected) {
    return false;
  }
  uint32_t index = 0u;
  while (actual[index] && expected[index] && actual[index] == expected[index]) {
    index++;
  }
  return actual[index] == '\0' && expected[index] == '\0';
}

static bool isIOMediaEntry (IOService *entry)
{
  const OSMetaClass *meta = entry ? entry->getMetaClass () : nullptr;
  for (uint32_t depth = 0u; depth < 16u && meta; depth++) {
    if (classNameMatches (meta->getClassName (), "IOMedia")) {
      return true;
    }
    meta = meta->getSuperClass ();
  }
  return false;
}

static void logApfsEntry (const char *stage, uint32_t index, IOService *entry)
{
  if (!entry) {
    return;
  }
  const char *className = entry->getMetaClass ()->getClassName ();
  const char *entryName = entry->getName ();
  char path[512] = {};
  int pathLength = static_cast<int> (sizeof (path));
  const bool hasPath = entry->getPath (path, &pathLength, gIOServicePlane);
  if (!hasPath) {
    path[0] = '\0';
  }

  if (!isIOMediaEntry (entry)) {
    OSString *hint = OSDynamicCast (OSString, entry->getProperty (kContentHintKey));
    IOLog ("[wayne-apfs] stage=%s index=%u class=%s name=%s state=%x hint=%s path=%s\n", stage, index,
           className ? className : "?", entryName ? entryName : "?",
           entry->getState (), hint ? hint->getCStringNoCopy () : "?",
           hasPath ? path : "<unavailable>");
    return;
  }

  IOMedia *media = static_cast<IOMedia *> (entry);
  OSString *uuid = OSDynamicCast (OSString, media->getProperty ("UUID"));
  OSString *bsdName = OSDynamicCast (OSString, media->getProperty ("BSD Name"));
  OSString *hint = OSDynamicCast (OSString, media->getProperty (kContentHintKey));
  const char *uuidText = uuid ? uuid->getCStringNoCopy () : nullptr;
  const char *bsdText = bsdName ? bsdName->getCStringNoCopy () : nullptr;
  const bool isRoot = uuidTextEqualsIgnoreCase (uuidText, kExpectedRootVolumeUuid);
  IOLog ("[wayne-apfs] stage=%s index=%u class=%s name=%s state=%x hint=%s uuid=%s bsd=%s bytes=%llu root=%u path=%s\n",
         stage, index, className ? className : "?", entryName ? entryName : "?",
         media->getState (), hint ? hint->getCStringNoCopy () : "?",
         uuidText ? uuidText : "?", bsdText ? bsdText : "?",
         static_cast<unsigned long long> (media->getSize ()), isRoot ? 1u : 0u,
         hasPath ? path : "<unavailable>");
}

static void logApfsChildren (const char *stage, IOService *parent)
{
  if (!parent) {
    IOLog ("[wayne-apfs] stage=%s parent=null\n", stage);
    return;
  }
  OSSharedPtr<OSIterator> children = parent->getChildIterator (gIOServicePlane);
  if (!children) {
    IOLog ("[wayne-apfs] stage=%s child-iterator=unavailable\n", stage);
    return;
  }

  uint32_t count = 0u;
  while (count < kApfsMaxChildren) {
    OSObject *object = children->getNextObject ();
    if (!object) {
      break;
    }
    IOService *entry = OSDynamicCast (IOService, object);
    if (entry) {
      logApfsEntry (stage, count + 1u, entry);
    } else {
      IOLog ("[wayne-apfs] stage=%s index=%u non-service-class=%s\n", stage, count + 1u,
             object->getMetaClass ()->getClassName ());
    }
    count++;
  }
  IOLog ("[wayne-apfs] stage=%s children=%u limit-reached=%u\n", stage, count,
         count == kApfsMaxChildren ? 1u : 0u);
}

__attribute__ ((noreturn)) static void fail (const char *step, uint64_t value)
{
  panic ("WayneBlock: %s=%llu", step, value);
}

static IOMedia *publishWindow (uint32_t first, uint32_t sectors, WayneBlockDevice **clientOut)
{
  /* v51's photograph: stage=0x0000001900000000, i.e. 25 with detail 0 -- postModLoad returned,
   * so the runtime metaclass machinery in this prelinked kernel works and the assertion is
   * inside this function. One mark per call below, because the question is now which of the six
   * IOKit calls trips ipc_voucher.c:1588 (a registration that is only legal before Mach IPC
   * starts), and that answer decides whether the device can be published here at all or has to
   * wait for a later boot phase. */
  /* v52's photograph: still stage=0x0000001900000000 -- 25, so even the first mark inside
   * publishWindow (30, after new + init + registerWindow) never ran. The marking therefore
   * moves one level in: 40 says publishWindow was entered at all, and 41-43 separate the three
   * calls made before 30. That matters because the assertion is ipc_voucher.c:1588, whose only
   * callers in this kernel are the boot-time *_init routines (bank_init, ipc_importance_init,
   * ipc_pthread_priority_init), i.e. something in this path re-runs an IPC init sequence rather
   * than doing anything storage-shaped. */
  markStage (40u);                                     /* 40: publishWindow entered */
  /* The early arming is gone by now (kexts are running), so re-arm here: if this publish is
   * where the boot stops, the device resets back to recovery by itself instead of needing a
   * manual reboot. 25 s, not 180: the bite count register holds 20 bits at 32765 Hz, so
   * anything above 31 s made rearm return 0 before any register write (180 s = 5,897,700
   * ticks). That, not "late APSS writes are ignored" (§333), is why this never fired. */
  {
    if (wayne_log_watchdog_rearm (25u)) {
      IOLog ("[wayne-wdt] re-armed for this publish\n");
    } else {
      IOLog ("[wayne-wdt] re-arm refused\n");
    }
  }
  wayneCtorTrace = 1u;
  WayneBlockDevice *device = new WayneBlockDevice;
  wayneCtorTrace = 0u;
  markStage (41u, device ? 1u : 0u);                   /* 41: the object was constructed */
  IOPlatformExpert *platform = IOService::getPlatform ();
  markStage (42u, platform ? 1u : 0u);                 /* 42: the platform expert was found */
  if (!device || !device->init (nullptr)) {
    fail ("device", 0);
  }
  markStage (43u);                                     /* 43: init(nullptr) returned */
  registerWindow (device, first, sectors);
  markStage (30u, platform ? 1u : 0u);                 /* 30: device allocated and initialised */
  bool deviceAttached = false;
  if (platform) {
    const uint32_t callId = iokitTraceBegin (WAYNE_IO_TRACE_CALL_DEVICE_ATTACH);
    deviceAttached = device->attach (platform);
    iokitTraceEnd (callId, WAYNE_IO_TRACE_CALL_DEVICE_ATTACH, deviceAttached);
  }
  if (!platform || !deviceAttached) {
    fail ("attach", 0);
  }
  markStage (31u);                                     /* 31: attached to the platform */
  const uint32_t deviceStartCall = iokitTraceBegin (WAYNE_IO_TRACE_CALL_DEVICE_START);
  const bool deviceStarted = device->start (platform);
  iokitTraceEnd (deviceStartCall, WAYNE_IO_TRACE_CALL_DEVICE_START, deviceStarted);
  if (!deviceStarted) {
    fail ("start", 0);
  }
  markStage (32u);                                     /* 32: device started */
  /* IOBlockStorageDriver is the class that turns this device into an IOMedia;
   * it lives in the same runtime kext, so it is looked up, not linked. */
  const OSMetaClass *driverMeta = lookupMetaClass ("IOBlockStorageDriver");
  markStage (33u, driverMeta ? static_cast<uint32_t> (driverMeta->getClassSize ()) : 0u);
  IOService *driver = driverMeta ? static_cast<IOService *> (driverMeta->alloc ()) : nullptr;
  if (!driver || !driver->init (nullptr)) {
    fail ("driver-init", 0);
  }
  markStage (34u);                                     /* 34: the driver class is instantiable */
  const uint32_t driverAttachCall = iokitTraceBegin (WAYNE_IO_TRACE_CALL_DRIVER_ATTACH);
  const bool driverAttached = driver->attach (device);
  iokitTraceEnd (driverAttachCall, WAYNE_IO_TRACE_CALL_DRIVER_ATTACH, driverAttached);
  if (!driverAttached) {
    fail ("driver-attach", 0);
  }
  markStage (35u);                                     /* 35: IOBlockStorageDriver attached */
  const uint32_t driverStartCall = iokitTraceBegin (WAYNE_IO_TRACE_CALL_DRIVER_START);
  const bool driverStarted = driver->start (device);
  iokitTraceEnd (driverStartCall, WAYNE_IO_TRACE_CALL_DRIVER_START, driverStarted);
  if (!driverStarted) {
    markStage (75u);
    fail ("driver-start", 0);
  }
  markStage (36u);                                     /* 36: IOBlockStorageDriver started */
  IORegistryEntry *mediaEntry = driver->getChildEntry (gIOServicePlane);
  IOMedia *whole = mediaEntry ? static_cast<IOMedia *> (mediaEntry->metaCast ("IOMedia")) : nullptr;
  if (!whole || whole->getSize () / kBlockBytes != sectors) {
    fail ("media", whole ? whole->getSize () / kBlockBytes : 0);
  }
  markStage (37u, static_cast<uint32_t> (whole->getSize () / kBlockBytes));  /* 37: the media exists */
  /* Stage C: tell IOKit what this media carries. The APFS kext's container scheme is the only
   * personality in this kernel that matches { IOProviderClass = IOMedia, IOMatchCategory =
   * IOStorage, Content Hint = 7C3457EF-0000-11AA-AA11-00306543ECAC } (read out of the built
   * kernel's __PRELINK_INFO), and IOMedia is a registry entry, so setting the property here is
   * what makes the scheme claim the media -- the same way a partition scheme sets the content of
   * the media it publishes. It goes on before IOBlockStorageDriver's media is matched, because
   * that matching happens after this publish returns (v58's name took until load_init_program).
   * A false return is not fatal: the media is still published, the boot just keeps the ramdisk. */
  unsigned mockfs = 0;
  const bool skipHint = PE_parse_boot_argn ("offline-mockfs", &mockfs, sizeof (mockfs)) && mockfs != 0;
  OSSharedPtr<OSString> hint = skipHint ? nullptr : OSString::withCString (kApfsContentHint);
  const bool announced = hint && whole->setProperty (kContentHintKey, hint.get ());
  if (skipHint) {
    /* offline-mockfs: no APFS claim, but the ADT root-matching wait still needs this UUID. */
    OSSharedPtr<OSString> uuid = OSString::withCString (kMockfsMediaUUID);
    const bool uuidSet = uuid && whole->setProperty ("UUID", uuid.get ());
    markStage (39u, uuidSet ? 1u : 0u);
    IOLog ("[wayne-block] mockfs UUID property=%u\n", uuidSet ? 1u : 0u);
  }
  markStage (38u, announced ? 1u : 0u);                /* 38: the content hint was announced */
  IOLog ("[wayne-block] content hint apfs=%u%s\n", announced ? 1u : 0u,
           skipHint ? " (offline-mockfs: no claim)" : "");
  *clientOut = device;
  uint32_t gpt = 0u;
  if (PE_parse_boot_argn ("wayne-gpt-scheme", &gpt, sizeof (gpt)) && gpt == 1u) {
    whole->removeProperty (kContentHintKey);
    const OSMetaClass *schemeMeta = lookupMetaClass ("IOGUIDPartitionScheme");
    IOService *scheme = schemeMeta ? static_cast<IOService *> (schemeMeta->alloc ()) : nullptr;
    IOLog ("[wayne-gpt] scheme allocated=%u\n", scheme ? 1u : 0u);
    SInt32 score = 0;
    OSSharedPtr<OSDictionary> schemeProperties = OSDictionary::withCapacity (4u);
    if (schemeProperties) {
      setDictionaryString (schemeProperties.get (), "IOClass", "IOGUIDPartitionScheme");
      setDictionaryString (schemeProperties.get (), "IOMatchCategory", "IOStorage");
      setDictionaryString (schemeProperties.get (), "Content Mask", "GUID_partition_scheme");
    }
    bool schemeInitialized = false;
    if (scheme && schemeProperties) {
      const uint32_t callId = iokitTraceBegin (WAYNE_IO_TRACE_CALL_GPT_SCHEME_INIT);
      schemeInitialized = scheme->init (schemeProperties.get ());
      iokitTraceEnd (callId, WAYNE_IO_TRACE_CALL_GPT_SCHEME_INIT, schemeInitialized);
    }
    bool schemeAttached = false;
    if (schemeInitialized) {
      const uint32_t callId = iokitTraceBegin (WAYNE_IO_TRACE_CALL_GPT_SCHEME_ATTACH);
      schemeAttached = scheme->attach (whole);
      iokitTraceEnd (callId, WAYNE_IO_TRACE_CALL_GPT_SCHEME_ATTACH, schemeAttached);
    }
    if (!scheme || !schemeProperties || !schemeInitialized || !schemeAttached) {
      IOLog ("[wayne-gpt] scheme init/attach failed\n");
      return whole;
    }
    const uint32_t probeCall = iokitTraceBegin (WAYNE_IO_TRACE_CALL_GPT_SCHEME_PROBE, 0u);
    IOService *probe = scheme->probe (whole, &score);
    iokitTraceEnd (probeCall, WAYNE_IO_TRACE_CALL_GPT_SCHEME_PROBE, probe != nullptr,
                   static_cast<uint32_t> (score));
    IOLog ("[wayne-gpt] probe returned=%p score=%d\n", probe, static_cast<int> (score));
    if (!probe) {
      IOLog ("[wayne-gpt] probe/start failed\n");
      return whole;
    }
    const uint32_t startCall = iokitTraceBegin (WAYNE_IO_TRACE_CALL_GPT_SCHEME_START);
    const bool schemeStarted = scheme->start (whole);
    iokitTraceEnd (startCall, WAYNE_IO_TRACE_CALL_GPT_SCHEME_START, schemeStarted);
    if (!schemeStarted) {
      IOLog ("[wayne-gpt] probe/start failed\n");
      return whole;
    }
    gPartitionScheme = scheme;
    const uint32_t registerSchemeCall =
        iokitTraceBegin (WAYNE_IO_TRACE_CALL_GPT_SCHEME_REGISTER);
    scheme->registerService ();
    iokitTraceEnd (registerSchemeCall, WAYNE_IO_TRACE_CALL_GPT_SCHEME_REGISTER, true,
                   scheme->getState ());
    const uint32_t registerWholeCall = iokitTraceBegin (WAYNE_IO_TRACE_CALL_WHOLE_REGISTER);
    whole->registerService ();
    iokitTraceEnd (registerWholeCall, WAYNE_IO_TRACE_CALL_WHOLE_REGISTER, true,
                   whole->getState ());
    IOLog ("[wayne-gpt] partition scheme started score=%d\n", static_cast<int> (score));
    OSSharedPtr<OSIterator> children = scheme->getChildIterator (gIOServicePlane);
    unsigned childCount = 0u;
    if (children) {
      while (OSObject *child = children->getNextObject ()) {
        IORegistryEntry *entry = OSDynamicCast (IORegistryEntry, child);
        IOLog ("[wayne-gpt] child=%u name=%s class=%s\n", ++childCount,
               entry ? entry->getName () : "?", child->getMetaClass ()->getClassName ());
      }
    }
    IOLog ("[wayne-gpt] children=%u\n", childCount);
  }
  return whole;
}

/* ------------------------------------------------------- the media-only publish
 *
 * IOFindBSDRoot only needs an IOMedia in the registry, and the storage-device stack is exactly
 * where this build stops (the IOBlockStorageDevice base constructor chain, in the prelinked
 * kext). This path therefore builds the media directly and registers it under the platform, with
 * one mark per call so a stop names its step.
 */
static bool publishMediaOnly (uint32_t first, uint32_t sectors)
{
  IOMedia *media;
  IOService *platform;
  const OSMetaClass *mediaMeta = lookupMetaClass ("IOMedia");
  markStage (50u, mediaMeta ? 1u : 0u);               /* 50: IOMedia metaclass found */
  if (!mediaMeta) {
    IOLog ("[wayne-media] IOMedia is not registered\n");
wayneMediaResult = 58u;
    wayneLogCaptureCpp (30u, 58u);
    return false;
  }
  media = static_cast<IOMedia *> (mediaMeta->alloc ());
  markStage (51u, media ? 1u : 0u);                   /* 51: the media was allocated */
  if (!media) {
wayneMediaResult = 60u;
    wayneLogCaptureCpp (30u, 60u);
    return false;
  }
  /* init(base, size, preferredBlockSize, attributes, isWhole, isWritable, contentHint,
   * properties): the media is the whole card window, so base is zero within the provider. */
  if (!media->init (0ull,
                    static_cast<UInt64> (sectors) * kBlockBytes,
                    kBlockBytes,
                    0u,
                    true,
                    false,  /* Registry-only diagnostic media has no writer. */
                    kApfsContentHint,
                    nullptr)) {
    IOLog ("[wayne-media] media init failed\n");
wayneMediaResult = 61u;
    wayneLogCaptureCpp (30u, 61u);
    return false;
  }
  markStage (52u);                                    /* 52: the media is initialised */
  platform = IOService::getPlatform ();
  if (!platform || !media->attach (platform)) {
    IOLog ("[wayne-media] media attach failed platform=%p\n", platform);
    wayneMediaResult = 62u;
    wayneLogCaptureCpp (30u, 58u); /* wayne-media-outcome: attach failed */
    return false;
  }
  markStage (53u);                                    /* 53: the media is attached */
  {
    char nameArg[32];
    OSSharedPtr<OSString> bsdName;
    if (PE_parse_boot_argn ("wayne-media-name", nameArg, sizeof (nameArg))) {
      bsdName = OSString::withCString (nameArg);
    } else {
      bsdName = OSString::withCString ("disk0");
    }
    if (bsdName && media->setProperty ("BSD Name", bsdName.get ())) {
      IOLog ("[wayne-media] bsd name set\n");
    } else {
      IOLog ("[wayne-media] bsd name not set\n");
    }
  }
  media->registerService ();
  markStage (54u);                                    /* 54: the media is registered */
  gWholeMedia = media;
  IOLog ("[wayne-media] published first=%u sectors=%u\n", first, sectors);
  wayneMediaResult = 59u;
  wayneLogCaptureCpp (31u, 59u); /* wayne-media-outcome: registered */
  return true;
}

/* One entry point, called right after drivers/WayneSdhci has proven the card.
 * Mode 0 (or an absent argument) publishes nothing: a storage device is a claim,
 * and a boot that has not measured the window has nothing to claim. */
extern "C" void wayne_block_run (void)
{
  static bool published = false;
  if (published) {
    uint32_t apfsProbe = 0u;
    if (PE_parse_boot_argn ("wayne-apfs-probe", &apfsProbe, sizeof (apfsProbe)) &&
        (apfsProbe == 1u || apfsProbe == 2u) &&
        gPartitionScheme != nullptr) {
      static bool probed = false;
      if (!probed) {
        probed = true;
        const OSMetaClass *schemeMeta = lookupMetaClass ("AppleAPFSContainerScheme");
        OSSharedPtr<OSIterator> providers = gPartitionScheme->getChildIterator (gIOServicePlane);
        if (!schemeMeta) {
          IOLog ("[wayne-apfs] scheme metaclass unavailable\n");
        } else if (!providers) {
          IOLog ("[wayne-apfs] partition iterator unavailable\n");
        } else {
          uint32_t providerCount = 0u;
          while (providerCount < kApfsMaxChildren) {
            OSObject *object = providers->getNextObject ();
            if (!object) { break; }
            const uint32_t providerIndex = ++providerCount;
            IOService *provider = OSDynamicCast (IOService, object);
            if (!provider) {
              IOLog ("[wayne-apfs] partition index=%u non-service-class=%s\n", providerIndex,
                     object->getMetaClass ()->getClassName ());
              continue;
            }
            logApfsEntry ("partition", providerIndex, provider);

            IOService *scheme = static_cast<IOService *> (schemeMeta->alloc ());
            if (!scheme) {
              IOLog ("[wayne-apfs] scheme alloc failed partition=%u\n", providerIndex);
              continue;
            }
            OSSharedPtr<OSDictionary> properties = OSDictionary::withCapacity (5u);
            if (!properties) {
              IOLog ("[wayne-apfs] scheme properties alloc failed partition=%u\n", providerIndex);
              continue;
            }
            const bool schemePropertiesSet =
                setDictionaryString (properties.get (), "IOClass", "AppleAPFSContainerScheme") &&
                setDictionaryString (properties.get (), "IOMatchCategory", "IOStorage") &&
                setDictionaryString (properties.get (), "CFBundleIdentifier", "com.apple.filesystems.apfs") &&
                setDictionaryString (properties.get (), "IOProviderClass", "IOMedia");
            OSSharedPtr<OSNumber> schemeProbeScore =
                OSNumber::withNumber (kApfsSchemeProbeScore, 32);
            if (!schemePropertiesSet || !schemeProbeScore ||
                !properties->setObject ("IOProbeScore", schemeProbeScore.get ())) {
              IOLog ("[wayne-apfs] scheme properties incomplete partition=%u\n", providerIndex);
              continue;
            }

            const bool schemeInitialized = scheme->init (properties.get ());
            IOLog ("[wayne-apfs] scheme init partition=%u result=%u\n", providerIndex,
                   schemeInitialized ? 1u : 0u);
            if (!schemeInitialized) { continue; }
            const bool schemeAttached = scheme->attach (provider);
            IOLog ("[wayne-apfs] scheme attach partition=%u result=%u\n", providerIndex,
                   schemeAttached ? 1u : 0u);
            if (!schemeAttached) { continue; }

            /* A zero score selects APFS's mount_apfs media path.
             * Use the original personality score for automatic container matching. */
            SInt32 score = static_cast<SInt32> (kApfsSchemeProbeScore);
            IOLog ("[wayne-apfs] scheme probe begin partition=%u score-seed=%d\n", providerIndex,
                   static_cast<int> (score));
            const uint32_t schemeProbeCall =
                iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_SCHEME_PROBE,
                                 static_cast<uint32_t> (score), providerIndex);
            IOService *schemeMatch = scheme->probe (provider, &score);
            iokitTraceEnd (schemeProbeCall, WAYNE_IO_TRACE_CALL_APFS_SCHEME_PROBE,
                           schemeMatch != nullptr, static_cast<uint32_t> (score), providerIndex);
            IOLog ("[wayne-apfs] scheme probe end partition=%u match=%p score=%d\n", providerIndex,
                   schemeMatch, static_cast<int> (score));
            if (!schemeMatch) {
              logApfsChildren ("scheme-probe-miss", scheme);
              continue;
            }
            const uint32_t schemeStartCall =
                iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_SCHEME_START, providerIndex);
            const bool schemeStarted = scheme->start (provider);
            iokitTraceEnd (schemeStartCall, WAYNE_IO_TRACE_CALL_APFS_SCHEME_START,
                           schemeStarted, providerIndex);
            IOLog ("[wayne-apfs] scheme start partition=%u result=%u\n", providerIndex,
                   schemeStarted ? 1u : 0u);
            if (!schemeStarted) {
              logApfsChildren ("scheme-start-failed", scheme);
              continue;
            }
            const uint32_t schemeRegisterCall =
                iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER, providerIndex);
            scheme->registerService ();
            iokitTraceEnd (schemeRegisterCall, WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER, true,
                           scheme->getState (), providerIndex);
            IOLog ("[wayne-apfs] scheme register-called partition=%u state=%x\n", providerIndex,
                   scheme->getState ());
            logApfsChildren ("scheme-child", scheme);

            /* Matching normally runs from the registration worker.  Keep one explicit,
             * separately gated synchronous retry for diagnosis: it is disabled by default so
             * the verified mode1 path keeps its asynchronous behavior.  Only children that have
             * not reached the registered state are retried after the scheme itself. */
            unsigned rematchSync = 0u;
            const bool rematchSyncEnabled =
                PE_parse_boot_argn ("wayne-apfs-rematch-sync", &rematchSync,
                                    sizeof (rematchSync)) && rematchSync != 0u;
            if (rematchSyncEnabled && providerIndex == 1u) {
              IOLog ("[wayne-apfs] rematch sync begin partition=%u scheme-state=%x\n",
                     providerIndex, scheme->getState ());
              const uint32_t rematchSchemeCall =
                  iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER,
                                   kIOServiceSynchronous, providerIndex);
              scheme->registerService (kIOServiceSynchronous);
              iokitTraceEnd (rematchSchemeCall, WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER,
                             true, scheme->getState (), providerIndex);
              IOLog ("[wayne-apfs] rematch sync scheme end partition=%u state=%x\n",
                     providerIndex, scheme->getState ());

              OSSharedPtr<OSIterator> rematchChildren =
                  scheme->getChildIterator (gIOServicePlane);
              if (!rematchChildren) {
                IOLog ("[wayne-apfs] rematch sync child iterator unavailable partition=%u\n",
                       providerIndex);
              } else {
                uint32_t rematchCount = 0u;
                while (rematchCount < kApfsMaxChildren) {
                  OSObject *object = rematchChildren->getNextObject ();
                  if (!object) { break; }
                  const uint32_t childIndex = ++rematchCount;
                  IOService *child = OSDynamicCast (IOService, object);
                  if (!child) {
                    IOLog ("[wayne-apfs] rematch sync child index=%u non-service-class=%s\n",
                           childIndex, object->getMetaClass ()->getClassName ());
                    continue;
                  }
                  const bool registered =
                      (child->getState () & kIOServiceRegisteredState) != 0u;
                  IOLog ("[wayne-apfs] rematch sync child begin partition=%u index=%u "
                         "registered=%u state=%x\n",
                         providerIndex, childIndex, registered ? 1u : 0u,
                         child->getState ());
                  if (!registered) {
                    const uint32_t rematchChildCall =
                        iokitTraceBegin (WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER,
                                         kIOServiceSynchronous, childIndex);
                    child->registerService (kIOServiceSynchronous);
                    iokitTraceEnd (rematchChildCall, WAYNE_IO_TRACE_CALL_APFS_SCHEME_REGISTER,
                                   true, child->getState (), childIndex);
                  }
                  IOLog ("[wayne-apfs] rematch sync child end partition=%u index=%u state=%x\n",
                         providerIndex, childIndex, child->getState ());
                }
                IOLog ("[wayne-apfs] rematch sync children partition=%u count=%u limit-reached=%u\n",
                       providerIndex, rematchCount,
                       rematchCount == kApfsMaxChildren ? 1u : 0u);
              }
              logApfsChildren ("rematch-sync-child", scheme);
            } else if (rematchSyncEnabled) {
              IOLog ("[wayne-apfs] rematch sync skipped partition=%u (OS partition is 1)\n",
                     providerIndex);
            }

            /* The hand-built container path is a separate diagnostic gate. With the async gate it
             * runs in a kernel thread so a synchronous APFS probe cannot strand bsd_init. */
            unsigned manualContainer = 0u;
            const bool manualContainerEnabled =
                PE_parse_boot_argn ("wayne-apfs-container-manual", &manualContainer,
                                    sizeof (manualContainer)) && manualContainer != 0u;
            if (apfsProbe == 2u && manualContainerEnabled && providerIndex == 1u) {
              OSSharedPtr<OSIterator> apfsChildren = scheme->getChildIterator (gIOServicePlane);
              if (!apfsChildren) {
                IOLog ("[wayne-apfs] scheme child iterator unavailable partition=%u\n", providerIndex);
              } else {
                OSObject *child = apfsChildren->getNextObject ();
                IOService *apfsMedia = OSDynamicCast (IOService, child);
                if (!apfsMedia) {
                  IOLog ("[wayne-apfs] container provider missing partition=%u\n", providerIndex);
                } else {
                  unsigned asyncProbe = 0u;
                  const bool async = PE_parse_boot_argn ("wayne-apfs-probe-async", &asyncProbe,
                                                         sizeof (asyncProbe)) && asyncProbe != 0u;
                  if (!async) {
                    runApfsContainerProbe (providerIndex, scheme, apfsMedia);
                  } else if (gApfsContainerJob.scheme || gApfsContainerJob.media) {
                    IOLog ("[wayne-apfs] async container worker already active\n");
                  } else {
                    gApfsContainerJob.providerIndex = providerIndex;
                    gApfsContainerJob.scheme = scheme;
                    gApfsContainerJob.media = apfsMedia;
                    scheme->retain ();
                    apfsMedia->retain ();
                    if (!gApfsContainerCall) {
                      gApfsContainerCall = thread_call_allocate_with_options (
                          wayneApfsContainerCall, &gApfsContainerJob,
                          THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
                    }
                    if (!gApfsContainerCall) {
                      IOLog ("[wayne-apfs] async container worker start failed partition=%u alloc=0\n",
                             providerIndex);
                      scheme->release ();
                      apfsMedia->release ();
                      gApfsContainerJob.scheme = nullptr;
                      gApfsContainerJob.media = nullptr;
                    } else if (!thread_call_enter (gApfsContainerCall)) {
                      IOLog ("[wayne-apfs] async container worker started partition=%u\n",
                             providerIndex);
                    } else {
                      IOLog ("[wayne-apfs] async container worker start failed partition=%u pending=%u\n",
                             providerIndex, 1u);
                      scheme->release ();
                      apfsMedia->release ();
                      gApfsContainerJob.scheme = nullptr;
                      gApfsContainerJob.media = nullptr;
                    }
                  }
                }
              }
            }

            }
          IOLog ("[wayne-apfs] partitions-visited=%u limit-reached=%u\n", providerCount,
                 providerCount == kApfsMaxChildren ? 1u : 0u);
        }
      }
    }
    IOLog ("[wayne-block] already published\n");
    return;
  }
  if (IOService::getPlatform () == nullptr) { IOLog ("[wayne-block] defer until platform exists\n"); return; }
  /* v43's photograph put the first kernel assertion of this port on the panel right after
   * the driver's GPT line: "ipc_voucher.c:1588 Assertion failed: startup_phase <
   * STARTUP_SUB_MACH_IPC", which is the assertion inside
   * ipc_register_well_known_mach_voucher_attr_manager() -- a registration that is only legal
   * before Mach IPC starts. The line before it was the GPT header, the next driver line never
   * appeared, and no line of this function did either, so the next boot says which step it is
   * by printing one line per step. A photograph then ends at the step that did not return. */
  uint32_t mode = 0;
  markStage (20u);                                     /* 20: the block stage was entered */
  IOLog ("[wayne-block] entry\n");
  if (!PE_parse_boot_argn ("wayne-block", &mode, sizeof (mode)) || mode == 0) {
    IOLog ("[wayne-block] not requested (wayne-block=)\n");
    return;
  }
  IOLog ("[wayne-block] mode=%u\n", mode);
  markStage (21u, mode);                               /* 21: the gate opened */
  if (!wayne_emmc_ready ()) {
    /* wayne_emmc_ready() is gHostMapped && gIdentified && gFifoFixed && gWindowCount != 0.
     * The two accessors below name which half is missing: a zero window means the GPT entry
     * was never read on this boot, which is what leaves the kernel with no root device. */
    IOLog ("[wayne-block] the card is not ready, nothing published "
           "(window first=%u count=%u)\n",
           static_cast<uint32_t> (wayne_emmc_window_first ()),
           static_cast<uint32_t> (wayne_emmc_window_count ()));
    return;
  }
  const uint32_t first = static_cast<uint32_t> (wayne_emmc_window_first ());
  const uint32_t sectors = static_cast<uint32_t> (wayne_emmc_window_count ());
  IOLog ("[wayne-block] window lba=%u sectors=%u mode=%u\n", first, sectors, mode);
  markStage (22u, sectors);                            /* 22: the window was read back */

  /* v45's photograph put the stage-B crash on the far side of the GPT header -- all ten
   * heartbeats printed, the driver returned early, and the kernel carried on to
   * load_init_program -- so the assertion comes from the part that boot skipped. The only
   * call in that part that can run a startup list is the kext load: OSKextLoadKextWithIdentifier
   * here runs __startup_func entries long after STARTUP_SUB_MACH_IPC was passed, which is
   * exactly what "ipc_voucher.c:1588 Assertion failed: startup_phase < STARTUP_SUB_MACH_IPC"
   * reports. IOStorageFamily is one of the prelinked roots already inside this kernel, so the
   * load is not needed: the metaclass lookup below says whether it is initialised, and that is
   * the only thing this boot asks. */
  IOLog ("[wayne-block] step: kext load skipped (IOStorageFamily is a prelinked root)\n");
  IOLog ("[wayne-block] step: look up IOBlockStorageDevice\n");
  const OSMetaClass *base = lookupMetaClass ("IOBlockStorageDevice");
  IOLog ("[wayne-block] step: abi base=%u own=%u\n",
         base ? static_cast<uint32_t> (base->getClassSize ()) : 0u,
         static_cast<uint32_t> (sizeof (WayneBlockDevice)));
  if (!base || base->getClassSize () != sizeof (WayneBlockDevice)) {
    return;
  }
  markStage (23u, static_cast<uint32_t> (base->getClassSize ()));  /* 23: ABI matched */
  WayneBlockDevice::superClass = base;
  IOLog ("[wayne-block] step: preModLoad\n");
  void *handle = OSMetaClass::preModLoad (g_kernel_kmod_info.name);
  if (!handle) {
    IOLog ("[wayne-block] preModLoad failed\n");
    return;
  }
  markStage (24u);                                     /* 24: preModLoad returned */
  wayne_block_static_init ();
  markStage (48u);                                     /* 48: static_init returned */
  IOLog ("[wayne-block] step: postModLoad\n");
  const OSReturn postRc = OSMetaClass::postModLoad (handle);
  if (postRc) {
    markStage (49u, static_cast<uint32_t> (postRc));   /* 49: postModLoad failed */
    IOLog ("[wayne-block] postModLoad failed\n");
    return;
  }
  markStage (25u);                                     /* 25: the class is registered */

  /* The panel reaches stage 47 (operator new returned) but not 44 (inside the constructor, after
   * the base chain), so the base constructor chain is where it stops -- and that chain lives in
   * the prelinked kext, where no mark can be placed. The chain it walks is the metaclass
   * superclass link, so print that link here: a self-reference or a loop would make
   * instanceConstructed() spin without printing anything. */
  {
    const OSMetaClass *cursor = &WayneBlockDevice::gMetaClass;
    for (unsigned index = 0u; index < 12u && cursor; index++) {
      const OSMetaClass *next = cursor->getSuperClass ();
      IOLog ("[wayne-chain] %u class=%s size=%u super=%p\n", index,
             cursor->getClassName () ? cursor->getClassName () : "?",
             static_cast<uint32_t> (cursor->getClassSize ()), next);
      if (next == cursor) {
        IOLog ("[wayne-chain] self link at %u\n", index);
        break;
      }
      cursor = next;
    }
  }
  {
    uint32_t mediaOnly = 0;
    if (PE_parse_boot_argn ("wayne-media-only", &mediaOnly, sizeof (mediaOnly)) && mediaOnly != 0) {
      IOLog ("[wayne-block] step: publish the media only\n");
      wayneMediaResult = 1u;
      if (publishMediaOnly (first, sectors)) {
        markStage (57u);                              /* 57: media-only publish succeeded */
      }
      return;
    }
  }
  IOLog ("[wayne-block] step: publish the window\n");
  WayneBlockDevice *device = nullptr;
  IOMedia *whole = publishWindow (first, sectors, &device);
  gWholeMedia = whole;
  markStage (26u, whole ? static_cast<uint32_t> (whole->getSize () / kBlockBytes) : 0u);
  IOLog ("[wayne-block] step: published whole=%llu sectors\n",
         whole->getSize () / kBlockBytes);

  /* v55's photograph: the publish itself worked -- "published whole=225396355 sectors", exactly
   * the window the GPT names -- and then nothing at all: no panic, no "done", so the boot stops
   * inside this wait. Two facts make the wait both pointless and risky at this point. A BSD name
   * is assigned by IOMediaBSDClient once the BSD side is up, which it is not inside bsd_init, so
   * the loop here can only time out; and the key it looks up (gIOBSDNameKey) belongs to
   * IOStorageFamily, whose module initialiser may not have run for a prelinked root, so reading
   * through a null key would fault. Therefore: mode 1 publishes and returns immediately, and only
   * mode 2 (wayne-block=2) waits, with a mark at each step so a photograph names the call that
   * blocked. The BSD node is expected to appear later, after bsd_init lets IOKit matching run --
   * that is what Stage C needs, and it is checked from the next boot, not from here. */
  if (mode >= 2) {
    markStage (50u);                                   /* 50: the wait was requested */
    for (uint32_t attempt = 0; attempt < 8; attempt++) {
      markStage (51u, attempt);                        /* 51: about to read the property */
      OSObject *name = gIOBSDNameKey ? whole->getProperty (gIOBSDNameKey) : nullptr;
      markStage (name ? 27u : 52u, attempt);           /* 27: named; 52: not yet */
      if (name) {
        OSString *text = OSDynamicCast (OSString, name);
        IOLog ("[wayne-block] whole named %s\n", text ? text->getCStringNoCopy () : "?");
        break;
      }
      markStage (53u, attempt);                        /* 53: about to sleep */
      IOSleep (2);
    }
  } else {
    IOLog ("[wayne-block] not waiting for a BSD name (mode %u)\n", mode);
  }
  markStage (28u);                                     /* 28: the block stage is done */
  IOLog ("[wayne-block] done\n");
  published = true;
}

/* v59 tried to read the media's BSD Major/BSD Minor from inside vfs_mountroot so this same boot
 * could aim `rootdev` at the card. That boot's photograph ends on "[wayne-root] probe start
 * media=1" and never reaches the next line: the bounded 300 x 10 ms wait never returned, i.e. the
 * media's properties cannot be read from that hook while IOKit is still matching the device it
 * describes. So the numbers are read where the read is proven (wayne_block_late_probe, at
 * load_init_program, as v58 did) and the next build uses them as a literal. Stage C proper does
 * not need the dev_t at all: the APFS kext claims the media by its Content Hint and publishes the
 * volumes itself. */

/* Called from a second hook that runs inside load_init_program, i.e. after vfs_mountroot: the BSD
 * side is up by then and IOKit matching has had its chance, so this answers the Stage C question
 * directly. 60 means the probe ran, 61 that the name key exists, 62 that the media carries a BSD
 * name, and the log line carries the digits; a boot that stops before 60 never got that far. */
extern "C" void r11_report_media_row (const char *text);

static void r11_try_apfs_scheme (IOService *provider, char *statusOut, size_t statusCap)
{
  const OSMetaClass *schemeMeta = lookupMetaClass ("AppleAPFSContainerScheme");
  if (!schemeMeta) {
    snprintf (statusOut, statusCap, "noMeta");
    return;
  }
  IOService *scheme = static_cast<IOService *> (schemeMeta->alloc ());
  OSSharedPtr<OSDictionary> props = OSDictionary::withCapacity (5u);
  if (!scheme || !props) {
    snprintf (statusOut, statusCap, "noAlloc");
    return;
  }
  const bool ok =
      setDictionaryString (props.get (), "IOClass", "AppleAPFSContainerScheme") &&
      setDictionaryString (props.get (), "IOMatchCategory", "IOStorage") &&
      setDictionaryString (props.get (), "CFBundleIdentifier", "com.apple.filesystems.apfs") &&
      setDictionaryString (props.get (), "IOProviderClass", "IOMedia");
  OSSharedPtr<OSNumber> scoreNum = OSNumber::withNumber (kApfsSchemeProbeScore, 32);
  if (!ok || !scoreNum || !props->setObject ("IOProbeScore", scoreNum.get ())) {
    snprintf (statusOut, statusCap, "noProps");
    return;
  }
  if (!scheme->init (props.get ())) {
    snprintf (statusOut, statusCap, "init0");
    return;
  }
  if (!scheme->attach (provider)) {
    snprintf (statusOut, statusCap, "att0");
    return;
  }
  SInt32 score = static_cast<SInt32> (kApfsSchemeProbeScore);
  IOService *matched = scheme->probe (provider, &score);
  if (!matched) {
    snprintf (statusOut, statusCap, "probe0");
    return;
  }
  if (!scheme->start (provider)) {
    snprintf (statusOut, statusCap, "start0");
    return;
  }
  scheme->registerService ();
  IOSleep (200);
  OSSharedPtr<OSIterator> ch = scheme->getChildIterator (gIOServicePlane);
  OSObject *firstChild = ch ? ch->getNextObject () : nullptr;
  IOService *apfsMedia = OSDynamicCast (IOService, firstChild);
  if (!apfsMedia) {
    snprintf (statusOut, statusCap, "OK/noCh");
    return;
  }
  gApfsContainerJob.providerIndex = 1u;
  gApfsContainerJob.scheme = scheme;
  gApfsContainerJob.media = apfsMedia;
  scheme->retain ();
  apfsMedia->retain ();
  if (!gApfsContainerCall) {
    gApfsContainerCall = thread_call_allocate_with_options (
        wayneApfsContainerCall, &gApfsContainerJob,
        THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  }
  if (gApfsContainerCall && !thread_call_enter (gApfsContainerCall)) {
    snprintf (statusOut, statusCap, "OK+async");
  } else {
    snprintf (statusOut, statusCap, "OK/noThd");
  }
}

static void r11_dump_iomedia_to_panel (const char *claimName)
{
  (void)claimName;
  extern volatile int r11_last_read_err;
  uint8_t blk0[512];
  uint32_t m0 = 0;
  if (wayne_emmc_read (wayne_emmc_window_first (), 1u, blk0)) {
    memcpy (&m0, blk0 + 0x20, 4u);
  } else {
    m0 = 0xdead0000u | (static_cast<uint32_t> (r11_last_read_err) & 0xffffu);
  }
  char stW[24] = "noWhole";
  if (gWholeMedia) {
    r11_try_apfs_scheme (gWholeMedia, stW, sizeof (stW));
  }
  char row[256];
  size_t pos = 0;
  int w = snprintf (row, sizeof (row), "m0=%08x w=%s re=%x media:", m0, stW,
                    static_cast<unsigned> (r11_last_read_err));
  if (w > 0) pos = static_cast<size_t> (w < (int)sizeof (row) ? w : (int)sizeof (row) - 1);
  OSSharedPtr<OSDictionary> matching = IOService::serviceMatching ("IOMedia");
  OSSharedPtr<OSIterator> it = matching ? IOService::getMatchingServices (matching.get ()) : nullptr;
  if (it) {
    uint32_t count = 0;
    while (OSObject *obj = it->getNextObject ()) {
      if (++count > 32u) break;
      IOService *m = OSDynamicCast (IOService, obj);
      if (!m) continue;
      OSSharedPtr<OSObject> bsdObj = m->copyProperty ("BSD Name");
      OSString *bsd = OSDynamicCast (OSString, bsdObj.get ());
      const char *bname = bsd ? bsd->getCStringNoCopy () : m->getName ();
      if (pos + 2 < sizeof (row)) {
        int n = snprintf (row + pos, sizeof (row) - pos, " %s", bname ? bname : "?");
        if (n > 0) {
          pos += static_cast<size_t> (n);
          if (pos >= sizeof (row)) pos = sizeof (row) - 1;
        }
      }
    }
  }
  r11_report_media_row (row);
}

extern "C" void wayne_block_late_probe (void)
{
  markStage (60u);                                     /* 60: the late probe ran */
  IOLog ("[wayne-late] media=%u key=%u\n",
         gWholeMedia ? 1u : 0u, gIOBSDNameKey ? 1u : 0u);
  if (!gWholeMedia) {
    return;
  }
  if (!gIOBSDNameKey) {
    markStage (63u);                                   /* 63: IOStorageFamily never started */
    return;
  }
  markStage (61u);                                     /* 61: the key exists */
  OSObject *name = nullptr;
  for (uint32_t w = 0u; w < 40u; w++) {
    name = gWholeMedia->getProperty (gIOBSDNameKey);
    if (name) break;
    IOSleep (100);
  }
  if (!name) {
    IOLog ("[wayne-late] no BSD name on the media yet\n");
    return;
  }
  OSString *text = OSDynamicCast (OSString, name);
  markStage (62u);                                     /* 62: the media has a BSD name */
  IOLog ("[wayne-late] whole named %s\n", text ? text->getCStringNoCopy () : "?");
  /* v59: the same numbers the root probe waits for, read again after the mount, so a photograph
   * can tell "the dev_t was there for the mount" from "it only appeared later". */
  const OSNumber *major = gIOBSDMajorKey
      ? OSDynamicCast (OSNumber, gWholeMedia->getProperty (gIOBSDMajorKey)) : nullptr;
  const OSNumber *minor = gIOBSDMinorKey
      ? OSDynamicCast (OSNumber, gWholeMedia->getProperty (gIOBSDMinorKey)) : nullptr;
  IOLog ("[wayne-late] bsd major=%u minor=%u\n",
         major ? major->unsigned32BitValue () : 0xffffffffu,
         minor ? minor->unsigned32BitValue () : 0xffffffffu);
  /* Stage C: did anything above IOStorageFamily claim the media? The APFS container scheme reads
   * the container through doAsyncReadWrite and this driver reads one 512-byte block per command,
   * so a claim takes real time. The loop waits for it and names the class that took the media;
   * the line before the first IOSleep is there so a photograph that stops on it names the sleep
   * rather than the probe. */
  for (uint32_t attempt = 0; attempt < 40u; attempt++) {
    IORegistryEntry *child = gWholeMedia->getChildEntry (gIOServicePlane);
    markStage (64u, attempt);                        /* 64: waiting for a claim */
    if (child) {
      const OSMetaClass *meta = child->getMetaClass ();
      const char *childName = meta ? meta->getClassName () : nullptr;
      markStage (65u);                               /* 65: something claimed the media */
      IOLog ("[wayne-late] claimed by %s at %u\n", childName ? childName : "?", attempt);
      r11_dump_iomedia_to_panel (childName);
      return;
    }
    if (attempt == 0u) {
      IOLog ("[wayne-late] no claim yet, waiting\n");
    }
    IOSleep (200);
  }
  markStage (66u);                                   /* 66: nothing claimed the media */
  IOLog ("[wayne-late] still unclaimed\n");
  r11_dump_iomedia_to_panel ("none");
}

extern "C" char r11_vol_info[64];
char r11_vol_info[64];

extern "C" int r11_wait_apfs_volume (char *outPath, unsigned cap, dev_t *outDev)
{
  if (!outPath || cap < 16u) return 0;
  outPath[0] = 0;
  for (uint32_t attempt = 0u; attempt < 300u; attempt++) {
    if (!gApfsContainerDone && attempt < 250u) {
      IOSleep (200);
      continue;
    }
    OSSharedPtr<OSDictionary> matching = IOService::serviceMatching ("IOMedia");
    OSSharedPtr<OSIterator> it = matching ? IOService::getMatchingServices (matching.get ()) : nullptr;
    if (it) {
      while (OSObject *obj = it->getNextObject ()) {
        IOService *m = OSDynamicCast (IOService, obj);
        if (!m) continue;
        OSSharedPtr<OSObject> bsdObj = m->copyProperty ("BSD Name");
        OSString *bsd = OSDynamicCast (OSString, bsdObj.get ());
        const char *bn = bsd ? bsd->getCStringNoCopy () : nullptr;
        if (!bn || strncmp (bn, "disk", 4u) != 0) continue;
        if (bn[4] < '2' || bn[4] > '9' || !strchr (bn + 5, 's')) continue;
        OSSharedPtr<OSObject> uuidObj = m->copyProperty ("UUID");
        OSString *uuid = OSDynamicCast (OSString, uuidObj.get ());
        const char *u = uuid ? uuid->getCStringNoCopy () : "?";
        if (strncmp (u, "97A3EB1A", 8u) != 0 && strncmp (u, "97a3eb1a", 8u) != 0) continue;
        OSSharedPtr<OSObject> majObj = m->copyProperty ("BSD Major");
        OSSharedPtr<OSObject> minObj = m->copyProperty ("BSD Minor");
        OSNumber *maj = OSDynamicCast (OSNumber, majObj.get ());
        OSNumber *min = OSDynamicCast (OSNumber, minObj.get ());
        snprintf (outPath, cap, "/dev/%s", bn);
        {
          const char *nm = m->getName () ? m->getName () : "?";
          snprintf (r11_vol_info, sizeof (r11_vol_info), "%.14s/%.8s", nm, u);
        }
        if (outDev && maj && min) {
          *outDev = static_cast<dev_t> ((maj->unsigned32BitValue () << 24) | (min->unsigned32BitValue () & 0xffffffu));
        }
        return 1;
      }
    }
    IOSleep (200);
  }
  return 0;
}

extern "C" int r11_publish_emmc_data (uint64_t lba, uint64_t sectors,
                                       char *outPath, unsigned cap, dev_t *outDev)
{
  const uint64_t kExpectedLba = 10944512ull + 0x1000000ull;
  const uint64_t kExpectedSectors = 0x5a0b7d8ull;
  if (r11_rw_ok == 0u || lba != kExpectedLba || sectors != kExpectedSectors ||
      !outPath || cap < 16u) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:badarg");
    return 0;
  }
  outPath[0] = 0;
  uint8_t sb[512];
  if (!wayne_emmc_read (lba, 1u, sb) || memcmp (sb + 0x20, "NXSB", 4u) != 0) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:nonxsb");
    return 0;
  }
  IOPlatformExpert *platform = IOService::getPlatform ();
  WayneBlockDevice *dev = new WayneBlockDevice;
  if (!platform || !dev || !dev->init (nullptr)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:devinit");
    return 0;
  }
  gPersistWindow.device = dev;
  gPersistWindow.first = static_cast<uint32_t> (lba);
  gPersistWindow.sectors = static_cast<uint32_t> (sectors);
  if (!dev->attach (platform) || !dev->start (platform)) {
    gPersistWindow.device = nullptr;
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:devstart");
    return 0;
  }
  const OSMetaClass *driverMeta = lookupMetaClass ("IOBlockStorageDriver");
  IOService *driver = driverMeta ? static_cast<IOService *> (driverMeta->alloc ()) : nullptr;
  if (!driver || !driver->init (nullptr) || !driver->attach (dev) || !driver->start (dev)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:drvstart");
    return 0;
  }
  IORegistryEntry *mediaEntry = driver->getChildEntry (gIOServicePlane);
  IOMedia *dataMedia = mediaEntry ? static_cast<IOMedia *> (mediaEntry->metaCast ("IOMedia")) : nullptr;
  if (!dataMedia) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:nomedia");
    return 0;
  }
  OSSharedPtr<OSString> hint = OSString::withCString (kApfsContentHint);
  if (hint) {
    dataMedia->setProperty (kContentHintKey, hint.get ());
  }
  dataMedia->registerService ();
  IOSleep (100);

  const OSMetaClass *schemeMeta = lookupMetaClass ("AppleAPFSContainerScheme");
  IOService *scheme = schemeMeta ? static_cast<IOService *> (schemeMeta->alloc ()) : nullptr;
  OSSharedPtr<OSDictionary> props = OSDictionary::withCapacity (5u);
  OSSharedPtr<OSNumber> scoreNum = OSNumber::withNumber (kApfsSchemeProbeScore, 32);
  const bool propsOk = scheme && props && scoreNum &&
      setDictionaryString (props.get (), "IOClass", "AppleAPFSContainerScheme") &&
      setDictionaryString (props.get (), "IOMatchCategory", "IOStorage") &&
      setDictionaryString (props.get (), "CFBundleIdentifier", "com.apple.filesystems.apfs") &&
      setDictionaryString (props.get (), "IOProviderClass", "IOMedia") &&
      props->setObject ("IOProbeScore", scoreNum.get ());
  SInt32 score = static_cast<SInt32> (kApfsSchemeProbeScore);
  if (!propsOk || !scheme->init (props.get ()) || !scheme->attach (dataMedia) ||
      !scheme->probe (dataMedia, &score) || !scheme->start (dataMedia)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:scheme0");
    return 0;
  }
  scheme->registerService ();
  IOSleep (100);
  OSSharedPtr<OSIterator> ch = scheme->getChildIterator (gIOServicePlane);
  IOService *apfsMedia = ch ? OSDynamicCast (IOService, ch->getNextObject ()) : nullptr;
  if (!apfsMedia) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:noapfsM");
    return 0;
  }
  gRamApfsDone = 0;
  gRamApfsContainer = nullptr;
  gRamApfsJob.providerIndex = 2u;
  gRamApfsJob.scheme = scheme;
  gRamApfsJob.media = apfsMedia;
  scheme->retain ();
  apfsMedia->retain ();
  if (!gRamApfsCall) {
    gRamApfsCall = thread_call_allocate_with_options (
        wayneApfsContainerCall, &gRamApfsJob,
        THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  }
  if (!gRamApfsCall || thread_call_enter (gRamApfsCall)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:nothd");
    return 0;
  }
  for (uint32_t i = 0u; i < 100u && !gRamApfsDone; i++) {
    IOSleep (200);
  }
  if (!gRamApfsDone || !gRamApfsContainer) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:ctimeo");
    return 0;
  }
  for (uint32_t attempt = 0u; attempt < 50u; attempt++) {
    OSSharedPtr<OSDictionary> matching = IOService::serviceMatching ("IOMedia");
    OSSharedPtr<OSIterator> vit = matching ? IOService::getMatchingServices (matching.get ()) : nullptr;
    if (vit) {
      while (OSObject *obj = vit->getNextObject ()) {
        IOService *v = OSDynamicCast (IOService, obj);
        if (!v || v == dataMedia || v == apfsMedia || v == gWholeMedia) continue;
        OSSharedPtr<OSObject> bsdObj = v->copyProperty ("BSD Name");
        OSString *bsd = OSDynamicCast (OSString, bsdObj.get ());
        const char *bn = bsd ? bsd->getCStringNoCopy () : nullptr;
        if (!bn || strncmp (bn, "disk", 4u) != 0) continue;
        if (bn[4] < '2' || bn[4] > '9' || !strchr (bn + 5, 's')) continue;
        OSSharedPtr<OSObject> ctObj = v->copyProperty ("Content");
        OSString *ct = OSDynamicCast (OSString, ctObj.get ());
        const char *cts = ct ? ct->getCStringNoCopy () : nullptr;
        if (cts && (strncmp (cts, "EF57347C", 8u) == 0 || strcmp (cts, "Apple_APFS") == 0)) continue;
        OSSharedPtr<OSObject> uuidObj = v->copyProperty ("UUID");
        OSString *uuid = OSDynamicCast (OSString, uuidObj.get ());
        const char *u = uuid ? uuid->getCStringNoCopy () : "?";
        if (strncmp (u, "97A3EB1A", 8u) == 0 || strncmp (u, "97a3eb1a", 8u) == 0) continue;
        OSSharedPtr<OSObject> majObj = v->copyProperty ("BSD Major");
        OSSharedPtr<OSObject> minObj = v->copyProperty ("BSD Minor");
        OSNumber *maj = OSDynamicCast (OSNumber, majObj.get ());
        OSNumber *min = OSDynamicCast (OSNumber, minObj.get ());
        snprintf (outPath, cap, "/dev/%s", bn);
        const char *nm = v->getName () ? v->getName () : "?";
        snprintf (r11_vol_info, sizeof (r11_vol_info), "P:%.12s/%.8s", nm, u);
        if (outDev && maj && min) {
          *outDev = static_cast<dev_t> ((maj->unsigned32BitValue () << 24) | (min->unsigned32BitValue () & 0xffffffu));
        }
        return 1;
      }
    }
    IOSleep (100);
  }
  snprintf (r11_vol_info, sizeof (r11_vol_info), "pm:novol");
  return 0;
}

extern "C" int r11_publish_ram_data (uint64_t vaddr, uint64_t bytes,
                                     char *outPath, unsigned cap, dev_t *outDev)
{
  if (!vaddr || bytes < 4096u || (bytes % kBlockBytes) != 0u || !outPath || cap < 16u) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:badarg");
    return 0;
  }
  outPath[0] = 0;
  const uint32_t sectors = static_cast<uint32_t> (bytes / kBlockBytes);
  IOPlatformExpert *platform = IOService::getPlatform ();
  WayneBlockDevice *dev = new WayneBlockDevice;
  if (!platform || !dev || !dev->init (nullptr)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:devinit");
    return 0;
  }
  gRamDevice = dev;
  gRamBase = reinterpret_cast<uint8_t *> (vaddr);
  gRamSectors = sectors;
  if (!dev->attach (platform) || !dev->start (platform)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:devstart");
    return 0;
  }
  const OSMetaClass *driverMeta = lookupMetaClass ("IOBlockStorageDriver");
  IOService *driver = driverMeta ? static_cast<IOService *> (driverMeta->alloc ()) : nullptr;
  if (!driver || !driver->init (nullptr) || !driver->attach (dev) || !driver->start (dev)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:drvstart");
    return 0;
  }
  IORegistryEntry *mediaEntry = driver->getChildEntry (gIOServicePlane);
  IOMedia *ramMedia = mediaEntry ? static_cast<IOMedia *> (mediaEntry->metaCast ("IOMedia")) : nullptr;
  if (!ramMedia) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:nomedia");
    return 0;
  }
  OSSharedPtr<OSString> hint = OSString::withCString (kApfsContentHint);
  if (hint) {
    ramMedia->setProperty (kContentHintKey, hint.get ());
  }
  ramMedia->registerService ();
  IOSleep (100);

  const OSMetaClass *schemeMeta = lookupMetaClass ("AppleAPFSContainerScheme");
  IOService *scheme = schemeMeta ? static_cast<IOService *> (schemeMeta->alloc ()) : nullptr;
  OSSharedPtr<OSDictionary> props = OSDictionary::withCapacity (5u);
  OSSharedPtr<OSNumber> scoreNum = OSNumber::withNumber (kApfsSchemeProbeScore, 32);
  const bool propsOk = scheme && props && scoreNum &&
      setDictionaryString (props.get (), "IOClass", "AppleAPFSContainerScheme") &&
      setDictionaryString (props.get (), "IOMatchCategory", "IOStorage") &&
      setDictionaryString (props.get (), "CFBundleIdentifier", "com.apple.filesystems.apfs") &&
      setDictionaryString (props.get (), "IOProviderClass", "IOMedia") &&
      props->setObject ("IOProbeScore", scoreNum.get ());
  SInt32 score = static_cast<SInt32> (kApfsSchemeProbeScore);
  if (!propsOk || !scheme->init (props.get ()) || !scheme->attach (ramMedia) ||
      !scheme->probe (ramMedia, &score) || !scheme->start (ramMedia)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:scheme0");
    return 0;
  }
  scheme->registerService ();
  IOSleep (100);
  OSSharedPtr<OSIterator> ch = scheme->getChildIterator (gIOServicePlane);
  IOService *apfsMedia = ch ? OSDynamicCast (IOService, ch->getNextObject ()) : nullptr;
  if (!apfsMedia) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:noapfsM");
    return 0;
  }
  gRamApfsDone = 0;
  gRamApfsContainer = nullptr;
  gRamApfsJob.providerIndex = 2u;
  gRamApfsJob.scheme = scheme;
  gRamApfsJob.media = apfsMedia;
  scheme->retain ();
  apfsMedia->retain ();
  if (!gRamApfsCall) {
    gRamApfsCall = thread_call_allocate_with_options (
        wayneApfsContainerCall, &gRamApfsJob,
        THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  }
  if (!gRamApfsCall || thread_call_enter (gRamApfsCall)) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:nothd");
    return 0;
  }
  for (uint32_t i = 0u; i < 60u && !gRamApfsDone; i++) {
    IOSleep (200);
  }
  if (!gRamApfsDone || !gRamApfsContainer) {
    snprintf (r11_vol_info, sizeof (r11_vol_info), "ram:ctimeo");
    return 0;
  }
  for (uint32_t attempt = 0u; attempt < 50u; attempt++) {
    OSSharedPtr<OSDictionary> matching = IOService::serviceMatching ("IOMedia");
    OSSharedPtr<OSIterator> vit = matching ? IOService::getMatchingServices (matching.get ()) : nullptr;
    if (vit) {
      while (OSObject *obj = vit->getNextObject ()) {
        IOService *v = OSDynamicCast (IOService, obj);
        if (!v || v == ramMedia || v == apfsMedia || v == gWholeMedia) continue;
        OSSharedPtr<OSObject> bsdObj = v->copyProperty ("BSD Name");
        OSString *bsd = OSDynamicCast (OSString, bsdObj.get ());
        const char *bn = bsd ? bsd->getCStringNoCopy () : nullptr;
        if (!bn || strncmp (bn, "disk", 4u) != 0) continue;
        if (bn[4] < '2' || bn[4] > '9' || !strchr (bn + 5, 's')) continue;
        OSSharedPtr<OSObject> ctObj = v->copyProperty ("Content");
        OSString *ct = OSDynamicCast (OSString, ctObj.get ());
        const char *cts = ct ? ct->getCStringNoCopy () : nullptr;
        if (cts && (strncmp (cts, "EF57347C", 8u) == 0 || strcmp (cts, "Apple_APFS") == 0)) continue;
        OSSharedPtr<OSObject> uuidObj = v->copyProperty ("UUID");
        OSString *uuid = OSDynamicCast (OSString, uuidObj.get ());
        const char *u = uuid ? uuid->getCStringNoCopy () : "?";
        if (strncmp (u, "97A3EB1A", 8u) == 0 || strncmp (u, "97a3eb1a", 8u) == 0) continue;
        OSSharedPtr<OSObject> majObj = v->copyProperty ("BSD Major");
        OSSharedPtr<OSObject> minObj = v->copyProperty ("BSD Minor");
        OSNumber *maj = OSDynamicCast (OSNumber, majObj.get ());
        OSNumber *min = OSDynamicCast (OSNumber, minObj.get ());
        snprintf (outPath, cap, "/dev/%s", bn);
        const char *nm = v->getName () ? v->getName () : "?";
        snprintf (r11_vol_info, sizeof (r11_vol_info), "%.14s/%.8s", nm, u);
        if (outDev && maj && min) {
          *outDev = static_cast<dev_t> ((maj->unsigned32BitValue () << 24) | (min->unsigned32BitValue () & 0xffffffu));
        }
        return 1;
      }
    }
    IOSleep (100);
  }
  {
    size_t pos = static_cast<size_t> (snprintf (r11_vol_info, sizeof (r11_vol_info), "nv:"));
    OSSharedPtr<OSDictionary> matching = IOService::serviceMatching ("IOMedia");
    OSSharedPtr<OSIterator> vit = matching ? IOService::getMatchingServices (matching.get ()) : nullptr;
    if (vit) {
      while (OSObject *obj = vit->getNextObject ()) {
        IOService *v = OSDynamicCast (IOService, obj);
        if (!v) continue;
        OSSharedPtr<OSObject> bsdObj = v->copyProperty ("BSD Name");
        OSString *bsd = OSDynamicCast (OSString, bsdObj.get ());
        const char *bn = bsd ? bsd->getCStringNoCopy () : v->getName ();
        if (pos + 2 < sizeof (r11_vol_info)) {
          int n = snprintf (r11_vol_info + pos, sizeof (r11_vol_info) - pos, "%s,", bn ? bn : "?");
          if (n > 0) pos += static_cast<size_t> (n);
          if (pos >= sizeof (r11_vol_info)) pos = sizeof (r11_vol_info) - 1;
        }
      }
    }
  }
  return 0;
}

extern "C" char r11_sysos_info[64];
char r11_sysos_info[64];

extern "C" int r11_publish_sysos (char *outPath, unsigned cap, dev_t *outDev)
{
  if (!outPath || cap < 16u) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:badarg");
    return 0;
  }
  outPath[0] = 0;
  const uint32_t osFirst = wayne_emmc_window_first ();
  if (osFirst < 0x800u) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:noos");
    return 0;
  }
  const uint32_t udFirst = (osFirst - 0x800u) & ~0x7ffu;
  uint8_t hdr[512];
  uint32_t sysFirst = 0u, sysSectors = 0u;
  if (wayne_emmc_read (udFirst, 1u, hdr) && memcmp (hdr, "SHNGROOT", 8u) == 0) {
    uint32_t wcount = 0;
    memcpy (&wcount, hdr + 12, 4u);
    if (wcount > 3u) wcount = 3u;
    for (uint32_t i = 0u; i < wcount; i++) {
      const uint8_t *w = hdr + 24u + i * 128u;
      if (strncmp (reinterpret_cast<const char *> (w), "SystemOS", 8u) == 0) {
        uint64_t offBytes = 0, szBytes = 0;
        memcpy (&offBytes, w + 32u, 8u);
        memcpy (&szBytes, w + 40u, 8u);
        sysFirst = udFirst + static_cast<uint32_t> (offBytes / kBlockBytes);
        sysSectors = static_cast<uint32_t> (szBytes / kBlockBytes);
        break;
      }
    }
  }
  if (!sysFirst || !sysSectors) {
    sysFirst = udFirst + 0xa7d000u;
    sysSectors = 5324800u;
  }
  uint8_t sb[512];
  if (!wayne_emmc_read (sysFirst, 1u, sb)) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:rderr@%x", sysFirst);
    return 0;
  }
  if (memcmp (sb + 0x20, "NXSB", 4u) != 0) {
    /* Check if SystemOS has a GPT header (e.g. partition at +0x22 or +0x28) */
    uint32_t foundOff = 0u;
    static const uint32_t kTryOffs[] = { 0x22u, 0x28u, 0x40u, 0x80u, 0x800u };
    for (uint32_t k = 0u; k < 5u; k++) {
      uint8_t sb2[512];
      if (wayne_emmc_read (sysFirst + kTryOffs[k], 1u, sb2) &&
          memcmp (sb2 + 0x20, "NXSB", 4u) == 0) {
        foundOff = kTryOffs[k];
        break;
      }
    }
    if (!foundOff) {
      uint32_t m0 = 0, m20 = 0;
      memcpy (&m0, sb, 4u);
      memcpy (&m20, sb + 0x20, 4u);
      snprintf (r11_sysos_info, sizeof (r11_sysos_info), "nonxsb@%x:%08x/%08x", sysFirst, m0, m20);
      return 0;
    }
    sysFirst += foundOff;
    if (sysSectors > foundOff) sysSectors -= foundOff;
  }
  IOPlatformExpert *platform = IOService::getPlatform ();
  WayneBlockDevice *dev = new WayneBlockDevice;
  if (!platform || !dev || !dev->init (nullptr)) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:devinit");
    return 0;
  }
  gSysOsWindow.device = dev;
  gSysOsWindow.first = sysFirst;
  gSysOsWindow.sectors = sysSectors;
  if (!dev->attach (platform) || !dev->start (platform)) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:devstart");
    return 0;
  }
  const OSMetaClass *driverMeta = lookupMetaClass ("IOBlockStorageDriver");
  IOService *driver = driverMeta ? static_cast<IOService *> (driverMeta->alloc ()) : nullptr;
  if (!driver || !driver->init (nullptr) || !driver->attach (dev) || !driver->start (dev)) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:drvstart");
    return 0;
  }
  IORegistryEntry *mediaEntry = driver->getChildEntry (gIOServicePlane);
  IOMedia *sysMedia = mediaEntry ? static_cast<IOMedia *> (mediaEntry->metaCast ("IOMedia")) : nullptr;
  if (!sysMedia) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:nomedia");
    return 0;
  }
  OSSharedPtr<OSString> hint = OSString::withCString (kApfsContentHint);
  if (hint) {
    sysMedia->setProperty (kContentHintKey, hint.get ());
  }
  sysMedia->registerService ();
  IOSleep (100);

  const OSMetaClass *schemeMeta = lookupMetaClass ("AppleAPFSContainerScheme");
  IOService *scheme = schemeMeta ? static_cast<IOService *> (schemeMeta->alloc ()) : nullptr;
  OSSharedPtr<OSDictionary> props = OSDictionary::withCapacity (5u);
  OSSharedPtr<OSNumber> scoreNum = OSNumber::withNumber (kApfsSchemeProbeScore, 32);
  const bool propsOk = scheme && props && scoreNum &&
      setDictionaryString (props.get (), "IOClass", "AppleAPFSContainerScheme") &&
      setDictionaryString (props.get (), "IOMatchCategory", "IOStorage") &&
      setDictionaryString (props.get (), "CFBundleIdentifier", "com.apple.filesystems.apfs") &&
      setDictionaryString (props.get (), "IOProviderClass", "IOMedia") &&
      props->setObject ("IOProbeScore", scoreNum.get ());
  SInt32 score = static_cast<SInt32> (kApfsSchemeProbeScore);
  if (!propsOk || !scheme->init (props.get ()) || !scheme->attach (sysMedia) ||
      !scheme->probe (sysMedia, &score) || !scheme->start (sysMedia)) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:scheme0");
    return 0;
  }
  scheme->registerService ();
  IOSleep (100);
  OSSharedPtr<OSIterator> ch = scheme->getChildIterator (gIOServicePlane);
  IOService *apfsMedia = ch ? OSDynamicCast (IOService, ch->getNextObject ()) : nullptr;
  if (!apfsMedia) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:noapfsM");
    return 0;
  }
  gSysOsApfsDone = 0;
  gSysOsApfsContainer = nullptr;
  gSysOsApfsJob.providerIndex = 3u;
  gSysOsApfsJob.scheme = scheme;
  gSysOsApfsJob.media = apfsMedia;
  scheme->retain ();
  apfsMedia->retain ();
  if (!gSysOsApfsCall) {
    gSysOsApfsCall = thread_call_allocate_with_options (
        wayneApfsContainerCall, &gSysOsApfsJob,
        THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  }
  if (!gSysOsApfsCall || thread_call_enter (gSysOsApfsCall)) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:nothd");
    return 0;
  }
  for (uint32_t i = 0u; i < 150u && !gSysOsApfsDone; i++) {
    IOSleep (200);
  }
  if (!gSysOsApfsDone || !gSysOsApfsContainer) {
    snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:ctimeo");
    return 0;
  }
  for (uint32_t attempt = 0u; attempt < 50u; attempt++) {
    OSSharedPtr<OSDictionary> matching = IOService::serviceMatching ("IOMedia");
    OSSharedPtr<OSIterator> vit = matching ? IOService::getMatchingServices (matching.get ()) : nullptr;
    if (vit) {
      while (OSObject *obj = vit->getNextObject ()) {
        IOService *v = OSDynamicCast (IOService, obj);
        if (!v || v == sysMedia || v == apfsMedia || v == gWholeMedia) continue;
        OSSharedPtr<OSObject> bsdObj = v->copyProperty ("BSD Name");
        OSString *bsd = OSDynamicCast (OSString, bsdObj.get ());
        const char *bn = bsd ? bsd->getCStringNoCopy () : nullptr;
        if (!bn || strncmp (bn, "disk", 4u) != 0) continue;
        if (bn[4] < '2' || bn[4] > '9' || !strchr (bn + 5, 's')) continue;
        OSSharedPtr<OSObject> ctObj = v->copyProperty ("Content");
        OSString *ct = OSDynamicCast (OSString, ctObj.get ());
        const char *cts = ct ? ct->getCStringNoCopy () : nullptr;
        if (cts && (strncmp (cts, "EF57347C", 8u) == 0 || strcmp (cts, "Apple_APFS") == 0)) continue;
        OSSharedPtr<OSObject> uuidObj = v->copyProperty ("UUID");
        OSString *uuid = OSDynamicCast (OSString, uuidObj.get ());
        const char *u = uuid ? uuid->getCStringNoCopy () : "?";
        if (strncmp (u, "97A3EB1A", 8u) == 0 || strncmp (u, "97a3eb1a", 8u) == 0) continue;
        if (strncmp (u, "9AFDD6E6", 8u) == 0 || strncmp (u, "9afdd6e6", 8u) == 0) continue;
        const char *nm = v->getName () ? v->getName () : "?";
        if (strcmp (nm, "Data") == 0 || strcmp (nm, "OwnerData") == 0) continue;
        OSSharedPtr<OSObject> majObj = v->copyProperty ("BSD Major");
        OSSharedPtr<OSObject> minObj = v->copyProperty ("BSD Minor");
        OSNumber *maj = OSDynamicCast (OSNumber, majObj.get ());
        OSNumber *min = OSDynamicCast (OSNumber, minObj.get ());
        snprintf (outPath, cap, "/dev/%s", bn);
        snprintf (r11_sysos_info, sizeof (r11_sysos_info), "%.14s/%.8s", nm, u);
        if (outDev && maj && min) {
          *outDev = static_cast<dev_t> ((maj->unsigned32BitValue () << 24) | (min->unsigned32BitValue () & 0xffffffu));
        }
        return 1;
      }
    }
    IOSleep (100);
  }
  snprintf (r11_sysos_info, sizeof (r11_sysos_info), "sys:novol");
  return 0;
}

#include "WayneVolumeIdentity.inc"

#pragma clang diagnostic pop
