/*
 * WayneHID.cpp: IOHIDEventService + WayneHIDButtons + WayneHIDTouch for
 * Darwin 24 (22H374) backboardd/SpringBoard on Xiaomi Mi 6X (wayne, 1080x2160).
 *
 * Adapted from UniXNU-marble MarbleHID.cpp; wire format audited 100% identical
 * against 22H374 com.apple.iokit.IOHIDFamily (sMethods @ 0xfffffff006d68c08,
 * IOHIDEvent size table @ 0xfffffff00527caa8).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>

#include "IOHIDEventService.h"
#include "IOHIDEventServiceUserClient.h"
#include "IOHIDEvent.h"
#include "IOHIDKeys.h"
#include "IOHIDPrivateKeys.h"
#include "IOHIDUsageTables.h"
#include "../R11TouchTelemetry.h"

extern "C" uint64_t mach_absolute_time(void);

class IOHIDEventServiceClient : public OSObject {
  OSDeclareDefaultStructors(IOHIDEventServiceClient);
public:
  bool                      initClient() { return OSObject::init(); }
  IOService                *client;
  void                     *context;
  IOHIDEventService::Action action;
};
OSDefineMetaClassAndStructors(IOHIDEventServiceClient, OSObject);

#define super IOService
OSDefineMetaClassAndStructors(IOHIDEventService, IOService);

bool
IOHIDEventService::start(IOService *provider)
{
  if (!super::start(provider)) {
    return false;
  }
  _clientLock = IOLockAlloc();
  _clients = OSArray::withCapacity(2);
  _hidWorkLoop = getWorkLoop();
  if (!_clientLock || !_clients || !_hidWorkLoop) {
    return false;
  }
  _hidWorkLoop->retain();
  _hidGate = IOCommandGate::commandGate(this);
  if (!_hidGate || _hidWorkLoop->addEventSource(_hidGate) != kIOReturnSuccess) {
    return false;
  }

  OSString *transport = getTransport();
  OSString *product = getProduct();
  setProperty(kIOHIDTransportKey, transport);
  setProperty(kIOHIDProductKey, product);
  setProperty(kIOHIDManufacturerKey, "Apple");
  setProperty(kIOHIDVendorIDKey, getVendorID(), 32);
  setProperty(kIOHIDProductIDKey, getProductID(), 32);
  setProperty(kIOHIDLocationIDKey, static_cast<unsigned long long>(getProductID()), 32);
  setProperty(kIOHIDReportIntervalKey, getReportInterval(), 32);
  setProperty(kIOHIDPrimaryUsagePageKey, getPrimaryUsagePage(), 32);
  setProperty(kIOHIDPrimaryUsageKey, getPrimaryUsage(), 32);
  setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
  OSSafeReleaseNULL(transport);
  OSSafeReleaseNULL(product);

  OSDictionary *pair = OSDictionary::withCapacity(2);
  OSArray *pairs = OSArray::withCapacity(1);
  OSNumber *page = OSNumber::withNumber(getPrimaryUsagePage(), 32);
  OSNumber *usage = OSNumber::withNumber(getPrimaryUsage(), 32);
  if (pair && pairs && page && usage) {
    pair->setObject(kIOHIDDeviceUsagePageKey, page);
    pair->setObject(kIOHIDDeviceUsageKey, usage);
    pairs->setObject(pair);
    setProperty(kIOHIDDeviceUsagePairsKey, pairs);
  }
  OSSafeReleaseNULL(pair);
  OSSafeReleaseNULL(pairs);
  OSSafeReleaseNULL(page);
  OSSafeReleaseNULL(usage);

  setProperty("HIDServiceSupport", kOSBooleanTrue);
  setProperty("IOUserClientClass", "IOHIDEventServiceUserClient");
  setProperty("NativeSandboxGrantProcess", "backboardd,SpringBoard");
  return true;
}

void
IOHIDEventService::free(void)
{
  if (_hidGate && _hidWorkLoop) {
    _hidWorkLoop->removeEventSource(_hidGate);
  }
  OSSafeReleaseNULL(_hidGate);
  OSSafeReleaseNULL(_hidWorkLoop);
  OSSafeReleaseNULL(_clients);
  if (_clientLock) {
    IOLockFree(_clientLock);
    _clientLock = nullptr;
  }
  super::free();
}

bool
IOHIDEventService::open(IOService *client, IOOptionBits options, void *context, Action action)
{
  IOHIDEventServiceClient *data = OSTypeAlloc(IOHIDEventServiceClient);
  bool ok = false;

  if (data && data->initClient()) {
    data->client = client;
    data->context = context;
    data->action = action;
    ok = super::open(client, options, data);
  }
  OSSafeReleaseNULL(data);
  if (ok) {
    if (getProductID() == 1u) {
      __atomic_add_fetch(&gWayneUITelemetry.hid_btn_opens, 1u, __ATOMIC_RELAXED);
    } else if (getProductID() == 2u) {
      __atomic_add_fetch(&gWayneUITelemetry.hid_touch_opens, 1u, __ATOMIC_RELAXED);
      IOLockLock(_clientLock);
      const uint32_t count = _clients ? _clients->getCount() : 0u;
      IOLockUnlock(_clientLock);
      __atomic_store_n(&gWayneUITelemetry.hid_touch_open_now, count, __ATOMIC_RELAXED);
    }
  }
  IOLog("WayneHID: %s open by %s -> %d\n", getName(), client ? client->getName() : "?", ok);
  return ok;
}

void
IOHIDEventService::close(IOService *forClient, IOOptionBits options)
{
  super::close(forClient, options);
  if (getProductID() == 2u && _clientLock) {
    IOLockLock(_clientLock);
    const uint32_t count = _clients ? _clients->getCount() : 0u;
    IOLockUnlock(_clientLock);
    __atomic_store_n(&gWayneUITelemetry.hid_touch_open_now, count, __ATOMIC_RELAXED);
  }
}

bool
IOHIDEventService::handleOpen(IOService *client, IOOptionBits options __unused, void *argument)
{
  IOHIDEventServiceClient *data = OSDynamicCast(IOHIDEventServiceClient, static_cast<OSObject *>(argument));
  bool ok = false;

  if (!data) {
    return false;
  }
  IOLockLock(_clientLock);
  if (!handleIsOpenLocked(client)) {
    OSArray *next = OSArray::withArray(_clients, _clients->getCount() + 1);
    if (next && next->setObject(data)) {
      _clients->release();
      _clients = next;
      ok = true;
    } else {
      OSSafeReleaseNULL(next);
    }
  }
  IOLockUnlock(_clientLock);
  return ok;
}

void
IOHIDEventService::handleClose(IOService *client, IOOptionBits options __unused)
{
  IOLockLock(_clientLock);
  OSArray *next = OSArray::withCapacity(_clients->getCount());
  if (next) {
    for (unsigned int i = 0; i < _clients->getCount(); i++) {
      IOHIDEventServiceClient *data = static_cast<IOHIDEventServiceClient *>(_clients->getObject(i));
      if (data->client != client) {
        next->setObject(data);
      }
    }
    _clients->release();
    _clients = next;
  }
  IOLockUnlock(_clientLock);
}

bool
IOHIDEventService::handleIsOpenLocked(const IOService *client) const
{
  for (unsigned int i = 0; i < _clients->getCount(); i++) {
    IOHIDEventServiceClient *data = static_cast<IOHIDEventServiceClient *>(_clients->getObject(i));
    if (client == nullptr || data->client == client) {
      return true;
    }
  }
  return false;
}

bool
IOHIDEventService::handleIsOpen(const IOService *client) const
{
  IOLockLock(_clientLock);
  bool isOpen = handleIsOpenLocked(client);
  IOLockUnlock(_clientLock);
  return isOpen;
}

void
IOHIDEventService::dispatchEvent(IOHIDEvent *event, IOOptionBits options)
{
  OSArray *clients;

  event->setSenderID(getRegistryEntryID());
  IOLockLock(_clientLock);
  clients = _clients;
  clients->retain();
  IOLockUnlock(_clientLock);

  for (unsigned int i = 0; i < clients->getCount(); i++) {
    IOHIDEventServiceClient *data = static_cast<IOHIDEventServiceClient *>(clients->getObject(i));
    if (data->action) {
      (*data->action)(data->client, this, data->context, event, options);
    }
  }
  clients->release();
}

IOHIDEvent *
IOHIDEventService::copyEvent(IOHIDEventType type __unused, IOHIDEvent *matching __unused, IOOptionBits options __unused)
{
  return nullptr;
}

IOHIDEvent *
IOHIDEventService::copyMatchingEvent(OSDictionary *matching __unused)
{
  return nullptr;
}

IOReturn
IOHIDEventService::setElementValue(UInt32 usagePage __unused, UInt32 usage __unused, UInt32 value __unused)
{
  return kIOReturnUnsupported;
}

IOReturn
IOHIDEventService::setProperties(OSObject *properties)
{
  return OSDynamicCast(OSDictionary, properties) ? kIOReturnSuccess : kIOReturnBadArgument;
}

UInt32
IOHIDEventService::getPrimaryUsagePage()
{
  return 0;
}

UInt32
IOHIDEventService::getPrimaryUsage()
{
  return 0;
}

OSString *
IOHIDEventService::getTransport()
{
  return OSString::withCString("SPU");
}

OSString *
IOHIDEventService::getProduct()
{
  return OSString::withCString(getName());
}

UInt32
IOHIDEventService::getVendorID()
{
  return 0x05ac;
}

UInt32
IOHIDEventService::getProductID()
{
  return 0;
}

UInt32
IOHIDEventService::getReportInterval()
{
  return 10000;
}

IOReturn
IOHIDEventService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
  IOUserClient *client;

  if (type != kIOHIDEventServiceUserClientType) {
    return super::newUserClient(owningTask, securityID, type, properties, handler);
  }
  client = OSTypeAlloc(IOHIDEventServiceUserClient);
  if (!client) {
    return kIOReturnNoMemory;
  }
  if (!client->initWithTask(owningTask, securityID, type)) {
    client->release();
    IOLog("WayneHID: %s user client init refused\n", getName());
    return kIOReturnBadArgument;
  }
  if (!client->attach(this)) {
    client->release();
    return kIOReturnUnsupported;
  }
  if (!client->start(this)) {
    client->detach(this);
    client->release();
    return kIOReturnUnsupported;
  }
  *handler = client;
  return kIOReturnSuccess;
}

class WayneHIDButtons : public IOHIDEventService {
  OSDeclareDefaultStructors(WayneHIDButtons);
public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  void key(UInt32 usage, bool down);
protected:
  virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Consumer; }
  virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Csmr_ConsumerControl; }
  virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 1; }
private:
  static void testFired(OSObject *owner, IOTimerEventSource *sender);
  IOTimerEventSource *fTest;
  UInt32 fTestSecs;
  UInt32 fTestCount;
};
OSDefineMetaClassAndStructors(WayneHIDButtons, IOHIDEventService);

#define WAYNE_TOUCH_FINGERS 10
class WayneHIDTouch : public IOHIDEventService {
  OSDeclareDefaultStructors(WayneHIDTouch);
public:
  virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
  void touch(int finger, bool down, int x, int y);
  void touchFrame(const uint8_t *downMask, const int *xArr, const int *yArr, int maxX, int maxY);
protected:
  virtual UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE { return kHIDPage_Digitizer; }
  virtual UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE { return kHIDUsage_Dig_TouchScreen; }
  virtual UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 2; }
private:
  IOLock *fLock;
  bool    fDown[WAYNE_TOUCH_FINGERS];
  bool    fEdgeTip[WAYNE_TOUCH_FINGERS];
  IOFixed fX[WAYNE_TOUCH_FINGERS];
  IOFixed fY[WAYNE_TOUCH_FINGERS];
};
OSDefineMetaClassAndStructors(WayneHIDTouch, IOHIDEventService);

static WayneHIDButtons *gWayneButtons = nullptr;
static WayneHIDTouch   *gWayneTouch   = nullptr;

bool
WayneHIDButtons::start(IOService *provider)
{
  setName("WayneHIDButtons");
  if (!IOHIDEventService::start(provider)) {
    return false;
  }
  gWayneButtons = this;
  registerService();
  IOLog("WayneHID: WayneHIDButtons registered\n");
  return true;
}

void
WayneHIDButtons::key(UInt32 usage, bool down)
{
  IOHIDEvent *event = IOHIDEvent::keyboardEvent(mach_absolute_time(), kHIDPage_Consumer, usage, down);
  if (event) {
    __atomic_add_fetch(&gWayneUITelemetry.hid_btn_events, 1u, __ATOMIC_RELAXED);
    dispatchEvent(event);
    event->release();
  }
}

void
WayneHIDButtons::testFired(OSObject *owner, IOTimerEventSource *sender)
{
  WayneHIDButtons *self = static_cast<WayneHIDButtons *>(owner);
  const bool press = (self->fTestCount & 1u) == 0u;
  self->key(kHIDUsage_Csmr_Menu, press);
  if (++self->fTestCount < 6u) {
    sender->setTimeoutMS(press ? 100u : self->fTestSecs * 1000u);
  }
}

bool
WayneHIDTouch::start(IOService *provider)
{
  setName("WayneHIDTouch");
  fLock = IOLockAlloc();
  if (!fLock || !IOHIDEventService::start(provider)) {
    return false;
  }
  /* OPPO R11 5.5 英寸屏幕物理尺寸：68 mm x 121 mm（1080 x 1920，16:9）。 */
  setProperty("DisplayIntegrated", kOSBooleanTrue);
  setProperty("SurfaceWidth", static_cast<unsigned long long>(68u << 16u), 32);
  setProperty("SurfaceHeight", static_cast<unsigned long long>(121u << 16u), 32);
  gWayneTouch = this;
  registerService();
  IOLog("WayneHID: WayneHIDTouch registered\n");
  return true;
}

