/*
 * R11Block -- expose the OPPO R11 eMMC APFS container as an IOBlockStorageDevice
 * so that XNU's own IOBlockStorageDriver and IOMedia sit above the board's proven
 * eMMC read path (bsd/dev/qcom_emmc.c), and the APFS kext's container scheme can
 * claim the media by its Content Hint.
 *
 * Why this exists at all: apfs mounts a *volume* device (the /dev/diskXsY media
 * that its own container scheme publishes from an IOMedia), never the raw
 * container device. Mounting the mdN seed device directly returns EPERM, which is
 * what stopped the Data mount on this port before this driver.
 *
 * The shape follows UniXNU-wayne's drivers/WayneBlock: the class carries its own
 * OSMetaClass because the runtime superclass (IOBlockStorageDevice) lives in
 * IOStorageFamily, which is a prelinked root and exports no symbol for it, and the
 * media is created by the standard IOBlockStorageDriver instead of by hand.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOMedia.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern "C" int qcom_emmc_read_blocks(uint64_t lba, uint32_t count, uint8_t *buf);
/* Panel-visible progress of r11_block_publish(); see the definition for the code list. */
volatile int r11_block_stage;
extern "C" volatile uint64_t qcom_emmc_part_lba;
extern "C" volatile uint64_t qcom_emmc_part_n;
/* The kernel's own kmod record; preModLoad/postModLoad register a runtime metaclass. */
extern "C" kmod_info_t g_kernel_kmod_info;

static const uint32_t kBlockBytes = 512;
static const char *const kContentHintKey = "Content Hint";
/* The APFS container scheme's only personality (read out of __PRELINK_INFO). */
static const char *const kApfsContainerContentHint = "EF57347C-0000-11AA-AA11-00306543ECAC";

/* Offsets where a UniXNU/Oppo userdata window can carry its APFS container. */
static const uint64_t kContainerCandidates[] = {
	0,              /* raw image: container at the window start */
	0x104400 / 512, /* standard userdata: behind the SHNGROOT manifest */
	0x100000 / 512,
};

class R11BlockDevice : public IOBlockStorageDevice {
public:
	class MetaClass : public OSMetaClass {
public:
		MetaClass();
		virtual OSObject *alloc() const APPLE_KEXT_OVERRIDE;
	};

	static const OSMetaClass *superClass;   /* set once IOStorageFamily is up */
	/* The metaclass is constructed at publish time, not by the kernel's static
	 * initialiser pass: at boot IOStorageFamily is not up yet, so the base
	 * constructor would register a class with a null superclass and corrupt the
	 * metaclass chain (which stalled IOKit matching). The storage below is what
	 * the metaclass is placement-constructed into. */
	static MetaClass gMetaClass;
	/* The compiler's static initialiser for this file: it constructs gMetaClass,
	 * which must not happen at boot (IOStorageFamily is not up yet). The kernel's
	 * __mod_init_func entry is stripped in the build and this is called at publish
	 * time instead, after superClass is known. */
	static void staticInit();

	virtual const OSMetaClass *getMetaClass() const APPLE_KEXT_OVERRIDE
	{
		return &gMetaClass;
	}

	R11BlockDevice();
	virtual ~R11BlockDevice() APPLE_KEXT_OVERRIDE;

