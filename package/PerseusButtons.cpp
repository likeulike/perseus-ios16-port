// Pure UniXNU SDM845 SPMI v5 button driver for Xiaomi Mi MIX 3 (perseus)
// Hardware facts from perseus boot_dtb_1.dtb:
//   SPMI arbiter v5: core=0x0c440000, obsrvr=0x0e600000, cnfg=0x0c40a000
//   PM8998 PON (PPID 0x008, RT_STS 0x10): bit 0 = kpdpwr (Power), bit 1 = resin (Vol Down)
//   PM8998 GPIO 6 (PPID 0x0c5, RT_STS 0x10): key_vol_up (active low input)
// Read-only PMIC access via SPMI observer channel; publishes Consumer HID report ID 3.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>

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

constexpr uint16_t kNoApid    = 0xffffU;
constexpr uint16_t kPpidPon   = 0x008U;
constexpr uint16_t kPpidGpio5 = 0x0c4U;
constexpr uint16_t kPpidGpio6 = 0x0c5U; // key_vol_up
constexpr uint16_t kPpidGpio7 = 0x0c6U; // key_cam_snapshot

constexpr uint8_t kRegSubtype    = 0x05U;
constexpr uint8_t kRegRtSts      = 0x10U;
constexpr uint8_t kRegModeCtl    = 0x40U;
constexpr uint8_t kRegEnCtl      = 0x46U;

constexpr uint8_t kHidPower   = 0x01U;
constexpr uint8_t kHidVolUp   = 0x02U;
constexpr uint8_t kHidVolDown = 0x04U;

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

static uint16_t find_apid(const volatile uint8_t *core, const volatile uint8_t *cnfg,
                          uint32_t count, uint16_t ppid) {
    uint16_t found = kNoApid;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t map = spmi_rd32(core, 0x900U + 4U * i);
        if (!map || ((map >> 8) & 0xfffU) != ppid) continue;
        uint32_t owner = spmi_rd32(cnfg, 0x700U + 4U * i) & 7U;
        if (found == kNoApid || owner == 0U) found = static_cast<uint16_t>(i);
    }
    return found;
}

static bool spmi_obs_read8(volatile uint8_t *obs, uint16_t apid, uint8_t reg, uint8_t *out, uint32_t *last_sts) {
    if (apid == kNoApid) return false;
    uint32_t off = 0x80U * static_cast<uint32_t>(apid); // EE=0 observer stride
    uint32_t cmd = (1U << 27) | (static_cast<uint32_t>(reg) << 4); // EXT_READL, 1 byte
    spmi_wr32(obs, off + 0x00U, cmd);
    for (unsigned i = 0; i < 1000U; i++) {
        uint32_t st = spmi_rd32(obs, off + 0x08U);
        if (last_sts) *last_sts = st;
        if (st & 1U) {
            if (st & 0x0eU) return false;
            *out = static_cast<uint8_t>(spmi_rd32(obs, off + 0x18U));
            return true;
        }
        IODelay(1);
    }
    return false;
}

static bool check_gpio_input(volatile uint8_t *obs, uint16_t apid, uint8_t *out_rt) {
    if (apid == kNoApid) return false;
    uint8_t subtype = 0, mode = 0, en = 0, rt = 0;
    if (!spmi_obs_read8(obs, apid, kRegSubtype, &subtype, nullptr) ||
        !spmi_obs_read8(obs, apid, kRegModeCtl, &mode, nullptr) ||
        !spmi_obs_read8(obs, apid, kRegEnCtl, &en, nullptr) ||
        !spmi_obs_read8(obs, apid, kRegRtSts, &rt, nullptr)) {
        return false;
    }
    unsigned dir = (subtype >= 0x10U && subtype <= 0x13U) ? (mode & 3U) : ((mode >> 4) & 7U);
    if (!(en & 0x80U) || (dir != 0U && dir != 2U)) return false;
    if (out_rt) *out_rt = rt;
    return true;
}

