// Pure UniXNU board bridge for drivers/GopFramebuffer (NativeLegacyDisplay + NativeGOPPresenter)
// on Xiaomi Mi MIX 3 (perseus, SDM845) with Apple official iOS 16.7.16 (20H392) IOMobileGraphicsFamily + IOSurface
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <sys/proc.h>

extern "C" void perseus_inspect_proc_threads(int32_t pid, char *summary, size_t sumCap,
                                             char linesOut[][96], int maxLines);
extern "C" void perseus_sample_top_procs(char *out, size_t cap);
extern "C" int32_t perseus_find_proc_by_name(const char *name);

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
int g_perseus_iogpu_kr = -1;
void *g_perseus_accel_ptr = nullptr;
volatile bool g_perseus_gop_premod_done = false;
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern void native_offline_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeOfflineAccelerator.cpp");
extern IOService *native_offline_accelerator_allocate(void);

extern "C" {
extern volatile uint64_t native_gop_gpu_offers, native_gop_gpu_completions, native_gop_gpu_failures, native_gop_gpu_abandoned;
extern volatile uint64_t native_gop_wait_stats[7];
extern volatile uint32_t native_legacy_swapstat[16];
extern volatile uint32_t native_legacy_formats[10];
extern volatile uint64_t native_legacy_swap_timeouts;
extern char g_perseus_gpu_last_sub[64];
extern int32_t g_perseus_bb_pid, g_perseus_sb_pid, g_perseus_ap_pid;
extern uint32_t g_perseus_bb_sub_cnt, g_perseus_sb_sub_cnt;
extern uint64_t g_perseus_bb_sub_ms, g_perseus_bb_wf_ms, g_perseus_sb_sub_ms;
extern int32_t g_perseus_bb_wf_rc;
extern uint32_t g_perseus_ap_wait_cnt, g_perseus_ap_cmp_cnt;
extern uint64_t g_perseus_ap_wait_ms, g_perseus_ap_cmp_ms;
extern uint32_t g_perseus_ap_last_m, g_perseus_bb_close_cnt, g_perseus_ho_close_cnt;
extern volatile uint32_t g_perseus_ufs_rd_cnt, g_perseus_ufs_wr_cnt, g_perseus_ufs_sy_cnt, g_perseus_ufs_max_ms;
extern "C" uint32_t g_perseus_hfs_attrs_pre, g_perseus_hfs_attrs_post;
extern "C" volatile int g_perseus_ls_drop_status __attribute__((weak_import));
extern volatile uint64_t g_perseus_ufs_rd_us, g_perseus_ufs_wr_us, g_perseus_ufs_sy_us;
extern volatile uint32_t g_perseus_map_cnt, g_perseus_map_max_ms, g_perseus_wf_cnt, g_perseus_wf_max_ms, g_perseus_bench_us;
extern volatile uint64_t g_perseus_map_us, g_perseus_wf_us;
extern volatile uint32_t g_perseus_scan_cnt, g_perseus_scan_max_ms;
extern volatile uint64_t g_perseus_scan_us;
extern volatile uint32_t g_perseus_gpu_perf_ok, g_perseus_gpu_dcvs_ok, g_perseus_gpu_dcvs_ret;
extern volatile uint32_t g_perseus_gpu_ddr_ok, g_perseus_gpu_irq_cnt;
extern int32_t g_perseus_ap_last_rc;
extern char g_perseus_touch_diag[160];
extern char g_perseus_keys_diag[160];
extern char g_perseus_batt_diag[96] __attribute__((weak_import));
extern char g_perseus_gpu_diag[160];
extern char g_perseus_gpu_diag2[160];
extern char g_perseus_gpu_text[160];
extern char g_perseus_gpu_prob[160];
extern volatile uint32_t g_perseus_gpu_prob_cnt;
extern char g_perseus_cpuclk_diag[96];
extern char g_perseus_exit_diag[96] __attribute__((weak_import));
extern "C" char g_perseus_abrt_diag[96] __attribute__((weak_import));
extern "C" char g_perseus_abrt_diag2[96] __attribute__((weak_import));
extern "C" volatile int native_gpu_addon3_stage __attribute__((weak_import));
extern "C" volatile int native_gpu_addon3_status __attribute__((weak_import));
extern "C" volatile int native_gpu_addon_files __attribute__((weak_import));
extern "C" volatile int native_gpu_addon_failed __attribute__((weak_import));
void perseus_adreno_debug_snapshot(uint64_t *seqOut, uint32_t *doneOut, uint32_t *rptrOut, uint32_t *wptrOut,
                                   uint32_t *rbbmOut, uint32_t *smmuOut, uint32_t *cpFaultOut) __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_requested, armcpu_smp_running, armcpu_cpu_init_completed;
extern volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8];
unsigned armcpu_stats_row(unsigned index, char *row, unsigned size);
}

// 5-column x 7-row ASCII font (0x20..0x5F; lowercase mapped to uppercase)
static const uint8_t kFont5x7[64][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5f,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7f,0x14,0x7f,0x14}, //  !"#
    {0x24,0x2a,0x7f,0x2a,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, // $%&'
    {0x00,0x1c,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1c,0x00}, {0x14,0x08,0x3e,0x08,0x14}, {0x08,0x08,0x3e,0x08,0x08}, // ()*+
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02}, // ,-./
    {0x3e,0x51,0x49,0x45,0x3e}, {0x00,0x42,0x7f,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4b,0x31}, // 0123
    {0x18,0x14,0x12,0x7f,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3c,0x4a,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03}, // 4567
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1e}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00}, // 89:;
    {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06}, // <=>?
    {0x32,0x49,0x79,0x41,0x3e}, {0x7e,0x11,0x11,0x11,0x7e}, {0x7f,0x49,0x49,0x49,0x36}, {0x3e,0x41,0x41,0x41,0x22}, // @ABC
    {0x7f,0x41,0x41,0x22,0x1c}, {0x7f,0x49,0x49,0x49,0x41}, {0x7f,0x09,0x09,0x09,0x01}, {0x3e,0x41,0x49,0x49,0x7a}, // DEFG
    {0x7f,0x08,0x08,0x08,0x7f}, {0x00,0x41,0x7f,0x41,0x00}, {0x20,0x40,0x41,0x3f,0x01}, {0x7f,0x08,0x14,0x22,0x41}, // HIJK
    {0x7f,0x40,0x40,0x40,0x40}, {0x7f,0x02,0x0c,0x02,0x7f}, {0x7f,0x04,0x08,0x10,0x7f}, {0x3e,0x41,0x41,0x41,0x3e}, // LMNO
    {0x7f,0x09,0x09,0x09,0x06}, {0x3e,0x41,0x51,0x21,0x5e}, {0x7f,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31}, // PQRS
    {0x01,0x01,0x7f,0x01,0x01}, {0x3f,0x40,0x40,0x40,0x3f}, {0x1f,0x20,0x40,0x20,0x1f}, {0x3f,0x40,0x38,0x40,0x3f}, // TUVW
    {0x63,0x14,0x08,0x14,0x63}, {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7f,0x41,0x41,0x00}, // XYZ[
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7f,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40}, // \]^_
};