void
WayneHIDTouch::touch(int finger, bool down, int x, int y)
{
  if (finger < 0 || finger >= WAYNE_TOUCH_FINGERS) {
    return;
  }
  uint8_t mask[WAYNE_TOUCH_FINGERS] = {};
  int xs[WAYNE_TOUCH_FINGERS] = {};
  int ys[WAYNE_TOUCH_FINGERS] = {};

  IOLockLock(fLock);
  for (int i = 0; i < WAYNE_TOUCH_FINGERS; i++) {
    mask[i] = fDown[i] ? 1u : 0u;
    xs[i] = static_cast<int>((static_cast<int64_t>(fX[i]) * 1080) >> 16);
    ys[i] = static_cast<int>((static_cast<int64_t>(fY[i]) * 1920) >> 16);
  }
  IOLockUnlock(fLock);

  mask[finger] = down ? 1u : 0u;
  xs[finger] = x;
  ys[finger] = y;
  touchFrame(mask, xs, ys, 1080, 1920);
}

void
WayneHIDTouch::touchFrame(const uint8_t *downMask, const int *xArr, const int *yArr,
    int maxX, int maxY)
{
  if (downMask == nullptr || xArr == nullptr || yArr == nullptr) {
    return;
  }
  if (maxX <= 0) maxX = 1080;
  if (maxY <= 0) maxY = 1920;

  IOFixed nx[WAYNE_TOUCH_FINGERS] = {};
  IOFixed ny[WAYNE_TOUCH_FINGERS] = {};
  bool    nd[WAYNE_TOUCH_FINGERS] = {};

  IOLockLock(fLock);
  bool anyChanged = false;
  int primaryFinger = -1;
  uint32_t downsThisFrame = 0u;
  uint32_t upsThisFrame = 0u;
  int lastPx = 0, lastPy = 0;

  for (int i = 0; i < WAYNE_TOUCH_FINGERS; i++) {
    const bool d = downMask[i] != 0u;
    nd[i] = d;
    if (d) {
      int cx = xArr[i] < 0 ? 0 : (xArr[i] >= maxX ? (maxX - 1) : xArr[i]);
      int cy = yArr[i] < 0 ? 0 : (yArr[i] >= maxY ? (maxY - 1) : yArr[i]);
      nx[i] = static_cast<IOFixed>((static_cast<int64_t>(cx) << 16) / maxX);
      ny[i] = static_cast<IOFixed>((static_cast<int64_t>(cy) << 16) / maxY);
      lastPx = cx;
      lastPy = cy;
      if (primaryFinger < 0) {
        primaryFinger = i;
      }
    } else {
      nx[i] = fX[i];
      ny[i] = fY[i];
      if (fDown[i] && primaryFinger < 0) {
        primaryFinger = i;
      }
    }
    const bool was = fDown[i];
    const bool moved = d && (nx[i] != fX[i] || ny[i] != fY[i]);
    if (was != d || moved) {
      anyChanged = true;
    }
    if (!was && d) downsThisFrame++;
    if (was && !d) upsThisFrame++;
  }

  if (!anyChanged) {
    IOLockUnlock(fLock);
    return;
  }

  const uint64_t now = mach_absolute_time();
  IOHIDEvent *collection = IOHIDEvent::digitizerEvent(
      now, 0, kIOHIDDigitizerTransducerTypeHand, false, 0, 0, 0);
  if (!collection) {
    IOLockUnlock(fLock);
    return;
  }
  collection->setIntegerValue(kIOHIDEventFieldDigitizerCollection, TRUE);
  collection->setIntegerValue(kIOHIDEventFieldDigitizerIsDisplayIntegrated, TRUE);

  UInt32 cmask = 0u;
  bool anyDown = false;
  const IOFixed kTopEdge = static_cast<IOFixed>((3LL << 16) / 100LL);
  const IOFixed kBotEdge = static_cast<IOFixed>((96LL << 16) / 100LL);
  const IOFixed kSideEdge = static_cast<IOFixed>((3LL << 16) / 100LL);
  for (int i = 0; i < WAYNE_TOUCH_FINGERS; i++) {
    const bool was = fDown[i];
    const bool d = nd[i];
    if (!was && !d) {
      continue;
    }
    const bool moved = d && (nx[i] != fX[i] || ny[i] != fY[i]);
    IOHIDEvent *child = IOHIDEvent::digitizerEvent(
        now, static_cast<UInt32>(i + 2), kIOHIDDigitizerTransducerTypeFinger,
        d, d ? 1 : 0, nx[i], ny[i]);
    if (!child) {
      continue;
    }
    UInt32 mask = 0u;
    if (was != d) {
      mask |= kIOHIDDigitizerEventTouch | kIOHIDDigitizerEventRange;
    }
    if (moved) {
      mask |= kIOHIDDigitizerEventPosition;
    }
    if (!was && d) {
      mask |= kIOHIDDigitizerEventIdentity;
      if (ny[i] <= kTopEdge || ny[i] >= kBotEdge ||
          nx[i] <= kSideEdge || nx[i] >= (65536 - kSideEdge)) {
        fEdgeTip[i] = true;
      }
    }
    if (fEdgeTip[i]) {
      mask |= kIOHIDDigitizerEventFromEdgeTip;
    }
    child->setIntegerValue(kIOHIDEventFieldDigitizerIsDisplayIntegrated, TRUE);
    child->setIntegerValue(kIOHIDEventFieldDigitizerIndex, i);
    child->setIntegerValue(kIOHIDEventFieldDigitizerIdentity, i + 2);
    child->setIntegerValue(kIOHIDEventFieldDigitizerTouch, d);
    child->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, mask);
    collection->appendChild(child);
    child->release();

    fDown[i] = d;
    if (d) {
      fX[i] = nx[i];
      fY[i] = ny[i];
    } else {
      fEdgeTip[i] = false;
    }
    cmask |= mask;
    anyDown |= d;
  }

  const int ref = primaryFinger >= 0 ? primaryFinger : 0;
  collection->setFixedValue(kIOHIDEventFieldDigitizerX, nx[ref]);
  collection->setFixedValue(kIOHIDEventFieldDigitizerY, ny[ref]);
  collection->setIntegerValue(kIOHIDEventFieldDigitizerRange, anyDown);
  collection->setIntegerValue(kIOHIDEventFieldDigitizerTouch, anyDown);
  collection->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, cmask);
  collection->setIntegerValue(kIOHIDEventFieldDigitizerChildEventMask, cmask);
  collection->setIntegerValue(kIOHIDEventFieldDigitizerButtonMask, anyDown ? 1 : 0);
  IOLockUnlock(fLock);

  __atomic_add_fetch(&gWayneUITelemetry.hid_touch_events, 1u, __ATOMIC_RELAXED);
  if (downsThisFrame) {
    __atomic_add_fetch(&gWayneUITelemetry.hid_touch_downs, downsThisFrame, __ATOMIC_RELAXED);
  }
  if (upsThisFrame) {
    __atomic_add_fetch(&gWayneUITelemetry.hid_touch_ups, upsThisFrame, __ATOMIC_RELAXED);
  }
  if (anyDown) {
    __atomic_store_n(&gWayneUITelemetry.hid_last_xy,
        (static_cast<uint32_t>(lastPx) << 16u) | static_cast<uint32_t>(lastPy),
        __ATOMIC_RELAXED);
  }

  dispatchEvent(collection);
  collection->release();
}

