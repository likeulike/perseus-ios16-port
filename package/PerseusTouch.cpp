// Pure UniXNU SDM845 touchscreen I2C driver for Xiaomi Mi MIX 3 (perseus)
// Uses verified SDM845 TLMM_NORTH GPIOs:
//   GPIO 31 = IRQ (active low input pull-up)
//   GPIO 32 = RST (active low output reset)
//   GPIO 33 = qupv3_se14_i2c SDA (open-drain bit-bang)
//   GPIO 34 = qupv3_se14_i2c SCL (open-drain bit-bang)
// Supports STMicroelectronics FTM5 (st,fts @ 0x49) and FocalTech (@ 0x38).
#include <IOKit/IOLib.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern volatile bool g_perseus_gop_premod_done;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern volatile int32_t g_perseus_hid_last_rc;
extern void perseus_perf_kick(void) __attribute__((weak_import));
extern void perseus_touch_hid_static_init(void) __asm__("__GLOBAL__sub_I_PerseusTouchHID.cpp");
extern IOService *perseus_touch_hid_allocate(void);
extern void perseus_hid_report_touch(const void *contacts, uint32_t max_contacts);
char g_perseus_touch_diag[160] = "init";
}

struct TouchContact {
    bool active;
    uint8_t id;
    uint16_t x;
    uint16_t y;
};

static constexpr uint64_t kTlmmNorthBase = 0x03900000ULL;
static constexpr uint64_t kTlmmTouchBase = 0x0391f000ULL; // GPIO 31 base (TLMM_NORTH + 31*0x1000)
static constexpr uint64_t kTlmmTouchSize = 0x4000ULL;     // GPIOs 31, 32, 33, 34
static constexpr uint64_t kTlmmGpio79PA  = 0x0394f000ULL; // GPIO 79 = disp_vddio_vreg (vdd-supply)
static constexpr uint64_t kCmdDbPtrPA    = 0x0c3f0000ULL; // +0x0c holds 32-bit cmd-db PA, +0x10 holds size
static constexpr uint64_t kAppsRscPA     = 0x179e0000ULL; // apps_rsc DRV-2 base
static constexpr uint64_t kAppsTcsPA     = 0x179e0d00ULL; // apps_rsc DRV-2 TCS bank (ACTIVE TCS = 2..4)
static constexpr uint32_t kPinIrq = 0; // GPIO 31 (+0x0000)
static constexpr uint32_t kPinRst = 1; // GPIO 32 (+0x1000)
static constexpr uint32_t kPinSda = 2; // GPIO 33 (+0x2000)
static constexpr uint32_t kPinScl = 3; // GPIO 34 (+0x3000)

static constexpr uint32_t kCfgPullUp   = 3U;
static constexpr uint32_t kCfgNoPull   = 0U;
static constexpr uint32_t kCfgDrv8mA   = (3U << 6);
static constexpr uint32_t kCfgOutEn    = (1U << 9);

static volatile uint8_t *g_tlmm = nullptr;
static TouchContact g_contacts[10];
static uint32_t g_log_w = 1080, g_log_h = 2340;
static volatile uint32_t g_pkt_count = 0;
static volatile uint32_t g_raw_count = 0;
static char g_last_ev[24] = "none";
static char g_ic_desc[64] = "none";
static char g_drv_desc[64] = "none";

