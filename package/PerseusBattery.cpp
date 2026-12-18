// Pure UniXNU native AppleHDQGasGaugeControl / IOPMPowerSource battery driver
// for Xiaomi Mi MIX 3 (perseus: SDM845 + PM8998 + PMI8998).
//
// Architecture:
//   - Upper iOS layer: AppleHDQGasGaugeControl : PerseusBattery : IOPMPowerSource
//     plus AppleHDQGasGaugeControlUserClient (matches powerd + PLGasGaugeAgent/PLBatteryAgent).
//   - Lower hardware layer: Read-only SPMI PMIC Arbiter v5 observer channel polling
//     PMI8998 (SID 2) FG Gen3 (PPID 0x240/0x241) and SMB2 (PPID 0x210/0x213/0x214/0x216).
//   - Zero ADSP/GLINK dependency; PMI8998 hardware autonomously runs charging & AICL.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <stdint.h>
#include <string.h>
#include "PerseusSpmi.h"

extern "C" {
char g_perseus_batt_diag[96] = "init";
}

namespace {

// PMI8998 (SID 2) verified PPIDs from stock Xiaomi SDM845 DTBO
constexpr uint16_t kPpidSmb2Chgr   = 0x210U; // qcom,chgr@1000
constexpr uint16_t kPpidSmb2Batif  = 0x212U; // qcom,bat-if@1200
constexpr uint16_t kPpidSmb2Usbin  = 0x213U; // qcom,usb-chgpth@1300
constexpr uint16_t kPpidSmb2Dcin   = 0x214U; // qcom,dc-chgpth@1400 (Qi wireless)
constexpr uint16_t kPpidSmb2Misc   = 0x216U; // qcom,chgr-misc@1600
constexpr uint16_t kPpidFgBattSoc  = 0x240U; // qcom,fg-batt-soc@4000
constexpr uint16_t kPpidFgBattInfo = 0x241U; // qcom,fg-batt-info@4100

// SMB2 registers (verified against qcom_smb2.c)
constexpr uint8_t kRegChgrSts1   = 0x06U; // bits [2:0]: 0..4 chg, 5 term, 6 inhib, 7 dis
constexpr uint8_t kRegChgrSts2   = 0x07U; // bit5 OV, bit4 term_missing, bits[1:0] hot/cold
constexpr uint8_t kRegApsdResult = 0x08U; // bit6 QC3, bit5 QC2, bit4 FLOAT, bit3 DCP, bit2 CDP, bit1 OCP, bit0 SDP
constexpr uint8_t kRegTypecSts1  = 0x0BU; // bit7 RDSTD, bit6 RD1P5, bit5 RD3P0
constexpr uint8_t kRegIntRtSts   = 0x10U; // bit4 USBIN_PLUGIN / DCIN_PLUGIN
constexpr uint8_t kRegIclStatus  = 0x07U; // on PPID 0x216 (25 mA steps)

// FG Gen3 registers (verified against qpnp-fg-gen3.c)
constexpr uint8_t kRegFgMonotonicSoc  = 0x09U; // 2 bytes (0x09, 0x0A)
constexpr uint8_t kRegFgBattTempLsb   = 0x50U; // 2 bytes (0x50, 0x51), 10-bit 0.25 K
constexpr uint8_t kRegFgVbattLsb      = 0xA0U; // 2 bytes (0xA0, 0xA1), u16 * 122.070 uV
constexpr uint8_t kRegFgIbattLsb      = 0xA2U; // 2 bytes (0xA2, 0xA3), s16 * 488.281 uA

constexpr uint32_t kDesignCapacityMah = 3200U; // Xiaomi Mi MIX 3 typical 3200 mAh
constexpr uint32_t kPollFastTickMs     = 200U; // lightweight 2-byte USB/DC plug check
constexpr uint32_t kFullPollTicksNorm  = 10U;  // 10 * 200ms = 2.0s full FG/SMB2 poll
constexpr uint32_t kFullPollTicksGauge = 5U;   // 5 * 200ms  = 1.0s when PLGasGaugeAgent active

// AppleHDQGasGaugeControlUserClient shared ring layout (matches iOS PLGasGaugeAgent)
struct GaugeHeader {
    uint32_t write_index;
    uint32_t count;
    uint32_t capacity;
    uint32_t enabled;
    uint64_t reserved[2];
};

struct GaugeSample {
    int32_t current_ma;
    uint32_t reserved0;
    int64_t tv_sec;
    uint32_t tv_usec;
    uint32_t reserved1;
};

constexpr uint32_t kGaugeRingCapacity = 128U;
struct GaugeSharedPage {
    GaugeHeader header;
    GaugeSample samples[kGaugeRingCapacity];
};
static_assert(sizeof(GaugeSharedPage) <= 4096U, "GaugeSharedPage must fit in 4 KiB");

static uint32_t mapAdapterFamily(bool usbOnline, bool dcOnline, uint8_t apsd, uint8_t typec1) {
    if (!usbOnline && !dcOnline) return 0U;
    if (dcOnline && !usbOnline) return 0xe0004004U; // wireless / DC adapter
    if (apsd & 0x60U) return 0xe000400aU;          // QC 2.0 / 3.0 -> fast/PD family
    if (apsd & 0x08U) return 0xe0004004U;          // DCP
    if (apsd & 0x04U) return 0xe0004005U;          // CDP
    if (typec1 & 0x60U) return 0xe0004009U;        // Type-C 1.5A / 3.0A
    return 0xe0004004U;                            // Stable USB charger family (avoids SDP 0xe0004000 powerd bounce)
}

static bool spmiReadU16(uint16_t apid, uint8_t regLsb, uint16_t *out) {
    uint8_t lo = 0, hi = 0;
    if (!perseus_spmi_obs_read8(apid, regLsb, &lo, nullptr) ||
        !perseus_spmi_obs_read8(apid, static_cast<uint8_t>(regLsb + 1U), &hi, nullptr)) {
        return false;
    }
    *out = static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8);
    return true;
}

