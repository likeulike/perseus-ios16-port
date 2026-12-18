// Pure UniXNU SDM845 SPMI v5 shared observer + button driver for Xiaomi Mi MIX 3 (perseus)
// Hardware facts from perseus boot_dtb_1.dtb:
//   SPMI arbiter v5: core=0x0c440000, obsrvr=0x0e600000, cnfg=0x0c40a000, EE=0
//   PM8998 PON (PPID 0x008, RT_STS 0x10): bit 0 = kpdpwr (Power), bit 1 = resin (Vol Down)
//   PM8998 GPIO 6 (PPID 0x0c5, RT_STS 0x10): key_vol_up (active low input)
// Read-only PMIC access via SPMI observer channel; publishes Consumer HID report ID 3.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>
#include "PerseusSpmi.h"

extern "C" {
extern volatile bool g_perseus_gop_premod_done;
extern volatile int32_t g_perseus_btn_last_rc;
extern int perseus_hid_is_ready(void);
extern void perseus_hid_report_buttons(uint8_t mask);
extern void perseus_diag_draw_overlay(const char *reason) __attribute__((weak_import));
extern void perseus_hud_toggle(void) __attribute__((weak_import));
extern void perseus_hud_tick(uint32_t ticks20ms) __attribute__((weak_import));
extern void perseus_safe_sync_reboot(void) __attribute__((weak_import));
extern void perseus_perf_kick(void) __attribute__((weak_import));
char g_perseus_keys_diag[160] = "init";
}