static inline volatile uint32_t *gpio_cfg(uint32_t pinIdx) {
    return reinterpret_cast<volatile uint32_t *>(g_tlmm + pinIdx * 0x1000U);
}
static inline volatile uint32_t *gpio_io(uint32_t pinIdx) {
    return reinterpret_cast<volatile uint32_t *>(g_tlmm + pinIdx * 0x1000U + 4U);
}
static inline void tlmm_sync(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void pin_cfg_in_pu(uint32_t pin) { *gpio_cfg(pin) = kCfgPullUp; tlmm_sync(); }
static inline void pin_cfg_out(uint32_t pin, int level) {
    *gpio_io(pin) = level ? 2U : 0U;
    tlmm_sync();
    *gpio_cfg(pin) = kCfgNoPull | kCfgDrv8mA | kCfgOutEn;
    tlmm_sync();
}
static inline int pin_read(uint32_t pin) { return (*gpio_io(pin) & 1U) ? 1 : 0; }
static inline void sda_hi(void) { pin_cfg_in_pu(kPinSda); }
static inline void sda_lo(void) { pin_cfg_out(kPinSda, 0); }
static inline void scl_lo(void) { pin_cfg_out(kPinScl, 0); }
static inline void i2c_dly(void) { IODelay(2); }
static inline void scl_hi(void) {
    pin_cfg_in_pu(kPinScl);
    for (int i = 0; i < 250 && !pin_read(kPinScl); i++) IODelay(2);
}

static void i2c_recover_bus(void) {
    sda_hi(); scl_hi(); i2c_dly();
    for (int i = 0; i < 9; i++) {
        if (pin_read(kPinSda)) break;
        scl_lo(); i2c_dly(); scl_hi(); i2c_dly();
    }
    sda_lo(); i2c_dly(); scl_hi(); i2c_dly(); sda_hi(); i2c_dly();
}

static void i2c_start(void) { sda_hi(); scl_hi(); i2c_dly(); sda_lo(); i2c_dly(); scl_lo(); i2c_dly(); }
static void i2c_stop(void) { sda_lo(); i2c_dly(); scl_hi(); i2c_dly(); sda_hi(); i2c_dly(); }

static bool i2c_write_byte(uint8_t byte) {
    for (int bit = 7; bit >= 0; bit--) {
        if ((byte >> bit) & 1) sda_hi(); else sda_lo();
        i2c_dly(); scl_hi(); i2c_dly(); scl_lo();
    }
    sda_hi(); i2c_dly(); scl_hi(); i2c_dly();
    bool ack = (pin_read(kPinSda) == 0);
    scl_lo(); i2c_dly();
    return ack;
}

static uint8_t i2c_read_byte(bool sendAck) {
    uint8_t val = 0;
    sda_hi();
    for (int bit = 7; bit >= 0; bit--) {
        i2c_dly(); scl_hi(); i2c_dly();
        if (pin_read(kPinSda)) val |= (uint8_t)(1U << bit);
        scl_lo();
    }
    if (sendAck) sda_lo(); else sda_hi();
    i2c_dly(); scl_hi(); i2c_dly(); scl_lo(); sda_hi();
    return val;
}

static bool i2c_write(uint8_t addr7, const uint8_t *buf, uint32_t len) {
    sda_hi(); scl_hi(); i2c_dly();
    if (!pin_read(kPinSda) || !pin_read(kPinScl)) return false;
    i2c_start();
    if (!i2c_write_byte((uint8_t)(addr7 << 1))) { i2c_stop(); return false; }
    for (uint32_t i = 0; i < len; i++) {
        if (!i2c_write_byte(buf[i])) { i2c_stop(); return false; }
    }
    i2c_stop();
    return true;
}

static bool i2c_write_read(uint8_t addr7, const uint8_t *wbuf, uint32_t wlen, uint8_t *rbuf, uint32_t rlen) {
    sda_hi(); scl_hi(); i2c_dly();
    if (!pin_read(kPinSda) || !pin_read(kPinScl)) return false;
    i2c_start();
    if (!i2c_write_byte((uint8_t)(addr7 << 1))) { i2c_stop(); return false; }
    for (uint32_t i = 0; i < wlen; i++) {
        if (!i2c_write_byte(wbuf[i])) { i2c_stop(); return false; }
    }
    if (rlen > 0) {
        i2c_start();
        if (!i2c_write_byte((uint8_t)((addr7 << 1) | 1U))) { i2c_stop(); return false; }
        for (uint32_t i = 0; i < rlen; i++) rbuf[i] = i2c_read_byte(i + 1 < rlen);
    }
    i2c_stop();
    return true;
}

static inline uint32_t mmio_read32(const volatile uint8_t *base, uint32_t off) {
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

static inline uint16_t mmio_read16_from32(const volatile uint8_t *base, uint32_t off) {
    uint32_t v = mmio_read32(base, off & ~3U);
    return static_cast<uint16_t>(v >> (8U * (off & 3U)));
}

static inline void mmio_write32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb osh" ::: "memory");
}

static bool tcs_sync(volatile uint8_t *tcs, uint32_t off, uint32_t val) {
    mmio_write32(tcs, off, val);
    for (int i = 0; i < 1000; i++) {
        if (mmio_read32(tcs, off) == val) return true;
        IODelay(1);
    }
    return false;
}

static int vote_ldoa28_3v3(uint32_t *out_addr) {
    // Locator at 0x0c3f000c is 4-byte aligned on Device memory: MUST use 32-bit loads, never 64-bit.
    uint32_t db_pa = 0x861e0000U;
    uint32_t db_size = 0x20000U;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(kCmdDbPtrPA, 0x1000, kIODirectionIn)) {
        if (IOMemoryMap *m = d->map(kIOMapInhibitCache)) {
            const volatile uint8_t *loc = reinterpret_cast<const volatile uint8_t *>(m->getVirtualAddress());
            uint32_t cand_pa = mmio_read32(loc, 0x0cU);
            uint32_t cand_sz = mmio_read32(loc, 0x10U);
            if (cand_pa >= 0x80000000U && (cand_pa & 3U) == 0 && cand_sz >= 144U && cand_sz <= 0x100000U) {
                db_pa = cand_pa;
                db_size = cand_sz;
            }
            m->release();
        }
        d->release();
    }

    uint32_t vrm_addr = 0;
    uint64_t db_map_pa = static_cast<uint64_t>(db_pa) & ~0xfffULL;
    uint32_t db_map_off = db_pa & 0xfffU;
    size_t db_map_len = (db_map_off + db_size + 0xfffU) & ~0xfffU;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(db_map_pa, db_map_len, kIODirectionIn)) {
        if (IOMemoryMap *m = d->map(kIOMapWriteCombineCache)) {
            const volatile uint8_t *base = reinterpret_cast<const volatile uint8_t *>(m->getVirtualAddress()) + db_map_off;
            uint32_t db_ver = mmio_read32(base, 0U);
            uint32_t magic = mmio_read32(base, 4U);
            if (magic == 0x0c0330dbU && db_ver == 1U) {
                for (uint32_t i = 0; i < 8U && !vrm_addr; i++) {
                    uint32_t h = 8U + 16U * i;
                    uint16_t slave = mmio_read16_from32(base, h);
                    if (!slave) break;
                    uint32_t entries = 144U + mmio_read16_from32(base, h + 2U);
                    uint16_t count = mmio_read16_from32(base, h + 6U);
                    if (slave != 4U || (entries & 3U) != 0 || entries + static_cast<uint32_t>(count) * 24U > db_size) {
                        continue;
                    }
                    for (uint32_t j = 0; j < count; j++) {
                        uint32_t e = entries + j * 24U;
                        // "ldoa28\0\0" little-endian
                        if (mmio_read32(base, e) == 0x616f646cU && mmio_read32(base, e + 4U) == 0x00003832U) {
                            uint32_t cand = mmio_read32(base, e + 16U);
                            if ((cand >> 16) == 4U && (cand & 0xfU) == 0) {
                                vrm_addr = cand;
                                break;
                            }
                        }
                    }
                }
            }
            m->release();
        }
        d->release();
    }
    if (out_addr) *out_addr = vrm_addr;
    if (!vrm_addr) return -1;

    // Validate apps_rsc DRV-2 geometry before touching TCS registers.
    uint32_t drv_id = 0, drv_cfg = 0;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(kAppsRscPA, 0x100, kIODirectionIn)) {
        if (IOMemoryMap *m = d->map(kIOMapInhibitCache)) {
            const volatile uint8_t *rsc = reinterpret_cast<const volatile uint8_t *>(m->getVirtualAddress());
            drv_id = mmio_read32(rsc, 0x00U);
            drv_cfg = mmio_read32(rsc, 0x0cU);
            m->release();
        }
        d->release();
    }
    uint32_t major = (drv_id >> 16) & 0xffU;
    uint32_t tcs_total = (drv_cfg >> 12) & 0x3fU; // DRV-2 TCS count
    uint32_t ncpt = (drv_cfg >> 27) & 0x1fU;
    if ((major != 1U && major != 2U) || drv_cfg == 0xffffffffU || tcs_total < 5U || ncpt < 3U) {
        return -2;
    }

    int rc = -3;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(kAppsTcsPA, 0x3000, kIODirectionInOut)) {
        if (IOMemoryMap *m = d->map(kIOMapInhibitCache)) {
            volatile uint8_t *tcs_bank = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
            // Per perseus DT qcom,tcs-config = <2 2 0 3 1 3 3 1>: TCS 0..1 = WAKE, TCS 2..4 = ACTIVE (stride 0x2a0).
            int chosen = -1;
            uint32_t irq_sts_init = mmio_read32(tcs_bank, 0x04U);
            if (irq_sts_init != 0xffffffffU) {
                for (int t = 2; t <= 4; t++) {
                    volatile uint8_t *cand = tcs_bank + static_cast<uint32_t>(t) * 0x2a0U;
                    uint32_t sts = mmio_read32(cand, 0x18U);
                    if (sts != 0U && sts != 0xffffffffU &&
                        mmio_read32(cand, 0x14U) == 0U &&
                        mmio_read32(cand, 0x1cU) == 0U &&
                        mmio_read32(cand, 0x10U) == 0U &&
                        (irq_sts_init & (1U << t)) == 0U) {
                        chosen = t;
                        break;
                    }
                }
            }
            if (chosen >= 2) {
                uint32_t bit = 1U << chosen;
                volatile uint8_t *tcs = tcs_bank + static_cast<uint32_t>(chosen) * 0x2a0U;
                uint32_t irq_en = mmio_read32(tcs_bank, 0x00U);
                if (irq_en != 0xffffffffU && tcs_sync(tcs_bank, 0x00U, irq_en & ~bit)) {
                    struct { uint32_t off; uint32_t val; } cmds[3] = {
                        { 0x0U, 3300U }, // voltage = 3300 mV (per dtbo.img 0x325aa0 uV)
                        { 0x8U, 7U },    // PMIC4 LDO HPM
                        { 0x4U, 1U },    // enable
                    };
                    bool ok = true;
                    for (uint32_t i = 0; i < 3U && ok; i++) {
                        uint32_t c_off = 0x30U + i * 20U;
                        ok = tcs_sync(tcs, c_off + 0x0U, 0x00010108U) && // WRITE | RESP_REQ | LEN=8
                             tcs_sync(tcs, c_off + 0x4U, vrm_addr + cmds[i].off) &&
                             tcs_sync(tcs, c_off + 0x8U, cmds[i].val);
                    }
                    if (ok && tcs_sync(tcs, 0x10U, 0x7U) && tcs_sync(tcs, 0x1cU, 0x7U) &&
                        tcs_sync(tcs, 0x14U, 0U) && tcs_sync(tcs, 0x14U, 1U << 16)) {
                        mmio_write32(tcs, 0x14U, (1U << 16) | (1U << 24)); // AMC_EN | TRIGGER
                        bool done = false;
                        for (int w = 0; w < 2000; w++) {
                            uint32_t irq = mmio_read32(tcs_bank, 0x04U);
                            uint32_t idle = mmio_read32(tcs, 0x18U);
                            bool cmpl = true;
                            for (uint32_t i = 0; i < 3U; i++) {
                                uint32_t st = mmio_read32(tcs, 0x3cU + i * 20U);
                                if (st == 0xffffffffU || (st & 0x00010100U) != 0x00010100U) cmpl = false;
                            }
                            if (idle != 0U && idle != 0xffffffffU && irq != 0xffffffffU && (irq & bit) && cmpl) {
                                done = true;
                                break;
                            }
                            IODelay(10);
                        }
                        if (done) {
                            tcs_sync(tcs, 0x14U, 1U << 16);
                            tcs_sync(tcs, 0x14U, 0U);
                            tcs_sync(tcs, 0x1cU, 0U);
                            tcs_sync(tcs, 0x10U, 0U);
                            mmio_write32(tcs_bank, 0x08U, bit);
                            tcs_sync(tcs_bank, 0x00U, (mmio_read32(tcs_bank, 0x00U) & ~bit) | (irq_en & bit));
                            rc = chosen;
                        } else {
                            rc = -4;
                        }
                    }
                    if (rc < 0) {
                        tcs_sync(tcs_bank, 0x00U, (mmio_read32(tcs_bank, 0x00U) & ~bit) | (irq_en & bit));
                    }
                }
            }
            m->release();
        }
        d->release();
    }
    return rc;
}

