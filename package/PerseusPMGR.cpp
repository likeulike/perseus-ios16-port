extern "C" char g_perseus_touch_diag[160];
extern "C" char g_perseus_keys_diag[160];
extern "C" char g_perseus_gpu_diag[160];
extern "C" char g_perseus_gpu_diag2[160];
extern "C" char g_perseus_gpu_text[160];
extern "C" char g_perseus_cpuclk_diag[96];
char g_perseus_cpuclk_diag[96] = "unprobed";
// Clean ApplePMGRNub + SDM845 PerseusUfs 3-window storage + IOMedia lookup for iOS 16.7.16 (20H392)
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/clock.h>
extern "C" volatile uint32_t g_perseus_bench_us = 0;
#include <libkern/crypto/crypto_internal.h>
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void perseus_adreno_set_idle_power(bool idle) __attribute__((weak_import));
extern "C" void perseus_ufs_sync_now(void) __attribute__((weak_import));
extern "C" volatile uint32_t g_perseus_gpu_mhz __attribute__((weak_import));

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern void source_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern void source_storage_ufs_init(void) __asm__("__GLOBAL__sub_I_PerseusUfs.cpp");
extern IOService *perseus_ufs_create_window(const char *name, uint64_t offBytes, uint64_t sizeBytes, int readOnly);
extern void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern IOService *native_keyevents_allocate(void);
extern void start_perseus_gop_display(void);
extern void perseus_dump_procs(int sec);
extern void native_aes_static_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
extern int g_perseus_iogpu_kr;
extern void *g_perseus_accel_ptr;
extern volatile uint32_t native_aes_kat_status;
extern volatile uint32_t native_aes_registered;
}

static uint32_t g_perseus_pmgr_aon = 0;
static uint32_t perseus_pmgr_read_aon(void *) { return g_perseus_pmgr_aon; }
static void perseus_pmgr_write_aon(void *, uint64_t val) { g_perseus_pmgr_aon = (uint32_t)val; }
static void *g_perseus_pmgr_vtable[340];
struct PerseusPmgrProvider { void **vtable; };
static PerseusPmgrProvider g_perseus_pmgr_provider;

static const OSMetaClass *g_storage_parent = nullptr;
extern "C" const OSMetaClass *native_source_storage_parent(void) {
    if (!g_storage_parent) panic("PerseusUfs: storage metaclass initialized before IOStorageFamily");
    return g_storage_parent;
}

extern "C" int perseus_find_iomedia_bsd_name(const char *prop_key, const char *prop_val, char *out_path, size_t out_len) {
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    if (!matching) return 0;
    OSDictionary *propMatch = OSDictionary::withCapacity(2);
    OSString *valStr = OSString::withCString(prop_val);
    if (!propMatch || !valStr) {
        if (propMatch) propMatch->release();
        if (valStr) valStr->release();
        matching->release();
        return 0;
    }
    propMatch->setObject(prop_key, valStr);
    matching->setObject(gIOPropertyMatchKey, propMatch);
    valStr->release();
    propMatch->release();

    // waitForMatchingService consumes 1 reference to matching
    IOService *svc = IOService::waitForMatchingService(matching, 5ULL * 1000000000ULL);
    if (!svc) return 0;

    int found = 0;
    OSObject *bsdObj = svc->getProperty("BSD Name");
    OSString *bsdStr = OSDynamicCast(OSString, bsdObj);
    if (bsdStr && bsdStr->getCStringNoCopy()) {
        snprintf(out_path, out_len, "/dev/%s", bsdStr->getCStringNoCopy());
        found = 1;
    }
    svc->release();
    return found;
}

extern "C" int perseus_find_iomedia_by_name(const char *name, char *out_path, size_t out_len) {
    OSDictionary *matching = IOService::nameMatching(name);
    if (!matching) return 0;
    IOService *svc = IOService::waitForMatchingService(matching, 5ULL * 1000000000ULL);
    if (!svc) return 0;
    int found = 0;
    OSObject *bsdObj = svc->getProperty("BSD Name");
    OSString *bsdStr = OSDynamicCast(OSString, bsdObj);
    if (bsdStr && bsdStr->getCStringNoCopy()) {
        snprintf(out_path, out_len, "/dev/%s", bsdStr->getCStringNoCopy());
        found = 1;
    }
    svc->release();
    return found;
}

static void register_window(IOService *platform, const char *name, uint64_t off, uint64_t sz, int ro) {
    IOService *dev = perseus_ufs_create_window(name, off, sz, ro);
    if (!dev || !dev->init()) {
        IOLog("PerseusUfs: init %s failed\n", name);
        return;
    }
    if (platform) dev->attach(platform);
    if (!dev->start(platform)) {
        IOLog("PerseusUfs: start %s failed\n", name);
        return;
    }
}

static void start_perseus_ufs(IOService *platform) {
    kern_return_t kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    IOLog("PerseusUfs: load IOStorageFamily -> 0x%x\n", kr);
    const OSSymbol *sym = OSSymbol::withCString("IOBlockStorageDevice");
    g_storage_parent = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    if (sym) sym->release();
    if (!g_storage_parent) {
        IOLog("PerseusUfs: IOBlockStorageDevice metaclass not found!\n");
        return;
    }

    kr = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    IOLog("PerseusUfs: load APFS -> 0x%x\n", kr);
    kr = OSKextLoadKextWithIdentifier("com.apple.filesystems.hfs.kext");
    IOLog("PerseusUfs: load HFS -> 0x%x\n", kr);

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    source_storage_base_init();
    source_storage_ufs_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return;

    const uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
    register_window(platform, "MIX3 UFS OS",       0ULL * kGiB,  6ULL * kGiB, 1);
    register_window(platform, "MIX3 UFS SystemOS", 6ULL * kGiB,  4ULL * kGiB, 1);
    register_window(platform, "MIX3 UFS Data",     10ULL * kGiB, 2ULL * kGiB, 0);
}