namespace {

constexpr uint64_t kSpmiCorePA = 0x0c440000ULL;
constexpr uint64_t kSpmiObsPA  = 0x0e600000ULL;
constexpr uint64_t kSpmiCnfgPA = 0x0c40a000ULL;

constexpr uint16_t kPpidPon   = 0x008U;
constexpr uint16_t kPpidGpio5 = 0x0c4U;
constexpr uint16_t kPpidGpio6 = 0x0c5U; // key_vol_up
constexpr uint16_t kPpidGpio7 = 0x0c6U; // key_cam_snapshot

constexpr uint8_t kRegSubtype = 0x05U;
constexpr uint8_t kRegRtSts   = 0x10U;
constexpr uint8_t kRegModeCtl = 0x40U;
constexpr uint8_t kRegEnCtl   = 0x46U;

constexpr uint8_t kHidPower   = 0x01U;
constexpr uint8_t kHidVolUp   = 0x02U;
constexpr uint8_t kHidVolDown = 0x04U;

static IOLock *gSpmiLock = nullptr;
static volatile int32_t gSpmiState = 0; // 0=uninit, 1=initing, 2=ready, -1=failed
static IOMemoryDescriptor *gCoreDesc = nullptr;
static IOMemoryDescriptor *gCnfgDesc = nullptr;
static IOMemoryDescriptor *gObsDesc  = nullptr;
static IOMemoryMap *gCoreMap = nullptr;
static IOMemoryMap *gCnfgMap = nullptr;
static IOMemoryMap *gObsMap  = nullptr;
static const volatile uint8_t *gCoreBase = nullptr;
static const volatile uint8_t *gCnfgBase = nullptr;
static volatile uint8_t *gObsBase        = nullptr;
static uint32_t gSpmiVer   = 0;
static uint32_t gSpmiCount = 0;

static inline uint32_t spmi_rd32(const volatile uint8_t *base, uint32_t off) {
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

static inline void spmi_wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb osh" ::: "memory");
}

static bool check_gpio_input(uint16_t apid, uint8_t *out_rt) {
    if (apid == kPerseusSpmiNoApid) return false;
    uint8_t subtype = 0, mode = 0, en = 0, rt = 0;
    if (!perseus_spmi_obs_read8(apid, kRegSubtype, &subtype, nullptr) ||
        !perseus_spmi_obs_read8(apid, kRegModeCtl, &mode, nullptr) ||
        !perseus_spmi_obs_read8(apid, kRegEnCtl, &en, nullptr) ||
        !perseus_spmi_obs_read8(apid, kRegRtSts, &rt, nullptr)) {
        return false;
    }
    unsigned dir = (subtype >= 0x10U && subtype <= 0x13U) ? (mode & 3U) : ((mode >> 4) & 7U);
    if (!(en & 0x80U) || (dir != 0U && dir != 2U)) return false;
    if (out_rt) *out_rt = rt;
    return true;
}

static void perseus_buttons_thread(void *, wait_result_t) {
    for (int w = 0; w < 2000 && !g_perseus_gop_premod_done; w++) IOSleep(10);

    if (!perseus_spmi_init()) {
        snprintf(g_perseus_keys_diag, sizeof(g_perseus_keys_diag),
                 "spmi_fail ver=0x%x cnt=%u", gSpmiVer, gSpmiCount);
        thread_terminate(current_thread());
        return;
    }

    uint16_t pon_apid   = perseus_spmi_find_apid(kPpidPon, nullptr);
    uint16_t volup_apid = perseus_spmi_find_apid(kPpidGpio6, nullptr);
    uint16_t g5_apid    = perseus_spmi_find_apid(kPpidGpio5, nullptr);
    uint16_t g7_apid    = perseus_spmi_find_apid(kPpidGpio7, nullptr);

    uint8_t rt_g6 = 0, rt_g5 = 0, rt_g7 = 0;
    bool g6_ok = check_gpio_input(volup_apid, &rt_g6);
    if (!g6_ok) volup_apid = kPerseusSpmiNoApid;
    bool g5_ok = check_gpio_input(g5_apid, &rt_g5);
    bool g7_ok = check_gpio_input(g7_apid, &rt_g7);

    uint8_t last_mask = 0;
    uint32_t events = 0;
    uint32_t last_sts = 0;
    uint32_t combo_ms = 0;
    uint32_t vol_combo_ms = 0;
    uint32_t tick_cnt = 0;
    bool reboot_triggered = false;
    bool synced = false;

    uint8_t init_pon = 0;
    bool pon_ok = perseus_spmi_obs_read8(pon_apid, kRegRtSts, &init_pon, &last_sts);
    snprintf(g_perseus_keys_diag, sizeof(g_perseus_keys_diag),
             "v=%x pon=%u(%02x:%d) g6=%u(%d)",
             gSpmiVer >> 28, pon_apid, init_pon, pon_ok ? 1 : 0,
             volup_apid, g6_ok ? 1 : 0);
    IOLog("PERSEUS KEYS: %s g5=%u(%d) g7=%u(%d)\n",
          g_perseus_keys_diag, g5_apid, g5_ok ? 1 : 0, g7_apid, g7_ok ? 1 : 0);

    while (true) {
        uint8_t pon = 0, g6 = 0xffU;
        bool pok = perseus_spmi_obs_read8(pon_apid, kRegRtSts, &pon, &last_sts);
        bool uok = (volup_apid != kPerseusSpmiNoApid) && perseus_spmi_obs_read8(volup_apid, kRegRtSts, &g6, &last_sts);

        uint8_t mask = 0;
        if (pok) {
            if (pon & 0x01U) mask |= kHidPower;
            if (pon & 0x02U) mask |= kHidVolDown;
        }
        if (uok && !(g6 & 0x01U)) {
            mask |= kHidVolUp;
        }

        if (perseus_hid_is_ready()) {
            if (!synced || mask != last_mask) {
                last_mask = mask;
                synced = true;
                if (mask != 0 && &perseus_perf_kick) perseus_perf_kick();
                perseus_hid_report_buttons(mask);
                if ((mask & (kHidVolUp | kHidVolDown)) == (kHidVolUp | kHidVolDown)) {
                    if (&perseus_hud_toggle) perseus_hud_toggle();
                    else if (&perseus_diag_draw_overlay) perseus_diag_draw_overlay("KEY VOL+&-");
                }
                events++;
                snprintf(g_perseus_keys_diag, sizeof(g_perseus_keys_diag),
                         "p=%02x g6=%02x m=%x ev=%u",
                         pon, g6, mask, events);
                if (events <= 16) {
                    IOLog("PERSEUS KEYS: %s rc=0x%x\n", g_perseus_keys_diag, (unsigned)g_perseus_btn_last_rc);
                }
            }
        }
        if ((mask & (kHidPower | kHidVolDown)) == (kHidPower | kHidVolDown)) combo_ms += 20;
        else combo_ms = 0;
        if ((mask & (kHidVolUp | kHidVolDown)) == (kHidVolUp | kHidVolDown)) vol_combo_ms += 20;
        else vol_combo_ms = 0;
        if (!reboot_triggered && (combo_ms >= 2000 || vol_combo_ms >= 3000)) {
            reboot_triggered = true;
            if (&perseus_diag_draw_overlay) perseus_diag_draw_overlay("SAFE SYNC REBOOT");
            if (&perseus_safe_sync_reboot) perseus_safe_sync_reboot();
        }
        if (&perseus_hud_tick) perseus_hud_tick(tick_cnt++);
        IOSleep(20);
    }
}

} // namespace