static void enable_gpio79_vddio(void) {
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(kTlmmGpio79PA, 0x1000, kIODirectionInOut)) {
        if (IOMemoryMap *m = d->map(kIOMapInhibitCache)) {
            volatile uint32_t *cfg = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
            volatile uint32_t *io  = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress() + 4U);
            *io = 2U;
            tlmm_sync();
            *cfg = kCfgNoPull | kCfgDrv8mA | kCfgOutEn;
            tlmm_sync();
            m->release();
        }
        d->release();
    }
}

static void hw_reset_touch(void) {
    pin_cfg_in_pu(kPinIrq);
    pin_cfg_out(kPinRst, 0);
    IOSleep(15);
    pin_cfg_out(kPinRst, 1);
    IOSleep(60);
    i2c_recover_bus();
}

static inline uint16_t map_x(uint32_t px) {
    if (px >= 1080) px = 1079;
    uint32_t lx = (px * g_log_w) / 1080U;
    if (lx >= g_log_w) lx = g_log_w - 1;
    return (uint16_t)lx;
}

static inline uint16_t map_y(uint32_t py) {
    if (py >= 2340) py = 2339;
    uint32_t ly = (py * g_log_h) / 2340U;
    if (ly >= g_log_h) ly = g_log_h - 1;
    return (uint16_t)ly;
}