static uint64_t nowEpochSeconds(uint32_t *outUsec) {
    clock_sec_t sec = 0;
    clock_nsec_t nsec = 0;
    clock_get_calendar_nanotime(&sec, &nsec);
    if (outUsec) *outUsec = static_cast<uint32_t>(nsec / 1000U);
    return static_cast<uint64_t>(sec);
}

} // namespace

class PerseusBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(PerseusBattery)

protected:
    IOWorkLoop *workLoop = nullptr;
    IOTimerEventSource *pollTimer = nullptr;
    IOLock *gaugeLock = nullptr;
    IOBufferMemoryDescriptor *gaugeBuf = nullptr;
    GaugeSharedPage *gaugePage = nullptr;
    uint32_t gaugeUsers = 0;

    uint16_t apidChgr = kPerseusSpmiNoApid;
    uint16_t apidBatif = kPerseusSpmiNoApid;
    uint16_t apidUsbin = kPerseusSpmiNoApid;
    uint16_t apidDcin = kPerseusSpmiNoApid;
    uint16_t apidMisc = kPerseusSpmiNoApid;
    uint16_t apidFgSoc = kPerseusSpmiNoApid;
    uint16_t apidFgInfo = kPerseusSpmiNoApid;

    bool serviceRegistered = false;
    bool debouncedExternal = false;
    uint8_t acDropConfirm = 0;
    uint8_t plugSettleTicks = 0;   // 200ms ticks after plug-in (absorbs PD/QC VBUS renegotiation)
    uint8_t notChargingTicks = 0;  // consecutive full polls with chgState >= 6 while plugged
    uint8_t lastDipTicks = 0;      // peak consecutive VBUS-low ticks seen
    uint8_t extFlips = 0;          // debouncedExternal transitions
    uint8_t chgFlips = 0;          // isCharging transitions
    bool lastIsCharging = false;
    bool lastWasDc = false;
    uint32_t pollCount = 0;
    uint32_t fastTickCount = 0;
    uint64_t bootEpoch = 0;

    volatile int32_t lastVoltageMv = 3850;
    volatile int32_t lastCurrentMa = 0;
    volatile uint32_t lastPercent = 50;

    void setNum(const char *key, int64_t value, unsigned bits = 32) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(value), bits);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }

    void setFlag(const char *key, bool value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }

    void setStr(const char *key, const char *val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *s = OSString::withCString(val);
        if (sym && s) setPSProperty(sym, s);
        OSSafeReleaseNULL(s);
        OSSafeReleaseNULL(sym);
    }

    void appendGaugeSample(int32_t currentMa) {
        if (!gaugeLock || !gaugePage) return;
        uint32_t usec = 0;
        uint64_t sec = nowEpochSeconds(&usec);
        IOLockLock(gaugeLock);
        uint32_t idx = gaugePage->header.write_index % kGaugeRingCapacity;
        gaugePage->samples[idx].current_ma = currentMa;
        gaugePage->samples[idx].reserved0 = 0;
        gaugePage->samples[idx].tv_sec = static_cast<int64_t>(sec);
        gaugePage->samples[idx].tv_usec = usec;
        gaugePage->samples[idx].reserved1 = 0;
        gaugePage->header.write_index = (idx + 1U) % kGaugeRingCapacity;
        if (gaugePage->header.count < kGaugeRingCapacity) gaugePage->header.count++;
        IOLockUnlock(gaugeLock);
    }

    void pollHardware() {
        // Fast 2-byte plug check every 200ms for near-instant (<400ms) plug/unplug response
        uint8_t usbinRt = 0, dcinRt = 0;
        bool usbOk = (apidUsbin != kPerseusSpmiNoApid) &&
                     perseus_spmi_obs_read8(apidUsbin, kRegIntRtSts, &usbinRt, nullptr);
        bool dcOk  = (apidDcin != kPerseusSpmiNoApid) &&
                     perseus_spmi_obs_read8(apidDcin, kRegIntRtSts, &dcinRt, nullptr);
        bool usbOnline = usbOk && ((usbinRt & 0x10U) != 0U);
        bool dcOnline  = dcOk  && ((dcinRt  & 0x10U) != 0U);
        bool rawExternal = usbOnline || dcOnline;

        bool plugChanged = false;
        if (rawExternal) {
            lastWasDc = dcOnline && !usbOnline;
            if (!debouncedExternal) {
                debouncedExternal = true;
                plugSettleTicks = 30U; // 30 * 200ms = 6.0s plug-in settle grace window
                notChargingTicks = 0;
                extFlips++;
                plugChanged = true;
            } else if (plugSettleTicks > 0U) {
                plugSettleTicks--;
            }
            if (acDropConfirm > lastDipTicks) lastDipTicks = acDropConfirm;
            acDropConfirm = 0;
        } else if (debouncedExternal) {
            if (plugSettleTicks > 0U) plugSettleTicks--;
            acDropConfirm++;
            if (acDropConfirm > lastDipTicks) lastDipTicks = acDropConfirm;
            // Hardware-measured PC USB-A SDP/AICL dip is ~2.8s (14 ticks);
            // absorb up to 3.6s (18 ticks) during first 6s after plug-in,
            // while keeping steady-state unplug at 2 ticks (~0.3-0.4s).
            uint8_t needed = (plugSettleTicks > 0U) ? 18U : 2U;
            if (acDropConfirm >= needed) {
                debouncedExternal = false;
                acDropConfirm = 0;
                plugSettleTicks = 0;
                notChargingTicks = 0;
                extFlips++;
                plugChanged = true;
            }
        }

        fastTickCount++;
        uint32_t fullPeriod = (__atomic_load_n(&gaugeUsers, __ATOMIC_ACQUIRE) > 0U)
                            ? kFullPollTicksGauge : kFullPollTicksNorm;
        bool needFullPoll = !serviceRegistered || plugChanged || (fastTickCount >= fullPeriod);
        if (!needFullPoll) {
            if (pollTimer) pollTimer->setTimeoutMS(kPollFastTickMs);
            return;
        }
        fastTickCount = 0;

        uint8_t socRaw = 0, socRaw2 = 0;
        bool socOk = false;
        if (apidFgSoc != kPerseusSpmiNoApid) {
            for (int tries = 0; tries < 3; tries++) {
                if (perseus_spmi_obs_read8(apidFgSoc, kRegFgMonotonicSoc, &socRaw, nullptr) &&
                    perseus_spmi_obs_read8(apidFgSoc, static_cast<uint8_t>(kRegFgMonotonicSoc + 1U), &socRaw2, nullptr)) {
                    if (socRaw == socRaw2) {
                        socOk = true;
                        break;
                    }
                    socOk = true; // fallback if transitioning
                }
            }
        }

        uint16_t vRaw = 0, iRaw = 0, tRaw = 0;
        bool vOk = (apidFgInfo != kPerseusSpmiNoApid) && spmiReadU16(apidFgInfo, kRegFgVbattLsb, &vRaw);
        bool iOk = (apidFgInfo != kPerseusSpmiNoApid) && spmiReadU16(apidFgInfo, kRegFgIbattLsb, &iRaw);
        bool tOk = (apidFgInfo != kPerseusSpmiNoApid) && spmiReadU16(apidFgInfo, kRegFgBattTempLsb, &tRaw);

        uint8_t chgr1 = 0, chgr2 = 0, apsd = 0, typec1 = 0, iclRaw = 0;
        bool chgrOk = (apidChgr != kPerseusSpmiNoApid) &&
                      perseus_spmi_obs_read8(apidChgr, kRegChgrSts1, &chgr1, nullptr) &&
                      perseus_spmi_obs_read8(apidChgr, kRegChgrSts2, &chgr2, nullptr);
        if (usbOk) {
            perseus_spmi_obs_read8(apidUsbin, kRegApsdResult, &apsd, nullptr);
            perseus_spmi_obs_read8(apidUsbin, kRegTypecSts1, &typec1, nullptr);
        }
        bool iclOk  = (apidMisc != kPerseusSpmiNoApid) &&
                      perseus_spmi_obs_read8(apidMisc, kRegIclStatus, &iclRaw, nullptr);

        if (!socOk) {
            snprintf(g_perseus_batt_diag, sizeof(g_perseus_batt_diag),
                     "wait soc=%u inf=%u chg=%u usb=%u",
                     apidFgSoc, apidFgInfo, apidChgr, apidUsbin);
            if (pollTimer) pollTimer->setTimeoutMS(kPollFastTickMs);
            return;
        }

        uint32_t pct = (static_cast<uint32_t>(socRaw) * 100U + 127U) / 255U;
        if (pct > 100U) pct = 100U;

        uint32_t voltageMv = vOk ? static_cast<uint32_t>((static_cast<uint64_t>(vRaw) * 122070ULL) / 1000000ULL) : 3850U;
        if (voltageMv < 2500U || voltageMv > 5200U) voltageMv = static_cast<uint32_t>(lastVoltageMv);

        // PMI8998 FG Gen3 IBATT is discharge-positive; Apple IOPMPowerSource is charge-positive.
        int16_t iSigned = static_cast<int16_t>(iRaw);
        int32_t currentMa = iOk ? -static_cast<int32_t>((static_cast<int64_t>(iSigned) * 488281LL) / 1000000LL) : 0;

        // PMI8998 FG Gen3 BATT_TEMP is 11-bit unsigned in 0.25 K (MSB[2:0] << 8 | LSB[7:0])
        uint32_t tempRaw11 = ((static_cast<uint32_t>(tRaw >> 8) & 0x07U) << 8) | (tRaw & 0xFFU);
        int32_t tempCentiC = static_cast<int32_t>(tempRaw11) * 25 - 27315;
        bool tempValid = tOk && tempCentiC >= -4000 && tempCentiC <= 9000;

        bool external = debouncedExternal;

        uint8_t chgState = chgrOk ? (chgr1 & 0x07U) : 7U;
        bool healthFault = chgrOk && ((chgr2 & 0x20U) != 0U);
        if (!external) {
            notChargingTicks = 0;
        } else if (chgrOk && chgState <= 4U) {
            notChargingTicks = 0;
        } else if (chgrOk && chgState >= 6U) {
            if (notChargingTicks < 10U) notChargingTicks++;
        }
        bool chargeInhibited = external && chgrOk && (chgState == 6U) && (notChargingTicks >= 3U);
        bool fullyCharged = external && (pct >= 98U) && ((chgrOk && chgState == 5U) || (pct >= 100U && chgState >= 5U));
        // Keep IsCharging steady through brief APSD/QC/PD buck-off transitions (< 6s)
        bool isCharging = external && !fullyCharged && !healthFault && (notChargingTicks < 3U);
        if (isCharging != lastIsCharging) {
            lastIsCharging = isCharging;
            chgFlips++;
        }

        uint32_t iclMa = iclOk ? (static_cast<uint32_t>(iclRaw) * 25U) : (external ? 500U : 0U);
        if (external && iclMa < 500U) iclMa = 500U;
        uint32_t adapterMv = external ? ((apsd & 0x60U) ? 9000U : 5000U) : 0U;
        uint32_t adapterWatts = external ? ((adapterMv * iclMa) / 1000000U) : 0U;
        if (external && adapterWatts < 5U) adapterWatts = 5U;
        uint32_t adapterFamily = mapAdapterFamily(external && !lastWasDc, external && lastWasDc, apsd, typec1);

        __atomic_store_n(&lastVoltageMv, static_cast<int32_t>(voltageMv), __ATOMIC_RELEASE);
        __atomic_store_n(&lastCurrentMa, currentMa, __ATOMIC_RELEASE);
        __atomic_store_n(&lastPercent, pct, __ATOMIC_RELEASE);
        appendGaugeSample(currentMa);

        uint32_t rawMah = (kDesignCapacityMah * pct) / 100U;
        uint64_t nowSec = nowEpochSeconds(nullptr);
        if (!bootEpoch && nowSec > 0) bootEpoch = nowSec;

        // Publish core IOPMPowerSource properties
        setBatteryInstalled(true);
        setExternalConnected(external);
        setExternalChargeCapable(external && !chargeInhibited);
        setIsCharging(isCharging);
        setAtWarnLevel(!external && pct <= 10U);
        setAtCriticalLevel(!external && pct <= 2U);
        setCurrentCapacity(pct);
        setMaxCapacity(100U);
        setVoltage(voltageMv);
        setAmperage(currentMa);
        setCycleCount(1U);
        setTimeRemaining(0xffff);
        setAdapterInfo(static_cast<int>(adapterWatts));

        // Extended Apple iOS properties (powerd / SpringBoard / Settings > Battery)
        setFlag("AppleRawExternalConnected", external);
        setFlag("FullyCharged", fullyCharged);
        setNum("InstantAmperage", currentMa);
        if (tempValid) setNum("Temperature", tempCentiC);
        setNum("AppleRawCurrentCapacity", rawMah);
        setNum("AppleRawMaxCapacity", kDesignCapacityMah);
        setNum("NominalChargeCapacity", kDesignCapacityMah);
        setNum("DesignCapacity", kDesignCapacityMah);
        setNum("MaximumCapacityPercent", 100);
        setNum("PermanentFailureStatus", 0);
        setStr(kIOPMPSBatteryHealthKey, healthFault ? "Check Battery" : "Good");

        if (nowSec > 0) {
            setNum("UpdateTime", static_cast<int64_t>(nowSec), 64);
            setNum("UserVisiblePathUpdated", static_cast<int64_t>(nowSec), 64);
            setNum("FullPathUpdated", static_cast<int64_t>(nowSec), 64);
            if (bootEpoch > 0) setNum("BootPathUpdated", static_cast<int64_t>(bootEpoch), 64);
        }

        if (OSDictionary *bdata = OSDictionary::withCapacity(6)) {
            auto putN = [&](const char *k, uint32_t v) {
                if (OSNumber *n = OSNumber::withNumber(v, 32)) { bdata->setObject(k, n); n->release(); }
            };
            putN("DesignCapacity", kDesignCapacityMah);
            putN("NominalChargeCapacity", kDesignCapacityMah);
            putN("FullChargeCapacity", kDesignCapacityMah);
            putN("CycleCount", 1U);
            putN("PermanentFailureStatus", 0U);
            putN("StateOfCharge", pct);
            if (const OSSymbol *sym = OSSymbol::withCString("BatteryData")) {
                setPSProperty(sym, bdata);
                sym->release();
            }
            bdata->release();
        }

        if (OSDictionary *cdata = OSDictionary::withCapacity(3)) {
            auto putN = [&](const char *k, uint32_t v) {
                if (OSNumber *n = OSNumber::withNumber(v, 32)) { cdata->setObject(k, n); n->release(); }
            };
            putN("IsCharging", isCharging ? 1U : 0U);
            putN("NotChargingReason", chargeInhibited ? 1U : 0U);
            putN("SlowChargingReason", 0U);
            if (const OSSymbol *sym = OSSymbol::withCString("ChargerData")) {
                setPSProperty(sym, cdata);
                sym->release();
            }
            cdata->release();
        }

        if (OSDictionary *adapter = OSDictionary::withCapacity(5)) {
            if (OSNumber *fam = OSNumber::withNumber(adapterFamily, 32)) {
                adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fam);
                fam->release();
            }
            if (external) {
                if (OSNumber *w = OSNumber::withNumber(adapterWatts, 32)) { adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release(); }
                if (OSNumber *mv = OSNumber::withNumber(adapterMv, 32)) { adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv); mv->release(); }
                if (OSNumber *ma = OSNumber::withNumber(iclMa, 32)) { adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma); ma->release(); }
            }
            if (const OSSymbol *sym = OSSymbol::withCString(kIOPMPSAdapterDetailsKey)) {
                setPSProperty(sym, adapter);
                sym->release();
            }
            adapter->release();
        }

        // Defer registerService() until first valid SOC so powerd never sees 0%
        if (!serviceRegistered) {
            if (const OSSymbol *ser = OSSymbol::withCString("PERSEUS-BAT-0001")) {
                setSerial(const_cast<OSSymbol *>(ser));
                ser->release();
            }
            serviceRegistered = true;
            registerService();
            IOLog("PerseusBattery: registered AppleHDQGasGaugeControl (%u%% %umV %dmA ext=%d chg=%d)\n",
                  pct, voltageMv, currentMa, external ? 1 : 0, isCharging ? 1 : 0);
        }
        updateStatus();

        pollCount++;
        if (tempValid) {
            snprintf(g_perseus_batt_diag, sizeof(g_perseus_batt_diag),
                     "%u%% %umV %dmA %dC s=%u e=%u c=%u d=%u",
                     pct, voltageMv, currentMa, tempCentiC / 100,
                     chgState, extFlips, chgFlips, lastDipTicks);
        } else {
            snprintf(g_perseus_batt_diag, sizeof(g_perseus_batt_diag),
                     "%u%% %umV %dmA t%04x s=%u u=%d d=%d",
                     pct, voltageMv, currentMa, tRaw,
                     chgState, usbOnline ? 1 : 0, dcOnline ? 1 : 0);
        }
        if (pollCount <= 3) {
            IOLog("PERSEUS BAT: %s (raw soc=%02x v=%04x i=%04x t=%04x c1=%02x apsd=%02x)\n",
                  g_perseus_batt_diag, socRaw, vRaw, iRaw, tRaw, chgr1, apsd);
        }

        if (pollTimer) {
            pollTimer->setTimeoutMS(kPollFastTickMs);
        }
    }

    static void pollAction(OSObject *owner, IOTimerEventSource *) {
        PerseusBattery *self = OSDynamicCast(PerseusBattery, owner);
        if (self) self->pollHardware();
    }

