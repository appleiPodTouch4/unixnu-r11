// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO R11 (SDM660, iOS 16.5 / 20F66) AppleKeyStore 开发兼容服务。
// 在无 SEP 的开发 bring-up 环境中提供无密码、启动后已解锁的易失性软件 keybag，
// 并实现可逆软件 wrap/unwrap（仅用于使 securityd/keychain-2.db 与 lockdownd
// 配对密钥对流程能够运行，并非加密，也不提供任何安全保护）。
//
// 兼容 selector 参考 UniXNU AppleKeyStoreState 与 UniXNU-wayne MiniAppleKeyStore：
//   0, 4, 5, 8, 9, 12, 13, 26, 27, 32, 55, 100, 101, 115  直接返回成功
//   7        aks_get_lock_state                            scalar out: 0x4 (已解锁)
//   10 (0x0a) aks_wrap_key                                 可逆软件包装 ("HKwr" 头)
//   11 (0x0b) aks_unwrap_key                               可逆软件解包 ("HKwr" 头)
//   14       aks_get_system                                scalar out: system handle 0
//   17, 35   aks_get_(extended_)device_state               DER SET{ SEQUENCE{ key, int } }
//   23 (0x17) aks_get_bag_uuid                             16 字节固定开发 UUID
//   31 (0x1f) aks_get_configuration                        DER 配置 (bd=0, gp=0, mua=10)
//   40 (0x28) aks_generation                               scalar out: 0
//   102/103  aks_notify_state_set / is_set                 内存 bool 状态
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>

extern "C" void native_keyevents_open_refused(void);
extern "C" bool native_aks_state_enabled(void);
extern "C" uint32_t native_aks_lock_state(void);
extern "C" void native_aks_call(uint32_t selector, int32_t result);
extern "C" void native_aks_opened(void);
extern "C" void native_aks_note_shape(uint32_t sel, uint32_t si, uint32_t so,
                                      uint32_t sti, uint32_t sto, uint32_t di, uint32_t d_o,
                                      uint64_t i0, int32_t rc);

namespace {
constexpr uint32_t kSelCreateBag = 2;
constexpr uint32_t kSelSaveBag = 3;
constexpr uint32_t kSelLoadBag = 6;
constexpr uint32_t kSelLockState = 7;
constexpr uint32_t kSelLockDevice = 8;
constexpr uint32_t kSelWrapKey = 10;
constexpr uint32_t kSelUnwrapKey = 11;
constexpr uint32_t kSelGetSystem = 14;
constexpr uint32_t kSelDeviceState = 17;
constexpr uint32_t kSelGetBagUUID = 23;
constexpr uint32_t kSelGetConfig = 31;
constexpr uint32_t kSelLockDeviceNow = 32;
constexpr uint32_t kSelExtendedDeviceState = 35;
constexpr uint32_t kSelGeneration = 40;
constexpr uint32_t kSelAssertPromote = 100;
constexpr uint32_t kSelNotifyStateSet = 102;
constexpr uint32_t kSelNotifyStateIsSet = 103;
constexpr uint32_t kSelPrewarm = 115;

constexpr uint64_t kUnlockedSinceBoot = 4;
constexpr uint32_t kStateFlags = 4;
constexpr uint64_t kSystemHandle = 0;
constexpr IOReturn kAksError = (IOReturn)0xe00002bc;
constexpr IOReturn kAksUnsupported = (IOReturn)0xe00002c7;

static const uint8_t kWrapMark[4] = { 'H', 'K', 'w', 'r' };
static const uint8_t kBagUUID[16] = {
    'R', '1', '1', 'V', 'o', 'l', 'a', 't', 'i', 'l', 'e', 'K', 'e', 'y', 0, 1
};
static const uint8_t kBagMark[4] = { 'R', '1', '1', 'B' };
static volatile uint32_t gNextBagHandle = 1;
static bool gNotifyState = false;

static void wrapMix(uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        bytes[i] ^= (uint8_t)(0x5a + 37 * i);
    }
}