static void update_diag(void);
static void emit_touch_report(void) {
    g_pkt_count = g_pkt_count + 1;
    if (&perseus_perf_kick) perseus_perf_kick();
    if (g_pkt_count <= 5 || (g_pkt_count & 31u) == 0) update_diag();
    perseus_hid_report_touch(g_contacts, 10);
}

static bool fts_process_event(const uint8_t *pkt, bool *edgeTransition) {
    uint8_t ev = pkt[0] >> 4;
    if (ev < 1 || ev > 3) return false; // 1=ENTER, 2=MOTION, 3=LEAVE; ignore 4=EVT_STATUS
    uint8_t tid = pkt[1] >> 4;
    uint8_t ttype = pkt[1] & 0x0f;
    if (tid >= 10 || ttype < 1 || ttype > 5) return false;

    bool was = g_contacts[tid].active;
    bool down = (ev == 1 || ev == 2) && (ttype != 5); // ttype 5 = HOVER
    uint32_t px = ((uint32_t)(pkt[3] & 0x0f) << 8) | pkt[2];
    uint32_t py = ((uint32_t)pkt[4] << 4) | (pkt[3] >> 4);
    g_contacts[tid].active = down;
    g_contacts[tid].id = tid;
    if (down) {
        g_contacts[tid].x = map_x(px);
        g_contacts[tid].y = map_y(py);
    }
    if (was != down && edgeTransition) *edgeTransition = true;
    return true;
}

static bool poll_fts_0x49(void) {
    const uint8_t cmd = 0x86; // FIFO_CMD_READONE: 8 bytes per I2C read
    bool pendingMove = false;
    for (uint32_t i = 0; i < 32; i++) {
        uint8_t ev[8] = {};
        if (!i2c_write_read(0x49, &cmd, 1, ev, 8)) break;
        if (ev[0] == 0) break;
        g_raw_count = g_raw_count + 1;
        snprintf(g_last_ev, sizeof(g_last_ev), "%02x%02x%02x%02x%02x",
                 ev[0], ev[1], ev[2], ev[3], ev[4]);
        bool transition = false;
        if (fts_process_event(ev, &transition)) {
            if (transition) {
                emit_touch_report();
                update_diag();
                pendingMove = false;
            } else {
                pendingMove = true;
            }
        }
        uint32_t left = ev[7] & 0x1f;
        if (left == 0 && pin_read(kPinIrq) != 0) break;
    }
    if (pendingMove) emit_touch_report();
    return false;
}

