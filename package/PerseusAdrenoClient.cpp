// SPDX-License-Identifier: MIT
// Pure UniXNU NativeAdrenoABI v2 UserClient, NativeAdrenoGpu service, and AGXAccelerator (IOAcceleratorES).
#include "PerseusAdreno630.h"
#include "NativeAdrenoABI.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <string.h>

enum : UInt32 {
    NativeAdrenoPluginOpenType  = 0x4147,
    NativeAdrenoHandoffOpenType = 0x4148,
    NativeAdrenoTunnelMagic     = 0x4e544e4cu,
    NativeAdrenoHandoffBase     = 0x7000,
    NativeAdrenoHandoffLast     = 0x7003,
    NativeAdrenoScanoutType     = 0x5343,
    NativeAdrenoMailboxType     = 0xC0DE,
};

extern "C" IOReturn native_gop_handoff_call(uint32_t op, task_t task, const void *in, size_t inSize, void *out, size_t outSize);
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);
extern "C" void native_gop_handoff_abandon(task_t task) __attribute__((weak_import));

class IOAcceleratorES : public IOService {
    OSDeclareAbstractStructors(IOAcceleratorES)
};
static_assert(sizeof(IOService) == 136 && sizeof(IOAcceleratorES) == 136, "IOAcceleratorES base size");

namespace {

constexpr uint32_t kInitialBoCap = 256u;
constexpr uint32_t kMaxBoCap     = 4096u;
constexpr uint64_t kMaxBoBytes   = (256ULL << 20);

struct BoSlot {
    bool used;
    bool mapped;
    bool imported;
    bool readOnly;
    uint32_t perms;
    uint32_t token;
    uint32_t leases;
    uint64_t handle;
    uint64_t bytes;
    uint64_t align;
    uint64_t iova;
    uint64_t lastFence;
    IOMemoryDescriptor *md;
    uint32_t metaBytes;
    char meta[NativeAdrenoAbiMetadataBytes];
};

constexpr uint32_t kMaxRetiredBos = 256u;
struct RetiredBo {
    uint64_t iova;
    uint64_t bytes;
    uint64_t fence;
    IOMemoryDescriptor *md;
};

IOReturn newAdrenoUserClient(IOService *provider, task_t owningTask, void *securityID,
                             UInt32 type, OSDictionary *properties, IOUserClient **handler);

} // namespace

class PerseusAdrenoService : public IOService {
    OSDeclareDefaultStructors(PerseusAdrenoService)
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PerseusAdrenoService, IOService)

class AGXAccelerator : public IOAcceleratorES {
    OSDeclareDefaultStructors(AGXAccelerator)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSString *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const char *key) const APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)

class AGXDeviceUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AGXDeviceUserClient)
private:
    task_t task_ = nullptr;
    IOLock *lock_ = nullptr;
    BoSlot *bos_ = nullptr;
    uint32_t boCap_ = 0;
    uint32_t highSlot_ = 0;
    uint32_t importedCount_ = 0;
    RetiredBo retired_[kMaxRetiredBos] = {};
    uint32_t retiredCount_ = 0;
    uint64_t nextHandle_ = 1;
    uint64_t vaStart_ = 0;
    uint64_t vaSize_ = 0;
    int pid_ = 0;
    bool handoffOnly_ = false;
    bool usedHandoff_ = false;
    bool closed_ = false;

    BoSlot *findBo(uint64_t handle);
    BoSlot *findBoByToken(uint32_t token);
    void drainRetiredLocked(bool waitAll);
    void releaseSlot(BoSlot &s);
    void cleanupAll();
    IOReturn dispatchMethod(uint32_t method, const void *inBuf, uint32_t inLen,
                            void *outBuf, uint32_t outLen);

public:
    void setHandoffOnly() { handoffOnly_ = true; }
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