static IOMemoryMap *gOverlayMap = nullptr;
static volatile uint32_t *gOverlayFb = nullptr;
static uint32_t gOverlayW = 0, gOverlayH = 0, gOverlayStrideW = 0;
static volatile uint32_t g_gop_rej_cnt = 0;
static volatile uint32_t g_gop_rej_reason = 0;

static void hudDrawStrTo(volatile uint32_t *fb, uint32_t x0, uint32_t y0, const char *s, uint32_t fg) {
    if (!fb || !s) return;
    for (uint32_t ci = 0; s[ci] && x0 + (ci + 1) * 12 <= gOverlayW; ci++) {
        char ch = s[ci];
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (ch == '{') ch = '(';
        else if (ch == '}') ch = ')';
        else if (ch == '|') ch = '/';
        if (ch < 0x20 || ch > 0x5f) ch = '?';
        const uint8_t *g = kFont5x7[ch - 0x20];
        for (uint32_t col = 0; col < 5; col++) {
            uint8_t bits = g[col];
            for (uint32_t row = 0; row < 7; row++) {
                uint32_t c = (bits & (1u << row)) ? fg : 0xff10141cu;
                uint32_t px = x0 + ci * 12 + col * 2;
                uint32_t py = y0 + row * 2;
                if (px + 1 < gOverlayW && py + 1 < gOverlayH) {
                    volatile uint32_t *p0 = &fb[py * gOverlayStrideW + px];
                    volatile uint32_t *p1 = &fb[(py + 1) * gOverlayStrideW + px];
                    p0[0] = c; p0[1] = c;
                    p1[0] = c; p1[1] = c;
                }
            }
        }
    }
}

static void hudDrawStr(uint32_t x0, uint32_t y0, const char *s, uint32_t fg) {
    hudDrawStrTo(gOverlayFb, x0, y0, s, fg);
}

static uint64_t gOverlayValMs = 0;
static volatile bool gHudPinned = false;
static char gHudLines[24][96] = {};
static char gDpuDiag[96] = "unprobed";
static volatile uint32_t gDpuMapTried = 0;
static uint64_t gFpsLastMs = 0, gFpsLastCmp = 0;
static uint32_t gMeasuredFps = 0;

static constexpr uint64_t kFb0Phys        = 0x9D400000ULL;
static constexpr uint64_t kFbMapMaxBytes = 0x01800000ULL;
static volatile uint64_t gFbStrideBytes = 0x00A00000ULL, gFbDblBytes = 0x01400000ULL;
static volatile bool gQseed3Active = false;
static constexpr uint32_t kDpuFlushMask   = 1u; // VIG0 only (mainline)

static volatile uint32_t *gMdpBase = nullptr;
static IOMemoryMap *gMdpMap = nullptr;
static volatile bool gDpuDblBufReady = false;
static volatile uint32_t gDpuFlipCnt = 0;
static volatile uint32_t gDpuLatchTo = 0;
static volatile uint32_t gDpuLastLatchUs = 0;
static volatile uint32_t gActiveFbIdx = 0;
static volatile uint32_t *gOverlayFb1 = nullptr;