public:
    bool startBattery() {
        if (!perseus_spmi_init()) {
            snprintf(g_perseus_batt_diag, sizeof(g_perseus_batt_diag), "spmi_init_fail");
            return false;
        }
        apidChgr   = perseus_spmi_find_apid(kPpidSmb2Chgr, nullptr);
        apidBatif  = perseus_spmi_find_apid(kPpidSmb2Batif, nullptr);
        apidUsbin  = perseus_spmi_find_apid(kPpidSmb2Usbin, nullptr);
        apidDcin   = perseus_spmi_find_apid(kPpidSmb2Dcin, nullptr);
        apidMisc   = perseus_spmi_find_apid(kPpidSmb2Misc, nullptr);
        apidFgSoc  = perseus_spmi_find_apid(kPpidFgBattSoc, nullptr);
        apidFgInfo = perseus_spmi_find_apid(kPpidFgBattInfo, nullptr);

        gaugeLock = IOLockAlloc();
        gaugeBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, 4096, 4096);
        if (gaugeBuf) {
            gaugePage = static_cast<GaugeSharedPage *>(gaugeBuf->getBytesNoCopy());
            if (gaugePage) {
                memset(gaugePage, 0, 4096);
                gaugePage->header.capacity = kGaugeRingCapacity;
            }
        }

        workLoop = IOWorkLoop::workLoop();
        pollTimer = IOTimerEventSource::timerEventSource(this, &PerseusBattery::pollAction);
        if (!workLoop || !pollTimer || workLoop->addEventSource(pollTimer) != kIOReturnSuccess) {
            snprintf(g_perseus_batt_diag, sizeof(g_perseus_batt_diag), "wl_fail");
            return false;
        }

        IOLog("PerseusBattery: APIDs soc=%u info=%u chg=%u usb=%u dc=%u misc=%u\n",
              apidFgSoc, apidFgInfo, apidChgr, apidUsbin, apidDcin, apidMisc);
        pollTimer->setTimeoutMS(100);
        return true;
    }

    IOMemoryDescriptor *getGaugeMemory() const { return gaugeBuf; }
    int32_t getVoltageMv() const { return __atomic_load_n(&lastVoltageMv, __ATOMIC_ACQUIRE); }
    int32_t getCurrentMa() const { return __atomic_load_n(&lastCurrentMa, __ATOMIC_ACQUIRE); }
    uint32_t getDesignMah() const { return kDesignCapacityMah; }

    void setGaugeLogging(bool enable) {
        if (enable) {
            __atomic_fetch_add(&gaugeUsers, 1U, __ATOMIC_ACQ_REL);
            if (gaugePage) gaugePage->header.enabled = 1U;
        } else {
            uint32_t prev = __atomic_load_n(&gaugeUsers, __ATOMIC_ACQUIRE);
            if (prev > 0U && __atomic_fetch_sub(&gaugeUsers, 1U, __ATOMIC_ACQ_REL) == 1U) {
                if (gaugePage) gaugePage->header.enabled = 0U;
            }
        }
    }
};
OSDefineMetaClassAndStructors(PerseusBattery, IOPMPowerSource)

class AppleHDQGasGaugeControlUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleHDQGasGaugeControlUserClient)

    PerseusBattery *provider = nullptr;
    bool loggingActive = false;

public:
    bool start(IOService *p) override {
        if (!IOUserClient::start(p)) return false;
        provider = OSDynamicCast(PerseusBattery, p);
        return provider != nullptr;
    }

    IOReturn clientClose(void) override {
        if (loggingActive && provider) {
            provider->setGaugeLogging(false);
            loggingActive = false;
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (type != 0 || !provider || !memory) return kIOReturnUnsupported;
        IOMemoryDescriptor *mem = provider->getGaugeMemory();
        if (!mem) return kIOReturnNoMemory;
        mem->retain();
        *memory = mem;
        if (options) *options = 0;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!provider || !args) return kIOReturnBadArgument;
        switch (selector) {
        case 2: // Gas gauge config struct (0x160 bytes, capacity at +0x9c)
            if (args->structureOutput && args->structureOutputSize >= 0x160U) {
                memset(args->structureOutput, 0, args->structureOutputSize);
                uint32_t cap = provider->getDesignMah();
                memcpy(static_cast<uint8_t *>(args->structureOutput) + 0x9c, &cap, sizeof(cap));
                return kIOReturnSuccess;
            }
            return kIOReturnBadArgument;
        case 3: // Enable/disable 1 Hz gas-gauge logging
            if (args->scalarInputCount >= 1 && args->scalarInput) {
                bool want = args->scalarInput[0] != 0;
                if (want != loggingActive) {
                    loggingActive = want;
                    provider->setGaugeLogging(want);
                }
                return kIOReturnSuccess;
            }
            return kIOReturnBadArgument;
        case 8: // Register read (0x08 = Voltage mV, 0x14 = InstantAmperage mA)
            if (args->scalarInputCount >= 1 && args->scalarInput &&
                args->scalarOutputCount >= 1 && args->scalarOutput) {
                uint64_t reg = args->scalarInput[0];
                if (reg == 0x08ULL) args->scalarOutput[0] = static_cast<uint64_t>(provider->getVoltageMv());
                else if (reg == 0x14ULL) args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(provider->getCurrentMa()));
                else args->scalarOutput[0] = 0ULL;
                return kIOReturnSuccess;
            }
            return kIOReturnBadArgument;
        default:
            return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(AppleHDQGasGaugeControlUserClient, IOUserClient)

class AppleHDQGasGaugeControl : public PerseusBattery {
    OSDeclareDefaultStructors(AppleHDQGasGaugeControl)

public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override {
        if (!handler) return kIOReturnBadArgument;
        AppleHDQGasGaugeControlUserClient *uc = OSTypeAlloc(AppleHDQGasGaugeControlUserClient);
        if (!uc) return kIOReturnNoMemory;
        if (!uc->initWithTask(owningTask, securityID, type, properties) ||
            !uc->attach(this) || !uc->start(this)) {
            uc->release();
            return kIOReturnError;
        }
        *handler = uc;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(AppleHDQGasGaugeControl, PerseusBattery)

extern "C" void perseus_battery_start(void) {
    AppleHDQGasGaugeControl *batt = OSTypeAlloc(AppleHDQGasGaugeControl);
    if (!batt || !batt->init() || !batt->attach(IOService::getPlatform())) {
        if (batt) batt->release();
        snprintf(g_perseus_batt_diag, sizeof(g_perseus_batt_diag), "alloc_fail");
        return;
    }
    if (!batt->startBattery()) {
        batt->detach(IOService::getPlatform());
        batt->release();
        return;
    }
    batt->release(); // platform attachment retains it
}