namespace {

extern "C" void proc_selfname(char *buf, int size);
extern "C" int proc_selfpid(void);
extern "C" char g_perseus_gpu_text[160];
extern "C" char g_perseus_gpu_diag2[160];
extern "C" char g_perseus_gpu_prob[160];
char g_perseus_gpu_prob[160] = "";
extern "C" volatile uint32_t g_perseus_gpu_prob_cnt = 0;

static bool ciContains(const char *hay, const char *ndl) {
    if (!hay || !ndl || !ndl[0]) return false;
    for (; *hay; hay++) {
        const char *h = hay, *n = ndl;
        while (*h && *n) {
            char a = *h, b = *n;
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
            h++; n++;
        }
        if (!*n) return true;
    }
    return false;
}
static volatile uint32_t sAdrenoErrCnt = 0;
static volatile uint32_t sAdrenoPollCnt = 0;
extern "C" char g_perseus_gpu_last_sub[64];
char g_perseus_gpu_last_sub[64] = "none";
extern "C" {
int32_t g_perseus_bb_pid = 0;
int32_t g_perseus_sb_pid = 0;
int32_t g_perseus_ap_pid = 0;
uint32_t g_perseus_bb_sub_cnt = 0;
uint32_t g_perseus_sb_sub_cnt = 0;
uint64_t g_perseus_bb_sub_ms = 0;
uint64_t g_perseus_bb_wf_ms = 0;
int32_t g_perseus_bb_wf_rc = 0;
uint64_t g_perseus_sb_sub_ms = 0;
uint32_t g_perseus_ap_wait_cnt = 0;
uint32_t g_perseus_ap_cmp_cnt = 0;
uint64_t g_perseus_ap_wait_ms = 0;
uint64_t g_perseus_ap_cmp_ms = 0;
uint32_t g_perseus_ap_last_m = 0;
int32_t g_perseus_ap_last_rc = 0;
uint32_t g_perseus_bb_close_cnt = 0;
uint32_t g_perseus_ho_close_cnt = 0;
volatile uint32_t g_perseus_map_cnt = 0;
volatile uint64_t g_perseus_map_us = 0;
volatile uint32_t g_perseus_map_max_ms = 0;
volatile uint32_t g_perseus_wf_cnt = 0;
volatile uint64_t g_perseus_wf_us = 0;
volatile uint32_t g_perseus_wf_max_ms = 0;
volatile uint32_t g_perseus_scan_cnt = 0;
volatile uint64_t g_perseus_scan_us = 0;
volatile uint32_t g_perseus_scan_max_ms = 0;
static volatile uint64_t g_perseus_scan_t0 = 0;
}

static uint64_t pac_now_us(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}
static uint64_t pac_now_ms(void) { return pac_now_us() / 1000ULL; }

static void pac_note_proc(const char *proc, int pid) {
    if (!proc || pid <= 0) return;
    if (strcmp(proc, "backboardd") == 0) g_perseus_bb_pid = pid;
    else if (strcmp(proc, "SpringBoard") == 0) g_perseus_sb_pid = pid;
    else if (strcmp(proc, "Preferences") == 0 || strcmp(proc, "adrenoprobed") == 0) g_perseus_ap_pid = pid;
}

void logMetalPropRead(const char *key) {
    if (!key) return;
    char proc[20] = {};
    proc_selfname(proc, sizeof(proc));
    bool isBb = (strcmp(proc, "backboardd") == 0);
    if (!isBb && strcmp(key, "MetalPluginName") != 0 && strcmp(key, "MetalPluginClassName") != 0) return;
    static volatile uint32_t sPropLogs = 0;
    uint32_t n = __atomic_fetch_add(&sPropLogs, 1u, __ATOMIC_RELAXED);
    if (n < 32u) {
        IOLog("PERSEUS GPU PROP (%s): %s\n", proc, key);
    }
}

IOReturn newAdrenoUserClient(IOService *provider, task_t owningTask, void *securityID,
                             UInt32 type, OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    char proc[20] = {};
    proc_selfname(proc, sizeof(proc));
    bool live = perseus_adreno_is_live();

    // Progress markers & streamText sent via open types 0x4147xxxx (xxxx != 0) before/during Metal plugin bring-up
    if ((type >> 16) == NativeAdrenoPluginOpenType && (type & 0xffffu)) {
        uint32_t mark = type & 0xffffu;
        if (mark == 0x7fffu || mark == 0x7ffeu || mark == 0x7ffdu || (mark >= 0x7000u && mark < 0x7100u)) {
            struct TextSlot {
                int pid;
                uint32_t len;
                char proc[20];
                char line[96];
            };
            static TextSlot sSlots[8] = {};
            static uint32_t sNextSlot = 0;
            int pid = proc_selfpid();
            TextSlot *slot = nullptr;
            for (uint32_t i = 0; i < 8; i++) {
                if (sSlots[i].pid == pid) { slot = &sSlots[i]; break; }
            }
            if (!slot) {
                for (uint32_t i = 0; i < 8; i++) {
                    if (sSlots[i].pid == 0) { slot = &sSlots[i]; break; }
                }
                if (!slot) slot = &sSlots[(sNextSlot++) & 7u];
                slot->pid = pid;
                slot->len = 0;
                memset(slot->line, 0, sizeof(slot->line));
            }
            strlcpy(slot->proc, proc, sizeof(slot->proc));
            if (mark == 0x7fffu || mark == 0x7ffeu || mark == 0x7ffdu) {
                if (slot->len > 0) {
                    snprintf(g_perseus_gpu_text, sizeof(g_perseus_gpu_text), "[%s] %s", slot->proc, slot->line);
                    IOLog("PERSEUS GPU TEXT: %s\n", g_perseus_gpu_text);
                    if (ciContains(slot->line, "problem") || ciContains(slot->line, "refus") ||
                        ciContains(slot->line, "fail") || ciContains(slot->line, "error") ||
                        ciContains(slot->line, "mismatch") || ciContains(slot->line, "unsup") ||
                        ciContains(slot->line, "b3a8") || ciContains(slot->line, "xr10") ||
                        ciContains(slot->line, "c0=f")) {
                        uint32_t pc = __atomic_add_fetch(&g_perseus_gpu_prob_cnt, 1u, __ATOMIC_RELAXED);
                        snprintf(g_perseus_gpu_prob, sizeof(g_perseus_gpu_prob), "#%u[%s] %s", pc, slot->proc, slot->line);
                    }
                    slot->len = 0;
                    memset(slot->line, 0, sizeof(slot->line));
                }
            } else if (slot->len + 1 < sizeof(slot->line)) {
                slot->line[slot->len++] = (char)(mark & 0xffu);
                slot->line[slot->len] = 0;
            }
            return kIOReturnUnsupported;
        }
        // Ignore high-volume telemetry row streaming markers (0x8000..0xffff)
        if (mark < 0x8000u) {
            static volatile uint32_t sMarkLogs = 0;
            uint32_t n = __atomic_fetch_add(&sMarkLogs, 1u, __ATOMIC_RELAXED);
            if (n < 48u) {
                IOLog("PERSEUS GPU MARK (%s): 0x%04x live=%d\n", proc, mark, live ? 1 : 0);
            }
        }
        return kIOReturnUnsupported;
    }

    static volatile uint32_t sOpenLogs = 0;
    uint32_t on = __atomic_fetch_add(&sOpenLogs, 1u, __ATOMIC_RELAXED);
    const bool isHandoff = (type == NativeAdrenoHandoffOpenType);
    if (!live && !isHandoff) {
        if (on < 24u) IOLog("PERSEUS GPU OPEN (%s): type=0x%x NOT_LIVE\n", proc, (unsigned)type);
        return kIOReturnNotReady;
    }

    AGXDeviceUserClient *uc = new AGXDeviceUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (isHandoff) uc->setHandoffOnly();
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        if (on < 24u) IOLog("PERSEUS GPU OPEN (%s): type=0x%x INIT_FAIL\n", proc, (unsigned)type);
        return kIOReturnNoResources;
    }
    if (provider && (!uc->attach(provider) || !uc->start(provider))) {
        uc->detach(provider);
        uc->release();
        if (on < 24u) IOLog("PERSEUS GPU OPEN (%s): type=0x%x START_FAIL\n", proc, (unsigned)type);
        return kIOReturnError;
    }
    *handler = uc;
    if (on < 24u) IOLog("PERSEUS GPU OPEN (%s): type=0x%x OK\n", proc, (unsigned)type);
    return kIOReturnSuccess;
}

} // namespace