extern "C" bool perseus_spmi_init(void) {
    int32_t st = __atomic_load_n(&gSpmiState, __ATOMIC_ACQUIRE);
    if (st == 2) return true;
    if (st == -1) return false;
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gSpmiState, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < 500; i++) {
            st = __atomic_load_n(&gSpmiState, __ATOMIC_ACQUIRE);
            if (st == 2) return true;
            if (st == -1) return false;
            IOSleep(2);
        }
        return false;
    }

    gSpmiLock = IOLockAlloc();
    gCoreDesc = IOMemoryDescriptor::withPhysicalAddress(kSpmiCorePA, 0x2000, kIODirectionIn);
    gCnfgDesc = IOMemoryDescriptor::withPhysicalAddress(kSpmiCnfgPA, 0x2000, kIODirectionIn);
    gObsDesc  = IOMemoryDescriptor::withPhysicalAddress(kSpmiObsPA, 0x10000, kIODirectionInOut);
    gCoreMap = gCoreDesc ? gCoreDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    gCnfgMap = gCnfgDesc ? gCnfgDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    gObsMap  = gObsDesc  ? gObsDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (!gSpmiLock || !gCoreMap || !gCnfgMap || !gObsMap) {
        __atomic_store_n(&gSpmiState, -1, __ATOMIC_RELEASE);
        return false;
    }

    gCoreBase = reinterpret_cast<const volatile uint8_t *>(gCoreMap->getVirtualAddress());
    gCnfgBase = reinterpret_cast<const volatile uint8_t *>(gCnfgMap->getVirtualAddress());
    gObsBase  = reinterpret_cast<volatile uint8_t *>(gObsMap->getVirtualAddress());
    gSpmiVer   = spmi_rd32(gCoreBase, 0x00U);
    gSpmiCount = spmi_rd32(gCoreBase, 0x04U) & 0x7ffU;
    if (gSpmiVer < 0x50000000U || gSpmiVer >= 0x70000000U || gSpmiCount == 0U || gSpmiCount > 512U) {
        __atomic_store_n(&gSpmiState, -1, __ATOMIC_RELEASE);
        return false;
    }
    __atomic_store_n(&gSpmiState, 2, __ATOMIC_RELEASE);
    return true;
}

extern "C" uint16_t perseus_spmi_find_apid(uint16_t ppid, uint8_t *out_owner) {
    if (!perseus_spmi_init()) return kPerseusSpmiNoApid;
    uint16_t found = kPerseusSpmiNoApid;
    uint8_t found_owner = 0xffU;
    IOLockLock(gSpmiLock);
    for (uint32_t i = 0; i < gSpmiCount; i++) {
        uint32_t map = spmi_rd32(gCoreBase, 0x900U + 4U * i);
        if (!map || ((map >> 8) & 0xfffU) != ppid) continue;
        uint8_t owner = static_cast<uint8_t>(spmi_rd32(gCnfgBase, 0x700U + 4U * i) & 7U);
        if (found == kPerseusSpmiNoApid || owner == 0U) {
            found = static_cast<uint16_t>(i);
            found_owner = owner;
        }
    }
    IOLockUnlock(gSpmiLock);
    if (out_owner) *out_owner = found_owner;
    return found;
}

extern "C" bool perseus_spmi_obs_read8(uint16_t apid, uint8_t reg, uint8_t *out, uint32_t *last_sts) {
    if (apid == kPerseusSpmiNoApid || apid >= 512U || !out) return false;
    if (__atomic_load_n(&gSpmiState, __ATOMIC_ACQUIRE) != 2) return false;
    IOLockLock(gSpmiLock);
    uint32_t off = 0x80U * static_cast<uint32_t>(apid); // EE=0 observer stride
    uint32_t cmd = (1U << 27) | (static_cast<uint32_t>(reg) << 4); // EXT_READL, 1 byte
    spmi_wr32(gObsBase, off + 0x00U, cmd);
    bool ok = false;
    for (unsigned i = 0; i < 1000U; i++) {
        uint32_t st = spmi_rd32(gObsBase, off + 0x08U);
        if (last_sts) *last_sts = st;
        if (st & 1U) {
            if (!(st & 0x0eU)) {
                *out = static_cast<uint8_t>(spmi_rd32(gObsBase, off + 0x18U));
                ok = true;
            }
            break;
        }
        IODelay(1);
    }
    IOLockUnlock(gSpmiLock);
    return ok;
}

extern "C" uint32_t perseus_spmi_version(void) { return gSpmiVer; }
extern "C" uint32_t perseus_spmi_apid_count(void) { return gSpmiCount; }

extern "C" void start_perseus_buttons(void) {
    thread_t th = nullptr;
    if (kernel_thread_start(perseus_buttons_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