extern "C" void
wayne_hid_key(int key, int down)
{
  static const UInt32 usages[] = {
    kHIDUsage_Csmr_Power,
    kHIDUsage_Csmr_VolumeIncrement,
    kHIDUsage_Csmr_VolumeDecrement,
    kHIDUsage_Csmr_Menu,
  };
  if (gWayneButtons && key >= 0 && key < static_cast<int>(sizeof(usages) / sizeof(usages[0]))) {
    gWayneButtons->key(usages[key], down != 0);
  }
}

extern "C" void
wayne_hid_touch(int finger, int down, int x, int y)
{
  if (gWayneTouch) {
    gWayneTouch->touch(finger, down != 0, x, y);
  }
}

extern "C" void
wayne_hid_touch_frame(const uint8_t *downMask10, const int *x10, const int *y10, int maxX, int maxY)
{
  if (gWayneTouch) {
    gWayneTouch->touchFrame(downMask10, x10, y10, maxX, maxY);
  }
}

extern "C" void
WayneHIDStart(void)
{
  IOService *provider = IOService::getPlatform();
  if (!provider) {
    provider = IOService::getResourceService();
  }
  if (!provider) {
    return;
  }

  WayneHIDButtons *btns = OSTypeAlloc(WayneHIDButtons);
  if (btns && btns->init() && btns->attach(provider)) {
    if (!btns->start(provider)) {
      btns->detach(provider);
    }
  }
  OSSafeReleaseNULL(btns);

  WayneHIDTouch *touch = OSTypeAlloc(WayneHIDTouch);
  if (touch && touch->init() && touch->attach(provider)) {
    if (!touch->start(provider)) {
      touch->detach(provider);
    }
  }
  OSSafeReleaseNULL(touch);
}