bool PerseusAdrenoService::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    setName("NativeAdrenoGpu");
    setProperty("NativeSandboxGrantProcess", "*");
    registerService();
    return true;
}

IOReturn PerseusAdrenoService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *properties, IOUserClient **handler) {
    return newAdrenoUserClient(this, owningTask, securityID, type, properties, handler);
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler) {
    return newAdrenoUserClient(this, owningTask, securityID, type, properties, handler);
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       IOUserClient **handler) {
    return newAdrenoUserClient(this, owningTask, securityID, type, nullptr, handler);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const {
    logMetalPropRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const {
    logMetalPropRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const {
    logMetalPropRead(key);
    return IORegistryEntry::copyProperty(key);
}

bool AGXDeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    task_ = owningTask;
    lock_ = IOLockAlloc();
    if (!lock_) return false;
    pid_ = proc_selfpid();
    { char pn[32] = {}; proc_selfname(pn, sizeof(pn)); if (strcmp(pn, "mediaserverd") == 0) { IOLockFree(lock_); lock_ = nullptr; return false; } }
    if (handoffOnly_) return true;
    bos_ = IONewData(BoSlot, kInitialBoCap);
    if (!bos_) return false;
    memset(bos_, 0, sizeof(BoSlot) * kInitialBoCap);
    boCap_ = kInitialBoCap;
    char proc[20] = {};
    proc_selfname(proc, sizeof(proc));
    pac_note_proc(proc, pid_);
    perseus_adreno_window_acquire(pid_, proc, &vaStart_, &vaSize_);
    return true;
}

bool AGXDeviceUserClient::start(IOService *provider) {
    return IOUserClient::start(provider);
}

BoSlot *AGXDeviceUserClient::findBo(uint64_t handle) {
    if (!handle || !bos_) return nullptr;
    for (uint32_t i = 0; i < highSlot_; i++) {
        if (bos_[i].used && bos_[i].handle == handle) return &bos_[i];
    }
    return nullptr;
}

BoSlot *AGXDeviceUserClient::findBoByToken(uint32_t token) {
    if (!token || !bos_ || token > boCap_) return nullptr;
    BoSlot &s = bos_[token - 1u];
    return (s.used && s.token == token) ? &s : nullptr;
}

extern "C" void perseus_adreno_vm_unmap_batch(const uint64_t *iovas, const uint64_t *bytes, uint32_t count);

void AGXDeviceUserClient::drainRetiredLocked(bool waitAll) {
    if (retiredCount_ == 0) return;
    if (waitAll) {
        uint64_t maxFence = 0;
        for (uint32_t i = 0; i < retiredCount_; i++) {
            if (retired_[i].fence && !perseus_adreno_fence_done(retired_[i].fence)) {
                maxFence = retired_[i].fence;
            }
        }
        if (maxFence) {
            IOLockUnlock(lock_);
            perseus_adreno_wait_fence(maxFence, 1000000000ULL);
            IOLockLock(lock_);
        }
    }
    for (;;) {
        RetiredBo ready[64];
        uint32_t nReady = 0, keep = 0;
        for (uint32_t i = 0; i < retiredCount_; i++) {
            RetiredBo &r = retired_[i];
            if (nReady < 64u && (waitAll || r.fence == 0 || perseus_adreno_fence_done(r.fence))) {
                ready[nReady++] = r;
            } else {
                retired_[keep++] = r;
            }
        }
        retiredCount_ = keep;
        if (nReady == 0) break;
        IOLockUnlock(lock_);
        uint64_t uIova[64], uBytes[64];
        uint32_t uCount = 0;
        for (uint32_t i = 0; i < nReady; i++) {
            if (ready[i].iova && ready[i].bytes) { uIova[uCount] = ready[i].iova; uBytes[uCount] = ready[i].bytes; uCount++; }
        }
        if (uCount > 0) {
            perseus_adreno_vm_unmap_batch(uIova, uBytes, uCount);
            for (uint32_t i = 0; i < uCount; i++) perseus_adreno_iova_free(uIova[i], uBytes[i]);
        }
        for (uint32_t i = 0; i < nReady; i++) {
            if (ready[i].md) { ready[i].md->complete(); ready[i].md->release(); }
        }
        IOLockLock(lock_);
        if (nReady < 64u) break;
    }
}

void AGXDeviceUserClient::releaseSlot(BoSlot &s) {
    if (!s.used) return;
    BoSlot slot = s;
    memset(&s, 0, sizeof(s));
    if (slot.imported && importedCount_ > 0) importedCount_--;
    if (slot.mapped && slot.lastFence && !perseus_adreno_fence_done(slot.lastFence)) {
        drainRetiredLocked(false);
        if (retiredCount_ >= kMaxRetiredBos) {
            uint64_t wf = retired_[0].fence;
            IOLockUnlock(lock_);
            perseus_adreno_wait_fence(wf, 500000000ULL);
            IOLockLock(lock_);
            drainRetiredLocked(false);
        }
        if (retiredCount_ < kMaxRetiredBos) {
            retired_[retiredCount_++] = { slot.iova, slot.bytes, slot.lastFence, slot.md };
            return;
        }
        uint64_t wf = slot.lastFence;
        IOLockUnlock(lock_);
        perseus_adreno_wait_fence(wf, 500000000ULL);
        IOLockLock(lock_);
    }
    IOLockUnlock(lock_);
    if (slot.mapped) {
        perseus_adreno_vm_unmap(slot.iova, slot.bytes);
        perseus_adreno_iova_free(slot.iova, slot.bytes);
    }
    if (slot.md) { slot.md->complete(); slot.md->release(); }
    IOLockLock(lock_);
}

void AGXDeviceUserClient::cleanupAll() {
    if (!lock_) return;
    bool abandonHandoff = false;
    task_t abandonTask = TASK_NULL;
    IOLockLock(lock_);
    if (!closed_) {
        closed_ = true;
        if (handoffOnly_ || usedHandoff_) {
            abandonHandoff = true;
            abandonTask = task_;
            __atomic_add_fetch(&g_perseus_ho_close_cnt, 1u, __ATOMIC_RELAXED);
        }
        if (!handoffOnly_) {
            if (g_perseus_bb_pid && pid_ == g_perseus_bb_pid) {
                __atomic_add_fetch(&g_perseus_bb_close_cnt, 1u, __ATOMIC_RELAXED);
            }
            for (uint32_t i = 0; i < highSlot_; i++) releaseSlot(bos_[i]);
            drainRetiredLocked(true);
            highSlot_ = 0;
            perseus_adreno_window_release(pid_);
        }
    }
    IOLockUnlock(lock_);
    if (abandonHandoff && &native_gop_handoff_abandon) {
        native_gop_handoff_abandon(abandonTask);
    }
}

IOReturn AGXDeviceUserClient::clientClose(void) {
    cleanupAll();
    terminate();
    return kIOReturnSuccess;
}

void AGXDeviceUserClient::free(void) {
    cleanupAll();
    if (bos_) {
        IODeleteData(bos_, BoSlot, boCap_);
        bos_ = nullptr;
        boCap_ = 0;
    }
    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    IOUserClient::free();
}

IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                  IOMemoryDescriptor **memory) {
    if (memory) *memory = nullptr;
    if (!memory || !options) return kIOReturnBadArgument;
    if (type == NativeAdrenoScanoutType) {
        IOMemoryDescriptor *scanout = native_gop_handoff_memory();
        if (!scanout) return kIOReturnNotReady;
        *memory = scanout;
        *options = kIOMapAnywhere | kIOMapInhibitCache;
        return kIOReturnSuccess;
    }
    if (type == NativeAdrenoStatusPageType) {
        if (handoffOnly_) return kIOReturnUnsupported;
        IOMemoryDescriptor *sp = perseus_adreno_status_page();
        if (!sp) return kIOReturnNotReady;
        sp->retain();
        *memory = sp;
        *options = kIOMapAnywhere | kIOMapReadOnly;
        return kIOReturnSuccess;
    }
    if (handoffOnly_ || type == NativeAdrenoMailboxType) {
        return kIOReturnUnsupported;
    }

    IOLockLock(lock_);
    BoSlot *s = closed_ ? nullptr : findBoByToken(type);
    if (!s || !s->md || s->imported) {
        IOLockUnlock(lock_);
        return kIOReturnNotFound;
    }
    s->md->retain();
    *memory = s->md;
    *options = kIOMapAnywhere | kIOMapCopybackCache;
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::dispatchMethod(uint32_t method, const void *inBuf, uint32_t inLen,
                                             void *outBuf, uint32_t outLen) {
    if (method >= NativeAdrenoHandoffBase && method <= NativeAdrenoHandoffLast) {
        uint32_t hm = method - NativeAdrenoHandoffBase;
        char proc[20] = {}; proc_selfname(proc, sizeof(proc));
        pac_note_proc(proc, pid_);
        usedHandoff_ = true;
        IOReturn hkr = native_gop_handoff_call(hm, task_, inBuf, inLen, outBuf, outLen);
        uint64_t nowMs = pac_now_ms();
        g_perseus_ap_last_m = hm;
        g_perseus_ap_last_rc = hkr;
        if (hm == 2) {
            g_perseus_ap_wait_cnt++; g_perseus_ap_wait_ms = nowMs;
            if (hkr == kIOReturnSuccess) g_perseus_scan_t0 = pac_now_us();
        } else if (hm == 3) {
            uint64_t t0 = g_perseus_scan_t0;
            if (t0) {
                uint64_t dt = pac_now_us() - t0;
                g_perseus_scan_t0 = 0;
                __atomic_add_fetch(&g_perseus_scan_cnt, 1u, __ATOMIC_RELAXED);
                __atomic_add_fetch(&g_perseus_scan_us, dt, __ATOMIC_RELAXED);
                uint32_t ms = (uint32_t)(dt / 1000ULL);
                if (ms > g_perseus_scan_max_ms) g_perseus_scan_max_ms = ms;
            }
            g_perseus_ap_cmp_cnt++; g_perseus_ap_cmp_ms = nowMs;
        }
        return hkr;
    }
    if (handoffOnly_) return kIOReturnUnsupported;
    if (!perseus_adreno_is_live()) return kIOReturnNotReady;

    switch (method) {
    case NativeAdrenoMethodQuery: {
        if (inLen != 0 || !outBuf || outLen != sizeof(NativeAdrenoAbiParams)) return kIOReturnBadArgument;
        NativeAdrenoAbiParams p = {};
        p.abi_version = NativeAdrenoAbiVersion;
        p.input_bits = 32;
        p.output_bits = 40;
        p.flags = NativeAdrenoParamsHostImport | NativeAdrenoParamsOwnedCoherent |
                  (perseus_adreno_status_page() ? NativeAdrenoParamsStatusPage : 0u);
        p.max_bo_bytes = kMaxBoBytes;
        memcpy(outBuf, &p, sizeof(p));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodGetDeviceInfo: {
        if (inLen != 0 || !outBuf || outLen != sizeof(NativeAdrenoAbiDeviceInfo)) return kIOReturnBadArgument;
        NativeAdrenoAbiDeviceInfo info = {};
        IOReturn kr = perseus_adreno_get_device_info(&info);
        if (kr == kIOReturnSuccess) {
            if (vaSize_) {
                info.va_start = vaStart_;
                info.va_size = vaSize_;
            }
            memcpy(outBuf, &info, sizeof(info));
        }
        return kr;
    }
    case NativeAdrenoMethodBoAlloc: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiBoAlloc) || !outBuf || outLen != sizeof(NativeAdrenoAbiBoAllocReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoAlloc req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (!req.bytes || (req.bytes & 0xfffULL) || req.bytes > kMaxBoBytes || req.align_log2 < 12 || req.align_log2 > 24) {
            return kIOReturnBadArgument;
        }

        IOBufferMemoryDescriptor *buf = nullptr;
        if (req.contiguous) {
            buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                nullptr,
                static_cast<IOOptionBits>(kIODirectionInOut | kIOMemoryMapperNone | kIOMemoryPhysicallyContiguous),
                req.bytes, 0x0000FFFFFFFFF000ULL);
        } else {
            buf = IOBufferMemoryDescriptor::inTaskWithOptions(
                nullptr,
                static_cast<IOOptionBits>(kIODirectionInOut | kIOMemoryMapperNone | kIOMemoryPageable),
                req.bytes, 4096);
        }
        if (!buf) {
            uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
            char proc[20] = {}; proc_selfname(proc, sizeof(proc));
            snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s BoAlloc NoMem sz=0x%llx c=%u", ec, proc, (unsigned long long)req.bytes, req.contiguous);
            return kIOReturnNoMemory;
        }
        if (buf->prepare() != kIOReturnSuccess) {
            uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
            char proc[20] = {}; proc_selfname(proc, sizeof(proc));
            snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s BoAlloc Prep sz=0x%llx", ec, proc, (unsigned long long)req.bytes);
            buf->release();
            return kIOReturnNoMemory;
        }
        IOMemoryMap *zmap = buf->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache);
        if (zmap) {
            void *p = reinterpret_cast<void *>(zmap->getVirtualAddress());
            memset(p, 0, req.bytes);
            __asm__ volatile("dsb ish" ::: "memory");
            zmap->release();
        }

        IOLockLock(lock_);
        drainRetiredLocked(false);
        if (closed_) {
            IOLockUnlock(lock_);
            buf->complete();
            buf->release();
            return kIOReturnNotReady;
        }
        int32_t freeIdx = -1;
        for (uint32_t i = 0; i < boCap_; i++) {
            if (!bos_[i].used) { freeIdx = (int32_t)i; break; }
        }
        if (freeIdx < 0 && boCap_ < kMaxBoCap) {
            uint32_t newCap = boCap_ * 2u;
            if (newCap > kMaxBoCap) newCap = kMaxBoCap;
            BoSlot *nb = IONewData(BoSlot, newCap);
            if (nb) {
                memcpy(nb, bos_, sizeof(BoSlot) * boCap_);
                memset(nb + boCap_, 0, sizeof(BoSlot) * (newCap - boCap_));
                IODeleteData(bos_, BoSlot, boCap_);
                freeIdx = (int32_t)boCap_;
                bos_ = nb;
                boCap_ = newCap;
            }
        }
        if (freeIdx < 0) {
            IOLockUnlock(lock_);
            buf->complete();
            buf->release();
            return kIOReturnNoResources;
        }
        if ((uint32_t)freeIdx + 1u > highSlot_) highSlot_ = (uint32_t)freeIdx + 1u;
        BoSlot &s = bos_[freeIdx];
        memset(&s, 0, sizeof(s));
        s.used = true;
        s.handle = nextHandle_++;
        s.token = (uint32_t)freeIdx + 1u;
        s.bytes = req.bytes;
        s.align = 1ULL << req.align_log2;
        s.md = buf;
        NativeAdrenoAbiBoAllocReply rep = { s.handle };
        IOLockUnlock(lock_);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoImport: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiBoImport) || !outBuf || outLen != sizeof(NativeAdrenoAbiBoAllocReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoImport req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (!req.address || (req.address & 0xfffULL) || !req.bytes || (req.bytes & 0xfffULL) || req.bytes > kMaxBoBytes) {
            return kIOReturnBadArgument;
        }
        bool roImport = false;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            (mach_vm_address_t)req.address, (mach_vm_size_t)req.bytes,
            kIODirectionInOut | kIOMemoryMapperNone | kIOMemoryPersistent, current_task());
        if (!md) {
            md = IOMemoryDescriptor::withAddressRange(
                (mach_vm_address_t)req.address, (mach_vm_size_t)req.bytes,
                kIODirectionInOut | kIOMemoryMapperNone, current_task());
        }
        if (!md) return kIOReturnNoMemory;
        IOReturn prepKr = md->prepare();
        if (prepKr != kIOReturnSuccess) {
            md->release();
            md = IOMemoryDescriptor::withAddressRange(
                (mach_vm_address_t)req.address, (mach_vm_size_t)req.bytes,
                kIODirectionOut | kIOMemoryMapperNone | kIOMemoryPersistent, current_task());
            if (!md) {
                md = IOMemoryDescriptor::withAddressRange(
                    (mach_vm_address_t)req.address, (mach_vm_size_t)req.bytes,
                    kIODirectionOut | kIOMemoryMapperNone, current_task());
            }
            if (!md) return kIOReturnNoMemory;
            prepKr = md->prepare();
            if (prepKr != kIOReturnSuccess) {
                md->release();
                return kIOReturnNoMemory;
            }
            roImport = true;
        }
        IOLockLock(lock_);
        drainRetiredLocked(false);
        if (closed_) {
            IOLockUnlock(lock_);
            md->complete();
            md->release();
            return kIOReturnNotReady;
        }
        int32_t freeIdx = -1;
        for (uint32_t i = 0; i < boCap_; i++) {
            if (!bos_[i].used) { freeIdx = (int32_t)i; break; }
        }
        if (freeIdx < 0 && boCap_ < kMaxBoCap) {
            uint32_t newCap = boCap_ * 2u;
            if (newCap > kMaxBoCap) newCap = kMaxBoCap;
            BoSlot *nb = IONewData(BoSlot, newCap);
            if (nb) {
                memcpy(nb, bos_, sizeof(BoSlot) * boCap_);
                memset(nb + boCap_, 0, sizeof(BoSlot) * (newCap - boCap_));
                IODeleteData(bos_, BoSlot, boCap_);
                freeIdx = (int32_t)boCap_;
                bos_ = nb;
                boCap_ = newCap;
            }
        }
        if (freeIdx < 0) {
            IOLockUnlock(lock_);
            md->complete();
            md->release();
            return kIOReturnNoResources;
        }
        if ((uint32_t)freeIdx + 1u > highSlot_) highSlot_ = (uint32_t)freeIdx + 1u;
        BoSlot &s = bos_[freeIdx];
        memset(&s, 0, sizeof(s));
        s.used = true;
        s.imported = true;
        importedCount_++;
        s.readOnly = roImport;
        s.handle = nextHandle_++;
        s.token = (uint32_t)freeIdx + 1u;
        s.bytes = req.bytes;
        s.align = 4096;
        s.md = md;
        NativeAdrenoAbiBoAllocReply rep = { s.handle };
        IOLockUnlock(lock_);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoMap: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiBoMap) || !outBuf || outLen != sizeof(NativeAdrenoAbiBoMapReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoMap req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.reserved != 0 || (req.permissions & 1u) == 0) return kIOReturnBadArgument;

        IOLockLock(lock_);
        drainRetiredLocked(false);
        BoSlot *s = findBo(req.handle);
        if (!s || !s->md) { IOLockUnlock(lock_); return kIOReturnNotFound; }
        if (s->mapped) {
            NativeAdrenoAbiBoMapReply rep = { s->iova };
            IOLockUnlock(lock_);
            memcpy(outBuf, &rep, sizeof(rep));
            return kIOReturnSuccess;
        }
        uint64_t iova = req.iova;
        if (iova == 0) {
            bool okAlloc = perseus_adreno_iova_alloc_range(vaStart_, vaSize_, s->bytes, s->align, &iova);
            if (!okAlloc && retiredCount_ > 0) {
                drainRetiredLocked(true);
                s = findBo(req.handle);
                if (!s || !s->md) { IOLockUnlock(lock_); return kIOReturnNotFound; }
                okAlloc = perseus_adreno_iova_alloc_range(vaStart_, vaSize_, s->bytes, s->align, &iova);
            }
            if (!okAlloc) {
                uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
                char proc[20] = {}; proc_selfname(proc, sizeof(proc));
                snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s BoMap NoSpace sz=0x%llx", ec, proc, (unsigned long long)s->bytes);
                IOLockUnlock(lock_);
                return kIOReturnNoSpace;
            }
        } else {
            if (iova < vaStart_ || iova + s->bytes < iova || iova + s->bytes > vaStart_ + vaSize_) {
                uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
                char proc[20] = {}; proc_selfname(proc, sizeof(proc));
                snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s BoMap Range va=0x%llx sz=0x%llx", ec, proc, (unsigned long long)iova, (unsigned long long)s->bytes);
                IOLockUnlock(lock_);
                return kIOReturnBadArgument;
            }
            bool okResv = perseus_adreno_iova_reserve(iova, s->bytes);
            if (!okResv && retiredCount_ > 0) {
                drainRetiredLocked(true);
                s = findBo(req.handle);
                if (!s || !s->md) { IOLockUnlock(lock_); return kIOReturnNotFound; }
                okResv = perseus_adreno_iova_reserve(iova, s->bytes);
            }
            if (!okResv) {
                uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
                char proc[20] = {}; proc_selfname(proc, sizeof(proc));
                snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s BoMap Resv va=0x%llx sz=0x%llx", ec, proc, (unsigned long long)iova, (unsigned long long)s->bytes);
                IOLockUnlock(lock_);
                return kIOReturnExclusiveAccess;
            }
        }
        bool ro = s->readOnly || ((req.permissions & 2u) == 0);
        bool coherent = !s->imported;
        uint64_t mapT0 = pac_now_us();
        if (s->imported && s->md) {
            s->md->performOperation(kIOMemoryIncoherentIOFlush, 0, s->bytes);
        }
        bool mappedOk = perseus_adreno_vm_map_md(iova, s->md, s->bytes, ro, coherent);
        uint64_t mapDt = pac_now_us() - mapT0;
        __atomic_add_fetch(&g_perseus_map_cnt, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_perseus_map_us, mapDt, __ATOMIC_RELAXED);
        uint32_t mapMs = (uint32_t)(mapDt / 1000ULL);
        if (mapMs > g_perseus_map_max_ms) g_perseus_map_max_ms = mapMs;
        if (!mappedOk) {
            uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
            char proc[20] = {}; proc_selfname(proc, sizeof(proc));
            snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s BoMap VmFail va=0x%llx sz=0x%llx", ec, proc, (unsigned long long)iova, (unsigned long long)s->bytes);
            perseus_adreno_iova_free(iova, s->bytes);
            IOLockUnlock(lock_);
            return kIOReturnNoMemory;
        }
        s->mapped = true;
        s->iova = iova;
        s->perms = req.permissions;
        NativeAdrenoAbiBoMapReply rep = { iova };
        IOLockUnlock(lock_);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoFree: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiBoFree) || outLen != 0) return kIOReturnBadArgument;
        NativeAdrenoAbiBoFree req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(lock_);
        BoSlot *s = findBo(req.handle);
        if (!s) {
            drainRetiredLocked(false);
            IOLockUnlock(lock_);
            return kIOReturnNotFound;
        }
        releaseSlot(*s);
        while (highSlot_ > 0 && !bos_[highSlot_ - 1u].used) highSlot_--;
        drainRetiredLocked(false);
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoCpuMap: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiBoCpuMap) || !outBuf || outLen != sizeof(NativeAdrenoAbiBoCpuMapReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiBoCpuMap req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(lock_);
        BoSlot *s = findBo(req.handle);
        if (!s || s->imported) { IOLockUnlock(lock_); return kIOReturnNotFound; }
        s->leases++;
        NativeAdrenoAbiBoCpuMapReply rep = { s->token, 0u, s->bytes };
        IOLockUnlock(lock_);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoCpuUnmap: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiBoCpuUnmap) || outLen != 0) return kIOReturnBadArgument;
        NativeAdrenoAbiBoCpuUnmap req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(lock_);
        BoSlot *s = findBo(req.handle);
        if (s && s->leases > 0) s->leases--;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodSubmit: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiSubmit) || !outBuf || outLen != sizeof(NativeAdrenoAbiSubmitReply)) {
            return kIOReturnBadArgument;
        }
        const NativeAdrenoAbiSubmit *req = static_cast<const NativeAdrenoAbiSubmit *>(inBuf);
        if (req->buffer_count == 0 || req->buffer_count > NativeAdrenoAbiMaxBuffers || req->reserved != 0) {
            return kIOReturnBadArgument;
        }
        if (req->wait_fence) {
            IOReturn wkr = perseus_adreno_wait_fence(req->wait_fence, req->wait_timeout_ns);
            if (wkr != kIOReturnSuccess) return wkr;
        }

        uint64_t ibIova[NativeAdrenoAbiMaxBuffers] = {};
        uint32_t ibDwords[NativeAdrenoAbiMaxBuffers] = {};
        IOLockLock(lock_);
        drainRetiredLocked(false);
        for (uint32_t i = 0; i < req->buffer_count; i++) {
            const NativeAdrenoAbiSubmitBuffer &b = req->buffers[i];
            if (!b.bytes || (b.bytes & 3u) || !b.iova) { IOLockUnlock(lock_); return kIOReturnBadArgument; }
            BoSlot *s = findBo(b.handle);
            if (!s || !s->mapped || b.iova < s->iova || b.iova + b.bytes > s->iova + s->bytes) {
                IOLockUnlock(lock_);
                return kIOReturnBadArgument;
            }
            ibIova[i] = b.iova;
            ibDwords[i] = (uint32_t)(b.bytes / 4u);
        }
        // Imported BOs are flushed once at BoMap; owned BOs are hardware WB-IS coherent.
        IOLockUnlock(lock_);

        uint64_t fence = 0;
        IOReturn kr = perseus_adreno_submit(ibIova, ibDwords, req->buffer_count, &fence);
        if (kr != kIOReturnSuccess) return kr;
        IOLockLock(lock_);
        for (uint32_t i = 0; i < highSlot_; i++) {
            if (bos_[i].used && bos_[i].mapped) {
                bos_[i].lastFence = fence;
            }
        }
        IOLockUnlock(lock_);
        {
            char proc[20] = {}; proc_selfname(proc, sizeof(proc));
            pac_note_proc(proc, pid_);
            uint64_t nowMs = pac_now_ms();
            if (strcmp(proc, "backboardd") == 0) {
                __atomic_add_fetch(&g_perseus_bb_sub_cnt, 1u, __ATOMIC_RELAXED);
                g_perseus_bb_sub_ms = nowMs;
            } else if (strcmp(proc, "SpringBoard") == 0) {
                __atomic_add_fetch(&g_perseus_sb_sub_cnt, 1u, __ATOMIC_RELAXED);
                g_perseus_sb_sub_ms = nowMs;
            }
            snprintf(g_perseus_gpu_last_sub, sizeof(g_perseus_gpu_last_sub), "%s#%llu(n=%u)",
                     proc, (unsigned long long)fence, (unsigned)req->buffer_count);
        }
        NativeAdrenoAbiSubmitReply rep = { fence };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodWaitFence: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiWaitFence) || outLen != 0) return kIOReturnBadArgument;
        NativeAdrenoAbiWaitFence req = {};
        memcpy(&req, inBuf, sizeof(req));
        uint64_t wfT0 = pac_now_us();
        IOReturn kr = perseus_adreno_wait_fence(req.fence, req.timeout_ns);
        if (req.timeout_ns > 0) {
            uint64_t wfDt = pac_now_us() - wfT0;
            __atomic_add_fetch(&g_perseus_wf_cnt, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_perseus_wf_us, wfDt, __ATOMIC_RELAXED);
            uint32_t wfMs = (uint32_t)(wfDt / 1000ULL);
            if (wfMs > g_perseus_wf_max_ms) g_perseus_wf_max_ms = wfMs;
        }
        if (g_perseus_bb_pid && pid_ == g_perseus_bb_pid) {
            g_perseus_bb_wf_ms = pac_now_ms();
            g_perseus_bb_wf_rc = kr;
        }
        if (kr != kIOReturnSuccess) {
            if (kr == kIOReturnTimeout && req.timeout_ns == 0) {
                __atomic_add_fetch(&sAdrenoPollCnt, 1u, __ATOMIC_RELAXED);
            } else {
                uint32_t ec = __atomic_add_fetch(&sAdrenoErrCnt, 1u, __ATOMIC_RELAXED);
                char proc[20] = {}; proc_selfname(proc, sizeof(proc));
                snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2), "#%u %s WaitFence kr=0x%x f=%llu to=%llums",
                         ec, proc, (unsigned)kr, (unsigned long long)req.fence, (unsigned long long)(req.timeout_ns / 1000000ULL));
            }
        }
        if (kr == kIOReturnSuccess) {
            IOLockLock(lock_);
            drainRetiredLocked(false);
            IOLockUnlock(lock_);
        }
        return kr;
    }
    case NativeAdrenoMethodGetTimestamp: {
        if (inLen != 0 || !outBuf || outLen != sizeof(NativeAdrenoAbiTimestamp)) return kIOReturnBadArgument;
        NativeAdrenoAbiTimestamp rep = { perseus_adreno_timestamp() };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodGetStatus: {
        if (inLen != 0 || !outBuf || outLen != sizeof(NativeAdrenoAbiStatus)) return kIOReturnBadArgument;
        NativeAdrenoAbiStatus rep = { perseus_adreno_faults(), 0u };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodSetMetadata: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiMetadata) || outLen != 0) return kIOReturnBadArgument;
        NativeAdrenoAbiMetadata req = {};
        memcpy(&req, inBuf, sizeof(req));
        if (req.bytes > NativeAdrenoAbiMetadataBytes) return kIOReturnBadArgument;
        IOLockLock(lock_);
        BoSlot *s = findBo(req.handle);
        if (!s) { IOLockUnlock(lock_); return kIOReturnNotFound; }
        s->metaBytes = req.bytes;
        if (req.bytes) memcpy(s->meta, req.text, req.bytes);
        char note[NativeAdrenoAbiMetadataBytes + 1];
        if (req.bytes) {
            memcpy(note, req.text, req.bytes);
            note[req.bytes] = '\0';
            IOLog("PERSEUS GPU META: %s\n", note);
        }
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodGetMetadata: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiMetadata) || !outBuf || outLen != sizeof(NativeAdrenoAbiMetadata)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiMetadata req = {};
        memcpy(&req, inBuf, sizeof(req));
        IOLockLock(lock_);
        BoSlot *s = findBo(req.handle);
        if (!s) { IOLockUnlock(lock_); return kIOReturnNotFound; }
        NativeAdrenoAbiMetadata rep = {};
        rep.handle = s->handle;
        rep.bytes = s->metaBytes;
        if (s->metaBytes) memcpy(rep.text, s->meta, s->metaBytes);
        IOLockUnlock(lock_);
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodCreateQueue: {
        if (!inBuf || inLen != sizeof(NativeAdrenoAbiQueue) || !outBuf || outLen != sizeof(NativeAdrenoAbiQueueReply)) {
            return kIOReturnBadArgument;
        }
        NativeAdrenoAbiQueueReply rep = { 1ULL };
        memcpy(outBuf, &rep, sizeof(rep));
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodCloseQueue: {
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodSetPriority:
    case NativeAdrenoMethodNote: {
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                             IOExternalMethodDispatch *, OSObject *, void *) {
    if (!arguments) return kIOReturnBadArgument;
    uint32_t method = selector;
    IOReturn kr = kIOReturnUnsupported;
    if (arguments->structureInput && arguments->structureInputSize >= 8 &&
        static_cast<const uint32_t *>(arguments->structureInput)[0] == NativeAdrenoTunnelMagic) {
        const uint32_t *hdr = static_cast<const uint32_t *>(arguments->structureInput);
        if (hdr[1] == 0xffffffffu) {
            static volatile uint32_t sProbeLogs = 0;
            if (__atomic_fetch_add(&sProbeLogs, 1u, __ATOMIC_RELAXED) < 16u) {
                char proc[20] = {};
                proc_selfname(proc, sizeof(proc));
                IOLog("PERSEUS GPU PROBE (%s): sel=%u OK\n", proc, (unsigned)selector);
            }
            return kIOReturnSuccess;
        }
        method = hdr[1];
        kr = dispatchMethod(method,
                            reinterpret_cast<const uint8_t *>(arguments->structureInput) + 8,
                            arguments->structureInputSize - 8,
                            arguments->structureOutput,
                            arguments->structureOutputSize);
    } else {
        kr = dispatchMethod(selector,
                            arguments->structureInput, arguments->structureInputSize,
                            arguments->structureOutput, arguments->structureOutputSize);
    }
    if (kr != kIOReturnSuccess && kr != kIOReturnTimeout) {
        static volatile uint32_t sErrLogs = 0;
        if (__atomic_fetch_add(&sErrLogs, 1u, __ATOMIC_RELAXED) < 24u) {
            char proc[20] = {};
            proc_selfname(proc, sizeof(proc));
            IOLog("PERSEUS GPU METH (%s): m=%u sel=%u rc=0x%x\n",
                  proc, (unsigned)method, (unsigned)selector, (unsigned)kr);
        }
    }
    return kr;
}

extern "C" void perseus_adreno_publish_service(void) {
    PerseusAdrenoService *svc = new PerseusAdrenoService;
    if (!svc) return;
    if (svc->init() && svc->attach(IOService::getPlatform())) {
        if (!svc->start(IOService::getPlatform())) svc->detach(IOService::getPlatform());
    }
    svc->release();
}

extern "C" IOService *perseus_adreno_accelerator_allocate(void) {
    return new AGXAccelerator;
}

extern "C" int IODTGetLoaderInfo(const char *key, void **infoAddr, int *infoSize);

extern "C" int native_ram_block_gpu_addon(const uint8_t **out, uint64_t *bytes) {
    if (!out || !bytes) return 0;
    *out = nullptr;
    *bytes = 0;

    static const uint8_t *cachedPtr = nullptr;
    static uint64_t cachedBytes = 0;
    static bool checked = false;
    if (checked) {
        *out = cachedPtr;
        *bytes = cachedBytes;
        return cachedPtr != nullptr;
    }
    checked = true;

    void *physAddr = nullptr;
    int sz = 0;
    if (IODTGetLoaderInfo("GpuAddon", &physAddr, &sz) != 0 || !physAddr || sz < 24) {
        return 0;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        reinterpret_cast<IOPhysicalAddress>(physAddr), static_cast<IOByteCount>(sz), kIODirectionIn);
    if (!md) return 0;
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        return 0;
    }
    IOMemoryMap *map = md->map();
    if (!map || !map->getVirtualAddress()) {
        if (map) map->release();
        md->complete();
        md->release();
        return 0;
    }
    // Keep descriptor and map alive for the kernel boot unpack lifetime.
    cachedPtr = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    cachedBytes = static_cast<uint64_t>(sz);
    *out = cachedPtr;
    *bytes = cachedBytes;
    return 1;
}