	virtual bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doEjectMedia(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doFormatMedia(UInt64 byteCapacity) APPLE_KEXT_OVERRIDE;
	virtual UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const APPLE_KEXT_OVERRIDE;
	virtual IOReturn doSynchronizeCache(void) APPLE_KEXT_OVERRIDE;
	virtual char *getVendorString(void) APPLE_KEXT_OVERRIDE;
	virtual char *getProductString(void) APPLE_KEXT_OVERRIDE;
	virtual char *getRevisionString(void) APPLE_KEXT_OVERRIDE;
	virtual char *getAdditionalDeviceInfoString(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportBlockSize(UInt64 *blockSize) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportEjectability(bool *isEjectable) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportMaxValidBlock(UInt64 *maxBlock) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportMediaState(bool *mediaPresent, bool *changedState = 0) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportRemovability(bool *isRemovable) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportWriteProtection(bool *isWriteProtected) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getWriteCacheState(bool *enabled) APPLE_KEXT_OVERRIDE;
	/* These base implementations live in IOStorageFamily and are not exported by the
	 * prelinked kernel, so every one the vtable can name is implemented here. */
	virtual OSObject *getProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doDiscard(UInt64 block, UInt64 nblks) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doLockUnlockMedia(bool doLock) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportLockability(bool *isLockable) APPLE_KEXT_OVERRIDE;
	virtual IOReturn reportPollRequirements(bool *pollRequired, bool *pollIsExpensive) APPLE_KEXT_OVERRIDE;
	static void *operator new(size_t size) { return OSObject::operator new(size); }
	static void operator delete(void *memory, size_t size) { OSObject::operator delete(memory, size); }
	virtual IOReturn setWriteCacheState(bool enabled) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
	    IOStorageAttributes *attributes, IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE;
	virtual IOReturn requestIdle(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
	    IOStorageUnmapOptions options = 0) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doSetPriority(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
	    IOStoragePriority priority) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doSynchronize(UInt64 block, UInt64 nblks,
	    IOStorageSynchronizeOptions options = 0) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doGetProvisionStatus(UInt64 block, UInt64 nblks, UInt32 *extentsCount,
	    IOBlockStorageProvisionDeviceExtent *extents,
	    IOStorageGetProvisionStatusOptions options = 0) APPLE_KEXT_OVERRIDE;
};

const OSMetaClass *R11BlockDevice::superClass = nullptr;
R11BlockDevice::MetaClass R11BlockDevice::gMetaClass;

R11BlockDevice::MetaClass::MetaClass()
	: OSMetaClass("R11BlockDevice", R11BlockDevice::superClass, sizeof(R11BlockDevice))
{
}

extern "C" void r11_block_file_static_init(void) __asm__("__GLOBAL__sub_I_R11Block.cpp");

void
R11BlockDevice::staticInit(void)
{
	r11_block_file_static_init();
}

OSObject *
R11BlockDevice::MetaClass::alloc() const
{
	return new R11BlockDevice;
}

/*
 * Geometry lives beside the object: the class layout is pinned to
 * IOBlockStorageDevice's, so the window cannot be a member.
 */
struct R11Window {
	const void *device;
	uint64_t first;         /* first 512-byte block of the media */
	uint64_t sectors;
};

static R11Window gWindow = { nullptr, 0, 0 };

static bool
windowRead(uint64_t block, uint32_t count, uint8_t *buffer)
{
	const R11Window *window = &gWindow;

	if (!window->device || !window->sectors || block > window->sectors ||
	    count > window->sectors - block) {
		return false;
	}
	return qcom_emmc_read_blocks(window->first + block, count, buffer) == 0;
}

/* IOStorage::complete() lives in IOStorageFamily and is not exported either. */
static void
completeIo(IOStorageCompletion *completion, IOReturn status, UInt64 actualByteCount)
{
	if (completion && completion->action) {
		completion->action(completion->target, completion->parameter, status, actualByteCount);
	}
}

R11BlockDevice::R11BlockDevice()
	: IOBlockStorageDevice(&R11BlockDevice::gMetaClass)
{
	_expansionData = nullptr;
	R11BlockDevice::gMetaClass.instanceConstructed();
}

R11BlockDevice::~R11BlockDevice()
{
}

bool
R11BlockDevice::init(OSDictionary *properties)
{
	/* IOBlockStorageDevice::init lives in IOStorageFamily and is not exported; the
	 * base only forwards to IOService in any case (UniXNU-wayne does the same). */
	r11_block_stage = 1521;
	printf("r11-block: init enter\n");
	if (!IOService::init(properties)) {
		printf("r11-block: IOService::init refused\n");
		r11_block_stage = 1522;
		return false;
	}
	printf("r11-block: IOService::init ok\n");
	r11_block_stage = 1523;
	/* IOBlockStorageDriver's personality matches on this type key. */
	{
		OSPtr<const OSSymbol> key = OSSymbol::withCString("IOBlockStorageDevice Type");
		OSPtr<OSString> value = OSString::withCString("Generic");

		if (key && value) {
			setProperty(key, value);
		}
	}
	r11_block_stage = 1524;
	return true;
}

IOReturn
R11BlockDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
    IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
	static const uint32_t kChunk = 0x10000;         /* 64 KiB bounce window */
	const uint64_t bytes = nblks * kBlockBytes;
	IOLock *lock = nullptr;
	IOStorageCompletion callback;
	uint8_t *bounce;
	IOReturn status = kIOReturnSuccess;
	uint64_t done = 0;

	(void)attributes;
	if (!completion || !completion->action) {
		return kIOReturnBadArgument;
	}
	callback = *completion;
	if (!buffer || (buffer->getDirection() != kIODirectionIn)) {
		/* The board's eMMC path is read-only; a write mount must fail loudly. */
		completeIo(&callback, kIOReturnNotWritable, 0);
		return kIOReturnNotWritable;
	}
	if (bytes > buffer->getLength() || (nblks * kBlockBytes) / kBlockBytes != nblks) {
		completeIo(&callback, kIOReturnBadArgument, 0);
		return kIOReturnBadArgument;
	}
	bounce = (uint8_t *)IOMalloc(kChunk);
	if (!bounce) {
		completeIo(&callback, kIOReturnNoMemory, 0);
		return kIOReturnNoMemory;
	}
	lock = IOLockAlloc();
	while (done < bytes) {
		uint64_t chunk = bytes - done;
		uint32_t blocks;

		if (chunk > kChunk) {
			chunk = kChunk;
		}
		blocks = (uint32_t)(chunk / kBlockBytes);
		if (!blocks) {
			break;
		}
		if (!windowRead(block + done / kBlockBytes, blocks, bounce)) {
			status = kIOReturnIOError;
			break;
		}
		if (buffer->writeBytes(done, bounce, (UInt32)blocks * kBlockBytes) !=
		    (UInt32)blocks * kBlockBytes) {
			status = kIOReturnIOError;
			break;
		}
		done += (uint64_t)blocks * kBlockBytes;
	}
	if (lock) {
		IOLockFree(lock);
	}
	IOFree(bounce, kChunk);
	completeIo(&callback, status, done);
	return status;
}

IOReturn
R11BlockDevice::doEjectMedia(void)
{
	return kIOReturnUnsupported;
}

IOReturn
R11BlockDevice::doFormatMedia(UInt64 byteCapacity)
{
	(void)byteCapacity;
	return kIOReturnUnsupported;
}

UInt32
R11BlockDevice::doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const
{
	if (capacities && capacitiesMaxCount) {
		capacities[0] = gWindow.sectors * kBlockBytes;
		return 1;
	}
	return 0;
}

IOReturn
R11BlockDevice::doSynchronizeCache(void)
{
	return kIOReturnSuccess;        /* nothing is ever written */
}

char *
R11BlockDevice::getVendorString(void)
{
	return (char *)"OPPO";
}

char *
R11BlockDevice::getProductString(void)
{
	return (char *)"R11 eMMC APFS";
}

char *
R11BlockDevice::getRevisionString(void)
{
	return (char *)"1.0";
}

char *
R11BlockDevice::getAdditionalDeviceInfoString(void)
{
	return (char *)"qcom_emmc read-only";
}

IOReturn
R11BlockDevice::reportBlockSize(UInt64 *blockSize)
{
	if (!blockSize) {
		return kIOReturnBadArgument;
	}
	*blockSize = kBlockBytes;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::reportEjectability(bool *isEjectable)
{
	if (!isEjectable) {
		return kIOReturnBadArgument;
	}
	*isEjectable = false;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::reportMaxValidBlock(UInt64 *maxBlock)
{
	if (!maxBlock) {
		return kIOReturnBadArgument;
	}
	*maxBlock = gWindow.sectors ? gWindow.sectors - 1 : 0;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::reportMediaState(bool *mediaPresent, bool *changedState)
{
	if (!mediaPresent) {
		return kIOReturnBadArgument;
	}
	*mediaPresent = gWindow.sectors != 0;
	if (changedState) {
		*changedState = false;
	}
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::reportRemovability(bool *isRemovable)
{
	if (!isRemovable) {
		return kIOReturnBadArgument;
	}
	*isRemovable = false;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::reportWriteProtection(bool *isWriteProtected)
{
	if (!isWriteProtected) {
		return kIOReturnBadArgument;
	}
	*isWriteProtected = true;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::getWriteCacheState(bool *enabled)
{
	if (!enabled) {
		return kIOReturnBadArgument;
	}
	*enabled = false;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::setWriteCacheState(bool enabled)
{
	(void)enabled;
	return kIOReturnUnsupported;
}

OSObject *
R11BlockDevice::getProperty(const OSSymbol *key) const
{
	return IOService::getProperty(key);
}

IOReturn
R11BlockDevice::setProperties(OSObject *properties)
{
	(void)properties;
	return kIOReturnUnsupported;
}

IOReturn
R11BlockDevice::doDiscard(UInt64 block, UInt64 nblks)
{
	(void)block;
	(void)nblks;
	return kIOReturnUnsupported;
}

IOReturn
R11BlockDevice::doLockUnlockMedia(bool doLock)
{
	(void)doLock;
	return kIOReturnUnsupported;
}

IOReturn
R11BlockDevice::reportLockability(bool *isLockable)
{
	if (!isLockable) {
		return kIOReturnBadArgument;
	}
	*isLockable = false;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::reportPollRequirements(bool *pollRequired, bool *pollIsExpensive)
{
	if (!pollRequired || !pollIsExpensive) {
		return kIOReturnBadArgument;
	}
	*pollRequired = false;
	*pollIsExpensive = false;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::requestIdle(void)
{
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
    IOStorageUnmapOptions options)
{
	(void)extents;
	(void)extentsCount;
	(void)options;
	return kIOReturnUnsupported;
}

IOReturn
R11BlockDevice::doSetPriority(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
    IOStoragePriority priority)
{
	(void)extents;
	(void)extentsCount;
	(void)priority;
	return kIOReturnUnsupported;
}

IOReturn
R11BlockDevice::doSynchronize(UInt64 block, UInt64 nblks, IOStorageSynchronizeOptions options)
{
	(void)block;
	(void)nblks;
	(void)options;
	return kIOReturnSuccess;
}

IOReturn
R11BlockDevice::doGetProvisionStatus(UInt64 block, UInt64 nblks, UInt32 *extentsCount,
    IOBlockStorageProvisionDeviceExtent *extents, IOStorageGetProvisionStatusOptions options)
{
	(void)block;
	(void)nblks;
	(void)extents;
	(void)options;
	if (extentsCount) {
		*extentsCount = 0;
	}
	return kIOReturnUnsupported;
}

/*
 * The macOS SDK's OSMetaClass declares more vtable padding virtuals than the
 * iOS 16.5 kernel defines (APPLE_KEXT_VTABLE_PADDING differs between the two
 * header sets), so this object's metaclass vtable names slots the prelinked
 * kernel never exports. They are never called; give them bodies so the kernel
 * link resolves.
 */
extern "C" {
#define R11_METACLASS_RESERVED(n) \
	void r11_metaclass_reserved##n(void) __asm__("__ZN11OSMetaClass21_RESERVEDOSMetaClass" #n "Ev"); \
	void r11_metaclass_reserved##n(void) {}
R11_METACLASS_RESERVED(0)
R11_METACLASS_RESERVED(1)
R11_METACLASS_RESERVED(2)
R11_METACLASS_RESERVED(3)
R11_METACLASS_RESERVED(4)
R11_METACLASS_RESERVED(5)
R11_METACLASS_RESERVED(6)
R11_METACLASS_RESERVED(7)
}

/* --------------------------------------------------------------- publish path */

static const OSMetaClass *
lookupMetaClass(const char *text)
{
	OSPtr<const OSSymbol> name = OSSymbol::withCString(text);

	return name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
}

/* Per-step progress, read by the boot panel (see the definition above). */

static bool
publishContainerWindow(uint64_t first, uint64_t sectors)
{
	OSPtr<OSString> hint;
	IOPlatformExpert *platform;
	IOService *driver;
	const OSMetaClass *base;
	const OSMetaClass *driverMeta;
	IORegistryEntry *mediaEntry;
	IOMedia *whole;
	R11BlockDevice *device;
	void *handle;

	r11_block_stage = 10;
	base = lookupMetaClass("IOBlockStorageDevice");
	if (!base || base->getClassSize() != sizeof(R11BlockDevice)) {
		printf("r11-block: IOBlockStorageDevice ABI mismatch (%u vs %u)\n",
		    base ? (unsigned)base->getClassSize() : 0u, (unsigned)sizeof(R11BlockDevice));
		return false;
	}
	r11_block_stage = 11;
	R11BlockDevice::superClass = base;
	r11_block_stage = 12;
	handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		printf("r11-block: preModLoad failed\n");
		return false;
	}
	/* The metaclass is constructed between preModLoad and postModLoad, exactly like a
	 * kext's static initialiser runs at that point (UniXNU-wayne's block driver does
	 * the same); constructing it earlier leaves it outside the kmod's class list. */
	r11_block_stage = 121;
	R11BlockDevice::staticInit();
	r11_block_stage = 13;
	if (OSMetaClass::postModLoad(handle)) {
		printf("r11-block: postModLoad failed\n");
		return false;
	}

	r11_block_stage = 14;
	platform = IOService::getPlatform();
	if (!platform) {
		printf("r11-block: no platform expert\n");
		return false;
	}
	r11_block_stage = 15;           /* 15: about to allocate the device */
	device = new R11BlockDevice;
	r11_block_stage = 15 ? 151 : 151;   /* 151: constructor returned */
	if (!device) {
		printf("r11-block: device allocation failed\n");
		return false;
	}
	r11_block_stage = 152;          /* 152: about to init */
	if (!device->init(nullptr)) {
		printf("r11-block: device init failed\n");
		return false;
	}
	r11_block_stage = 153;          /* 153: init returned true */
	gWindow.device = device;
	gWindow.first = first;
	gWindow.sectors = sectors;
	r11_block_stage = 16;
	if (!device->attach(platform)) {
		printf("r11-block: device attach failed\n");
		return false;
	}
	r11_block_stage = 17;
	if (!device->start(platform)) {
		printf("r11-block: device attach/start failed\n");
		return false;
	}

	r11_block_stage = 18;
	driverMeta = lookupMetaClass("IOBlockStorageDriver");
	driver = driverMeta ? (IOService *)driverMeta->alloc() : nullptr;
	r11_block_stage = 19;
	if (!driver || !driver->init(nullptr)) {
		printf("r11-block: driver init failed\n");
		return false;
	}
	r11_block_stage = 20;
	if (!driver->attach(device)) {
		printf("r11-block: driver attach failed\n");
		return false;
	}
	r11_block_stage = 21;
	if (!driver->start(device)) {
		printf("r11-block: IOBlockStorageDriver failed\n");
		return false;
	}
	r11_block_stage = 22;
	mediaEntry = driver->getChildEntry(gIOServicePlane);
	whole = mediaEntry ? (IOMedia *)mediaEntry->metaCast("IOMedia") : nullptr;
	if (!whole) {
		printf("r11-block: no IOMedia\n");
		return false;
	}
	r11_block_stage = 23;
	hint = OSString::withCString(kApfsContainerContentHint);
	if (hint) {
		whole->setProperty(kContentHintKey, hint);
	}
	printf("r11-block: published %llu sectors at %llu (content hint %s)\n",
	    sectors, first, hint ? "set" : "missing");
	return true;
}

/* Panel visibility: 0 = not requested/failed, 1 = media published,
 * 2 = device/IOMedia built but content hint not set, negative = stage. */
volatile int r11_block_state = -1;

extern "C" int
r11_block_publish(void)
{
	static int published;
	uint64_t base;
	uint64_t count;
	uint64_t start = 0;
	uint64_t sectors = 0;
	uint8_t *block = nullptr;

	r11_block_stage = 1;            /* entry */
	if (published) {
		return published;
	}
	if (!PE_parse_boot_argn("r11-block", &published, sizeof(published)) || published == 0) {
		published = 0;
		r11_block_state = 0;
		return 0;               /* not requested */
	}
	published = 0;
	r11_block_stage = 2;            /* requested */
	base = qcom_emmc_part_lba;
	count = qcom_emmc_part_n;
	r11_block_stage = 3;            /* window read */
	if (!count) {
		printf("r11-block: no eMMC window\n");
		r11_block_state = -2;
		return -1;
	}
	r11_block_stage = 4;            /* about to allocate the probe buffer */
	block = (uint8_t *)IOMalloc(4096);
	if (!block) {
		return -1;
	}
	/* Find the APFS container: NXSB sits at container offset +0x20. */
	for (unsigned i = 0; i < sizeof(kContainerCandidates) / sizeof(kContainerCandidates[0]); i++) {
		uint64_t candidate = kContainerCandidates[i];

		if (candidate >= count) {
			continue;
		}
		if (qcom_emmc_read_blocks(base + candidate, 1, block) != 0) {
			continue;
		}
		if (memcmp(block + 0x20, "NXSB", 4) != 0) {
			continue;
		}
		{
			uint32_t block_size = *(volatile uint32_t *)(block + 0x24);
			uint64_t block_count = *(volatile uint64_t *)(block + 0x28);

			if (block_size != 4096 || block_count == 0) {
				continue;
			}
			start = candidate;
			sectors = block_count * (block_size / kBlockBytes);
			if (start + sectors > count) {
				sectors = count - start;
			}
			printf("r11-block: NXSB at +%llu sectors, %llu sectors\n", start, sectors);
			break;
		}
	}
	IOFree(block, 4096);
	if (!sectors) {
		printf("r11-block: no APFS container in the window\n");
		r11_block_state = -3;
		return -1;
	}
	r11_block_state = 2;
	if (!publishContainerWindow(base + start, sectors)) {
		r11_block_state = -4;
		return -1;
	}
	r11_block_state = 1;
	published = 1;
	return 1;
}