static bool poll_focaltech_0x38(void) {
    const uint8_t reg = 0x02;
    uint8_t buf[1 + 5 * 6] = {};
    if (!i2c_write_read(0x38, &reg, 1, buf, 1 + 5 * 6)) return false;
    uint8_t n = buf[0] & 0x0f;
    if (n > 5) n = 5;
    TouchContact next[10];
    memset(next, 0, sizeof(next));
    for (uint8_t i = 0; i < n; i++) {
        const uint8_t *p = buf + 1 + i * 6;
        uint8_t ev = p[0] >> 6;
        uint8_t tid = p[2] >> 4;
        if (tid >= 10) continue;
        if (ev == 0 || ev == 2) {
            uint32_t px = ((uint32_t)(p[0] & 0x0f) << 8) | p[1];
            uint32_t py = ((uint32_t)(p[2] & 0x0f) << 8) | p[3];
            next[tid].active = true;
            next[tid].id = tid;
            next[tid].x = map_x(px);
            next[tid].y = map_y(py);
        }
    }
    bool changed = (memcmp(next, g_contacts, sizeof(g_contacts)) != 0);
    if (changed) memcpy(g_contacts, next, sizeof(g_contacts));
    return changed;
}

static void registerInKernelTouchPersonality(bool doMatch) {
    if (!gIOCatalogue) return;
    OSDictionary *dict = OSDictionary::withCapacity(8);
    OSString *bundle = OSString::withCString("com.apple.iokit.IOHIDFamily");
    OSString *ioclass = OSString::withCString("IOHIDEventDriver");
    OSString *provider = OSString::withCString("IOHIDInterface");
    OSNumber *score = OSNumber::withNumber((uint64_t)1000000, 32);
    OSArray *pairs = OSArray::withCapacity(2);
    OSDictionary *pairKbd = OSDictionary::withCapacity(2);
    OSNumber *pageKbd = OSNumber::withNumber((uint64_t)0x01, 64);
    OSNumber *usageKbd = OSNumber::withNumber((uint64_t)0x06, 64);
    OSDictionary *pairDig = OSDictionary::withCapacity(2);
    OSNumber *pageDig = OSNumber::withNumber((uint64_t)0x0d, 64);
    OSNumber *usageDig = OSNumber::withNumber((uint64_t)0x04, 64);
    OSArray *arr = OSArray::withCapacity(1);

    if (dict && bundle && ioclass && provider && score && pairs &&
        pairKbd && pageKbd && usageKbd && pairDig && pageDig && usageDig && arr) {
        pairKbd->setObject("DeviceUsagePage", pageKbd);
        pairKbd->setObject("DeviceUsage", usageKbd);
        pairDig->setObject("DeviceUsagePage", pageDig);
        pairDig->setObject("DeviceUsage", usageDig);
        pairs->setObject(pairKbd);
        pairs->setObject(pairDig);
        dict->setObject("CFBundleIdentifier", bundle);
        dict->setObject("IOClass", ioclass);
        dict->setObject("IOProviderClass", provider);
        dict->setObject("DeviceUsagePairs", pairs);
        dict->setObject("IOProbeScore", score);
        arr->setObject(dict);
        gIOCatalogue->addDrivers(arr, doMatch);
    }
    OSSafeReleaseNULL(arr);
    OSSafeReleaseNULL(usageDig);
    OSSafeReleaseNULL(pageDig);
    OSSafeReleaseNULL(pairDig);
    OSSafeReleaseNULL(usageKbd);
    OSSafeReleaseNULL(pageKbd);
    OSSafeReleaseNULL(pairKbd);
    OSSafeReleaseNULL(pairs);
    OSSafeReleaseNULL(score);
    OSSafeReleaseNULL(provider);
    OSSafeReleaseNULL(ioclass);
    OSSafeReleaseNULL(bundle);
    OSSafeReleaseNULL(dict);
}

static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!depth || !parent) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver")) { found = entry; break; }
        if ((found = findEventDriver(entry, depth - 1))) break;
    }
    it->release();
    return found;
}

static bool hasDigitizerPair(IORegistryEntry *driver) {
    OSObject *pv = driver->copyProperty("PrimaryUsagePage");
    OSObject *uv = driver->copyProperty("PrimaryUsage");
    OSNumber *page = OSDynamicCast(OSNumber, pv);
    OSNumber *usage = OSDynamicCast(OSNumber, uv);
    bool ok = page && usage && page->unsigned32BitValue() == 0x0d && usage->unsigned32BitValue() == 4;
    OSSafeReleaseNULL(uv);
    OSSafeReleaseNULL(pv);
    return ok;
}

static void publishDigitizer(IORegistryEntry *driver) {
    OSArray *pairs = OSArray::withCapacity(1);
    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSNumber *page = OSNumber::withNumber((uint64_t)0x0d, 32);
    OSNumber *usage = OSNumber::withNumber((uint64_t)0x04, 32);
    if (pairs && pair && page && usage) {
        pair->setObject("DeviceUsagePage", page);
        pair->setObject("DeviceUsage", usage);
        pairs->setObject(pair);
    }

    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
    driver->setProperty("PrimaryUsage", (unsigned long long)4, 32);
    if (pairs) driver->setProperty("DeviceUsagePairs", pairs);
    if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
        iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        iface->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
        iface->setProperty("PrimaryUsage", (unsigned long long)4, 32);
        if (pairs) iface->setProperty("DeviceUsagePairs", pairs);
    }
    OSSafeReleaseNULL(usage);
    OSSafeReleaseNULL(page);
    OSSafeReleaseNULL(pair);
    OSSafeReleaseNULL(pairs);
}