extern "C" {
void native_keyevents_open_refused(void) {}
bool native_aks_state_enabled(void) { return true; }
uint32_t native_aks_lock_state(void) { return 3; } // 3 = no passcode (iOS/iPadOS)
void native_aks_opened(void) {}
void native_aks_call(uint32_t, int32_t) {}
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    static const uint8_t kId[8] = {0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12};
    if (!out || capacity < sizeof(kId)) return 0;
    memcpy(out, kId, sizeof(kId));
    return sizeof(kId);
}
}

static void start_perseus_aks(void) {
    IOService *res = IOService::getResourceService();
    if (!res) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return;
    IOService *aks = native_keyevents_allocate();
    if (aks && aks->init() && aks->attach(res) && aks->start(res)) {
        IOLog("PerseusAKS: registered AppleKeyStore (sls=3)\n");
    } else {
        IOLog("PerseusAKS: failed to start AppleKeyStore\n");
    }
}





static int g_perseus_aes_kr = -1;
static int g_perseus_aes_ok = -1;
static int g_perseus_crypto_wait = 0;
static void perseus_aes_thread(void *, wait_result_t) {
    for (int i = 0; i < 600; i++) {
        if (g_crypto_funcs && g_crypto_funcs->ccaes_cbc_encrypt && g_crypto_funcs->ccaes_cbc_decrypt) {
            g_perseus_crypto_wait = i;
            break;
        }
        IOSleep(50);
    }
    kern_return_t kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
    g_perseus_aes_kr = kr;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { g_perseus_aes_ok = -2; thread_terminate(current_thread()); return; }
    native_aes_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) { g_perseus_aes_ok = -3; thread_terminate(current_thread()); return; }
    OSObject *obj = OSMetaClass::allocClassWithName("NativeAES");
    IOService *aes = OSDynamicCast(IOService, obj);
    IOService *parent = IOService::getResourceService();
    if (aes && parent && aes->init() && aes->attach(parent)) {
        if (aes->start(parent)) {
            g_perseus_aes_ok = 1;
            IOLog("PerseusAES: IOAESAccelerator started (wait=%d kr=0x%x)\n", g_perseus_crypto_wait, kr);
        } else {
            aes->detach(parent);
            g_perseus_aes_ok = -4;
            IOLog("PerseusAES: start failed (kr=0x%x kat=%u crypto=%p)\n", kr, native_aes_kat_status, g_crypto_funcs);
        }
    } else {
        g_perseus_aes_ok = -5;
        IOLog("PerseusAES: alloc/attach failed (kr=0x%x aes=%p parent=%p)\n", kr, aes, parent);
    }
    if (obj) obj->release();
    thread_terminate(current_thread());
}
static void start_perseus_aes(void) {
    thread_t ath = nullptr;
    if (kernel_thread_start(perseus_aes_thread, nullptr, &ath) == KERN_SUCCESS) thread_deallocate(ath);
}

static void perseus_diag_thread(void *, wait_result_t) {
    char last[256] = "";
    for (int round = 1; round <= 12; round++) {
        IOSleep(10000);
        int sec = round * 10;
        IOService *root = IOService::getServiceRoot();
        UInt32 busy = root ? root->getBusyState() : 0;
        char line[256];
        int at = snprintf(line, sizeof(line), "PERSEUS IOKIT +%ds busy=%u:", sec, (unsigned)busy);
        unsigned shown = 0;
        if (busy) {
            if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
                while (OSObject *object = it->getNextObject()) {
                    IOService *svc = OSDynamicCast(IOService, object);
                    if (!svc || !svc->getBusyState()) continue;
                    bool busyChild = false;
                    if (OSIterator *children = svc->getChildIterator(gIOServicePlane)) {
                        while (OSObject *ch = children->getNextObject()) {
                            IOService *c = OSDynamicCast(IOService, ch);
                            if (c && c->getBusyState()) { busyChild = true; break; }
                        }
                        children->release();
                    }
                    if (busyChild) continue;
                    if (at < (int)sizeof(line) - 4) {
                        at += snprintf(line + at, sizeof(line) - at, " %s(%s,%u)",
                                       svc->getName(), svc->getMetaClass()->getClassName(), (unsigned)svc->getBusyState());
                    }
                    if (++shown >= 8) break;
                }
                it->release();
            }
        }
        if (round == 1 || (busy && (round % 3) == 0)) IOLog("PERSEUS KEXTS: iogpu=0x%x accel=%p aeskr=0x%x aes=%d reg=%u kat=%u\n", g_perseus_iogpu_kr, g_perseus_accel_ptr, g_perseus_aes_kr, g_perseus_aes_ok, native_aes_registered, native_aes_kat_status);
        if (round == 1 || (round % 3) == 0) IOLog("PERSEUS TOUCH: %s\n", g_perseus_touch_diag[0] ? g_perseus_touch_diag : "pending");
        if (round == 1 || (round % 3) == 0) IOLog("PERSEUS KEYS: %s\n", g_perseus_keys_diag[0] ? g_perseus_keys_diag : "pending");
        if (round == 1 || (round % 3) == 0) IOLog("PERSEUS GPU: %s\n", g_perseus_gpu_diag[0] ? g_perseus_gpu_diag : "pending");
        if ((round == 1 || (round % 3) == 0) && g_perseus_gpu_diag2[0] && strcmp(g_perseus_gpu_diag2, "pending") != 0) {
            IOLog("PERSEUS GPU2: %s\n", g_perseus_gpu_diag2);
        }
        if ((round == 1 || (round % 3) == 0) && g_perseus_gpu_text[0]) {
            IOLog("PERSEUS GPU TEXT: %s\n", g_perseus_gpu_text);
        }
        if (strcmp(line, last) != 0 || (round % 3) == 1) {
            IOLog("%s\n", line);
            strlcpy(last, line, sizeof(last));
        }
        perseus_dump_procs(sec);
    }
    thread_terminate(current_thread());
}


