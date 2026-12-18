// Clean SDM845 (perseus) UFSHCI 2.1 multi-window IOBlockStorageDevice for UniXNU mainline
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <machine/machine_routines.h>
#include <kern/clock.h>

extern "C" {
volatile uint32_t g_perseus_ufs_rd_cnt = 0;
volatile uint32_t g_perseus_ufs_wr_cnt = 0;
volatile uint32_t g_perseus_ufs_sy_cnt = 0;
volatile uint64_t g_perseus_ufs_rd_us = 0;
volatile uint64_t g_perseus_ufs_wr_us = 0;
volatile uint64_t g_perseus_ufs_sy_us = 0;
volatile uint32_t g_perseus_ufs_max_ms = 0;
}
static inline uint64_t ufs_now_us(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

extern "C" {
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
}

static constexpr uint64_t kUfsHcPhys       = 0x01d84000ULL;
static constexpr size_t   kUfsHcSize       = 0x3000;
static constexpr uint32_t kUfsBlockSize    = 4096;
static constexpr uint64_t kUserdataLbaBase = 0x2e0000ULL;   // MIX 3 LUN 0 userdata start LBA (4K blocks)
static constexpr uint32_t kMaxChunkBlocks  = 64;            // 256 KiB per SCSI command
static constexpr size_t   kDmaTotalBytes   = 512 * 1024;
static constexpr size_t   kUtrlOff         = 0x0000;
static constexpr size_t   kUcdOff          = 0x1000;
static constexpr size_t   kRespOff         = 0x0080;
static constexpr size_t   kPrdtOff         = 0x0100;
static constexpr size_t   kBounceOff       = 0x2000;

static inline void dcache_clean(const void *addr, size_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t e = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
    for (; p < e; p += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void dcache_clean_inval(const void *addr, size_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t e = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
    for (; p < e; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// Shared UFSHCI controller state (single slot 0, serialized via gIoLock)
static uintptr_t gHcBase = 0;
static IOBufferMemoryDescriptor *gDmaDesc = nullptr;
static uint8_t *gDmaVirt = nullptr;
static uint64_t gDmaPhys = 0;
static IOLock *gIoLock = nullptr;
static uint8_t gTaskTag = 1;
extern "C" uint32_t g_perseus_hfs_attrs_pre = 0;
extern "C" uint32_t g_perseus_hfs_attrs_post = 0;
static bool gOnline = false;

static inline uint32_t r32(uint32_t off) {
    uint32_t v = *(volatile uint32_t *)(gHcBase + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline void w32(uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(gHcBase + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static IOReturn ufsRwRaw(uint8_t lun, uint64_t lba, uint32_t nblks, bool isWrite) {
    if (!gOnline || nblks == 0 || nblks > kMaxChunkBlocks) return kIOReturnBadArgument;
    uint64_t t0 = ufs_now_us();
    const uint32_t byteLen = nblks * kUfsBlockSize;

    uint8_t *utrd = gDmaVirt + kUtrlOff;
    uint8_t *ucd  = gDmaVirt + kUcdOff;
    uint8_t *resp = ucd + kRespOff;
    uint8_t *prdt = ucd + kPrdtOff;
    uint8_t *buf  = gDmaVirt + kBounceOff;

    memset(utrd, 0, 32);
    memset(ucd,  0, 32);
    memset(resp, 0, 32);
    memset(prdt, 0, 16);

    uint8_t tag = gTaskTag++;
    if (gTaskTag == 0) gTaskTag = 1;
    ucd[0] = 0x01;
    ucd[1] = isWrite ? 0x20 : 0x40;
    ucd[2] = lun;
    ucd[3] = tag;
    ucd[12] = (uint8_t)(byteLen >> 24);
    ucd[13] = (uint8_t)(byteLen >> 16);
    ucd[14] = (uint8_t)(byteLen >> 8);
    ucd[15] = (uint8_t)(byteLen);
    ucd[16] = isWrite ? 0x2A : 0x28;
    ucd[18] = (uint8_t)(lba >> 24);
    ucd[19] = (uint8_t)(lba >> 16);
    ucd[20] = (uint8_t)(lba >> 8);
    ucd[21] = (uint8_t)(lba);
    ucd[23] = (uint8_t)(nblks >> 8);
    ucd[24] = (uint8_t)(nblks);

    uint64_t dataPhys = gDmaPhys + kBounceOff;
    *(uint32_t *)(prdt + 0)  = (uint32_t)(dataPhys & 0xFFFFFFFFULL);
    *(uint32_t *)(prdt + 4)  = (uint32_t)(dataPhys >> 32);
    *(uint32_t *)(prdt + 8)  = 0;
    *(uint32_t *)(prdt + 12) = byteLen - 1;

    uint32_t dd = isWrite ? 1U : 2U;
    *(uint32_t *)(utrd + 0)  = (1U << 28) | (dd << 25) | (1U << 24);
    *(uint32_t *)(utrd + 8)  = 0x0F;
    uint64_t ucdPhys = gDmaPhys + kUcdOff;
    *(uint32_t *)(utrd + 16) = (uint32_t)(ucdPhys & 0xFFFFFFFFULL);
    *(uint32_t *)(utrd + 20) = (uint32_t)(ucdPhys >> 32);
    *(uint32_t *)(utrd + 24) = ((uint32_t)(kRespOff / 4) << 16) | (uint32_t)(32 / 4);
    *(uint32_t *)(utrd + 28) = ((uint32_t)(kPrdtOff / 4) << 16) | 1U;

    dcache_clean(utrd, 32);
    dcache_clean(ucd, 0x200);
    if (isWrite) {
        dcache_clean(buf, byteLen);
    } else {
        dcache_clean_inval(buf, byteLen);
    }

    w32(0x20, 0xFFFFFFFFU);
    w32(0x58, 1U);

    for (uint32_t i = 0; i < 500000; i++) {
        if ((r32(0x58) & 1U) == 0) break;
        IODelay(1);
    }
    if ((r32(0x58) & 1U) != 0) {
        IOLog("PerseusUfs: timeout lba=%llu n=%u wr=%d IS=0x%x\n",
              (unsigned long long)lba, nblks, isWrite ? 1 : 0, r32(0x20));
        return kIOReturnTimeout;
    }

    dcache_clean_inval(utrd, 32);
    dcache_clean_inval(resp, 32);
    if (!isWrite) dcache_clean_inval(buf, byteLen);

    uint32_t ocs = *(volatile uint32_t *)(utrd + 8) & 0xFFU;
    if (ocs != 0) {
        IOLog("PerseusUfs: OCS=0x%x lba=%llu n=%u wr=%d\n", ocs, (unsigned long long)lba, nblks, isWrite ? 1 : 0);
        return kIOReturnIOError;
    }
    uint64_t dt = ufs_now_us() - t0;
    if (isWrite) {
        __atomic_add_fetch(&g_perseus_ufs_wr_cnt, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_perseus_ufs_wr_us, dt, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&g_perseus_ufs_rd_cnt, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_perseus_ufs_rd_us, dt, __ATOMIC_RELAXED);
    }
    uint32_t ms = (uint32_t)(dt / 1000ULL);
    if (ms > g_perseus_ufs_max_ms) g_perseus_ufs_max_ms = ms;
    return kIOReturnSuccess;
}

static IOReturn ufsSyncCache(uint8_t lun) {
    if (!gOnline) return kIOReturnNotReady;
    uint64_t t0 = ufs_now_us();

    uint8_t *utrd = gDmaVirt + kUtrlOff;
    uint8_t *ucd  = gDmaVirt + kUcdOff;
    uint8_t *resp = ucd + kRespOff;

    memset(utrd, 0, 32);
    memset(ucd,  0, 32);
    memset(resp, 0, 32);

    uint8_t tag = gTaskTag++;
    if (gTaskTag == 0) gTaskTag = 1;
    ucd[0] = 0x01; // Command UPIU
    ucd[1] = 0x00; // No data phase
    ucd[2] = lun;
    ucd[3] = tag;
    ucd[16] = 0x35; // SYNCHRONIZE CACHE (10)

    *(uint32_t *)(utrd + 0)  = (1U << 28) | (1U << 24); // dd = 0 (no data), interrupt/UFS cmd
    *(uint32_t *)(utrd + 8)  = 0x0F;
    uint64_t ucdPhys = gDmaPhys + kUcdOff;
    *(uint32_t *)(utrd + 16) = (uint32_t)(ucdPhys & 0xFFFFFFFFULL);
    *(uint32_t *)(utrd + 20) = (uint32_t)(ucdPhys >> 32);
    *(uint32_t *)(utrd + 24) = ((uint32_t)(kRespOff / 4) << 16) | (uint32_t)(32 / 4);
    *(uint32_t *)(utrd + 28) = ((uint32_t)(kPrdtOff / 4) << 16) | 0U;

    dcache_clean(utrd, 32);
    dcache_clean(ucd, 0x100);

    w32(0x20, 0xFFFFFFFFU);
    w32(0x58, 1U);

    for (uint32_t i = 0; i < 500000; i++) {
        if ((r32(0x58) & 1U) == 0) break;
        IODelay(1);
    }
    if ((r32(0x58) & 1U) != 0) {
        IOLog("PerseusUfs: sync timeout IS=0x%x\n", r32(0x20));
        return kIOReturnTimeout;
    }

    dcache_clean_inval(utrd, 32);
    dcache_clean_inval(resp, 32);
    uint32_t ocs = *(volatile uint32_t *)(utrd + 8) & 0xFFU;
    if (ocs != 0) {
        IOLog("PerseusUfs: sync OCS=0x%x\n", ocs);
        return kIOReturnIOError;
    }
    uint64_t dt = ufs_now_us() - t0;
    __atomic_add_fetch(&g_perseus_ufs_sy_cnt, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_perseus_ufs_sy_us, dt, __ATOMIC_RELAXED);
    uint32_t ms = (uint32_t)(dt / 1000ULL);
    if (ms > g_perseus_ufs_max_ms) g_perseus_ufs_max_ms = ms;
    return kIOReturnSuccess;
}

static bool initSharedUfsController(void) {
    if (gOnline) return true;
    gIoLock = IOLockAlloc();
    if (!gIoLock) return false;

    gHcBase = (uintptr_t)ml_io_map(kUfsHcPhys, kUfsHcSize);
    if (!gHcBase) return false;

    uint32_t hce = r32(0x34);
    uint32_t hcs = r32(0x30);
    IOLog("PerseusUfs: HC mapped va=0x%llx HCE=0x%x HCS=0x%x\n",
          (unsigned long long)gHcBase, hce, hcs);
    if ((hce & 1U) == 0 || (hcs & 1U) == 0) return false;

    gDmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        kDmaTotalBytes,
        0x0000FFFFFFFFF000ULL);
    if (!gDmaDesc || gDmaDesc->prepare() != kIOReturnSuccess) return false;

    gDmaVirt = (uint8_t *)gDmaDesc->getBytesNoCopy();
    IOByteCount segLen = 0;
    gDmaPhys = gDmaDesc->getPhysicalSegment(0, &segLen);
    if (!gDmaVirt || !gDmaPhys || segLen < kDmaTotalBytes) return false;
    memset(gDmaVirt, 0, kDmaTotalBytes);
    dcache_clean(gDmaVirt, kDmaTotalBytes);

    w32(0x60, 0);
    for (int i = 0; i < 10000 && (r32(0x60) & 1U); i++) IODelay(1);
    uint64_t utrlPhys = gDmaPhys + kUtrlOff;
    w32(0x50, (uint32_t)(utrlPhys & 0xFFFFFFFFULL));
    w32(0x54, (uint32_t)(utrlPhys >> 32));
    w32(0x24, 0);
    w32(0x20, 0xFFFFFFFFU);
    w32(0x60, 1U);
    gOnline = true;
    return true;
}

class PerseusUfsBlockDevice : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(PerseusUfsBlockDevice)

private:
    static constexpr uint64_t kLogicalBlockSize = 512;
    uint64_t winLbaBase = kUserdataLbaBase;
    uint64_t winUfsBlocks = 0;
    uint64_t winLogicalBlocks = 0;
    bool winReadOnly = true;
    const char *winName = "MIX3 UFS";

public:
    void configureWindow(const char *name, uint64_t offsetBytes, uint64_t sizeBytes, bool readOnly) {
        winName = name;
        winLbaBase = kUserdataLbaBase + (offsetBytes / kUfsBlockSize);
        winUfsBlocks = sizeBytes / kUfsBlockSize;
        winLogicalBlocks = winUfsBlocks * (kUfsBlockSize / kLogicalBlockSize);
        winReadOnly = readOnly;
    }

    bool start(IOService *provider) override {
        if (!IOBlockStorageDevice::start(provider)) return false;
        if (!initSharedUfsController()) return false;

        if (!winReadOnly) {
            IOLockLock(gIoLock);
            if (ufsRwRaw(0, winLbaBase + 5, 1, false) == kIOReturnSuccess) {
                uint8_t *vh = gDmaVirt + kBounceOff + 1024;
                if (vh[0] == 'H' && (vh[1] == '+' || vh[1] == 'X')) {
                    uint32_t attrs = ((uint32_t)vh[4] << 24) | ((uint32_t)vh[5] << 16) |
                                     ((uint32_t)vh[6] << 8) | (uint32_t)vh[7];
                    /* Clear the software-lock (0x8000) and inconsistent (0x800) bits,
                     * but PRESERVE bit 0x100 (kHFSVolumeUnmountedBit): clearing 0x100
                     * made HFS+ skip journal replay and roll back recent app metadata
                     * after any unclean power-off. A dirty volume (0x100 clear) now
                     * keeps 0x100 clear so hfs.kext can replay its journal. */
                    uint32_t clean = attrs & ~0x00008800U;
                    g_perseus_hfs_attrs_pre = attrs;
                    g_perseus_hfs_attrs_post = clean;
                    if (clean != attrs) {
                        vh[4] = (uint8_t)(clean >> 24);
                        vh[5] = (uint8_t)(clean >> 16);
                        vh[6] = (uint8_t)(clean >> 8);
                        vh[7] = (uint8_t)(clean);
                        if (ufsRwRaw(0, winLbaBase + 5, 1, true) == kIOReturnSuccess) {
                            IOLog("PerseusUfs: HFS+ attrs 0x%x -> 0x%x (unmounted=%u)\n",
                                  attrs, clean, (clean & 0x100U) ? 1u : 0u);
                        }
                    }
                }
            }
            IOLockUnlock(gIoLock);
        }

        if (OSDictionary *proto = OSDictionary::withCapacity(2)) {
            setProperty("Protocol Characteristics", proto);
            proto->release();
        }
        if (OSDictionary *devChar = OSDictionary::withCapacity(2)) {
            if (OSString *ssd = OSString::withCString(kIOPropertyMediumTypeSolidStateKey)) {
                devChar->setObject(kIOPropertyMediumTypeKey, ssd);
                ssd->release();
            }
            setProperty(kIOPropertyDeviceCharacteristicsKey, devChar);
            devChar->release();
        }
        registerService();
        IOLog("PerseusUfs: registered %s (@ 0x%llx, %llu 4K blocks, %s)\n",
              winName, (unsigned long long)winLbaBase, (unsigned long long)winUfsBlocks,
              winReadOnly ? "RO" : "RW");
        return true;
    }

    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override {
        if (!buffer || !nblks || block >= winLogicalBlocks || nblks > winLogicalBlocks - block) {
            if (completion && completion->action)
                completion->action(completion->target, completion->parameter, kIOReturnBadArgument, 0);
            return kIOReturnBadArgument;
        }
        bool isWrite = (buffer->getDirection() == kIODirectionOut);
        if (isWrite && winReadOnly) {
            if (completion && completion->action)
                completion->action(completion->target, completion->parameter, kIOReturnNotWritable, 0);
            return kIOReturnNotWritable;
        }
        uint64_t totalBytes = nblks * kLogicalBlockSize;
        uint64_t byteOff = block * kLogicalBlockSize;
        uint64_t doneBytes = 0;
        IOReturn rc = kIOReturnSuccess;
        IOLockLock(gIoLock);
        while (doneBytes < totalBytes) {
            uint64_t curByte = byteOff + doneBytes;
            uint64_t ufsLba = curByte / kUfsBlockSize;
            uint32_t inBlockOff = (uint32_t)(curByte % kUfsBlockSize);
            uint64_t remBytes = totalBytes - doneBytes;
            uint32_t maxBytes = kMaxChunkBlocks * kUfsBlockSize - inBlockOff;
            uint32_t copyBytes = (remBytes > maxBytes) ? maxBytes : (uint32_t)remBytes;
            uint32_t ufsBlks = (inBlockOff + copyBytes + kUfsBlockSize - 1) / kUfsBlockSize;
            uint8_t *buf = gDmaVirt + kBounceOff;
            if (isWrite) {
                if (inBlockOff != 0 || ((inBlockOff + copyBytes) % kUfsBlockSize) != 0) {
                    rc = ufsRwRaw(0, winLbaBase + ufsLba, ufsBlks, false);
                    if (rc != kIOReturnSuccess) break;
                }
                if (buffer->readBytes(doneBytes, buf + inBlockOff, copyBytes) != copyBytes) { rc = kIOReturnIOError; break; }
                rc = ufsRwRaw(0, winLbaBase + ufsLba, ufsBlks, true);
                if (rc != kIOReturnSuccess) break;
            } else {
                rc = ufsRwRaw(0, winLbaBase + ufsLba, ufsBlks, false);
                if (rc != kIOReturnSuccess) break;
                if (buffer->writeBytes(doneBytes, buf + inBlockOff, copyBytes) != copyBytes) { rc = kIOReturnIOError; break; }
            }
            doneBytes += copyBytes;
        }
        IOLockUnlock(gIoLock);
        if (completion && completion->action)
            completion->action(completion->target, completion->parameter, rc, doneBytes);
        return kIOReturnSuccess;
    }

    IOReturn doEjectMedia(void) override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *cap, UInt32 maxCount) const override {
        if (cap && maxCount > 0) cap[0] = winLogicalBlocks * kLogicalBlockSize;
        return 1;
    }
    IOReturn doSynchronizeCache(void) override {
        if (winReadOnly || !gIoLock) return kIOReturnSuccess;
        IOLockLock(gIoLock);
        IOReturn rc = ufsSyncCache(0);
        IOLockUnlock(gIoLock);
        return rc;
    }
    char *getVendorString(void) override { return (char *)"Xiaomi"; }
    char *getProductString(void) override { return (char *)winName; }
    char *getRevisionString(void) override { return (char *)"1.0"; }
    char *getAdditionalDeviceInfoString(void) override { return (char *)"SDM845"; }
    IOReturn reportBlockSize(UInt64 *blockSize) override { *blockSize = kLogicalBlockSize; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *isEjectable) override { *isEjectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *maxBlock) override { *maxBlock = winLogicalBlocks - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *mediaPresent, bool *changedState) override {
        *mediaPresent = gOnline; *changedState = false; return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *isRemovable) override { *isRemovable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *isWriteProtected) override { *isWriteProtected = winReadOnly; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = true; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
};

OSDefineMetaClassAndStructors(PerseusUfsBlockDevice, IOBlockStorageDevice)

extern "C" IOService *perseus_ufs_create_window(const char *name, uint64_t offBytes, uint64_t sizeBytes, int readOnly) {
    PerseusUfsBlockDevice *dev = new PerseusUfsBlockDevice;
    if (dev) dev->configureWindow(name, offBytes, sizeBytes, readOnly != 0);
    return dev;
}

extern "C" void perseus_ufs_sync_now(void) {
    if (!gOnline || !gIoLock) return;
    IOLockLock(gIoLock);
    (void)ufsSyncCache(0);
    IOLockUnlock(gIoLock);
}