static void perseus_buttons_thread(void *, wait_result_t) {
    for (int w = 0; w < 2000 && !g_perseus_gop_premod_done; w++) IOSleep(10);

    IOMemoryDescriptor *coreDesc = IOMemoryDescriptor::withPhysicalAddress(kSpmiCorePA, 0x2000, kIODirectionIn);
    IOMemoryDescriptor *cnfgDesc = IOMemoryDescriptor::withPhysicalAddress(kSpmiCnfgPA, 0x2000, kIODirectionIn);
    IOMemoryDescriptor *obsDesc  = IOMemoryDescriptor::withPhysicalAddress(kSpmiObsPA, 0x10000, kIODirectionInOut);

    IOMemoryMap *coreMap = coreDesc ? coreDesc->map(kIOMapInhibitCache) : nullptr;
    IOMemoryMap *cnfgMap = cnfgDesc ? cnfgDesc->map(kIOMapInhibitCache) : nullptr;
    IOMemoryMap *obsMap  = obsDesc  ? obsDesc->map(kIOMapInhibitCache) : nullptr;

    if (!coreMap || !cnfgMap || !obsMap ||
        !coreMap->getVirtualAddress() || !cnfgMap->getVirtualAddress() || !obsMap->getVirtualAddress()) {
        snprintf(g_perseus_keys_diag, sizeof(g_perseus_keys_diag), "map_fail");
        OSSafeReleaseNULL(obsMap); OSSafeReleaseNULL(cnfgMap); OSSafeReleaseNULL(coreMap);
        OSSafeReleaseNULL(obsDesc); OSSafeReleaseNULL(cnfgDesc); OSSafeReleaseNULL(coreDesc);
        thread_terminate(current_thread());
        return;
    }

    const volatile uint8_t *core = reinterpret_cast<const volatile uint8_t *>(coreMap->getVirtualAddress());
    const volatile uint8_t *cnfg = reinterpret_cast<const volatile uint8_t *>(cnfgMap->getVirtualAddress());
    volatile uint8_t *obs        = reinterpret_cast<volatile uint8_t *>(obsMap->getVirtualAddress());

    uint32_t ver = spmi_rd32(core, 0x00U);
    uint32_t count = spmi_rd32(core, 0x04U) & 0x7ffU;
    if (ver < 0x50000000U || ver >= 0x70000000U || count == 0U || count > 512U) {
        snprintf(g_perseus_keys_diag, sizeof(g_perseus_keys_diag), "bad_arb ver=0x%x cnt=%u", ver, count);
        OSSafeReleaseNULL(obsMap); OSSafeReleaseNULL(cnfgMap); OSSafeReleaseNULL(coreMap);
        OSSafeReleaseNULL(obsDesc); OSSafeReleaseNULL(cnfgDesc); OSSafeReleaseNULL(coreDesc);
        thread_terminate(current_thread());
        return;
    }

    uint16_t pon_apid   = find_apid(core, cnfg, count, kPpidPon);
    uint16_t volup_apid = find_apid(core, cnfg, count, kPpidGpio6);
    uint16_t g5_apid    = find_apid(core, cnfg, count, kPpidGpio5);
    uint16_t g7_apid    = find_apid(core, cnfg, count, kPpidGpio7);

    uint8_t rt_g6 = 0, rt_g5 = 0, rt_g7 = 0;
    bool g6_ok = check_gpio_input(obs, volup_apid, &rt_g6);
    if (!g6_ok) volup_apid = kNoApid;
    bool g5_ok = check_gpio_input(obs, g5_apid, &rt_g5);
    bool g7_ok = check_gpio_input(obs, g7_apid, &rt_g7);

    uint8_t last_mask = 0;
    uint32_t events = 0;
    uint32_t last_sts = 0;
    uint32_t combo_ms = 0;
    uint32_t vol_combo_ms = 0;
    uint32_t tick_cnt = 0;
    bool reboot_triggered = false;
    bool synced = false;

    uint8_t init_pon = 0;
    bool pon_ok = spmi_obs_read8(obs, pon_apid, kRegRtSts, &init_pon, &last_sts);
    snprintf(g_perseus_keys_diag, sizeof(g_perseus_keys_diag),
             "ver=0x%x pon=%u(0x%02x:%d) g6=%u(%d) g5=%u(%d) g7=%u(%d)",
             ver, pon_apid, init_pon, pon_ok ? 1 : 0,
             volup_apid, g6_ok ? 1 : 0, g5_apid, g5_ok ? 1 : 0, g7_apid, g7_ok ? 1 : 0);
    IOLog("PERSEUS KEYS: %s\n", g_perseus_keys_diag);

    while (true) {
        uint8_t pon = 0, g6 = 0xffU;
        bool pok = spmi_obs_read8(obs, pon_apid, kRegRtSts, &pon, &last_sts);
        bool uok = (volup_apid != kNoApid) && spmi_obs_read8(obs, volup_apid, kRegRtSts, &g6, &last_sts);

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
                         "pon=0x%02x g6=0x%02x mask=0x%x ev=%u rc=0x%x",
                         pon, g6, mask, events, (unsigned)g_perseus_btn_last_rc);
                if (events <= 16) {
                    IOLog("PERSEUS KEYS: %s\n", g_perseus_keys_diag);
                }
            }
        }
        if ((mask & (kHidPower | kHidVolDown)) == (kHidPower | kHidVolDown)) {
            combo_ms += 20;
        } else {
            combo_ms = 0;
        }
        if ((mask & (kHidVolUp | kHidVolDown)) == (kHidVolUp | kHidVolDown)) {
            vol_combo_ms += 20;
        } else {
            vol_combo_ms = 0;
        }
        if (!reboot_triggered && (combo_ms >= 2000 || vol_combo_ms >= 3000)) {
            reboot_triggered = true;
            if (&perseus_diag_draw_overlay) {
                perseus_diag_draw_overlay("SAFE SYNC REBOOT");
            }
            if (&perseus_safe_sync_reboot) {
                perseus_safe_sync_reboot();
            }
        }
        if (&perseus_hud_tick) {
            perseus_hud_tick(tick_cnt++);
        }
        IOSleep(20);
    }
}

} // namespace

extern "C" void start_perseus_buttons(void) {
    thread_t th = nullptr;
    if (kernel_thread_start(perseus_buttons_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