static volatile uint32_t g_edge_count = 0;

static void update_diag(void) {
    uint32_t act = 0;
    for (uint32_t i = 0; i < 10; i++) if (g_contacts[i].active) act |= (1u << i);
    snprintf(g_perseus_touch_diag, sizeof(g_perseus_touch_diag),
             "%s raw=%u pkt=%u edg=%u act=0x%x rc=%x ev=%s",
             g_ic_desc, (unsigned)g_raw_count, (unsigned)g_pkt_count,
             (unsigned)g_edge_count, (unsigned)act, (unsigned)g_perseus_hid_last_rc, g_last_ev);
}


// 20H392 IOHIDEventDriver vtable wrapper (verified slot 198 = IOHIDEventService::dispatchEvent)
// Sets kIOHIDDigitizerEventFromEdgeTip (1<<11) on contacts that begin near a panel edge (~48 px)
// so UIKit / SpringBoard recognizes Home Bar swipe-up and edge gestures.
typedef void (*HIDDispatchEventFn)(OSObject *self, void *event, uint32_t options);
static HIDDispatchEventFn g_orig_hid_dispatch = nullptr;
static void *g_edge_driver_vtbl[258] = {};
static volatile bool g_edge_hook_installed = false;
static bool g_edge_down[16] = {};
static bool g_edge_tip[16] = {};

static void mark_edge_digitizer_event(void *event) {
    if (!event) return;
    uint8_t *data = *reinterpret_cast<uint8_t **>(reinterpret_cast<uint8_t *>(event) + 16);
    if (!data) return;
    uint32_t type = *reinterpret_cast<const uint32_t *>(data + 4);
    if (type != 11U /* kIOHIDEventTypeDigitizer */) return;

    const uint32_t edgeX = (64U * 65536U) / (g_log_w ? g_log_w : 1125U);
    const uint32_t edgeY = (80U * 65536U) / (g_log_h ? g_log_h : 2436U);

    auto processNode = [&](uint8_t *nodeData) -> bool {
        if (!nodeData) return false;
        if (*reinterpret_cast<const uint32_t *>(nodeData + 4) != 11U) return false;
        uint32_t tid = *reinterpret_cast<const uint32_t *>(nodeData + 28);
        if (tid >= 16U) tid &= 0x0fU;
        int32_t px = *reinterpret_cast<const int32_t *>(nodeData + 16);
        int32_t py = *reinterpret_cast<const int32_t *>(nodeData + 20);
        uint32_t opts = *reinterpret_cast<const uint32_t *>(nodeData + 8);
        uint32_t evMask = *reinterpret_cast<const uint32_t *>(nodeData + 40);
        uint32_t btnMask = *reinterpret_cast<const uint32_t *>(nodeData + 48);
        bool down = (btnMask != 0U) || ((opts & 0x10000U) != 0U);
        bool applyEdge = false;
        if (!g_edge_down[tid] && down) {
            bool nearEdge = (px <= (int32_t)edgeX || px >= (int32_t)(65536U - edgeX) ||
                             py <= (int32_t)edgeY || py >= (int32_t)(65536U - edgeY));
            g_edge_down[tid] = true;
            g_edge_tip[tid] = nearEdge;
            if (nearEdge) g_edge_count++;
        }
        if (g_edge_tip[tid]) {
            *reinterpret_cast<uint32_t *>(nodeData + 40) = evMask | (1U << 11);
            applyEdge = true;
        }
        if (!down) {
            g_edge_down[tid] = false;
            g_edge_tip[tid] = false;
        }
        return applyEdge;
    };

    OSArray *children = *reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event) + 24);
    bool anyEdge = false;
    if (children && children->getCount() > 0) {
        unsigned cnt = children->getCount();
        for (unsigned i = 0; i < cnt; i++) {
            if (OSObject *ch = children->getObject(i)) {
                uint8_t *cdata = *reinterpret_cast<uint8_t **>(reinterpret_cast<uint8_t *>(ch) + 16);
                if (processNode(cdata)) anyEdge = true;
            }
        }
    } else {
        anyEdge = processNode(data);
    }
    if (anyEdge) {
        *reinterpret_cast<uint32_t *>(data + 40) |= (1U << 11);
        *reinterpret_cast<uint32_t *>(data + 44) |= (1U << 11);
    }
}

static void edge_dispatch_hook(OSObject *self, void *event, uint32_t options) {
    mark_edge_digitizer_event(event);
    if (g_orig_hid_dispatch) g_orig_hid_dispatch(self, event, options);
}