// PSCI 1.0 SMC power transition handler (kPEHaltCPU -> SYSTEM_OFF, kPERestartCPU -> SYSTEM_RESET)
enum : uint32_t {
    kPsciFeaturesFid    = 0x8400000aU,
    kPsciSystemOffFid   = 0x84000008U,
    kPsciSystemResetFid = 0x84000009U,
};

#include <stdarg.h>
extern "C" void perseus_reboot_banner(int lineIdx, const char *msg) __attribute__((weak_import));

static void rebootBannerf(int lineIdx, const char *fmt, ...) {
    if (!&perseus_reboot_banner) return;
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    perseus_reboot_banner(lineIdx, buf);
}

static int g_perseus_psci_off_ok = 0;
static int g_perseus_psci_reset_ok = 0;
static vm_offset_t gPsHoldBase = 0;
static vm_offset_t gWdtBase = 0;
static vm_offset_t gPonChBase = 0;
static vm_offset_t gPonObsBase = 0;
static uint32_t gPonObsOff = 0;
static uint16_t gPonApid = 0xffffu;
static uint32_t gPonOwner = 0xffu;

static uint64_t perseus_psci_smc(uint64_t fid, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                       "x14", "x15", "x16", "x17");
    return x0;
}

static bool perseus_pon_read8(uint8_t reg, uint8_t *out) {
    if (!gPonObsBase || !out) return false;
    volatile uint32_t *obs = reinterpret_cast<volatile uint32_t *>(gPonObsBase + gPonObsOff);
    __asm__ volatile("dmb oshst" ::: "memory");
    obs[0x00u / 4u] = (1u << 27) | ((uint32_t)reg << 4); // EXT_READL, 1 byte
    __asm__ volatile("dsb osh" ::: "memory");
    for (unsigned i = 0; i < 2000u; i++) {
        uint32_t st = obs[0x08u / 4u];
        __asm__ volatile("dmb oshld" ::: "memory");
        if (st & 1u) {
            if (st & 0x0eu) return false;
            *out = (uint8_t)(obs[0x18u / 4u] & 0xffu);
            return true;
        }
        delay(1);
    }
    return false;
}

static int perseus_pon_write8(uint8_t reg, uint8_t val) {
    if (!gPonChBase) return -1;
    volatile uint32_t *ch = reinterpret_cast<volatile uint32_t *>(gPonChBase);
    __asm__ volatile("dmb oshst" ::: "memory");
    ch[0x10u / 4u] = (uint32_t)val; // PMIC_ARB_WDATA0
    __asm__ volatile("dsb osh" ::: "memory");
    ch[0x00u / 4u] = (0u << 27) | ((uint32_t)reg << 4); // EXT_WRITEL, 1 byte (bc=0)
    __asm__ volatile("dsb osh" ::: "memory");
    for (unsigned i = 0; i < 2000u; i++) {
        uint32_t st = ch[0x08u / 4u];
        __asm__ volatile("dmb oshld" ::: "memory");
        if (st & 1u) return (int)(st & 0x0fu); // 1 = DONE OK, >1 = error bits
        delay(1);
    }
    return -2;
}

extern "C" void perseus_ufs_sync_now(void) __attribute__((weak_import));
extern "C" void perseus_dpu_blank_now(void) __attribute__((weak_import));