struct DerWriter {
    uint8_t *p; size_t cap, n = 0; bool ok = true;
    void put(uint8_t b) { if (n < cap) p[n++] = b; else ok = false; }
    void len(size_t l) { if (l < 0x80) put((uint8_t)l); else { put(0x81); put((uint8_t)l); } }
};

size_t derIntegerContent(uint64_t v, uint8_t out[9]) {
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i) raw[i] = (uint8_t)(v >> (56 - 8 * i));
    size_t start = 0;
    while (start < 7 && raw[start] == 0) ++start;
    size_t n = 0;
    if (raw[start] & 0x80) out[n++] = 0;
    while (start < 8) out[n++] = raw[start++];
    return n;
}

size_t entrySize(const char *key, uint64_t value) {
    uint8_t c[9]; size_t kl = 0; while (key[kl]) ++kl;
    size_t body = (2 + kl) + (2 + derIntegerContent(value, c));
    return 2 + body;
}

template <size_t N>
size_t encodeDerEntries(uint8_t *out, size_t capacity, const char *const (&keys)[N], const uint64_t (&vals)[N]) {
    size_t total = 0;
    for (size_t i = 0; i < N; ++i) total += entrySize(keys[i], vals[i]);
    DerWriter w{out, capacity};
    w.put(0x31); w.len(total);
    for (size_t i = 0; i < N; ++i) {
        uint8_t c[9]; size_t kl = 0; while (keys[i][kl]) ++kl;
        size_t il = derIntegerContent(vals[i], c);
        w.put(0x30); w.len((2 + kl) + (2 + il));
        w.put(0x0c); w.put((uint8_t)kl);
        for (size_t j = 0; j < kl; ++j) w.put((uint8_t)keys[i][j]);
        w.put(0x02); w.put((uint8_t)il);
        for (size_t j = 0; j < il; ++j) w.put(c[j]);
    }
    return w.ok ? w.n : 0;
}

size_t encodeConfig(uint8_t *out, size_t capacity) {
    const char *const keys[] = {"bd", "gp", "mua"};
    const uint64_t vals[] = {0, 0, 10};
    return encodeDerEntries(out, capacity, keys, vals);
}

IOReturn readStructInput(IOExternalMethodArguments *args, uint8_t *buf, size_t maxLen, size_t *outLen) {
    if (args->structureInputDescriptor) {
        IOMemoryDescriptor *in = args->structureInputDescriptor;
        size_t n = (size_t)in->getLength();
        if (n == 0 || n > maxLen) return kIOReturnBadArgument;
        IOReturn ret = in->prepare();
        if (ret != kIOReturnSuccess) return ret;
        if (in->readBytes(0, buf, n) != n) ret = kIOReturnVMError;
        IOReturn cret = in->complete();
        if (ret == kIOReturnSuccess) ret = cret;
        if (ret == kIOReturnSuccess) *outLen = n;
        return ret;
    }
    size_t n = args->structureInputSize;
    if (!args->structureInput || n == 0 || n > maxLen) return kIOReturnBadArgument;
    memcpy(buf, args->structureInput, n);
    *outLen = n;
    return kIOReturnSuccess;
}

IOReturn writeStructOutput(IOExternalMethodArguments *args, const uint8_t *bytes, size_t length) {
    if (args->structureOutputDescriptor) {
        IOMemoryDescriptor *out = args->structureOutputDescriptor;
        if (out->getLength() < length) return kIOReturnNoSpace;
        IOReturn ret = out->prepare();
        if (ret != kIOReturnSuccess) return ret;
        if (out->writeBytes(0, bytes, length) != length) ret = kIOReturnVMError;
        IOReturn cret = out->complete();
        if (ret == kIOReturnSuccess) ret = cret;
        if (ret == kIOReturnSuccess) args->structureOutputDescriptorSize = (uint32_t)length;
        return ret;
    }
    if (!args->structureOutput || args->structureOutputSize < length) return kIOReturnNoSpace;
    memcpy(args->structureOutput, bytes, length);
    args->structureOutputSize = (uint32_t)length;
    return kIOReturnSuccess;
}
}  // namespace