static bool install_edge_dispatch_hook(IORegistryEntry *driver) {
    if (g_edge_hook_installed) return true;
    if (!driver || strcmp(driver->getMetaClass()->getClassName(), "IOHIDEventDriver") != 0) return false;
    void **vptr = *reinterpret_cast<void ***>(driver);
    if (!vptr) return false;
    uint32_t nslots = 0;
    while (nslots < 254 && vptr[nslots] != nullptr) nslots++;
    if (nslots < 205 || nslots > 250 || !vptr[198]) return false;
    // Clone including the 2 RTTI prefix words (vptr[-2], vptr[-1]) and trailing nullptr
    memcpy(g_edge_driver_vtbl, vptr - 2, (nslots + 3) * sizeof(void *));
    g_orig_hid_dispatch = reinterpret_cast<HIDDispatchEventFn>(g_edge_driver_vtbl[2 + 198]);
    g_edge_driver_vtbl[2 + 198] = reinterpret_cast<void *>(&edge_dispatch_hook);
    __asm__ volatile("dmb ishst" ::: "memory");
    *reinterpret_cast<void ***>(driver) = &g_edge_driver_vtbl[2];
    __asm__ volatile("dsb sy" ::: "memory");
    g_edge_hook_installed = true;
    IOLog("PerseusTouch: edge hook installed (slots=%u, orig=%p)\n", nslots, (const void *)g_orig_hid_dispatch);
    return true;
}

static void digitizerPairGuard(void *context, wait_result_t) {
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned stopAt = 180000;
    bool logged = false;
    for (unsigned ms = 0; ms < stopAt; ms += 5) {
        if (IORegistryEntry *driver = findEventDriver(device, 4)) {
            if (!g_edge_hook_installed) install_edge_dispatch_hook(driver);
            if (!hasDigitizerPair(driver) || !logged) {
                publishDigitizer(driver);
                snprintf(g_drv_desc, sizeof(g_drv_desc), "%s+%ums", driver->getMetaClass()->getClassName(), ms);
                update_diag();
                logged = true;
            }
            IOService *svc = OSDynamicCast(IOService, driver);
            if (stopAt == 180000 && svc && (svc->getState() & kIOServiceRegisteredState) && ms + 10000 < stopAt) {
                stopAt = ms + 10000;
            }
        }
        IOSleep(5);
    }
    thread_terminate(current_thread());
}