static void perseus_hw_reset_cascade(bool shutdown) {
    static volatile uint32_t sCascadeOnce = 0;
    if (__atomic_exchange_n(&sCascadeOnce, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    // Stage A: PM8998 PON PS_HOLD reset action ONLY if HLOS (EE=0) owns the APID!
    // Writing an unowned SPMI APID causes an immediate XPU bus fault on Qualcomm SoCs.
    uint8_t pre5a = 0xffu, pre5b = 0xffu, post5a = 0xffu, post5b = 0xffu;
    (void)perseus_pon_read8(0x5au, &pre5a);
    (void)perseus_pon_read8(0x5bu, &pre5b);
    int w1 = -9, w2 = -9, w3 = -9;
    if (gPonOwner == 0u && gPonChBase) {
        rebootBannerf(2, "A: PON wr id=%u own=%u 5a=%02x 5b=%02x...", (unsigned)gPonApid, (unsigned)gPonOwner, pre5a, pre5b);
        w1 = perseus_pon_write8(0x5bu, 0x00u);
        delay(500);
        w2 = perseus_pon_write8(0x5au, shutdown ? 0x04u : 0x07u);
        delay(500);
        w3 = perseus_pon_write8(0x5bu, 0x80u);
        delay(500);
        (void)perseus_pon_read8(0x5au, &post5a);
        (void)perseus_pon_read8(0x5bu, &post5b);
    }
    rebootBannerf(2, "A: PON id=%u own=%u 5a:%02x->%02x 5b:%02x->%02x wr=%d/%d/%d",
                  (unsigned)gPonApid, (unsigned)gPonOwner, pre5a, post5a, pre5b, post5b, w1, w2, w3);

    if (shutdown) {
        rebootBannerf(3, "B: TRY PSCI SYSTEM_OFF + SCM OFF...");
        uint64_t po = perseus_psci_smc(kPsciSystemOffFid, 0ULL);
        delay(50000);
        (void)perseus_psci_smc(0xC2000109ULL, 0ULL);
        delay(30000);
        uint64_t s0 = perseus_psci_smc(0xC2000901ULL, 0ULL);
        delay(30000);
        (void)perseus_psci_smc(0x82000901ULL, 0ULL);
        delay(30000);
        if (gPsHoldBase && ((gPonOwner == 0u && post5a == 0x04u) || pre5a == 0x04u)) {
            *(volatile uint32_t *)gPsHoldBase = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
            delay(150000);
        }
        rebootBannerf(4, "B: SAFE HALT (PSCI=%llx SCM=%llx 5a=%02x)",
                      (unsigned long long)(po & 0xffffffffULL),
                      (unsigned long long)(s0 & 0xffffffffULL),
                      (unsigned)(gPonOwner == 0u ? post5a : pre5a));
        delay(300000);
        if (&perseus_dpu_blank_now) perseus_dpu_blank_now();
        for (;;) { __asm__ volatile("wfi"); }
    }

    // Stage B: Direct MPM_PS_HOLD deassert (0x0c264000 = 0)
    rebootBannerf(3, "B: TRY MPM_PS_HOLD va=%llx = 0...", (unsigned long long)gPsHoldBase);
    uint32_t psPre = 0xdeadbeefu, psPost = 0xdeadbeefu;
    if (gPsHoldBase) {
        psPre = *(volatile uint32_t *)gPsHoldBase;
        *(volatile uint32_t *)gPsHoldBase = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        delay(150000);
        psPost = *(volatile uint32_t *)gPsHoldBase;
    }
    rebootBannerf(3, "B: PSHOLD pre=0x%x post=0x%x", psPre, psPost);

    // Stage C: QCOM SCM (arginfo=0) + PSCI SYSTEM_RESET / SYSTEM_RESET2
    rebootBannerf(4, "C: TRY SCM 0902/0901 + PSCI...");
    uint64_t s64 = perseus_psci_smc(0xC2000902ULL, 0ULL);
    delay(30000);
    uint64_t s32 = perseus_psci_smc(0x82000902ULL, 0ULL);
    delay(30000);
    uint64_t d64 = perseus_psci_smc(0xC2000901ULL, 0ULL);
    delay(30000);
    (void)perseus_psci_smc(0x82000901ULL, 0ULL);
    delay(30000);
    uint64_t pr1 = perseus_psci_smc(kPsciSystemResetFid, 0ULL);
    delay(30000);
    uint64_t pr2 = perseus_psci_smc(0x84000012ULL, 0ULL);
    delay(30000);
    (void)perseus_psci_smc(0xC4000012ULL, 0ULL);
    delay(30000);
    (void)perseus_psci_smc(0x84000012ULL, 0x80000000ULL);
    rebootBannerf(4, "C: SCM=%llx/%llx/%llx PSCI=%llx/%llx",
                  (unsigned long long)(s64 & 0xffffffffULL),
                  (unsigned long long)(s32 & 0xffffffffULL),
                  (unsigned long long)(d64 & 0xffffffffULL),
                  (unsigned long long)(pr1 & 0xffffffffULL),
                  (unsigned long long)(pr2 & 0xffffffffULL));

    // Stage D: SDM845 APSS WDT (0x17980000, qcom,apss-wdt-sdm845) hardware bite (~8ms)
    rebootBannerf(5, "D: TRY APSS WDT va=%llx BITE...", (unsigned long long)gWdtBase);
    if (gWdtBase) {
        volatile uint32_t *wdt = reinterpret_cast<volatile uint32_t *>(gWdtBase);
        uint32_t en0 = wdt[0x08u / 4u], st0 = wdt[0x0cu / 4u];
        wdt[0x08u / 4u] = 0u;     // WDT_EN = 0
        __asm__ volatile("dsb sy" ::: "memory");
        wdt[0x04u / 4u] = 1u;     // WDT_RST = 1
        wdt[0x10u / 4u] = 0x100u; // WDT_BARK_TIME (~8ms)
        wdt[0x14u / 4u] = 0x100u; // WDT_BITE_TIME (~8ms)
        __asm__ volatile("dsb sy" ::: "memory");
        wdt[0x08u / 4u] = 1u;     // WDT_EN = 1 -> hardware bite!
        __asm__ volatile("dsb sy" ::: "memory");
        delay(150000);
        uint32_t en1 = wdt[0x08u / 4u], st1 = wdt[0x0cu / 4u];
        rebootBannerf(5, "D: WDT en=%x->%x sts=%x->%x bk=%x bt=%x",
                      en0, en1, st0, st1, wdt[0x10u / 4u], wdt[0x14u / 4u]);
    }
}

static int perseus_halt_restart(unsigned int type) {
    IOLog("PerseusPower: halt_restart type=%u off=%d reset=%d pshold=%p wdt=%p pon=%u\n",
          type, g_perseus_psci_off_ok, g_perseus_psci_reset_ok,
          (void *)gPsHoldBase, (void *)gWdtBase, (unsigned)gPonApid);
    switch (type) {
    case kPEHaltCPU:
    case kPEUPSDelayHaltCPU:
        if (&perseus_ufs_sync_now) perseus_ufs_sync_now();
        perseus_hw_reset_cascade(true);
        return -1;
    case kPERestartCPU:
    case kPEPanicRestartCPU:
    case kPEPanicRestartCPUNoCallouts:
        if (&perseus_ufs_sync_now) perseus_ufs_sync_now();
        perseus_hw_reset_cascade(false);
        return -1;
    case kPEPanicSync:
    case kPEPagingOff:
    case kPEPanicBegin:
    case kPEPanicEnd:
    case kPEPanicDiagnosticsDone:
    case kPEPanicDiagnosticsInProgress:
        return 0;
    default:
        return -1;
    }
}

extern "C" int sync(void *p, void *uap, int *retval);
extern "C" int reboot_kernel(int howto, char *message);

static void perseus_sync_reboot_thread(void *, wait_result_t) {
    rebootBannerf(1, "SAFE REBOOT: CLEAN VFS UNMOUNT + UFS SYNC...");
    /* Route through reboot_kernel so /private/var (journaled HFS+) is cleanly
     * unmounted and checkpointed (perseus-clean-shutdown.patch skips TerminateDEXTs
     * and jumps to force_reboot). Without the unmount, HFS+ metadata only lives
     * in its journal and the boot-time dirty-bit clear would drop app metadata. */
    (void)reboot_kernel(0, (char *)"perseus-clean-reboot");
    /* Fallback if the shutdown path refused (e.g. already shutting down). */
    int dummy = 0;
    (void)sync(nullptr, nullptr, &dummy);
    if (&perseus_ufs_sync_now) perseus_ufs_sync_now();
    IOSleep(100);
    perseus_hw_reset_cascade(false);
    thread_terminate(current_thread());
}

extern "C" void perseus_safe_sync_reboot(void) {
    static volatile uint32_t sRebootOnce = 0;
    if (__atomic_exchange_n(&sRebootOnce, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(perseus_sync_reboot_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        perseus_hw_reset_cascade(false);
    }
}

static void perseus_install_power_handlers(void) {
    gPsHoldBase = ml_io_map(0x0c264000ULL, 0x1000u);
    gWdtBase    = ml_io_map(0x17980000ULL, 0x1000u);
    vm_offset_t spmiCore = ml_io_map(0x0c440000ULL, 0x2000u);
    vm_offset_t spmiCnfg = ml_io_map(0x0c40a000ULL, 0x2000u);
    if (spmiCore && spmiCnfg) {
        uint16_t found = 0xffffu;
        uint32_t foundOwner = 0xffu;
        for (uint32_t i = 0; i < 512u; i++) {
            uint32_t map = *(const volatile uint32_t *)(spmiCore + 0x900u + 4u * i);
            if (!map || ((map >> 8) & 0xfffu) != 0x008u) continue;
            uint32_t owner = *(const volatile uint32_t *)(spmiCnfg + 0x700u + 4u * i) & 7u;
            if (found == 0xffffu || owner == 0u) {
                found = (uint16_t)i;
                foundOwner = owner;
            }
        }
        if (found != 0xffffu) {
            gPonApid = found;
            gPonOwner = foundOwner;
            gPonChBase = ml_io_map(0x0c600000ULL + 0x10000ULL * (uint64_t)found, 0x1000u);
            uint64_t obsByte = 0x80ULL * (uint64_t)found;
            gPonObsBase = ml_io_map(0x0e600000ULL + (obsByte & ~0xfffULL), 0x1000u);
            gPonObsOff = (uint32_t)(obsByte & 0xfffULL);
        }
    }
    g_perseus_psci_off_ok   = ((int32_t)perseus_psci_smc(kPsciFeaturesFid, kPsciSystemOffFid) >= 0) ? 1 : 0;
    g_perseus_psci_reset_ok = ((int32_t)perseus_psci_smc(kPsciFeaturesFid, kPsciSystemResetFid) >= 0) ? 1 : 0;
    __atomic_store_n(&PE_halt_restart, perseus_halt_restart, __ATOMIC_RELEASE);
    IOLog("PerseusPower: PE_halt_restart installed off=%d reset=%d pshold=%p wdt=%p pon=%u(own=%u)\n",
          g_perseus_psci_off_ok, g_perseus_psci_reset_ok,
          (void *)gPsHoldBase, (void *)gWdtBase, (unsigned)gPonApid, (unsigned)gPonOwner);
}

static vm_offset_t gFreqBase[2] = {};
static uint32_t gFreqMhz[2][40] = {};
static uint32_t gFreqRows[2] = {};
static uint32_t gSilverIdleRow = 0, gSilverWarmRow = 0, gSilverBoostRow = 0;
static uint32_t gGoldIdleRow = 0, gGoldWarmRow = 0, gGoldFloorRow = 0, gGoldUpperRow = 0;
static volatile uint32_t gGoldCapRow = 0;
static volatile bool gCpuFreqReady = false;
static volatile bool gBoosted = false;
static volatile uint32_t gFreqGate = 0;
static volatile uint64_t gLastActiveMs = 0;

static uint64_t pmgr_now_ms(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static inline uint32_t tsens_mmio_rd(vm_offset_t base, uint32_t off) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

static bool perseus_read_max_cpu_temp(int *outMc) {
    static vm_offset_t tm = 0;
    static bool attempted = false;
    static const uint32_t sensors[8] = { 1, 2, 3, 4, 7, 8, 9, 10 };
    if (!attempted) {
        tm = ml_io_map(0x0c263000ULL, 0x1ffu);
        attempted = true;
    }
    if (!tm) return false;
    int maxMc = -1000000;
    for (int i = 0; i < 8; i++) {
        uint32_t st = tsens_mmio_rd(tm, 0xa0u + 4u * sensors[i]);
        if (!(st & (1u << 21))) return false;
        int val = (int)(st & 0xfffu);
        if (val & 0x800) val -= 0x1000;
        int mc = val * 100;
        if (mc > maxMc) maxMc = mc;
    }
    *outMc = maxMc;
    return true;
}

static void cpufreq_apply_locked(uint32_t silverRow, uint32_t goldRow) {
    if (gFreqBase[0] && gFreqRows[0]) {
        uint32_t r = silverRow < gFreqRows[0] ? silverRow : gFreqRows[0] - 1u;
        *(volatile uint32_t *)(gFreqBase[0] + 0x920u) = r;
    }
    if (gFreqBase[1] && gFreqRows[1]) {
        uint32_t r = goldRow < gFreqRows[1] ? goldRow : gFreqRows[1] - 1u;
        *(volatile uint32_t *)(gFreqBase[1] + 0x920u) = r;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void perseus_sample_cluster_busy(uint32_t *s, uint32_t *g) __attribute__((weak_import));
static volatile uint32_t gCurS = 0, gCurG = 0;

extern "C" void perseus_adreno_touch_boost(void) __attribute__((weak_import));
extern "C" void perseus_adreno_dcvs_tick(void) __attribute__((weak_import));
static volatile uint64_t gGpuFrameFloorUntilMs = 0, gGpuSubWinStartMs = 0;
static volatile uint32_t gGpuSubWinCount = 0;

extern "C" void perseus_cpu_note_gpu_submit(void) {
  uint64_t nowMs = pmgr_now_ms();
  uint64_t ws = __atomic_load_n(&gGpuSubWinStartMs, __ATOMIC_RELAXED);
  if (ws == 0ULL || nowMs < ws || (nowMs - ws) > 64ULL) {
    __atomic_store_n(&gGpuSubWinStartMs, nowMs, __ATOMIC_RELAXED);
    __atomic_store_n(&gGpuSubWinCount, 1u, __ATOMIC_RELAXED);
  } else if (__atomic_add_fetch(&gGpuSubWinCount, 1u, __ATOMIC_RELAXED) >= 2u) {
    __atomic_store_n(&gGpuFrameFloorUntilMs, nowMs + 300ULL, __ATOMIC_RELEASE);
  }
}

extern "C" void perseus_perf_kick(void) {
  __atomic_store_n(&gLastActiveMs, pmgr_now_ms(), __ATOMIC_RELEASE);
  if (&perseus_adreno_touch_boost) perseus_adreno_touch_boost();
  if (!__atomic_load_n(&gCpuFreqReady, __ATOMIC_ACQUIRE)) return;
  uint32_t cS = __atomic_load_n(&gCurS, __ATOMIC_ACQUIRE), cG = __atomic_load_n(&gCurG, __ATOMIC_ACQUIRE);
  uint32_t cap = __atomic_load_n(&gGoldCapRow, __ATOMIC_ACQUIRE);
  uint32_t wS = cS < gSilverWarmRow ? gSilverWarmRow : cS, wG = cG < cap ? cap : cG;
  if (wG > cap) wG = cap;
  if (wS == cS && wG == cG) return;
  if (__atomic_exchange_n(&gFreqGate, 1u, __ATOMIC_ACQ_REL) == 0u) {
    cpufreq_apply_locked(wS, wG);
    __atomic_store_n(&gCurS, wS, __ATOMIC_RELEASE); __atomic_store_n(&gCurG, wG, __ATOMIC_RELEASE);
    __atomic_store_n(&gFreqGate, 0u, __ATOMIC_RELEASE);
  }
}

static uint32_t map_row(uint32_t pct, uint32_t lo, uint32_t hi) {
  if (hi <= lo || pct >= 70u) return hi;
  uint32_t sc = (pct * 3u + 1u) / 2u;
  if (sc >= 100u) return hi;
  uint32_t r = lo + (sc * (hi - lo) + 50u) / 100u;
  return r > hi ? hi : r;
}

static uint32_t step_row(uint32_t cur, uint32_t want) {
  if (want >= cur) return want;
  uint32_t d = (cur - want + 2u) / 3u;
  return cur - (d ? d : 1u);
}

static void perseus_governor_thread(void *, wait_result_t) {
  int tMc = 0; bool tOk = false;
  uint32_t hot = 0, cool = 0;
  uint64_t bootMs = pmgr_now_ms(), lastThermMs = bootMs, lastDiagMs = bootMs, lastGpuMs = bootMs;
  uint64_t gHoldMs = bootMs, sHoldMs = bootMs, gQuietMs = bootMs;
  uint32_t gQuietRow = (gGoldIdleRow + gGoldUpperRow) / 2u;
  __atomic_store_n(&gCurS, gSilverBoostRow, __ATOMIC_RELEASE);
  __atomic_store_n(&gCurG, __atomic_load_n(&gGoldCapRow, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
  for (;;) {
    uint64_t nowMs = pmgr_now_ms();
    uint64_t la = __atomic_load_n(&gLastActiveMs, __ATOMIC_ACQUIRE);
    bool active = (nowMs - bootMs < 45000ULL) || (nowMs >= la && (nowMs - la) < 1000ULL) ||
                  (nowMs < __atomic_load_n(&gGpuFrameFloorUntilMs, __ATOMIC_ACQUIRE));
    IOSleep(active ? 10 : 20);
    nowMs = pmgr_now_ms();
    la = __atomic_load_n(&gLastActiveMs, __ATOMIC_ACQUIRE);
    uint64_t idleMs = (nowMs >= la) ? (nowMs - la) : 0ULL;
    bool inBoot = (nowMs - bootMs < 45000ULL);
    bool frameAct = (nowMs < __atomic_load_n(&gGpuFrameFloorUntilMs, __ATOMIC_ACQUIRE));
    uint32_t cap = __atomic_load_n(&gGoldCapRow, __ATOMIC_ACQUIRE);
    if ((nowMs - lastThermMs) >= 1000ULL) {
      lastThermMs = nowMs;
      if ((tOk = perseus_read_max_cpu_temp(&tMc))) {
        if (tMc >= 88000) { cool = 0; if (++hot >= 3u) { hot = 0; if (cap > gGoldFloorRow) { cap--; __atomic_store_n(&gGoldCapRow, cap, __ATOMIC_RELEASE); } } }
        else if (tMc <= 80000) { hot = 0; if (++cool >= 4u) { cool = 0; if (cap < gGoldUpperRow) { cap++; __atomic_store_n(&gGoldCapRow, cap, __ATOMIC_RELEASE); } } }
        else { hot = 0; cool = 0; }
      }
    }
    uint32_t sB = 0, gB = 0;
    if (&perseus_sample_cluster_busy) perseus_sample_cluster_busy(&sB, &gB);
    uint32_t wS = inBoot ? gSilverBoostRow : map_row(sB, gSilverIdleRow, gSilverBoostRow);
    uint32_t wG = inBoot ? cap : map_row(gB, gGoldIdleRow, cap);
    if (!inBoot && idleMs < 1000ULL) { if (wS < gSilverWarmRow) wS = gSilverWarmRow; if (wG < cap) wG = cap; }
    if (!inBoot && frameAct) { uint32_t ff = (gGoldFloorRow > cap) ? cap : gGoldFloorRow; if (wG < ff) wG = ff; }
    if (gB >= 10u || idleMs < 1000ULL || frameAct) gQuietMs = nowMs + 192ULL;
    else if (!inBoot && nowMs < gQuietMs) { uint32_t qf = (gQuietRow > cap) ? cap : gQuietRow; if (wG < qf) wG = qf; }
    if (wG > cap) wG = cap;
    uint32_t cS = __atomic_load_n(&gCurS, __ATOMIC_ACQUIRE), cG = __atomic_load_n(&gCurG, __ATOMIC_ACQUIRE);
    uint32_t nS = cS, nG = cG;
    if (wS >= cS) { nS = wS; sHoldMs = nowMs + 64ULL; } else if (nowMs >= sHoldMs) nS = step_row(cS, wS);
    if (wG >= cG) { nG = wG; gHoldMs = nowMs + 64ULL; } else if (nowMs >= gHoldMs) nG = step_row(cG, wG);
    if (nG > cap) nG = cap;
    if ((nS != cS || nG != cG) && __atomic_exchange_n(&gFreqGate, 1u, __ATOMIC_ACQ_REL) == 0u) {
      cpufreq_apply_locked(nS, nG);
      __atomic_store_n(&gCurS, nS, __ATOMIC_RELEASE); __atomic_store_n(&gCurG, nG, __ATOMIC_RELEASE);
      __atomic_store_n(&gBoosted, (nG >= gGoldWarmRow), __ATOMIC_RELEASE);
      __atomic_store_n(&gFreqGate, 0u, __ATOMIC_RELEASE);
    }
    if ((nowMs - lastGpuMs) >= 16ULL) {
      lastGpuMs = nowMs;
      if (&perseus_adreno_dcvs_tick) perseus_adreno_dcvs_tick();
    }
    if ((nowMs - lastDiagMs) >= 250ULL) {
      lastDiagMs = nowMs;
      uint32_t sR = gFreqBase[0] ? *(volatile uint32_t *)(gFreqBase[0] + 0x920u) : 0u;
      uint32_t gR = gFreqBase[1] ? *(volatile uint32_t *)(gFreqBase[1] + 0x920u) : 0u;
      uint32_t sM = (sR < gFreqRows[0]) ? gFreqMhz[0][sR] : 0u, gM = (gR < gFreqRows[1]) ? gFreqMhz[1][gR] : 0u;
      uint32_t cM = (cap < gFreqRows[1]) ? gFreqMhz[1][cap] : 0u, gpuM = (&g_perseus_gpu_mhz) ? g_perseus_gpu_mhz : 0u;
      extern uint64_t max_mem; uint32_t memMb = (uint32_t)(max_mem >> 20);
      if (tOk) snprintf(g_perseus_cpuclk_diag, sizeof(g_perseus_cpuclk_diag), "T=%dC S=%uM(%u%%) G=%u/%uM(%u%%) GPU=%uM RAM=%uM", tMc/1000, sM, sB, gM, cM, gB, gpuM, memMb);
      else snprintf(g_perseus_cpuclk_diag, sizeof(g_perseus_cpuclk_diag), "T=NA S=%uM(%u%%) G=%u/%uM(%u%%) GPU=%uM RAM=%uM", sM, sB, gM, cM, gB, gpuM, memMb);
    }
  }
}
static void perseus_probe_cpufreq(void) {
    static const vm_offset_t kBases[2] = { 0x17d43000ULL, 0x17d45800ULL };
    uint32_t curMhz[2] = {}, maxMhz[2] = {}, state[2] = {}, en[2] = {};
    for (int d = 0; d < 2; d++) {
        vm_offset_t b = ml_io_map(kBases[d], 0x1400);
        gFreqBase[d] = b;
        if (!b) continue;
        en[d] = *(volatile uint32_t *)(b + 0x0);
        state[d] = *(volatile uint32_t *)(b + 0x920);
        uint32_t n = 0;
        for (uint32_t r = 0; r < 40; r++) {
            uint32_t lut = *(volatile uint32_t *)(b + 0x110 + 32 * r);
            if (lut == 0) break;
            gFreqMhz[d][r] = (lut >> 30) ? (uint32_t)((lut & 0xffu) * 192u / 10u) : 300u;
            n = r + 1;
            if (gFreqMhz[d][r] > maxMhz[d]) maxMhz[d] = gFreqMhz[d][r];
        }
        gFreqRows[d] = n;
        if (state[d] < n) curMhz[d] = gFreqMhz[d][state[d]];
    }
    if (gFreqRows[0] > 0 && gFreqRows[1] > 0) {
        gSilverIdleRow = 0;
        while (gSilverIdleRow + 1 < gFreqRows[0] && gFreqMhz[0][gSilverIdleRow] < 576u) gSilverIdleRow++;
        gSilverWarmRow = 0;
        while (gSilverWarmRow + 1 < gFreqRows[0] && gFreqMhz[0][gSilverWarmRow] < 1324u) gSilverWarmRow++;
        gSilverBoostRow = 0;
        while (gSilverBoostRow + 1 < gFreqRows[0] && gFreqMhz[0][gSilverBoostRow] < maxMhz[0]) gSilverBoostRow++;

        gGoldIdleRow = 0;
        gGoldFloorRow = 0;
        while (gGoldFloorRow + 1 < gFreqRows[1] && gFreqMhz[1][gGoldFloorRow] < 1600u) gGoldFloorRow++;
        gGoldWarmRow = gGoldFloorRow;
        while (gGoldWarmRow + 1 < gFreqRows[1] && gFreqMhz[1][gGoldWarmRow] < 1824u) gGoldWarmRow++;
        gGoldUpperRow = 0;
        uint32_t targetMax = maxMhz[1];
        while (gGoldUpperRow + 1 < gFreqRows[1] && gFreqMhz[1][gGoldUpperRow] < targetMax) gGoldUpperRow++;
        if (gGoldFloorRow > gGoldUpperRow) gGoldFloorRow = gGoldUpperRow;
        gGoldCapRow = gGoldUpperRow;
        cpufreq_apply_locked(gSilverBoostRow, gGoldCapRow);
        __atomic_store_n(&gLastActiveMs, pmgr_now_ms(), __ATOMIC_RELEASE);
        __atomic_store_n(&gBoosted, true, __ATOMIC_RELEASE);
        __atomic_store_n(&gCpuFreqReady, true, __ATOMIC_RELEASE);
        {
            uint64_t t0 = mach_absolute_time();
            uint64_t n = 1000000ULL;
            __asm__ volatile("1: subs %0, %0, #1\n b.ne 1b\n" : "+r"(n) :: "cc");
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
            g_perseus_bench_us = (uint32_t)(ns / 1000ULL);
        }
        thread_t gth = nullptr;
        if (kernel_thread_start(perseus_governor_thread, nullptr, &gth) == KERN_SUCCESS) thread_deallocate(gth);
    }
    snprintf(g_perseus_cpuclk_diag, sizeof(g_perseus_cpuclk_diag),
             "S=%u/%uM(r%u,e%u) G=%u/%uM(r%u,e%u)",
             curMhz[0], maxMhz[0], state[0], en[0],
             curMhz[1], maxMhz[1], state[1], en[1]);
    IOLog("PerseusCPUFreq: init %s -> boost S=%uM G=%uM\n", g_perseus_cpuclk_diag,
          gFreqMhz[0][gSilverBoostRow], gFreqMhz[1][gGoldCapRow]);
}

extern "C" void start_perseus_touch(void);
extern "C" void start_perseus_buttons(void);
extern "C" void start_perseus_adreno(void);
extern "C" void sheng_pmgr_run(void) {
    perseus_probe_cpufreq();
    for (unsigned i = 0; i < 340; i++) g_perseus_pmgr_vtable[i] = nullptr;
    g_perseus_pmgr_vtable[312] = (void *)&perseus_pmgr_read_aon;
    g_perseus_pmgr_vtable[313] = (void *)&perseus_pmgr_write_aon;
    g_perseus_pmgr_provider.vtable = g_perseus_pmgr_vtable;

    IOService *platform = IOService::getPlatform();
    if (platform) {
        platform->setProperty("IOPlatformUUID", "A9683613-3704-53F2-95D0-98A8FB574E78");
        platform->setProperty("IOPlatformSerialNumber", "F2LPERSEUS845");
        IOLog("Perseus: published IOPlatformUUID\n");
    }
    OSObject *obj = OSMetaClass::allocClassWithName("ApplePMGRNub");
    if (obj) {
        IOService *nub = OSDynamicCast(IOService, obj);
        if (nub && nub->init()) {
            *(void **)((char *)nub + 0x88) = &g_perseus_pmgr_provider;
            if (platform) nub->attach(platform);
            nub->registerService();
            IOLog("PerseusPMGR: registered ApplePMGRNub (AON slots 312/313)\n");
        }
    }

    perseus_install_power_handlers();
    start_perseus_aes();
    start_perseus_aks();
    start_perseus_ufs(platform);
    start_perseus_gop_display();
    start_perseus_touch();
    start_perseus_buttons();
    start_perseus_adreno();
    thread_t dth = nullptr;
    if (kernel_thread_start(perseus_diag_thread, nullptr, &dth) == KERN_SUCCESS) thread_deallocate(dth);
}