extern "C" size_t native_aks_encode_state(uint8_t *out, size_t capacity, uint32_t lockState) {
    const char *const keys[] = {"ss", "sls", "sb", "sfa", "sgs", "sas", "sgpe", "srcd", "sms", "bh"};
    const uint64_t vals[] = {kStateFlags, lockState, 0, 0, 0, 0, 0, 0, 0, 0};
    return encodeDerEntries(out, capacity, keys, vals);
}

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
public:
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override {
        IOReturn rc = kAksUnsupported;
        if (!args) rc = kAksError;
        else switch (selector) {
        case 0: case 4: case 5: case kSelLockDevice: case 9: case 12: case 13:
        case 26: case 27: case kSelLockDeviceNow: case 55:
        case kSelAssertPromote: case 101: case kSelPrewarm:
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelNotifyStateSet:
            __atomic_store_n(&gNotifyState, true, __ATOMIC_RELEASE);
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
            break;
        case kSelNotifyStateIsSet:
            if (args->scalarOutputCount < 1 || !args->scalarOutput) { rc = kIOReturnBadArgument; break; }
            args->scalarOutput[0] = __atomic_load_n(&gNotifyState, __ATOMIC_ACQUIRE) ? 1u : 0u;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        case kSelCreateBag: {
            uint32_t h = __atomic_fetch_add(&gNextBagHandle, 1u, __ATOMIC_RELAXED);
            if (h == 0u || h > 0x7fff0000u) h = 1u;
            if (args->scalarOutputCount >= 1 && args->scalarOutput) {
                args->scalarOutput[0] = h;
                args->scalarOutputCount = 1;
                rc = kIOReturnSuccess;
            } else {
                rc = kIOReturnBadArgument;
            }
            break;
        }
        case kSelSaveBag: {
            uint8_t blob[64];
            memset(blob, 0, sizeof blob);
            memcpy(blob, kBagMark, sizeof kBagMark);
            uint32_t h = (args->scalarInputCount >= 1) ? (uint32_t)args->scalarInput[0] : 1u;
            memcpy(blob + 4, &h, sizeof h);
            memcpy(blob + 8, kBagUUID, sizeof kBagUUID);
            blob[15] = (uint8_t)(h & 0xffu);
            rc = writeStructOutput(args, blob, sizeof blob);
            break;
        }
        case kSelLoadBag: {
            uint8_t blob[256];
            size_t len = 0;
            uint32_t h = 1u;
            IOReturn rret = readStructInput(args, blob, sizeof blob, &len);
            if (rret == kIOReturnSuccess && len >= 8 && memcmp(blob, kBagMark, sizeof kBagMark) == 0) {
                memcpy(&h, blob + 4, sizeof h);
                if (h == 0u) h = 1u;
            }
            if (args->scalarOutputCount >= 1 && args->scalarOutput) {
                args->scalarOutput[0] = h;
                args->scalarOutputCount = 1;
                rc = kIOReturnSuccess;
            } else {
                rc = kIOReturnBadArgument;
            }
            break;
        }
        case kSelGetSystem:
        case kSelGeneration:
            if (args->scalarOutputCount < 1 || !args->scalarOutput) { rc = kIOReturnBadArgument; break; }
            args->scalarOutput[0] = kSystemHandle;
            args->scalarOutputCount = 1;
            rc = kIOReturnSuccess;
            break;
        case kSelLockState:
            rc = (args->scalarInputCount == 1 && args->scalarOutputCount == 1 && args->scalarOutput)
                     ? kIOReturnSuccess : kIOReturnBadArgument;
            if (rc == kIOReturnSuccess) args->scalarOutput[0] = kUnlockedSinceBoot;
            break;
        case kSelDeviceState:
        case kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) { rc = kIOReturnBadArgument; break; }
            uint8_t der[160];
            size_t n = native_aks_encode_state(der, sizeof der, native_aks_lock_state());
            rc = n ? writeStructOutput(args, der, n) : kIOReturnNoSpace;
            break;
        }
        case kSelGetConfig: {
            uint8_t der[64];
            size_t n = encodeConfig(der, sizeof der);
            rc = n ? writeStructOutput(args, der, n) : kIOReturnNoSpace;
            break;
        }
        case kSelGetBagUUID:
            rc = writeStructOutput(args, kBagUUID, sizeof kBagUUID);
            break;
        case kSelWrapKey: {
            uint8_t wrapped[8 + 128];
            size_t length = 0;
            rc = readStructInput(args, wrapped + 8, 128, &length);
            if (rc != kIOReturnSuccess) break;
            memcpy(wrapped, kWrapMark, sizeof kWrapMark);
            uint8_t keyClass = (args->scalarInputCount >= 2) ? (uint8_t)args->scalarInput[1] : 0u;
            wrapped[4] = keyClass;
            wrapped[5] = wrapped[6] = wrapped[7] = 0;
            wrapMix(wrapped + 8, length);
            rc = writeStructOutput(args, wrapped, 8 + length);
            if (rc == kIOReturnSuccess && args->scalarOutputCount >= 1 && args->scalarOutput) {
                args->scalarOutput[0] = keyClass;
                args->scalarOutputCount = 1;
            }
            break;
        }
        case kSelUnwrapKey: {
            uint8_t wrapped[8 + 128];
            size_t length = 0;
            rc = readStructInput(args, wrapped, sizeof wrapped, &length);
            if (rc != kIOReturnSuccess) break;
            if (length <= 8 || memcmp(wrapped, kWrapMark, sizeof kWrapMark) != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            size_t keyLen = length - 8;
            wrapMix(wrapped + 8, keyLen);
            rc = writeStructOutput(args, wrapped + 8, keyLen);
            break;
        }
        default: break;
        }
        if (args && (selector == kSelCreateBag || selector == kSelSaveBag || selector == kSelLoadBag || rc == kAksUnsupported)) {
            uint32_t di = args->structureInputDescriptor ? (uint32_t)args->structureInputDescriptor->getLength() : 0u;
            uint32_t d_o = args->structureOutputDescriptor ? (uint32_t)args->structureOutputDescriptor->getLength() : 0u;
            uint64_t i0 = (args->scalarInputCount >= 1 && args->scalarInput) ? args->scalarInput[0] : 0ull;
            native_aks_note_shape(selector, args->scalarInputCount, args->scalarOutputCount,
                                  (uint32_t)args->structureInputSize, (uint32_t)args->structureOutputSize,
                                  di, d_o, i0, (int32_t)rc);
        }
        native_aks_call(selector, (int32_t)rc);
        return rc;
    }
};
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        if (out) *out = nullptr;
        if (!native_aks_state_enabled() || !out) { native_keyevents_open_refused(); return kIOReturnNotReady; }
        AppleKeyStoreUserClient *client = new AppleKeyStoreUserClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release(); return kIOReturnError;
        }
        if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
        native_aks_opened();
        *out = client;
        return kIOReturnSuccess;
    }
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setName("Native keystore state service");
        if (!setProperty("NativeKeyStoreEvents", true) ||
            !setProperty("KeyOperationsAvailable", true) ||
            !setProperty("VolatileSoftwareKeybag", true)) {
            IOService::stop(provider);
            return false;
        }
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override {
        return open(t, s, type, p, out);
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService)
extern "C" IOService *native_keyevents_allocate(void) { return new AppleKeyStore; }