static void perseus_touch_thread(void *, wait_result_t) {
    unsigned lw = 0, lh = 0;
    if (PE_parse_boot_argn("offline-legacy-logical-w", &lw, sizeof(lw)) && lw >= 1080 && lw <= 16384 &&
        PE_parse_boot_argn("offline-legacy-logical-h", &lh, sizeof(lh)) && lh >= 2340 && lh <= 16384) {
        g_log_w = lw;
        g_log_h = lh;
    }

    for (int w = 0; w < 2000 && !g_perseus_gop_premod_done; w++) IOSleep(10);

    kern_return_t kr1 = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    kern_return_t kr2 = OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver",
        true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);

    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *resource = match ? IOService::waitForMatchingService(match, 10000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    if (!resource) resource = IOService::getResourceService();

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        snprintf(g_perseus_touch_diag, sizeof(g_perseus_touch_diag), "preModLoad fail kr1=0x%x kr2=0x%x", kr1, kr2);
        thread_terminate(current_thread());
        return;
    }
    perseus_touch_hid_static_init();
    kern_return_t mkr = OSMetaClass::postModLoad(handle);
    if (mkr != kOSReturnSuccess) {
        snprintf(g_perseus_touch_diag, sizeof(g_perseus_touch_diag), "postModLoad fail 0x%x", mkr);
        thread_terminate(current_thread());
        return;
    }

    IOMemoryDescriptor *tlmmDesc = IOMemoryDescriptor::withPhysicalAddress(kTlmmTouchBase, kTlmmTouchSize, kIODirectionInOut);
    IOMemoryMap *tlmmMap = tlmmDesc ? tlmmDesc->map(kIOMapInhibitCache) : nullptr;
    if (!tlmmMap || !tlmmMap->getVirtualAddress()) {
        snprintf(g_perseus_touch_diag, sizeof(g_perseus_touch_diag), "tlmm map fail");
        OSSafeReleaseNULL(tlmmMap);
        OSSafeReleaseNULL(tlmmDesc);
        thread_terminate(current_thread());
        return;
    }
    g_tlmm = reinterpret_cast<volatile uint8_t *>(tlmmMap->getVirtualAddress());

    // Power-cycle & RPMh avdd vote per perseus dtbo.img (disp_vddio GPIO 79 + pm8998_l28 / ldoa28 3300 mV)
    pin_cfg_out(kPinRst, 0);
    enable_gpio79_vddio();
    IOSleep(2);
    uint32_t ldoa28_addr = 0;
    int vrm_rc = vote_ldoa28_3v3(&ldoa28_addr);
    IOSleep(15);

    enum { kNone = 0, kFts = 1, kFocalTech = 2 } kind = kNone;
    for (int attempt = 0; attempt < 4 && kind == kNone; attempt++) {
        hw_reset_touch();
        uint8_t fts_buf[8] = {};
        const uint8_t fts_read = 0x86;
        uint8_t chip_id[8] = {};
        const uint8_t id_cmd[5] = {0xFA, 0x20, 0x00, 0x00, 0x00};
        if (i2c_write_read(0x49, id_cmd, sizeof(id_cmd), chip_id, 4)) {
            kind = kFts;
            for (int r = 0; r < 20; r++) {
                if (i2c_write_read(0x49, &fts_read, 1, fts_buf, 8) && fts_buf[0] == 0x03) break;
                IOSleep(5);
            }
            for (int d = 0; d < 16; d++) {
                uint8_t dummy[8] = {};
                if (!i2c_write_read(0x49, &fts_read, 1, dummy, 8) || dummy[0] == 0) break;
            }
            // Verified from stock perseus kernel:
            //   {0xA0, 0x00, 0x01} = Sense ON (setScanMode(0, 1))
            //   {0xC0, 0x09, 0x00, 0x00} = Enable finger report (0x00=enable, 0x01=disable)
            const uint8_t sense_on[3] = {0xA0, 0x00, 0x01};
            const uint8_t enable_finger[4] = {0xC0, 0x09, 0x00, 0x00};
            bool s_ok = i2c_write(0x49, sense_on, sizeof(sense_on));
            IOSleep(15);
            bool f_ok = i2c_write(0x49, enable_finger, sizeof(enable_finger));
            IOSleep(15);
            for (int d = 0; d < 16; d++) {
                uint8_t dummy[8] = {};
                if (!i2c_write_read(0x49, &fts_read, 1, dummy, 8) || dummy[0] == 0) break;
            }
            snprintf(g_ic_desc, sizeof(g_ic_desc),
                     "fts@49(v=%d:%x,id=%02x%02x,s=%d,%d,irq=%d)",
                     vrm_rc, (unsigned)ldoa28_addr, chip_id[0], chip_id[1],
                     s_ok ? 1 : 0, f_ok ? 1 : 0, pin_read(kPinIrq));
        } else {
            uint8_t ft_id = 0;
            const uint8_t id_reg = 0xA3;
            if (i2c_write_read(0x38, &id_reg, 1, &ft_id, 1)) {
                kind = kFocalTech;
                snprintf(g_ic_desc, sizeof(g_ic_desc), "ft@38(%02x,v=%d,irq=%d)", ft_id, vrm_rc, pin_read(kPinIrq));
            }
        }
    }

    if (kind == kNone) {
        snprintf(g_perseus_touch_diag, sizeof(g_perseus_touch_diag),
                 "noIC(v=%d:%x irq=%d sda=%d scl=%d) kr1=0x%x kr2=0x%x",
                 vrm_rc, (unsigned)ldoa28_addr, pin_read(kPinIrq), pin_read(kPinSda), pin_read(kPinScl), kr1, kr2);
        thread_terminate(current_thread());
        return;
    }

    registerInKernelTouchPersonality(false);

    IOService *hid = perseus_touch_hid_allocate();
    bool started = hid && resource && hid->init() && hid->attach(resource) && hid->start(resource);
    if (!started) {
        snprintf(g_perseus_touch_diag, sizeof(g_perseus_touch_diag), "%s hidStart fail res=%p", g_ic_desc, resource);
        OSSafeReleaseNULL(hid);
        thread_terminate(current_thread());
        return;
    }
    registerInKernelTouchPersonality(true);

    unsigned drv_cnt = 0;
    char top_cls[24] = "none";
    const OSMetaClass *ev_mc = OSMetaClass::getMetaClassWithName(OSSymbol::withCString("IOHIDEventDriver"));
    IORegistryEntry *iface = hid->getChildEntry(gIOServicePlane);
    IOService *iface_svc = OSDynamicCast(IOService, iface);
    if (iface_svc && gIOCatalogue) {
        SInt32 gen = 0;
        OSOrderedSet *cand = gIOCatalogue->findDrivers(iface_svc, &gen);
        if (cand) {
            drv_cnt = cand->getCount();
            if (OSDictionary *first = OSDynamicCast(OSDictionary, cand->getFirstObject())) {
                if (OSString *cs = OSDynamicCast(OSString, first->getObject("IOClass"))) {
                    snprintf(top_cls, sizeof(top_cls), "%s", cs->getCStringNoCopy());
                }
            }
            cand->release();
        }
    }
    snprintf(g_drv_desc, sizeof(g_drv_desc), "wait(mc=%d,cnt=%u,%s)", ev_mc ? 1 : 0, drv_cnt, top_cls);
    update_diag();

    thread_t guard = nullptr;
    if (kernel_thread_start(digitizerPairGuard, hid, &guard) == KERN_SUCCESS) thread_deallocate(guard);

    memset(g_contacts, 0, sizeof(g_contacts));
    uint32_t hb = 0;
    while (true) {
        bool irq_low = (pin_read(kPinIrq) == 0);
        bool any_down = false;
        for (int i = 0; i < 10; i++) {
            if (g_contacts[i].active) { any_down = true; break; }
        }
        hb++;
        if (irq_low || any_down || (hb % 10) == 0) {
            uint32_t prev_raw = g_raw_count;
            bool changed = (kind == kFts) ? poll_fts_0x49() : poll_focaltech_0x38();
            if (g_raw_count != prev_raw && g_raw_count <= 5) update_diag();
            if (changed) {
                emit_touch_report();
            }
            IOSleep(irq_low ? 2 : 4);
        } else {
            IOSleep(4);
        }
    }
}

extern "C" void start_perseus_touch(void) {
    thread_t th = nullptr;
    if (kernel_thread_start(perseus_touch_thread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