static inline uint32_t dpuRd(uint32_t off) {
    uint32_t v = gMdpBase[off / 4u];
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

static inline void dpuWr(uint32_t off, uint32_t val) {
    gMdpBase[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool dpuEnsureMapped() {
    if (gMdpBase) return true;
    if (__atomic_exchange_n(&gDpuMapTried, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return gMdpBase != nullptr;
    }
    // Exact SDM845 mdp_phys = 0x0ae00000 (boot_dtb_1.dtb: sde=0x1000, ctl0=0x2000,
    // vig0=0x5000, intf1(DSI0)=0x6b800, pp0=0x71000 are ALL relative to 0x0ae00000!).
    IODeviceMemory *mem = IODeviceMemory::withRange(0x0ae00000ULL, 0x82000u);
    gMdpMap = mem ? mem->map(kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!gMdpMap || !gMdpMap->getVirtualAddress()) {
        strlcpy(gDpuDiag, "map-fail", sizeof(gDpuDiag));
        return false;
    }
    gMdpBase = reinterpret_cast<volatile uint32_t *>(gMdpMap->getVirtualAddress());
    return true;
}

static bool qseed3Wanted(void) {
    unsigned q3 = 1u, lw = 0, lh = 0;
    PE_parse_boot_argn("dpu-qseed3", &q3, sizeof(q3));
    PE_parse_boot_argn("offline-legacy-logical-w", &lw, sizeof(lw));
    PE_parse_boot_argn("offline-legacy-logical-h", &lh, sizeof(lh));
    return q3 != 0u && lw == 1125u && lh == 2436u;
}
extern "C" uint64_t perseus_dpu_dblbuf_size(uint64_t basePhys, uint64_t singleBytes) {
    unsigned dblEn = 1u; PE_parse_boot_argn("dpu-dblbuf", &dblEn, sizeof(dblEn));
    if (dblEn == 0u || basePhys != kFb0Phys || singleBytes > 0x00C00000ULL) return 0;
    if (!gDpuDblBufReady) {
        if (!dpuEnsureMapped()) return 0;
        uint32_t pA = dpuRd(0x5014u), cT = dpuRd(0x2014u), pAr = dpuRd(0x71030u);
        if ((pA != (uint32_t)kFb0Phys && pA != (uint32_t)(kFb0Phys + 0xA00000ULL) &&
             pA != (uint32_t)(kFb0Phys + 0xC00000ULL)) || cT != 0x20020u || (pAr & 0x80000000u) == 0u) return 0;
        if (qseed3Wanted() && dpuRd(0x5a00u) == 0x1003u) { gFbStrideBytes = 0xC00000ULL; gFbDblBytes = 0x1800000ULL; }
        gDpuDblBufReady = true;
    }
    return gFbDblBytes;
}
extern "C" bool perseus_dpu_qseed3_mode(uint64_t basePhys, uint64_t *w, uint64_t *h, uint64_t *st, uint64_t *by) {
    if (!perseus_dpu_dblbuf_size(basePhys, 0xAB4800ULL)) return false;
    if (!qseed3Wanted() || !gMdpBase || dpuRd(0x5a00u) != 0x1003u) return false;
    if (!gQseed3Active) {
        constexpr uint32_t kS = (2436u << 16) | 1125u, kD = (2340u << 16) | 1080u;
        dpuWr(0x5000u, kS); dpuWr(0x5008u, 0u); dpuWr(0x500cu, kD); dpuWr(0x5010u, 0u); dpuWr(0x5024u, 4608u);
        dpuWr(0x5100u, 0u); dpuWr(0x5104u, 0u); dpuWr(0x5108u, kS);
        dpuWr(0x5110u, 0u); dpuWr(0x5114u, 0u); dpuWr(0x5118u, kS);
        dpuWr(0x5120u, 0u); dpuWr(0x5124u, 0u); dpuWr(0x5128u, kS);
        dpuWr(0x5a10u, 0x00215555u); dpuWr(0x5a14u, 0x00215015u);
        dpuWr(0x5a18u, 0x00215555u); dpuWr(0x5a1cu, 0x00215015u);
        dpuWr(0x5a20u, 0x03040304u); dpuWr(0x5a40u, kS); dpuWr(0x5a44u, kS); dpuWr(0x5a48u, kD);
        dpuWr(0x5a90u, 0u); dpuWr(0x5a94u, 0u); dpuWr(0x5a98u, 0u); dpuWr(0x5a9cu, 0u);
        dpuWr(0x5a04u, 0xa0034401u); dpuWr(0x5014u, (uint32_t)kFb0Phys); dpuWr(0x2018u, kDpuFlushMask);
        gFbStrideBytes = 0xC00000ULL; gFbDblBytes = 0x1800000ULL; gQseed3Active = true;
        if (gOverlayMap && gOverlayMap->getVirtualAddress()) {
            gOverlayW = 1125u; gOverlayH = 2436u; gOverlayStrideW = 1152u;
            gOverlayFb1 = reinterpret_cast<volatile uint32_t *>((uintptr_t)gOverlayMap->getVirtualAddress() + gFbStrideBytes);
        }
    }
    if (w) *w = 1125ULL; if (h) *h = 2436ULL; if (st) *st = 4608ULL; if (by) *by = gFbDblBytes;
    return true;
}
extern "C" void perseus_perf_kick(void) __attribute__((weak_import));
static volatile uint32_t gDpuFlipPending = 0;

extern "C" void perseus_dpu_wait_latch(void) {
    if (!gDpuDblBufReady || !gMdpBase) return;
    if (__atomic_exchange_n(&gDpuFlipPending, 0u, __ATOMIC_ACQ_REL) == 0u) return;
    uint64_t t0 = mach_absolute_time();
    bool latched = false;
    for (uint32_t i = 0; i < 5u; ++i) {
        if ((dpuRd(0x2018u) & kDpuFlushMask) == 0u) { latched = true; break; }
        delay(100);
    }
    for (uint32_t i = 0; !latched && i < 25u; ++i) {
        if ((dpuRd(0x2018u) & kDpuFlushMask) == 0u) { latched = true; break; }
        IOSleep(1);
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    gDpuLastLatchUs = (uint32_t)(ns / 1000ULL);
    if (!latched) {
        __atomic_add_fetch(&gDpuLatchTo, 1u, __ATOMIC_RELAXED);
        if (gDpuFlipCnt <= 1u) {
            dpuWr(0x5014u, (uint32_t)kFb0Phys);
            dpuWr(0x2018u, kDpuFlushMask);
            gDpuDblBufReady = false;
        }
    }
}

static void hudBlitTarget(volatile uint32_t *fb);

extern "C" void perseus_dpu_flip(uint32_t fbIdx) {
    if (!gDpuDblBufReady || !gMdpBase || fbIdx > 1u) return;
    perseus_dpu_wait_latch();
    if (!gDpuDblBufReady) return;
    if (gHudPinned && gOverlayFb) {
        volatile uint32_t *dst = (fbIdx == 1u && gOverlayFb1) ? gOverlayFb1 : gOverlayFb;
        hudBlitTarget(dst);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    uint32_t targetPhys = (uint32_t)(kFb0Phys + (uint64_t)fbIdx * gFbStrideBytes);
    dpuWr(0x5014u, targetPhys);
    dpuWr(0x2018u, kDpuFlushMask);
    __atomic_store_n(&gDpuFlipPending, 1u, __ATOMIC_RELEASE);
    gActiveFbIdx = fbIdx;
    __atomic_add_fetch(&gDpuFlipCnt, 1u, __ATOMIC_RELAXED);
}

static void hudProbeDpuOnce() {
    if (!dpuEnsureMapped()) return;
    uint32_t ver   = dpuRd(0x1000u); // MDP_HW_VERSION
    uint32_t pSrc  = dpuRd(0x5000u); // VIG0_SRC_SIZE
    uint32_t pAddr = dpuRd(0x5014u); // VIG0_SRC0_ADDR
    uint32_t c0Top = dpuRd(0x2014u); // CTL0_TOP
    uint32_t c0Flu = dpuRd(0x2018u); // CTL0_FLUSH
    uint32_t ppTe  = dpuRd(0x71000u); // PP0_TEAR_CHECK_EN
    uint32_t ppAr  = dpuRd(0x71030u); // PP0_AUTOREFRESH_CONFIG
    snprintf(gDpuDiag, sizeof(gDpuDiag),
             "V=%X A=%X %ux%u Q3=%u C=%X F=%X TE=%u FLP=%u/%u L=%uU",
             ver >> 16, pAddr, pSrc & 0xffffu, pSrc >> 16,
             (unsigned)gQseed3Active, c0Top, c0Flu, ppTe,
             gDpuFlipCnt, gDpuLatchTo, gDpuLastLatchUs);
}

static constexpr int kHudNumLines = 24;

static uint64_t gopNowMs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static bool hudEnsureFb(void) {
    if (gOverlayFb) return true;
    PE_Video v = {};
    if (PE_current_console(&v) || !v.v_baseAddr || !v.v_width || !v.v_height) return false;
    uint64_t singleBytes = v.v_rowBytes * v.v_height;
    bool mapDbl = (v.v_baseAddr == kFb0Phys && singleBytes <= 0x00C00000ULL);
    uint64_t mapBytes = mapDbl ? kFbMapMaxBytes : singleBytes;
    IODeviceMemory *m = IODeviceMemory::withRange(v.v_baseAddr, mapBytes);
    IOMemoryMap *mp = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (m) m->release();
    if (!mp || !mp->getVirtualAddress()) { OSSafeReleaseNULL(mp); return false; }
    gOverlayMap = mp;
    gOverlayW = gQseed3Active ? 1125u : (uint32_t)v.v_width;
    gOverlayH = gQseed3Active ? 2436u : (uint32_t)v.v_height;
    gOverlayStrideW = gQseed3Active ? 1152u : (uint32_t)(v.v_rowBytes / 4);
    uintptr_t baseVa = (uintptr_t)mp->getVirtualAddress();
    gOverlayFb1 = mapDbl ? reinterpret_cast<volatile uint32_t *>(baseVa + gFbStrideBytes) : nullptr;
    __asm__ volatile("dmb ishst" ::: "memory");
    gOverlayFb = reinterpret_cast<volatile uint32_t *>(baseVa);
    return true;
}

static uint32_t *gFadeSnap = nullptr;
static size_t gFadeSnapBytes = 0;

extern "C" void perseus_dpu_fade_out(void) {
    if (!gDpuDblBufReady || !gMdpBase || !hudEnsureFb() || !gOverlayFb || !gOverlayFb1) return;
    uint32_t w = gOverlayW, h = gOverlayH, sw = gOverlayStrideW;
    if (!w || !h || sw < w) return;
    size_t rowBytes = (size_t)w * 4u;
    size_t totalBytes = rowBytes * (size_t)h;
    if (totalBytes > gFbStrideBytes) return;
    if (!gFadeSnap || gFadeSnapBytes < totalBytes) {
        uint32_t *buf = reinterpret_cast<uint32_t *>(IOMalloc(totalBytes));
        if (!buf) return;
        gFadeSnap = buf;
        gFadeSnapBytes = totalBytes;
    }
    perseus_dpu_wait_latch();
    uint32_t curIdx = gActiveFbIdx & 1u;
    const volatile uint32_t *srcFb = (curIdx == 1u) ? gOverlayFb1 : gOverlayFb;
    for (uint32_t y = 0; y < h; ++y) {
        memcpy(gFadeSnap + (size_t)y * w, const_cast<const uint32_t *>(srcFb + (size_t)y * sw), rowBytes);
    }
    static constexpr uint32_t kCurve[7] = { 200u, 150u, 105u, 68u, 38u, 18u, 6u };
    for (uint32_t step = 0; step < 7u; ++step) {
        uint32_t mul = kCurve[step];
        uint32_t dstIdx = 1u - (gActiveFbIdx & 1u);
        volatile uint32_t *dstFb = (dstIdx == 1u) ? gOverlayFb1 : gOverlayFb;
        const uint32_t *snap = gFadeSnap;
        for (uint32_t y = 0; y < h; ++y) {
            volatile uint32_t *drow = dstFb + (size_t)y * sw;
            const uint32_t *srow = snap + (size_t)y * w;
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t px = srow[x];
                uint32_t rb = ((px & 0x00ff00ffu) * mul) >> 8;
                uint32_t g  = (((px >> 8) & 0x000000ffu) * mul) & 0x0000ff00u;
                drow[x] = 0xff000000u | (rb & 0x00ff00ffu) | g;
            }
        }
        __asm__ volatile("dmb ishst" ::: "memory");
        perseus_dpu_flip(dstIdx);
        IOSleep(14);
    }
    perseus_dpu_wait_latch();
}

extern "C" void perseus_dpu_blank_now(void) {
    if (!hudEnsureFb() || !gOverlayFb) return;
    uint32_t w = gOverlayW, h = gOverlayH, sw = gOverlayStrideW;
    volatile uint32_t *fbs[2] = { gOverlayFb, gDpuDblBufReady ? gOverlayFb1 : nullptr };
    for (int i = 0; i < 2; ++i) {
        if (!fbs[i]) continue;
        for (uint32_t y = 0; y < h; ++y) {
            volatile uint32_t *row = fbs[i] + (size_t)y * sw;
            for (uint32_t x = 0; x < w; ++x) row[x] = 0xff000000u;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (gDpuDblBufReady && gMdpBase) perseus_dpu_flip(0u);
}

static void hudBlitTarget(volatile uint32_t *fb) {
    if (!fb) return;
    for (uint32_t y = 122; y < 646 && y < gOverlayH; y++) {
        volatile uint64_t *row64 = reinterpret_cast<volatile uint64_t *>(&fb[y * gOverlayStrideW]);
        for (uint32_t x = 0; x + 2 <= gOverlayW; x += 2) row64[x / 2] = 0xff10141cff10141cULL;
    }
    for (int i = 0; i < kHudNumLines; i++) {
        uint32_t col = (i == 0 || i == 7 || i == 8 || i == 15 || i == 16) ? 0xffffff00u : 0xffffffffu;
        hudDrawStrTo(fb, 16, 130 + i * 21, gHudLines[i], col);
    }
}

static void hudBlitCached(void) {
    if (!hudEnsureFb()) return;
    hudBlitTarget(gOverlayFb);
    if (gOverlayFb1 && gDpuFlipCnt > 0) hudBlitTarget(gOverlayFb1);
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void perseus_reboot_banner(int lineIdx, const char *msg) {
    if (!msg || lineIdx < 0 || lineIdx >= 6 || !hudEnsureFb()) return;
    uint32_t y0 = 130u + (uint32_t)lineIdx * 21u;
    volatile uint32_t *targets[2] = { gOverlayFb, (gOverlayFb1 && gDpuFlipCnt > 0) ? gOverlayFb1 : nullptr };
    for (int t = 0; t < 2; t++) {
        volatile uint32_t *fb = targets[t];
        if (!fb) continue;
        for (uint32_t y = y0; y < y0 + 20u && y < gOverlayH; y++) {
            volatile uint64_t *row64 = reinterpret_cast<volatile uint64_t *>(&fb[y * gOverlayStrideW]);
            for (uint32_t x = 0; x + 2 <= gOverlayW; x += 2) row64[x / 2] = 0xff10141cff10141cULL;
        }
        hudDrawStrTo(fb, 16, y0, msg, lineIdx == 0 ? 0xffffff00u : 0xff80ff80u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void perseus_diag_draw_overlay(const char *reason) {
    if (!hudEnsureFb()) return;
    if (reason && strncmp(reason, "SAFE", 4) == 0) {
        gHudPinned = false;
        for (uint32_t y = 122; y < 268 && y < gOverlayH; y++) {
            volatile uint64_t *row64 = reinterpret_cast<volatile uint64_t *>(&gOverlayFb[y * gOverlayStrideW]);
            for (uint32_t x = 0; x + 2 <= gOverlayW; x += 2) row64[x / 2] = 0xff10141cff10141cULL;
        }
        hudDrawStr(16, 130, "PERSEUS: SAFE SYNC REBOOTING...", 0xffffff00u);
        __asm__ volatile("dsb sy" ::: "memory");
        return;
    }
    uint64_t seq = 0; uint32_t done = 0, rptr = 0, wptr = 0, rbbm = 0, smmu = 0, cpf = 0;
    if (&perseus_adreno_debug_snapshot) {
        perseus_adreno_debug_snapshot(&seq, &done, &rptr, &wptr, &rbbm, &smmu, &cpf);
    }
    uint64_t nowMs = gopNowMs();
    char bbSum[40] = {}, sbSum[40] = {}, apSum[40] = {};
    char bbTh[2][96] = {}, sbTh[3][96] = {}, apTh[2][96] = {};
    perseus_inspect_proc_threads(g_perseus_bb_pid, bbSum, sizeof(bbSum), bbTh, 2);
    perseus_inspect_proc_threads(g_perseus_sb_pid, sbSum, sizeof(sbSum), sbTh, 3);
    int32_t apPid = perseus_find_proc_by_name("Preferences");
    if (apPid <= 0) apPid = g_perseus_ap_pid;
    perseus_inspect_proc_threads(apPid, apSum, sizeof(apSum), apTh, 2);

    char cpuRow[160] = {};
    armcpu_stats_row(0, cpuRow, sizeof(cpuRow));

    snprintf(gHudLines[0], 96, "PERSEUS HUD [%s]", reason ? reason : "?");
    hudProbeDpuOnce();
    if (gFpsLastMs && nowMs > gFpsLastMs) {
        uint64_t dt = nowMs - gFpsLastMs;
        uint64_t dc = native_gop_gpu_completions - gFpsLastCmp;
        gMeasuredFps = (uint32_t)((dc * 1000ULL + dt / 2ULL) / dt);
    }
    gFpsLastMs = nowMs;
    gFpsLastCmp = native_gop_gpu_completions;
    snprintf(gHudLines[1], 96, "GOP OFF=%llu CMP=%llu FPS=%u FAIL=%llu ABD=%llu W=%llu/%llu",
             (unsigned long long)native_gop_gpu_offers, (unsigned long long)native_gop_gpu_completions,
             gMeasuredFps, (unsigned long long)native_gop_gpu_failures, (unsigned long long)native_gop_gpu_abandoned,
             (unsigned long long)native_gop_wait_stats[0], (unsigned long long)native_gop_wait_stats[1]);
    snprintf(gHudLines[2], 96, "STAT VAL=%u(%llums) K=%u T=%u N=%u B=%u R=%u TO=%llu",
             native_legacy_swapstat[0], (unsigned long long)(gOverlayValMs ? nowMs - gOverlayValMs : 0),
             native_legacy_swapstat[1], native_legacy_swapstat[2], native_legacy_swapstat[4],
             native_legacy_swapstat[8], native_legacy_swapstat[11], (unsigned long long)native_legacy_swap_timeouts);
    snprintf(gHudLines[3], 96, "GPU SEQ=%llu/%u R=%u/%u RB=%X SM=%X P=%u D=%u/%X B=%u I=%u",
             (unsigned long long)seq, done, rptr, wptr, rbbm, smmu,
             g_perseus_gpu_perf_ok, g_perseus_gpu_dcvs_ok, g_perseus_gpu_dcvs_ret,
             g_perseus_gpu_ddr_ok, g_perseus_gpu_irq_cnt);
    snprintf(gHudLines[4], 96, "SUB: %.82s", g_perseus_gpu_last_sub);
    snprintf(gHudLines[5], 96, "EX: %.48s | E:%.30s", (&g_perseus_exit_diag ? g_perseus_exit_diag : "na"), g_perseus_gpu_diag2);
    snprintf(gHudLines[6], 96, "%s: %.82s", g_perseus_gpu_prob[0] ? "PROB" : "TXT1", g_perseus_gpu_prob[0] ? g_perseus_gpu_prob : g_perseus_gpu_text);
    snprintf(gHudLines[7], 96, "BB: %s sub=%u(%llums) wf=%llums(0x%x)",
             bbSum, g_perseus_bb_sub_cnt,
             (unsigned long long)(g_perseus_bb_sub_ms ? nowMs - g_perseus_bb_sub_ms : 0),
             (unsigned long long)(g_perseus_bb_wf_ms ? nowMs - g_perseus_bb_wf_ms : 0),
             (unsigned)g_perseus_bb_wf_rc);
    snprintf(gHudLines[8], 96, "SB: %s sub=%u(%llums) | AP: %s",
             sbSum, g_perseus_sb_sub_cnt,
             (unsigned long long)(g_perseus_sb_sub_ms ? nowMs - g_perseus_sb_sub_ms : 0), apSum);
    snprintf(gHudLines[9], 96, "HO: W=%u(%llums) C=%u(%llums) m=%u rc=0x%x cls=%u/%u",
             g_perseus_ap_wait_cnt, (unsigned long long)(g_perseus_ap_wait_ms ? nowMs - g_perseus_ap_wait_ms : 0),
             g_perseus_ap_cmp_cnt, (unsigned long long)(g_perseus_ap_cmp_ms ? nowMs - g_perseus_ap_cmp_ms : 0),
             g_perseus_ap_last_m, (unsigned)g_perseus_ap_last_rc,
             g_perseus_bb_close_cnt, g_perseus_ho_close_cnt);
    snprintf(gHudLines[10], 96, "BB %.85s", bbTh[0]);
    snprintf(gHudLines[11], 96, "BB %.85s", bbTh[1]);
    snprintf(gHudLines[12], 96, "SB %.85s", sbTh[0]);
    if (&g_perseus_abrt_diag && g_perseus_abrt_diag[0]) snprintf(gHudLines[13], 96, "%.88s", g_perseus_abrt_diag);
    else snprintf(gHudLines[13], 96, "%s %.85s", apTh[0][0] ? "AP" : "SB", apTh[0][0] ? apTh[0] : sbTh[1]);
    if (&g_perseus_abrt_diag2 && g_perseus_abrt_diag2[0]) snprintf(gHudLines[14], 96, "%.88s", g_perseus_abrt_diag2);
    else snprintf(gHudLines[14], 96, "%s %.85s", apTh[1][0] ? "AP" : "SB", apTh[1][0] ? apTh[1] : sbTh[2]);
    snprintf(gHudLines[15], 96, "CLK %.84s", g_perseus_cpuclk_diag);
    snprintf(gHudLines[16], 96, "CPU SMP=%u/%u %.72s",
             (unsigned)armcpu_smp_running, (unsigned)armcpu_smp_requested,
             cpuRow[0] ? cpuRow : "none");
    snprintf(gHudLines[17], 96, "TMR 0=%u 1=%u 2=%u 3=%u 4=%u 5=%u 6=%u 7=%u",
             armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3],
             armcpu_core_timer[4], armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7]);
    snprintf(gHudLines[18], 96, "TCH: %.82s", g_perseus_touch_diag);
    snprintf(gHudLines[19], 96, "KEY: %.34s | BAT: %.46s", g_perseus_keys_diag, (&g_perseus_batt_diag ? g_perseus_batt_diag : "na"));
    {
        uint32_t rc = g_perseus_ufs_rd_cnt, wc = g_perseus_ufs_wr_cnt, sc = g_perseus_ufs_sy_cnt;
        uint32_t ra = rc ? (uint32_t)(g_perseus_ufs_rd_us / rc) : 0u;
        uint32_t wa = wc ? (uint32_t)(g_perseus_ufs_wr_us / wc) : 0u;
        uint32_t sa = sc ? (uint32_t)(g_perseus_ufs_sy_us / sc) : 0u;
        int lsSt = (&g_perseus_ls_drop_status) ? g_perseus_ls_drop_status : -9;
        snprintf(gHudLines[20], 96, "UFS: R=%u(%u) W=%u(%u) S=%u(%u) MX=%u H=%x LS=%d",
                 rc, ra, wc, wa, sc, sa, g_perseus_ufs_max_ms,
                 g_perseus_hfs_attrs_pre, lsSt);
    }
    {
        uint32_t mc = g_perseus_map_cnt, fc = g_perseus_wf_cnt, sc2 = g_perseus_scan_cnt;
        uint32_t ma = mc ? (uint32_t)(g_perseus_map_us / mc) : 0u;
        uint32_t fa = fc ? (uint32_t)(g_perseus_wf_us / fc) : 0u;
        uint32_t sa2 = sc2 ? (uint32_t)(g_perseus_scan_us / sc2) : 0u;
        snprintf(gHudLines[21], 96, "GMS: M=%u(%uus) WF=%u(%uus,%ums) SC=%u(%uus,%ums)",
                 mc, ma, fc, fa, g_perseus_wf_max_ms, sc2, sa2, g_perseus_scan_max_ms);
    }
    {
        char topBuf[88] = {};
        perseus_sample_top_procs(topBuf, sizeof(topBuf));
        int wpStg=(&native_gpu_addon3_stage)?native_gpu_addon3_stage:-9, wpSt=(&native_gpu_addon3_status)?native_gpu_addon3_status:-9, wpF=(&native_gpu_addon_files)?native_gpu_addon_files:-9, wpFl=(&native_gpu_addon_failed)?native_gpu_addon_failed:-9;
        snprintf(gHudLines[22], 96, "TOP: %.56s WP=%d/%d F=%d/%d", topBuf, wpStg, wpSt, wpF, wpFl);
    }
    static bool sSmmuProbed = false;
    static char sSmmuTag[48] = "";
    if (!sSmmuProbed) {
        sSmmuProbed = true;
        vm_offset_t sb = ml_io_map(0x15000000ULL, 0x2000u);
        if (sb) {
            uint32_t idr1 = *(volatile uint32_t *)(sb + 0x24u);
            uint32_t pgShift = (idr1 & 0x80000000u) ? 16u : 12u;
            uint32_t numPg = 1u << (((idr1 >> 28) & 7u) + 1u);
            uint32_t cb0Users = 0;
            for (uint32_t i = 0; i < 128u; i++) {
                uint32_t smr = *(volatile uint32_t *)(sb + 0x800u + 4u * i);
                if (smr & 0x80000000u) {
                    uint32_t s2cr = *(volatile uint32_t *)(sb + 0xc00u + 4u * i);
                    if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xffu) == 0u) cb0Users++;
                }
            }
            uint32_t idr0 = *(volatile uint32_t *)(sb + 0x20u);
            snprintf(sSmmuTag, sizeof(sSmmuTag), " SM=%X/%X/%u", idr0, idr1, cb0Users);
        }
    }
    snprintf(gHudLines[23], 96, "DPU: %.52s%s", gDpuDiag, sSmmuTag);
    hudBlitCached();
}

extern "C" void perseus_hud_toggle(void) {
    bool on = !gHudPinned;
    gHudPinned = on;
    if (on) {
        perseus_diag_draw_overlay("PINNED VOL+&-");
    }
}

extern "C" void perseus_hud_tick(uint32_t ticks20ms) {
    if (!gHudPinned) return;
    if ((ticks20ms % 25u) == 0u) {
        perseus_diag_draw_overlay("PINNED VOL+&-");
    } else if ((ticks20ms % 5u) == 0u) {
        hudBlitCached();
    }
}

extern IOService *native_legacy_display_allocate(void);
extern IOService *native_gop_presenter_create(void);
extern void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
extern bool native_gop_gpu_offer(IOService *presenter, void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format);
static IOService *gGpuHandoffPresenter = nullptr;
// Board observation hooks required by UniXNU drivers/GopFramebuffer/NativeLegacyDisplay.cpp
__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *obj, void *caller) {
    panic("PerseusGopDisplay: unimplemented IOMobileFramebufferLegacy leaf slot %u obj=%p caller=%p", slot, obj, caller);
}
bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *, uint32_t w, uint32_t h) {
    IOLog("PerseusGopDisplay: GOP mapped %ux%u\n", w, h);
    return true;
}
void native_legacy_registration_observed(IOService *disp) {
    IOLog("PerseusGopDisplay: IOMobileFramebufferLegacy registered (%p)\n", disp);
}
void native_legacy_swap_stage(unsigned) {}
void native_legacy_client_enter(task_t, uint32_t) {}
void native_legacy_client_observed(IOReturn rc, IOUserClient *c) {

    static int logged = 0;
    if (logged < 12) {
        logged++;
        char name[32] = {0};
        proc_selfname(name, sizeof(name));
        IOLog("PerseusGopDisplay: client open %s rc=0x%x client=%p retain=%d\n",
              name, rc, c, c ? c->getRetainCount() : -1);
    }
}
void native_legacy_pm_observed(unsigned, IOReturn, unsigned long) {}
void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *req, const void *surf) {
    gOverlayValMs = gopNowMs();
    if (!accepted) {
        __atomic_add_fetch(&g_gop_rej_cnt, 1u, __ATOMIC_RELAXED);
        g_gop_rej_reason = reason;
    }
    static unsigned cnt = 0;
    cnt++;
    if (!accepted && (cnt == 1 || (cnt % 100) == 0)) {
        PE_Video v = {};
        PE_current_console(&v);
        const unsigned char *b = (const unsigned char *)req;
        uint32_t m0=0,m1=0,m2=0,o0=0,o1=0,o2=0,d0=0,d1=0,r0[4]={},r1[4]={};
        if (b) {
            memcpy(&m0, b+792, 4); memcpy(&m1, b+796, 4); memcpy(&m2, b+800, 4);
            memcpy(&o0, b+804, 4); memcpy(&o1, b+808, 4); memcpy(&o2, b+812, 4);
            memcpy(&d0, b+816, 4); memcpy(&d1, b+820, 4);
            memcpy(r0, b+17, 16);  memcpy(r1, b+81, 16);
        }
        IOLog("PerseusGopVal #%u r=%u surf=%p vd=%lu m=%x,%x,%x o=%x,%x,%x d=%u,%u r0=%u,%u,%u,%u r1=%u,%u,%u,%u\n",
              cnt, reason, surf, v.v_display, m0, m1, m2, o0, o1, o2, d0, d1,
              r0[0], r0[1], r0[2], r0[3], r1[0], r1[1], r1[2], r1[3]);
        if (b && (reason == 2 || reason == 3)) {
            for (unsigned off = 0; off + 8 <= 2200; off++) {
                uint32_t w0 = 0, w1 = 0;
                memcpy(&w0, b + off, 4);
                memcpy(&w1, b + off + 4, 4);
                if (w0 == 1080 && w1 == 2340) {
                    IOLog("PerseusGopVal 1080x2340 @ +%u\n", off);
                }
            }
        }
    }
}
void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes, uint64_t stride, uint64_t alloc, uint64_t len) {
    static unsigned n = 0;
    n++;
    if (n == 1 || (n % 100) == 0) {
        IOLog("PerseusGopReject #%u %llux%llu fmt=0x%x pl=%u str=%llu alloc=%llu len=%llu\n",
              n, w, h, fmt, planes, stride, alloc, len);
    }
}
bool native_legacy_prepare_scanout(void) { return true; }
extern void vc_progress_set(boolean_t enable, uint32_t vc_delay);
void native_legacy_transfer_observed(IOReturn rc, const void *, uint64_t bytes) {
    static unsigned n = 0;
    static bool muted = false;
    n++;
    if (n <= 3) {
        IOLog("PerseusGopDisplay: swap #%u rc=0x%x bytes=%llu\n", n, rc, bytes);
    }
    if (!muted && rc == kIOReturnSuccess && n >= 1) {
        muted = true;
        vc_progress_set(FALSE, 0);
        PE_initialize_console(nullptr, kPEDisableScreen);
    }
}
void native_legacy_copy_timing_observed(uint64_t, uint64_t) {}
void native_legacy_retirement_observed(IOService *) {}
bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {
    return gGpuHandoffPresenter && native_gop_gpu_offer(gGpuHandoffPresenter, display, memory, stride, width, height, format);
}
void native_legacy_gpu_fallback_observed(int) {}
void native_legacy_vsync_observed(unsigned, unsigned) {}

// Optional macOS/IOAV stubs (unused on iOS 16)
void native_legacy_swap_info_dispatch(void *, void *) {}
IOReturn native_legacy_relbufinfo_notify_dispatch(void *, uint32_t, uint64_t, uint64_t) { return kIOReturnUnsupported; }
OSObject *native_legacy_ioav_timing(const void *, uint32_t, uint32_t) { return nullptr; }
void native_legacy_ioav_timing_colors(OSObject *, OSArray *) {}
void native_legacy_hotplug_notify(void *, uint64_t) {}

// Optional GPU/DPU weak-import defaults (no Adreno DPU scanout SMMU linked yet)
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch(void) {}
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
void native_adreno_register_display_wake(void (*)(void *), void *) {}
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *) { return false; }
bool native_gpu_trace_enabled(void) { return false; }
void native_gpu_trace_record(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
volatile uint32_t native_ufs_dpu_state = 0;

extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" void native_offline_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeOfflineAccelerator.cpp");
extern "C" void perseus_adreno_client_static_init(void) __asm__("__GLOBAL__sub_I_PerseusAdrenoClient.cpp");
extern "C" void perseus_battery_static_init(void) __asm__("__GLOBAL__sub_I_PerseusBattery.cpp");
extern "C" void perseus_battery_start(void);
extern "C" IOService *perseus_adreno_accelerator_allocate(void);
extern "C" boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

OSObject *native_legacy_ioav_color(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return nullptr; }
}

static void perseus_gop_start_thread(void *, wait_result_t) {
    kern_return_t kr1 = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    kern_return_t kr2 = OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    kern_return_t kr3 = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    g_perseus_iogpu_kr = kr3;
    IOLog("PerseusGopDisplay: load IOGPUFamily=0x%x\n", kr3);
    IOLog("PerseusGopDisplay: load IOSurface=0x%x IOMobileGraphicsFamily=0x%x\n", kr1, kr2);

    // Wait for official Apple IOCoreSurfaceRoot to register (starts after IOBSD resource)
    OSDictionary *matching = OSDictionary::withCapacity(1);
    OSString *surfName = OSString::withCString("IOCoreSurfaceRoot");
    if (matching && surfName) matching->setObject(gIONameMatchKey, surfName);
    OSSafeReleaseNULL(surfName);
    IOService *surf = matching ? IOService::waitForMatchingService(matching, 10000000000ULL) : nullptr;
    IOLog("PerseusGopDisplay: IOCoreSurfaceRoot=%p\n", surf);
    OSSafeReleaseNULL(surf);
    OSSafeReleaseNULL(matching);

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("PerseusGopDisplay: preModLoad failed\n");
        g_perseus_gop_premod_done = true;
        thread_terminate(current_thread());
        return;
    }
    native_legacy_display_static_init();
    native_gop_presenter_static_init();
    native_offline_accelerator_static_init();
    perseus_adreno_client_static_init();
    perseus_battery_static_init();
    kern_return_t mkr = OSMetaClass::postModLoad(handle);
    g_perseus_gop_premod_done = true;
    if (mkr != kOSReturnSuccess) {
        IOLog("PerseusGopDisplay: postModLoad failed 0x%x\n", mkr);
        thread_terminate(current_thread());
        return;
    }
    perseus_battery_start();

    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height) {
        IOLog("PerseusGopDisplay: no boot GOP video\n");
        thread_terminate(current_thread());
        return;
    }

    IOService *parent = IOService::getResourceService();
    IOService *nub = new IOService;
    IODeviceMemory *mem = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
    OSArray *ranges = OSArray::withCapacity(1);
    if (nub && mem && ranges && parent && nub->init()) {
        ranges->setObject(mem);
        nub->setDeviceMemory(ranges);
        nub->setName("NativeGOPFramebuffer");
        uint32_t dpi = 458;
        if (OSData *pitch = OSData::withBytes(&dpi, sizeof(dpi))) {
            nub->setProperty("dot-pitch", pitch);
            pitch->release();
        }
        if (nub->attach(parent) && nub->start(parent)) {
            if (IORegistryEntry *armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane)) {
                const char dtype[] = "display-subsystem";
                if (OSData *d = OSData::withBytes(dtype, sizeof(dtype))) {
                    nub->setProperty("device_type", d);
                    d->release();
                }
                nub->setName("gop-display", gIODTPlane);
                nub->attachToParent(armio, gIODTPlane);
                armio->release();
            }

            IOService *display = native_legacy_display_allocate();
            if (display && display->init()) {
                SInt32 score = 0;
                if (display->attach(nub) && display->probe(nub, &score) && display->start(nub)) {
                    IOLog("PerseusGopDisplay: NativeLegacyDisplay started (%lux%lu @ 0x%lx)\n",
                          video.v_width, video.v_height, video.v_baseAddr);
                    uint32_t fbGpu = 0;
                    (void)PE_parse_boot_argn("fb-gpu", &fbGpu, sizeof(fbGpu));
                    if (fbGpu == 1) {
                        IOService *handoff = native_gop_presenter_create();
                        bool handoffAttached = false;
                        if (handoff) native_gop_presenter_set_source(handoff, nub);
                        if (handoff && handoff->init() && (handoffAttached = handoff->attach(parent)) && handoff->start(parent)) {
                            gGpuHandoffPresenter = handoff;
                            IOLog("PerseusGopDisplay: NativeGOPPresenter GPU handoff started (fb-gpu=1)\n");
                        } else {
                            if (handoffAttached) handoff->detach(parent);
                            OSSafeReleaseNULL(handoff);
                        }
                    }
                    uint32_t metalOn = 0;
                    (void)PE_parse_boot_argn("gpu-metal", &metalOn, sizeof(metalOn));
                    IOService *accel = metalOn ? perseus_adreno_accelerator_allocate()
                                               : native_offline_accelerator_allocate();
                    if (accel && accel->init()) {
                        accel->setName("sgx");
                        if (metalOn) {
                            accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
                            accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
                            accel->setProperty("NativeSandboxGrantProcess", "*");
                            accel->setProperty("IOMatchCategory", "IOAcceleratorES");
                            accel->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
                            accel->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
                        }
                        g_perseus_accel_ptr = accel;
                        if (accel->attach(display)) {
                            accel->registerService();
                            IOLog("PerseusGopDisplay: published IOAcceleratorES (%s)\n",
                                  metalOn ? "AGXAccelerator NativeAdrenoMetal" : "no 30s Metal poll");
                        }
                        accel->release();
                    }
                } else {
                    IOLog("PerseusGopDisplay: NativeLegacyDisplay start failed\n");
                }
            }
        }
    }
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(mem);
    thread_terminate(current_thread());
}

extern "C" void start_perseus_gop_display(void) {
    thread_t th = nullptr;
    if (kernel_thread_start(perseus_gop_start_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
