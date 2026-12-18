// SPDX-License-Identifier: MIT
// Pure UniXNU Adreno 630 (SDM845 v2, qcom,chipid 0x06030001) kernel bring-up & submission engine for perseus.
#include "PerseusAdreno630.h"
#include "PerseusA630Fw.h"
#include "NativeAdrenoABI.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>

extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router) __attribute__((weak_import));

extern "C" {
volatile uint32_t g_perseus_gpu_perf_ok = 0;
volatile uint32_t g_perseus_gpu_dcvs_ok = 0;
volatile uint32_t g_perseus_gpu_dcvs_ret = 0xdeadbeefu;
volatile uint32_t g_perseus_gpu_ddr_ok = 0;
volatile uint32_t g_perseus_gpu_irq_cnt = 0;
}
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

extern "C" {
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern volatile bool g_perseus_gop_premod_done;
extern void perseus_adreno_publish_service(void);
char g_perseus_gpu_diag[160] = "pending";
char g_perseus_gpu_diag2[160] = "pending";
char g_perseus_gpu_text[160] = "";
volatile uint32_t g_perseus_gpu_mhz = 0;
void perseus_diag_draw_overlay(const char *reason) __attribute__((weak_import));
void perseus_perf_kick(void) __attribute__((weak_import));
}

namespace {

// Perseus hardware map (verified against boot_dtb_1.dtb)
constexpr uint64_t kGpuPa            = 0x05000000ULL;
constexpr uint64_t kGpuCxDbgcPa      = 0x05061000ULL;
constexpr uint64_t kGpuCxMiscPa      = 0x0509e000ULL;
constexpr uint64_t kGpuGmuPa         = 0x0506a000ULL;
constexpr uint64_t kGpuSmmuPa        = 0x05040000ULL;
constexpr uint64_t kGpuCcPa          = 0x05090000ULL;
constexpr uint64_t kGpuGccPa         = 0x00100000ULL;
constexpr uint64_t kGpuPdcCfgPa      = 0x0b280000ULL;
constexpr uint64_t kGpuPdcSeqPa      = 0x0b480000ULL;
constexpr uint64_t kCmdDbLocPa       = 0x0c3f0000ULL;
constexpr uint64_t kCmdDbFallbackPa  = 0x861e0000ULL;
constexpr uint32_t kCmdDbBytes       = 0x20000u;
constexpr uint64_t kZapRegionPa      = 0x8c415000ULL;
constexpr uint32_t kZapRegionSize    = 0x2000u;

// Clocks & GDSCs
constexpr uint32_t kGccCfgAhb        = 0x71004u;
constexpr uint32_t kGccMemnocGfx     = 0x7100cu;
constexpr uint32_t kGccSnocDvm       = 0x71018u;
constexpr uint32_t kGccDdrssGpuAxi   = 0x44038u;
constexpr uint32_t kGccPllVote       = 0x52000u;
constexpr uint32_t kGccPllVoteGpuDiv = (1u << 16);
constexpr uint32_t kGpuccGxGdscr     = 0x100cu;
constexpr uint32_t kGpuccCxGdscr     = 0x106cu;
constexpr uint32_t kGpuccCxHwCtrl    = 0x1540u;
constexpr uint32_t kGpuccGmuRcgr     = 0x1120u;
constexpr uint32_t kGpuccHubRcgr     = 0x117cu;
constexpr uint32_t kGdscSwCollapse   = (1u << 0);
constexpr uint32_t kGdscHwControl    = (1u << 1);
constexpr uint32_t kGdscPowerOn      = (1u << 31);
constexpr uint32_t kCbcrOff          = (1u << 31);
constexpr uint32_t kRcgUpdate        = (1u << 0);
constexpr uint32_t kRcgSourceMask    = 0x371fu;
constexpr uint32_t kRcgGpll0Div3     = ((6u << 8) | 2u);
constexpr uint32_t kRcgGpll0Div4     = ((6u << 8) | 3u);

// GMU
constexpr uint32_t kGmuItcm          = 0x3000u;
constexpr uint32_t kGmuDtcm          = 0x7000u;
constexpr uint32_t kGmuFwBytes       = 0x8000u;
constexpr uint32_t kGmuSysbusCfg     = 0x1303cu;
constexpr uint32_t kGmuIcacheCfg     = 0x13000u;
constexpr uint32_t kGmuDcacheCfg     = 0x13004u;
constexpr uint32_t kGmuSysReset      = 0x14000u;
constexpr uint32_t kGmuBootConfig    = 0x14004u;
constexpr uint32_t kGmuWfiConfig     = 0x14008u;
constexpr uint32_t kGmuFwInit        = 0x14070u;
constexpr uint32_t kGmuCm3Cfg        = 0x140b4u;
constexpr uint32_t kGmuPowerCounter  = 0x14100u;
constexpr uint32_t kGmuAoCounterL    = 0x14220u;
constexpr uint32_t kGmuAoCounterH    = 0x14224u;
constexpr uint32_t kGmuPwrColInterFr = 0x14300u;
constexpr uint32_t kGmuSptpracStatus = 0x14340u;
constexpr uint32_t kGmuRpmhCtrl      = 0x143a0u;
constexpr uint32_t kGmuRpmhPwrState  = 0x143b0u;
constexpr uint32_t kGmuPwrColCpMsg   = 0x14400u;
constexpr uint32_t kGmuPwrColCpResp  = 0x14404u;
constexpr uint32_t kGmuHfiStatus     = 0x14600u;
constexpr uint32_t kGmuHfiSfr        = 0x14608u;
constexpr uint32_t kGmuHfiQtblInfo   = 0x14610u;
constexpr uint32_t kGmuHfiQtblAddr   = 0x14614u;
constexpr uint32_t kGmuHfiCtrlInit   = 0x14618u;
constexpr uint32_t kGmuGmu2HostClr   = 0x14644u;
constexpr uint32_t kGmuGmu2HostInfo  = 0x14648u;
constexpr uint32_t kGmuHost2GmuSet   = 0x14650u;
constexpr uint32_t kGmuGeneral7      = 0x14730u;
constexpr uint32_t kGmuGxSptpracPwr  = 0x204u;
constexpr uint32_t kGmuBootSlumber   = 0x8fe0u;
constexpr uint32_t kGmuGxVoteIdx     = 0x8fe4u;
constexpr uint32_t kGmuMxVoteIdx     = 0x8fe8u;
constexpr uint32_t kGmuRsccReq       = 0x24c1cu;
constexpr uint32_t kGmuRsccAck       = 0x24c20u;
constexpr uint32_t kGmuAoAhbFence    = 0x24c40u;
constexpr uint32_t kGmuAhbFenceRange = 0x24c44u;
constexpr uint32_t kGmuHfiFwVer    = 1u;
constexpr uint32_t kGmuHfiBwTbl    = 3u;
constexpr uint32_t kGmuHfiPerfTbl  = 4u;
constexpr uint32_t kGmuHfiTest     = 5u;

constexpr uint32_t kGmuDcvsAckOpt  = 0x8ff0u;
constexpr uint32_t kGmuDcvsPerfSet = 0x8ff4u;
constexpr uint32_t kGmuDcvsBwSet   = 0x8ff8u;
constexpr uint32_t kGmuDcvsReturn  = 0x8ffcu;
constexpr uint32_t kGmuAoCgcMode   = 0x24c24u;
constexpr uint32_t kGmuAoCgcDelay  = 0x24c28u;
constexpr uint32_t kGmuAoCgcHyst   = 0x24c2cu;
constexpr uint32_t kGmuAoBusyMask  = 0x24c38u;
constexpr uint32_t kGmuPwrCntSel0  = 0x14104u;
constexpr uint32_t kGmuOobGpuSet   = 0u; // bit 16 set / bit 24 ack & clear
constexpr uint32_t kGmuOobDcvs     = 7u; // bit 23 set / bit 31 ack & clear
constexpr uint32_t kGmuOobBootSlumb = 6u; // bit 22 set / bit 30 ack & clear
constexpr uint32_t kGmuFwRunning     = 0xbabefaceu;
constexpr uint32_t kGmuChipId        = 0x06030100u;

constexpr uint64_t kAppsRscPa        = 0x179e0000ULL;
constexpr uint64_t kAppsTcsPa        = 0x179e0d00ULL;

constexpr uint32_t rsccReg(uint32_t off) { return 0x23000u + 4u * off; }
constexpr uint32_t pdcReg(uint32_t off)  { return 4u * off; }

// SMMU v2
constexpr uint32_t kSmmuScr0         = 0x000u;
constexpr uint32_t kSmmuSgfsr        = 0x048u;
constexpr uint32_t kSmmuTlbiallnsnh  = 0x068u;
constexpr uint32_t kSmmuStlbGstatus  = 0x074u;
constexpr uint32_t kSmmuSmr(uint32_t n)  { return 0x800u + 4u * n; }
constexpr uint32_t kSmmuS2cr(uint32_t n) { return 0xc00u + 4u * n; }
constexpr uint32_t kSmmuGr1          = 0x1000u;
constexpr uint32_t kSmmuCbar(uint32_t n)  { return 4u * n; }
constexpr uint32_t kSmmuCba2r(uint32_t n) { return 0x800u + 4u * n; }
constexpr uint32_t kSmmuMicroCtrl    = 0x6000u;
constexpr uint32_t kSmmuMicroHalt    = (1u << 2);
constexpr uint32_t kSmmuMicroIdle    = (1u << 3);
constexpr uint32_t kSmmuCb(uint32_t n)   { return 0x8000u + 0x1000u * n; }
constexpr uint32_t kSmmuCbSctlr      = 0x000u;
constexpr uint32_t kSmmuCbActlr      = 0x004u;
constexpr uint32_t kSmmuCbTtbr0      = 0x020u;
constexpr uint32_t kSmmuCbTtbcr2     = 0x010u;
constexpr uint32_t kSmmuCbTcr        = 0x030u;
constexpr uint32_t kSmmuCbMair0      = 0x038u;
constexpr uint32_t kSmmuCbMair1      = 0x03cu;
constexpr uint32_t kSmmuCbFsr        = 0x058u;
constexpr uint32_t kSmmuCbTlbiasid   = 0x610u;
constexpr uint32_t kSmmuCbTlbiall    = 0x618u;
constexpr uint32_t kSmmuCbTlbsync    = 0x7f0u;
constexpr uint32_t kSmmuCbTlbstatus  = 0x7f4u;

constexpr uint32_t kS2crTrans(uint32_t cb) { return (3u << 8) | cb; }
constexpr uint32_t kSmrValid         = (1u << 31);
constexpr uint32_t kCbarS1           = ((1u << 16) | (3u << 8) | (0xfu << 12));
constexpr uint32_t kTcrCb            = ((2u << 12) | (1u << 23) | 25u); // T0SZ=25 -> 39-bit (512 GiB) 3-level Stage-1 VA
constexpr uint32_t kTcr2Cb           = (1u | (7u << 15) | (1u << 4));
constexpr uint32_t kMair0Cb          = 0x0004ff44u;
constexpr uint32_t kActlrCb          = 0x70000000u;
constexpr uint32_t kSctlrCb          = 0x00c01067u;
constexpr uint64_t kGpuPteTable      = 3ULL;
constexpr uint64_t kGpuPtePage       = (3ULL | (1ULL << 10) | (2ULL << 8) | (1ULL << 6) | (1ULL << 11));
constexpr uint64_t kGpuPtePageWbIs   = (3ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 2) | (1ULL << 6) | (1ULL << 11));
constexpr uint64_t kGpuPteRoBit      = (1ULL << 7);

// Fixed kernel DMA blob layout (192 KiB contiguous)
constexpr uint32_t kBlobBytes        = 0x30000u;
constexpr uint32_t kGmemL1           = 0x00000u;
constexpr uint32_t kGmemL2           = 0x01000u;
constexpr uint32_t kGmemL3a          = 0x02000u;
constexpr uint32_t kGmemL3b          = 0x03000u;
constexpr uint32_t kGmemDummy        = 0x04000u;
constexpr uint32_t kGmemHfi          = 0x05000u;
constexpr uint32_t kGmemHfiBytes     = 0x05000u;
constexpr uint32_t kGmemDump         = 0x0a000u;
constexpr uint32_t kGmemDumpBytes    = 0x04000u;
constexpr uint32_t kGmemLog          = 0x0e000u;

constexpr uint32_t kCpBase           = 0x10000u;
constexpr uint32_t kCpL3             = kCpBase + 0x2000u;
constexpr uint32_t kCpRing           = kCpBase + 0x4000u;
constexpr uint32_t kCpRingBytes      = 0x8000u;
constexpr uint32_t kCpSqe            = kCpBase + 0xc000u;
constexpr uint32_t kCpSqeBytes       = 0x8000u;
constexpr uint32_t kCpScratch        = kCpBase + 0x14000u;

constexpr uint32_t kZapMdtOff        = 0x25000u;
constexpr uint32_t kZapSegOff        = 0x27000u;
constexpr uint32_t kArenaL2          = 0x28000u;
constexpr uint32_t kArenaL3          = 0x29000u;
constexpr uint32_t kArenaData        = 0x2a000u;

constexpr uint32_t kVaCpRing         = 0x40000000u;
constexpr uint32_t kVaCpSqe          = 0x40010000u;
constexpr uint32_t kVaCpScratch      = 0x40020000u;
constexpr uint32_t kVaDummy          = 0x60000000u;
constexpr uint32_t kVaHfi            = 0x60100000u;
constexpr uint32_t kVaDump           = 0x60200000u;
constexpr uint32_t kVaLog            = 0x60300000u;
constexpr uint32_t kVaClientTest     = 0x80000000u;
constexpr uint32_t kVaClientIb       = 0x80001000u;
constexpr uint64_t kVaClientBase     = 0x80200000ULL;
constexpr uint64_t kVaClientSize     = 0x280000000ULL; // 10 GiB across L1[2]..L1[12]
constexpr uint64_t kVaServerStart    = 0x80200000ULL;
constexpr uint64_t kVaServerSize     = 0x80000000ULL;  // 2 GiB (backboardd)
constexpr uint64_t kVaOtherBase      = 0x100200000ULL;
constexpr uint64_t kVaOtherStride    = 0x10000000ULL;  // 256 MiB per non-compositor process
constexpr uint32_t kNumWindowSlots   = 33u;            // Slot 0 = backboardd (2 GiB), Slots 1..32 = 32x 256 MiB
constexpr uint32_t kMaxClientL1      = 14u;            // L1[2]..L1[15] (14 GiB capacity)

// CP registers (dword indexes)
constexpr uint32_t A6XX_RBBM_VBIF_CLIENT_QOS_CNTL   = 0x0010u;
constexpr uint32_t A6XX_RBBM_INTERFACE_HANG_CNTL    = 0x001fu;
constexpr uint32_t A6XX_RBBM_INT_CLEAR_CMD          = 0x0037u;
constexpr uint32_t A6XX_RBBM_INT_0_MASK             = 0x0038u;
constexpr uint32_t kRbbmIntCpCacheFlushTs           = (1u << 20);
constexpr uint32_t kGpuGicSpiIntId                  = 332u; // SDM845 kgsl-3d0 SPI 0x12c (300) + 32
constexpr uint32_t A6XX_RBBM_SW_RESET_CMD           = 0x0043u;
constexpr uint32_t A6XX_RBBM_INT_0_STATUS           = 0x0201u;
constexpr uint32_t A6XX_RBBM_STATUS                 = 0x0210u;
constexpr uint32_t A6XX_RBBM_PERFCTR_CNTL           = 0x0500u;
constexpr uint32_t A6XX_RBBM_PERFCTR_GPU_BUSY       = 0x050bu;
constexpr uint32_t A6XX_RBBM_NC_MODE_CNTL           = 0x0534u;
constexpr uint32_t A6XX_CP_RB_BASE                  = 0x0800u;
constexpr uint32_t A6XX_CP_RB_CNTL                  = 0x0802u;
constexpr uint32_t A6XX_CP_RB_RPTR_ADDR             = 0x0804u;
constexpr uint32_t A6XX_CP_RB_RPTR                  = 0x0806u;
constexpr uint32_t A6XX_CP_RB_WPTR                  = 0x0807u;
constexpr uint32_t A6XX_CP_SQE_CNTL                 = 0x0808u;
constexpr uint32_t A6XX_CP_HW_FAULT                 = 0x0821u;
constexpr uint32_t A6XX_CP_INT_STATUS               = 0x0823u;
constexpr uint32_t A6XX_CP_PROTECT_STATUS           = 0x0824u;
constexpr uint32_t A6XX_CP_STATUS_1                 = 0x0825u;
constexpr uint32_t A6XX_CP_SQE_INSTR_BASE           = 0x0830u;
constexpr uint32_t A6XX_CP_ADDR_MODE_CNTL           = 0x0842u;
constexpr uint32_t A6XX_CP_ROQ_THRESHOLDS_1         = 0x08c1u;
constexpr uint32_t A6XX_CP_ROQ_THRESHOLDS_2         = 0x08c2u;
constexpr uint32_t A6XX_CP_MEM_POOL_SIZE            = 0x08c3u;
constexpr uint32_t A6XX_CP_SQE_STAT_ADDR            = 0x0908u;
constexpr uint32_t A6XX_CP_SQE_STAT_DATA            = 0x0909u;
constexpr uint32_t A6XX_CP_AHB_CNTL                 = 0x098du;
constexpr uint32_t A6XX_VSC_ADDR_MODE_CNTL          = 0x0c01u;
constexpr uint32_t A6XX_UCHE_ADDR_MODE_CNTL         = 0x0e00u;
constexpr uint32_t A6XX_UCHE_MODE_CNTL              = 0x0e01u;
constexpr uint32_t A6XX_UCHE_WRITE_RANGE_MAX        = 0x0e05u;
constexpr uint32_t A6XX_UCHE_WRITE_THRU_BASE        = 0x0e07u;
constexpr uint32_t A6XX_UCHE_TRAP_BASE              = 0x0e09u;
constexpr uint32_t A6XX_UCHE_GMEM_RANGE_MIN         = 0x0e0bu;
constexpr uint32_t A6XX_UCHE_GMEM_RANGE_MAX         = 0x0e0du;
constexpr uint32_t A6XX_UCHE_CACHE_WAYS             = 0x0e17u;
constexpr uint32_t A6XX_UCHE_FILTER_CNTL            = 0x0e18u;
constexpr uint32_t A6XX_UCHE_CLIENT_PF              = 0x0e19u;
constexpr uint32_t A6XX_VBIF_GATE_OFF_WRREQ_EN      = 0x302au;
constexpr uint32_t A6XX_GRAS_ADDR_MODE_CNTL         = 0x8601u;
constexpr uint32_t A6XX_RB_ADDR_MODE_CNTL           = 0x8e05u;
constexpr uint32_t A6XX_RB_NC_MODE_CNTL             = 0x8e08u;
constexpr uint32_t A6XX_VPC_ADDR_MODE_CNTL          = 0x9601u;
constexpr uint32_t A6XX_PC_DBG_ECO_CNTL             = 0x9e00u;
constexpr uint32_t A6XX_PC_ADDR_MODE_CNTL           = 0x9e01u;
constexpr uint32_t A6XX_VFD_ADDR_MODE_CNTL          = 0xa601u;
constexpr uint32_t A6XX_SP_ADDR_MODE_CNTL           = 0xae01u;
constexpr uint32_t A6XX_SP_NC_MODE_CNTL             = 0xae02u;
constexpr uint32_t A6XX_TPL1_ADDR_MODE_CNTL         = 0xb601u;
constexpr uint32_t A6XX_TPL1_NC_MODE_CNTL           = 0xb604u;
constexpr uint32_t A6XX_HLSQ_ADDR_MODE_CNTL         = 0xbe05u;
constexpr uint32_t A6XX_RBBM_SECVID_TRUST_CNTL      = 0xf400u;
constexpr uint32_t A6XX_RBBM_SECVID_TSB_TRUSTED_BASE = 0xf800u;
constexpr uint32_t A6XX_RBBM_SECVID_TSB_TRUSTED_SIZE = 0xf802u;
constexpr uint32_t A6XX_RBBM_SECVID_TSB_CNTL        = 0xf803u;
constexpr uint32_t A6XX_RBBM_SECVID_TSB_ADDR_MODE   = 0xf810u;
constexpr uint32_t kCpRbCntlValue                   = ((1u << 27) | (2u << 8) | 12u);

// PM4 opcodes
constexpr uint32_t kCpCacheFlushTs      = 4u;
constexpr uint32_t kCpCcuInvDepth       = 0x18u;
constexpr uint32_t kCpCcuInvColor       = 0x19u;
constexpr uint32_t kCpWaitForIdle       = 0x26u;
constexpr uint32_t kCpCacheInvalidate   = 0x31u;
constexpr uint32_t kCpNop               = 16u;
constexpr uint32_t kCpIndirectBufferPfe = 0x3fu;
constexpr uint32_t kCpMemWrite          = 61u;
constexpr uint32_t kCpEventWrite        = 70u;
constexpr uint32_t kCpMeInit            = 72u;
constexpr uint32_t kCpSetSecureMode     = 102u;
constexpr uint32_t kCpEventWriteIrq     = 0x80000000u;
constexpr uint32_t kScratchMemWrOff     = 0x100u;
constexpr uint32_t kScratchTsOff        = 0x110u;
constexpr uint32_t kScratchFenceOff     = 0x200u;

// HFI
constexpr uint32_t kHfiQhdrDw = 12u;
constexpr uint32_t kHfiQtblHdrDw = 6u;
constexpr uint32_t kHfiMsgAck = 2u;
constexpr uint32_t kHfiMsgError = 100u;
constexpr uint32_t kHfiH2fInit = 0u;
constexpr uint32_t kHfiH2fFwVer = 1u;
constexpr uint32_t kHfiH2fBwTbl = 3u;
constexpr uint32_t kHfiH2fPerfTbl = 4u;
constexpr uint32_t kHfiH2fTest = 5u;

constexpr uint32_t hfiHdr(uint32_t id, uint32_t dw, uint32_t type) {
    return (type << 16) | ((dw & 0xffu) << 8) | (id & 0xffu);
}

// SCM PAS 13 constants
constexpr uint32_t kScmSip         = 0x02000000u;
constexpr uint32_t kScm64          = 0x40000000u;
constexpr uint32_t kScmPasGpu      = 13u;
constexpr int32_t  kScmInterrupted = 1;
constexpr int32_t  kScmBusy        = -12;
constexpr uint32_t kMdtPtLoad      = 1u;
constexpr uint32_t kMdtTypeMask    = (7u << 24);
constexpr uint32_t kMdtTypeHash    = (2u << 24);
constexpr uint32_t kMdtRelocatable = (1u << 27);

// Dynamic L3 pool (slab of 256 tables = 512 MiB + per-slot cached L3 tables up to 1024 = 2 GiB)
constexpr uint32_t kL3SlabTables   = 256u;
constexpr uint32_t kMaxVaExtents   = 4096u;

struct VaExtent {
    uint64_t off;
    uint64_t size;
};

IOLock *gGpuLock = nullptr;
vm_offset_t gGcc = 0, gCc = 0, gDbgc = 0, gMisc = 0, gGmu = 0, gSmmu = 0, gCore = 0;
vm_offset_t gPdcCfg = 0, gPdcSeq = 0, gCmdDb = 0;
uint32_t gCmdDbSize = kCmdDbBytes;

IOBufferMemoryDescriptor *gBlobDesc = nullptr;
bool gCmdDbValid = false;
uint64_t gCmdDbPa = 0;
uint32_t gCmdDbVer = 0, gCmdDbMagic = 0;
vm_offset_t gBlob = 0;
uint64_t gBlobPa = 0;

IOBufferMemoryDescriptor *gL3SlabDesc = nullptr;
vm_offset_t gL3Slab = 0;
uint64_t gL3SlabPa = 0;
IOBufferMemoryDescriptor *gExtraL2Desc[kMaxClientL1] = {};
vm_offset_t gExtraL2Va[kMaxClientL1] = {};
uint64_t gExtraL2Pa[kMaxClientL1] = {};
IOBufferMemoryDescriptor *gExtraL3Desc[kMaxClientL1][512] = {};
vm_offset_t gExtraL3Va[kMaxClientL1][512] = {};
uint64_t gExtraL3Pa[kMaxClientL1][512] = {};

struct WindowSlot {
    int pid;
    uint32_t openRefs;
    uint32_t lastSeq;
};
WindowSlot gWinSlots[kNumWindowSlots] = {};
uint32_t gWinSeq = 0;

VaExtent gVaFree[kMaxVaExtents] = {};
uint32_t gCpWptr = 0;
uint64_t gCpSeq = 0;
uint64_t gFaultCount = 0;
IOBufferMemoryDescriptor *gStatusPageDesc = nullptr;
NativeAdrenoSharedStatus *gStatusLine = nullptr;
IOLock *gFenceWakeLock = nullptr;
uint32_t gFenceWakeEvent = 0;
thread_call_t gFenceCall = nullptr;
volatile bool gIrqAttached = false;
volatile uint32_t gStatusSeqLock = 0;

void initStatusPage() {
    if (gStatusPageDesc) return;
    gStatusPageDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, 4096, 4096);
    if (!gStatusPageDesc) return;
    void *p = gStatusPageDesc->getBytesNoCopy();
    if (!p) { gStatusPageDesc->release(); gStatusPageDesc = nullptr; return; }
    memset(p, 0, 4096);
    gStatusLine = static_cast<NativeAdrenoSharedStatus *>(p);
    gStatusLine->magic = NativeAdrenoStatusPageMagic;
    gStatusLine->version = NativeAdrenoStatusPageVer;
}

void publishStatusPage() {
    NativeAdrenoSharedStatus *p = gStatusLine;
    if (!p || !gBlob) return;
    while (__atomic_exchange_n(&gStatusSeqLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
    uint32_t done = *(volatile uint32_t *)(gBlob + kCpScratch + kScratchFenceOff);
    __asm__ volatile("dsb ld" ::: "memory");
    uint32_t issued = (uint32_t)__atomic_load_n(&gCpSeq, __ATOMIC_ACQUIRE);
    uint32_t flags = (gIrqAttached && __atomic_load_n(&g_perseus_gpu_irq_cnt, __ATOMIC_RELAXED) > 0u)
                   ? NativeAdrenoStatusIrqRetire : 0u;
    uint32_t s = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&p->flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&p->submitted, issued, __ATOMIC_RELAXED);
    __atomic_store_n(&p->global_retired, done, __ATOMIC_RELAXED);
    __atomic_store_n(&p->ring_retired[0], done, __ATOMIC_RELAXED);
    __atomic_store_n(&p->ring_retired[1], 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->fault_epoch, (uint32_t)gFaultCount, __ATOMIC_RELAXED);
    __atomic_store_n(&p->suspends, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->recovery_epoch, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, s + 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatusSeqLock, 0u, __ATOMIC_RELEASE);
}

void adrenoFenceWakeCall(thread_call_param_t, thread_call_param_t) {
    publishStatusPage();
    if (gFenceWakeLock) {
        IOLockLock(gFenceWakeLock);
        IOLockWakeup(gFenceWakeLock, &gFenceWakeEvent, false);
        IOLockUnlock(gFenceWakeLock);
    }
}

void adrenoIrqHandler(void *) {
    if (!gCore) return;
    uint32_t st = *(volatile uint32_t *)(gCore + 4u * A6XX_RBBM_INT_0_STATUS);
    __asm__ volatile("dsb ld" ::: "memory");
    if (st) {
        *(volatile uint32_t *)(gCore + 4u * A6XX_RBBM_INT_CLEAR_CMD) = st;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    __atomic_add_fetch(&g_perseus_gpu_irq_cnt, 1u, __ATOMIC_RELAXED);
    if ((st & kRbbmIntCpCacheFlushTs) && gFenceCall) {
        (void)thread_call_enter(gFenceCall);
    }
}
bool gZapStarted = false;
bool gGpuLive = false;
bool gStarted = false;

volatile uint32_t *gHfiCmdQh = nullptr, *gHfiMsgQh = nullptr;
volatile uint32_t *gHfiCmdData = nullptr, *gHfiMsgData = nullptr;

inline void setDiag(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_perseus_gpu_diag, sizeof(g_perseus_gpu_diag), fmt, ap);
    va_end(ap);
    IOLog("PerseusAdreno630: %s\n", g_perseus_gpu_diag);
}

inline uint32_t rd32(vm_offset_t base, uint32_t off) {
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline void wr32(vm_offset_t base, uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *(volatile uint32_t *)(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint32_t cpRd(uint32_t dword) { return rd32(gCore, 4u * dword); }
inline void cpWr(uint32_t dword, uint32_t v) { wr32(gCore, 4u * dword, v); }
inline void cpWr64(uint32_t dword, uint64_t v) {
    cpWr(dword, (uint32_t)v);
    cpWr(dword + 1, (uint32_t)(v >> 32));
}

inline void waitMs(uint32_t ms) { delay(ms * 1000u); }

void dcacheClean(const void *addr, size_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t e = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
    for (; p < e; p += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void dcacheCleanInval(const void *addr, size_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t e = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
    for (; p < e; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool allocCachedPage(IOBufferMemoryDescriptor **outDesc, uint64_t *outPa, vm_offset_t *outVa) {
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 0x1000u, 0x0000FFFFFFFFF000ULL);
    if (!d || d->prepare() != kIOReturnSuccess) {
        if (d) d->release();
        return false;
    }
    void *kva = d->getBytesNoCopy();
    IOByteCount segLen = 0;
    uint64_t pa = d->getPhysicalSegment(0, &segLen);
    if (!kva || !pa || segLen < 0x1000u) {
        d->complete();
        d->release();
        return false;
    }
    memset(kva, 0, 0x1000u);
    dcacheClean(kva, 0x1000u);
    *outDesc = d;
    *outPa = pa;
    *outVa = (vm_offset_t)kva;
    return true;
}

bool allocContigBlob(size_t bytes, IOBufferMemoryDescriptor **outDesc, uint64_t *outPa, vm_offset_t *outIoVa) {
    IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ULL);
    if (!d || d->prepare() != kIOReturnSuccess) {
        if (d) d->release();
        return false;
    }
    void *kva = d->getBytesNoCopy();
    IOByteCount segLen = 0;
    uint64_t pa = d->getPhysicalSegment(0, &segLen);
    if (!kva || !pa || segLen < bytes) {
        d->complete();
        d->release();
        return false;
    }
    memset(kva, 0, bytes);
    dcacheCleanInval(kva, bytes);
    vm_offset_t ioVa = ml_io_map((vm_offset_t)pa, bytes);
    if (!ioVa) {
        d->complete();
        d->release();
        return false;
    }
    *outDesc = d;
    *outPa = pa;
    *outIoVa = ioVa;
    return true;
}

uint32_t u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint16_t u16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

// Perseus cmd-db dynamic locator (32-bit aligned reads only!)
bool initCmdDb() {
    if (gCmdDb) return gCmdDbValid;
    uint64_t pa = kCmdDbFallbackPa;
    uint32_t sz = kCmdDbBytes;
    vm_offset_t loc = ml_io_map((vm_offset_t)kCmdDbLocPa, 0x1000);
    if (loc) {
        uint32_t dpa = rd32(loc, 0x0c);
        uint32_t dsz = rd32(loc, 0x10);
        if (dpa >= 0x80000000u && dpa < 0xf0000000u) {
            pa = dpa;
            if (dsz >= 0x1000u && dsz <= 0x40000u) sz = dsz;
        }
    }
    gCmdDbPa = pa;
    gCmdDb = ml_io_map((vm_offset_t)pa, sz);
    gCmdDbSize = sz;
    if (!gCmdDb) return false;
    gCmdDbVer = rd32(gCmdDb, 0);
    gCmdDbMagic = rd32(gCmdDb, 4);
    gCmdDbValid = (gCmdDbVer == 1 && gCmdDbMagic == 0x0c0330dbu);
    IOLog("PerseusAdreno630: cmd-db pa=0x%llx sz=0x%x ver=%u magic=0x%x valid=%d\n",
          (unsigned long long)pa, sz, gCmdDbVer, gCmdDbMagic, gCmdDbValid ? 1 : 0);
    return gCmdDbValid;
}

uint32_t db32(uint32_t off) { return rd32(gCmdDb, off & ~3u); }
uint16_t db16(uint32_t off) { return (uint16_t)(db32(off) >> (8u * (off & 3u))); }
bool dbRange(uint32_t off, uint32_t sz) { return off <= gCmdDbSize && sz <= gCmdDbSize - off; }

int cmddbLookup(const char *res, uint32_t *address, uint16_t *vals, uint32_t maxVals) {
    if (!initCmdDb()) return -1;
    uint32_t key[2] = {0, 0};
    for (uint32_t i = 0; i < 8 && res[i]; i++) {
        key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
    }
    uint32_t matches = 0;
    int kind = -1;
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t h = 8u + 16u * i;
        uint32_t slave = db16(h);
        if (!slave) break;
        uint32_t entries = 144u + db16(h + 2);
        uint32_t aux = 144u + db16(h + 4);
        uint32_t count = db16(h + 6);
        if (slave < 3 || slave > 5 || (entries & 3u) || !dbRange(entries, count * 24u)) return -1;
        for (uint32_t j = 0; j < count; j++) {
            uint32_t e = entries + 24u * j;
            if (db32(e) != key[0] || db32(e + 4) != key[1]) continue;
            uint32_t addr = db32(e + 16);
            uint32_t len = db16(e + 20);
            uint32_t off = aux + db16(e + 22);
            if (!dbRange(off, len)) return -1;
            if (slave == 3u && vals) {
                for (uint32_t k = 0; k < maxVals; k++) {
                    vals[k] = k < len / 2 ? db16(off + 2 * k) : 0;
                }
            }
            *address = addr;
            kind = (int)slave;
            matches++;
        }
    }
    return matches == 1 ? kind : -1;
}

void pdcTcsCmd(uint32_t msgid0, uint32_t n, uint32_t addr, uint32_t data) {
    uint32_t r = msgid0 + n * 4u;
    wr32(gPdcCfg, pdcReg(r), 0x10108u);
    wr32(gPdcCfg, pdcReg(r + 1), addr);
    wr32(gPdcCfg, pdcReg(r + 2), data);
}

bool rpmhUcodeAndStart() {
    static const uint32_t rscSeq[5] = {0xa7a506a0u, 0xa1e6a6e7u, 0xa2e081e1u, 0xe9a982e2u, 0x0020e8a8u};
    static const uint32_t pdcSeq[5] = {0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu};
    uint32_t mx = 0x30010u, cx = 0x30000u, gfx = 0x30080u, a = 0;
    uint16_t lv[16] = {};
    if (cmddbLookup("mx.lvl", &a, lv, 16) == 3 && a) mx = a;
    if (cmddbLookup("cx.lvl", &a, lv, 16) == 3 && a) cx = a;
    if (cmddbLookup("gfx.lvl", &a, lv, 16) == 3 && a) gfx = a;

    wr32(gGmu, rsccReg(0x0004u), 1u << 24);
    wr32(gGmu, rsccReg(0x000bu), 1u);
    for (uint32_t i = 0; i < 3; i++) {
        wr32(gGmu, rsccReg(0x000eu + i * 2u), i == 2 ? 0x80000000u : 0u);
        wr32(gGmu, rsccReg(0x000du + i * 2u), 0u);
    }
    wr32(gGmu, rsccReg(0x0100u), 0u);
    wr32(gGmu, rsccReg(0x0008u), 0x4520u);
    wr32(gGmu, rsccReg(0x0009u), 0x4510u);
    wr32(gGmu, rsccReg(0x000au), 0x4514u);
    for (uint32_t i = 0; i < 5; i++) wr32(gGmu, rsccReg(0x0180u + i), rscSeq[i]);
    for (uint32_t i = 0; i < 5; i++) wr32(gPdcSeq, pdcReg(i), pdcSeq[i]);

    wr32(gPdcCfg, pdcReg(0x1573u), 7u);
    wr32(gPdcCfg, pdcReg(0x1574u), 0u);
    wr32(gPdcCfg, pdcReg(0x1572u), 0u);
    pdcTcsCmd(0x1575u, 0, mx, 1u);
    pdcTcsCmd(0x1575u, 1, cx, 0u);
    pdcTcsCmd(0x1575u, 2, gfx, 0u);

    wr32(gPdcCfg, pdcReg(0x15d7u), 7u);
    wr32(gPdcCfg, pdcReg(0x15d8u), 0u);
    wr32(gPdcCfg, pdcReg(0x15d6u), 0u);
    pdcTcsCmd(0x15d9u, 0, mx, 2u);
    pdcTcsCmd(0x15d9u, 1, cx, 3u);
    pdcTcsCmd(0x15d9u, 2, gfx, 3u);

    wr32(gPdcCfg, pdcReg(0x1148u), 0u);
    wr32(gPdcCfg, pdcReg(0x1140u), 0x80000001u);
    __asm__ volatile("dsb sy" ::: "memory");

    wr32(gGmu, kGmuRsccReq, 1u << 1);
    for (int i = 0; i < 100 && !(rd32(gGmu, kGmuRsccAck) & (1u << 1)); i++) waitMs(1);
    for (int i = 0; i < 100 && rd32(gGmu, rsccReg(0x0101u)) != 0; i++) waitMs(1);
    wr32(gGmu, kGmuRsccReq, 0u);
    return true;
}

void tlbSyncCb(vm_offset_t cb) {
    wr32(cb, kSmmuCbTlbsync, 1u);
    for (int i = 0; i < 64; i++) {
        if ((rd32(cb, kSmmuCbTlbstatus) & 1u) == 0) return;
        __asm__ volatile("yield" ::: "memory");
    }
    for (int i = 0; i < 1000 && (rd32(cb, kSmmuCbTlbstatus) & 1u); i++) delay(1);
}

void tlbInvalidateClient() {
    vm_offset_t cb = gSmmu + kSmmuCb(1);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(cb, kSmmuCbTlbiasid, 2u);
    tlbSyncCb(cb);
}

void tlbInvalidate() {
    for (uint32_t c = 0; c < 2; c++) {
        vm_offset_t b = gSmmu + kSmmuCb(c);
        wr32(b, kSmmuCbTlbiall, 0u);
        tlbSyncCb(b);
    }
    wr32(gSmmu, kSmmuTlbiallnsnh, 0u);
    for (int i = 0; i < 100 && (rd32(gSmmu, kSmmuStlbGstatus) & 1u); i++) delay(10);
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t gHfiSeq = 0;

int hfiSend(uint32_t *msg, uint32_t n) {
    if (!gHfiCmdQh || !gHfiMsgQh || n == 0) return -1;
    uint32_t seq = (++gHfiSeq) & 0xfffu;
    if (seq == 0) seq = (++gHfiSeq) & 0xfffu;
    msg[0] = (seq << 20) | (msg[0] & 0x000fffffu);
    uint32_t w = gHfiCmdQh[11] % 1024u;
    for (uint32_t i = 0; i < n; i++) gHfiCmdData[(w + i) % 1024u] = msg[i];
    gHfiCmdQh[11] = (w + n) % 1024u;
    __asm__ volatile("dmb oshst" ::: "memory");
    wr32(gGmu, kGmuHost2GmuSet, 1u);

    for (int round = 0; round < 4; round++) {
        uint32_t info = 0;
        for (int i = 0; i < 200; i++) {
            info = rd32(gGmu, kGmuGmu2HostInfo);
            if (info & 1u) break;
            waitMs(1);
        }
        if (!(info & 1u)) return -1;
        wr32(gGmu, kGmuGmu2HostClr, 1u);

        while (gHfiMsgQh[10] != gHfiMsgQh[11]) {
            uint32_t r = gHfiMsgQh[10] % 1024u;
            uint32_t hdr = gHfiMsgData[r];
            uint32_t dw = (hdr >> 8) & 0xffu;
            if (dw == 0 || dw > 32u) return -1;
            uint32_t ackHdr = gHfiMsgData[(r + 1) % 1024u];
            uint32_t err = gHfiMsgData[(r + 2) % 1024u];
            gHfiMsgQh[10] = (r + dw) % 1024u;
            __asm__ volatile("dmb oshst" ::: "memory");
            if ((hdr & 0xffu) == kHfiMsgError) {
                IOLog("PerseusAdreno630: HFI F2H error code=0x%x\n", ackHdr);
                continue;
            }
            if (((hdr >> 16) & 0xfu) == kHfiMsgAck && ((ackHdr >> 20) & 0xfffu) == seq) {
                return err == 0 ? (int)(ackHdr & 0xffu) : -1;
            }
        }
    }
    return -1;
}

bool gmuOobSet(uint32_t oobBit) {
    wr32(gGmu, kGmuHost2GmuSet, 1u << (oobBit + 16u));
    uint32_t ackBit = 1u << (oobBit + 24u);
    for (int i = 0; i < 100; i++) {
        if (rd32(gGmu, kGmuGmu2HostInfo) & ackBit) {
            wr32(gGmu, kGmuGmu2HostClr, ackBit);
            return true;
        }
        waitMs(1);
    }
    wr32(gGmu, kGmuGmu2HostClr, ackBit);
    return false;
}

void gmuOobClear(uint32_t oobBit) {
    wr32(gGmu, kGmuHost2GmuSet, 1u << (oobBit + 24u));
}

bool arcVoteWord(const char *priName, const char *secName, uint32_t level, uint32_t *voteOut) {
    uint16_t pri[16] = {}, sec[16] = {};
    uint32_t pa = 0, sa = 0;
    if (cmddbLookup(priName, &pa, pri, 16) != 3 || cmddbLookup(secName, &sa, sec, 16) != 3) return false;
    uint32_t np = 1, ns = 1;
    while (np < 16 && !(pri[np - 1] && !pri[np])) np++;
    while (ns < 16 && !(sec[ns - 1] && !sec[ns])) ns++;
    uint32_t pi = 0;
    while (pi < np && pri[pi] < level) pi++;
    if (pi >= np) return false;
    uint32_t si = 0;
    for (uint32_t j = 0; j < ns; j++) {
        if (sec[j] >= level) { si = j; break; }
        if (sec[j]) si = j;
    }
    *voteOut = ((uint32_t)(pri[pi] & 0xffffu) << 16) | (si << 8) | pi;
    return true;
}

bool gmuSendPerfAndBwTables() {
    static const struct { uint32_t khz, lvl; } gxPerf[8] = {
        { 0u, 0u }, { 257000u, 64u }, { 342000u, 128u }, { 414000u, 192u },
        { 520000u, 256u }, { 596000u, 320u }, { 675000u, 384u }, { 710000u, 416u },
    };
    static const struct { uint32_t khz, lvl; } cxPerf[3] = {
        { 0u, 0u }, { 200000u, 48u }, { 400000u, 128u },
    };
    uint32_t perf[43] = {};
    perf[0] = hfiHdr(kHfiH2fPerfTbl, 43u, 0u);
    perf[1] = 8u;
    perf[2] = 3u;
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t v = 0;
        if (!arcVoteWord("gfx.lvl", "mx.lvl", gxPerf[i].lvl, &v)) return false;
        perf[3u + 2u * i] = v;
        perf[4u + 2u * i] = gxPerf[i].khz;
    }
    for (uint32_t i = 0; i < 3u; i++) {
        uint32_t v = 0;
        if (!arcVoteWord("cx.lvl", "mx.lvl", cxPerf[i].lvl, &v)) return false;
        perf[35u + 2u * i] = v;
        perf[36u + 2u * i] = cxPerf[i].khz;
    }
    if (hfiSend(perf, 43u) != (int)kHfiH2fPerfTbl) return false;

    uint32_t bw[160] = {};
    bw[0] = hfiHdr(kHfiH2fBwTbl, 160u, 0u);
    bw[1] = 1u;
    bw[2] = 3u;
    bw[3] = 3u;
    bw[4] = 0x05u;
    bw[5] = 0x07u;
    bw[6] = 0x50034u; bw[7] = 0x5007cu; bw[8] = 0x5004cu;
    bw[12] = 0x40000000u; bw[13] = 0x00000000u; bw[14] = 0x40000000u;
    bw[18] = 0x60000001u; bw[19] = 0x20000001u; bw[20] = 0x60000001u;
    bw[24] = 0x50000u; bw[25] = 0x5005cu; bw[26] = 0x5000cu;
    bw[32] = 0x40000000u; bw[33] = 0x40000000u; bw[34] = 0x40000000u;
    return hfiSend(bw, 160u) == (int)kHfiH2fBwTbl;
}

bool gmuSetFreq(uint32_t idx, bool log = true) {
    wr32(gGmu, kGmuDcvsAckOpt, 0u);
    wr32(gGmu, kGmuDcvsPerfSet, (3u << 28) | idx);
    wr32(gGmu, kGmuDcvsBwSet, 0xffu);
    bool ok = gmuOobSet(kGmuOobDcvs);
    gmuOobClear(kGmuOobDcvs);
    waitMs(1);
    uint32_t ret = rd32(gGmu, kGmuDcvsReturn);
    g_perseus_gpu_dcvs_ok = ok ? 1u : 0u;
    g_perseus_gpu_dcvs_ret = ret;
    if (log || !ok) {
        IOLog("PerseusAdreno630: DCVS perf[%u] ok=%d ret=0x%x\n", idx, ok ? 1 : 0, ret);
    }
    return ok && (ret == 0u);
}

uint32_t voteDdrBandwidth() {
    uint32_t mc0 = 0, sh0 = 0;
    if (cmddbLookup("MC0", &mc0, nullptr, 0) != 5 || cmddbLookup("SH0", &sh0, nullptr, 0) != 5 || !mc0 || !sh0) {
        IOLog("PerseusAdreno630: cmd-db MC0/SH0 unavailable (mc0=0x%x sh0=0x%x)\n", mc0, sh0);
        return 2u;
    }
    vm_offset_t rsc = ml_io_map((vm_offset_t)kAppsRscPa, 0x10000u);
    if (!rsc) return 3u;

    // SDM845 apps_rsc drv-2: qcom,tcs-config = <2 2  0 3  1 3  3 1>
    // ACTIVE_TCS (type 2) are TCS 0 (offset 0xd00) and TCS 1 (offset 0xd00 + 0x2a0).
    // (TCS 2..4 are SLEEP_TCS and cannot be triggered directly as AMC!)
    int chosen = -1;
    vm_offset_t tcs = 0;
    for (int t = 0; t < 2; t++) {
        vm_offset_t cand = rsc + 0xd00u + (uint32_t)t * 0x2a0u;
        uint32_t st = rd32(cand, 0x18u);
        uint32_t ctrl = rd32(cand, 0x14u);
        if ((st & 1u) && (ctrl & (1u << 24)) == 0u) {
            chosen = t;
            tcs = cand;
            break;
        }
    }
    if (chosen < 0) return 4u;

    uint32_t irqBit = 1u << (uint32_t)chosen;
    vm_offset_t tcs0 = rsc + 0xd00u;
    wr32(tcs, 0x14u, 0u);
    wr32(tcs0, 0x08u, irqBit);
    __asm__ volatile("dsb sy" ::: "memory");

    const uint32_t addrs[2] = { mc0, sh0 };
    const uint32_t vote = 0x3fffu;
    const uint32_t cmd = (1u << 30) | (1u << 29) | (vote << 14) | vote;
    for (uint32_t i = 0; i < 2u; i++) {
        uint32_t cOff = 0x30u + i * 20u;
        wr32(tcs, cOff + 0x0u, 0x00010108u);
        wr32(tcs, cOff + 0x4u, addrs[i]);
        wr32(tcs, cOff + 0x8u, cmd);
    }
    wr32(tcs, 0x10u, 0x3u); // wait_for_cmpl
    wr32(tcs, 0x1cu, 0x3u); // cmd_enable
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(tcs, 0x14u, 1u << 16);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(tcs, 0x14u, (1u << 16) | (1u << 24));
    __asm__ volatile("dsb sy" ::: "memory");

    bool done = false;
    for (int w = 0; w < 20000; w++) {
        if (rd32(tcs0, 0x04u) & irqBit) {
            done = true;
            break;
        }
        if ((rd32(tcs, 0x18u) & 1u) &&
            (rd32(tcs, 0x3cu) & (1u << 16)) &&
            (rd32(tcs, 0x3cu + 20u) & (1u << 16))) {
            done = true;
            break;
        }
        delay(10);
    }
    wr32(tcs0, 0x08u, irqBit);
    wr32(tcs, 0x14u, 0u);
    wr32(tcs, 0x1cu, 0u);
    __asm__ volatile("dsb sy" ::: "memory");
    IOLog("PerseusAdreno630: DDR vote MC0/SH0 (active tcs=%d) done=%d\n", chosen, done ? 1 : 0);
    return done ? 1u : 5u;
}

bool gxRailOn() {
    uint16_t gfx[16] = {}, mx[16] = {};
    uint32_t ga = 0, ma = 0;
    int gk = cmddbLookup("gfx.lvl", &ga, gfx, 16);
    int mk = cmddbLookup("mx.lvl", &ma, mx, 16);
    if (gk != 3 || mk != 3) {
        setDiag("gx-rail-cmddb(gk=%d mk=%d pa=0x%llx v=%u m=0x%x)",
                gk, mk, (unsigned long long)gCmdDbPa, gCmdDbVer, gCmdDbMagic);
        return false;
    }
    uint32_t ngfx = 1, nmx = 1;
    while (ngfx < 16 && !(gfx[ngfx - 1] && !gfx[ngfx])) ngfx++;
    while (nmx < 16 && !(mx[nmx - 1] && !mx[nmx])) nmx++;
    uint32_t gi = 0, mi = 0;
    const uint32_t bootVlvl = 64u;
    while (gi < ngfx && gfx[gi] < bootVlvl) gi++;
    while (mi < nmx && mx[mi] < bootVlvl) mi++;
    if (gi >= ngfx || mi >= nmx) {
        setDiag("gx-rail-vlvl(ng=%u nm=%u gi=%u mi=%u g0=%u g1=%u m0=%u)",
                ngfx, nmx, gi, mi, gfx[0], gfx[1], mx[0]);
        return false;
    }

    wr32(gGmu, kGmuBootSlumber, 0u);
    wr32(gGmu, kGmuGxVoteIdx, gi);
    wr32(gGmu, kGmuMxVoteIdx, mi);
    bool ok = gmuOobSet(kGmuOobBootSlumb);
    if (!ok) {
        setDiag("gx-rail-oob(gi=%u mi=%u ga=0x%x ma=0x%x inf=0x%x ps=0x%x)",
                gi, mi, ga, ma, rd32(gGmu, kGmuGmu2HostInfo), rd32(gGmu, kGmuRpmhPwrState));
    }
    return ok;
}

bool sptpracOn() {
    wr32(gGmu, kGmuGxSptpracPwr, 0x778000u);
    for (int i = 0; i < 100; i++) {
        if ((rd32(gGmu, kGmuSptpracStatus) & 0x38u) == 0x28u) return true;
        waitMs(1);
    }
    return false;
}

// SMCCC PAS 13 for a630_zap
struct ScmRegs { uint64_t a[7]; };
void scmSmccc(ScmRegs *r) {
    register uint64_t x0 __asm__("x0") = r->a[0];
    register uint64_t x1 __asm__("x1") = r->a[1];
    register uint64_t x2 __asm__("x2") = r->a[2];
    register uint64_t x3 __asm__("x3") = r->a[3];
    register uint64_t x4 __asm__("x4") = r->a[4];
    register uint64_t x5 __asm__("x5") = r->a[5];
    register uint64_t x6 __asm__("x6") = r->a[6];
    __asm__ volatile("smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
        : : "x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","cc","memory");
    *r = {{x0, x1, x2, x3, x4, x5, x6}};
}

int scmPas(uint32_t cmd, uint32_t arginfo, uint64_t arg1, uint64_t arg2) {
    ScmRegs init = {{kScm64 | kScmSip | 0x0200u | cmd, arginfo, kScmPasGpu, arg1, arg2, 0, 0}};
    ScmRegs r = {};
    for (uint32_t busy = 0; busy <= 3u; busy++) {
        r = init;
        for (uint32_t res = 0; res < 64u; res++) {
            scmSmccc(&r);
            if ((int32_t)r.a[0] != kScmInterrupted) break;
        }
        if ((int32_t)r.a[0] != kScmBusy) {
            return ((int32_t)r.a[0] == 0 && (int32_t)r.a[1] == 0) ? 0 : -1;
        }
        waitMs(30);
    }
    return -1;
}

bool loadZap() {
    const uint8_t *e = (const uint8_t *)(uintptr_t)(gBlob + kZapMdtOff);
    uint64_t metaPa = gBlobPa + kZapMdtOff;
    uint32_t phoff = u32le(e + 28);
    uint32_t phnum = u16le(e + 44);
    if (u32le(e) != 0x464c457fu || e[4] != 1 || e[5] != 1 || phnum == 0 || phnum > 16) return false;

    uint64_t minAddr = ~0ULL, maxAddr = 0;
    bool reloc = false;
    for (uint32_t i = 0; i < phnum; i++) {
        const uint8_t *p = e + phoff + 32u * i;
        uint32_t type = u32le(p), paddr = u32le(p + 12), memsz = u32le(p + 20), flags = u32le(p + 24);
        if (type != kMdtPtLoad || (flags & kMdtTypeMask) == kMdtTypeHash || memsz == 0) continue;
        reloc = reloc || !!(flags & kMdtRelocatable);
        if (paddr < minAddr) minAddr = paddr;
        uint64_t end = ((uint64_t)paddr + memsz + 0xfffULL) & ~0xfffULL;
        if (end > maxAddr) maxAddr = end;
    }
    if (minAddr == ~0ULL || maxAddr <= minAddr || maxAddr - minAddr > kZapRegionSize) return false;
    uint32_t memSize = (uint32_t)(maxAddr - minAddr);

    if (scmPas(1, 0x82, metaPa, 0) != 0) return false;
    if (scmPas(2, 3, kZapRegionPa, memSize) != 0) { scmPas(6, 1, 0, 0); return false; }

    vm_offset_t reg = ml_io_map((vm_offset_t)kZapRegionPa, kZapRegionSize);
    if (!reg) { scmPas(6, 1, 0, 0); return false; }
    for (uint32_t o = 0; o < memSize; o += 4) wr32(reg, o, 0u);
    const uint8_t *seg = (const uint8_t *)(uintptr_t)(gBlob + kZapSegOff);
    for (uint32_t i = 0; i < phnum; i++) {
        const uint8_t *p = e + phoff + 32u * i;
        uint32_t type = u32le(p), paddr = u32le(p + 12), filesz = u32le(p + 16), memsz = u32le(p + 20), flags = u32le(p + 24);
        if (type != kMdtPtLoad || (flags & kMdtTypeMask) == kMdtTypeHash || memsz == 0 || filesz == 0) continue;
        uint64_t off = reloc ? (uint64_t)paddr - minAddr : (uint64_t)paddr - kZapRegionPa;
        if (off + filesz > memSize) { scmPas(6, 1, 0, 0); return false; }
        for (uint32_t o = 0; o < filesz; o += 4) {
            uint32_t w = 0;
            for (uint32_t b = 0; b < 4 && o + b < filesz; b++) w |= (uint32_t)seg[o + b] << (8 * b);
            wr32(reg, (uint32_t)(off + o), w);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (scmPas(5, 1, 0, 0) != 0) return false;
    gZapStarted = true;
    return true;
}

inline uint32_t pm4Parity(uint32_t v) {
    return (0x9669u >> (0xfu & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^
            (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1u;
}
inline uint32_t pkt7(uint32_t opcode, uint32_t cnt) {
    return 0x70000000u | cnt | (pm4Parity(cnt) << 15) |
           ((opcode & 0x7fu) << 16) | (pm4Parity(opcode) << 23);
}
inline void ringEmit(uint32_t v) {
    *(volatile uint32_t *)(gBlob + kCpRing + 4u * gCpWptr) = v;
    gCpWptr = (gCpWptr + 1u) % (kCpRingBytes / 4u);
}
inline void ringFlush() {
    __asm__ volatile("dsb sy" ::: "memory");
    cpWr(A6XX_CP_RB_WPTR, gCpWptr);
}
bool ringWaitIdle(uint32_t maxMs) {
    uint32_t steps = maxMs > 20 ? 1000u + (maxMs - 20u) : maxMs * 50u;
    for (uint32_t i = 0; i < steps; i++) {
        if (cpRd(A6XX_CP_RB_RPTR) == gCpWptr) return true;
        if (i < 1000u) delay(20);
        else waitMs(1);
    }
    return false;
}

volatile uint64_t *getL3TableLocked(uint64_t iova, bool allocIfMissing, bool *isCachedOut = nullptr) {
    uint32_t l1i = (uint32_t)((iova >> 30) & 0x1ffu);
    uint32_t l2i = (uint32_t)((iova >> 21) & 0x1ffu);
    if (isCachedOut) *isCachedOut = false;
    if (l1i < 2u || l1i >= 2u + kMaxClientL1) return nullptr;
    uint32_t l1Slot = l1i - 2u;
    if (l1i == 2u) {
        if (l2i == 0u) return (volatile uint64_t *)(gBlob + kArenaL3);
        if (l2i <= kL3SlabTables && gL3Slab) {
            uint32_t slabSlot = l2i - 1u;
            volatile uint64_t *l2 = (volatile uint64_t *)(gBlob + kArenaL2);
            vm_offset_t va = gL3Slab + slabSlot * 0x1000u;
            if ((l2[l2i] & 3u) != kGpuPteTable) {
                l2[l2i] = (gL3SlabPa + (uint64_t)slabSlot * 0x1000ULL) | kGpuPteTable;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            return (volatile uint64_t *)va;
        }
    }

    if (gExtraL3Va[l1Slot][l2i]) {
        if (isCachedOut) *isCachedOut = true;
        return (volatile uint64_t *)gExtraL3Va[l1Slot][l2i];
    }
    if (!allocIfMissing) return nullptr;

    volatile uint64_t *l2 = nullptr;
    bool l2Cached = false;
    if (l1i == 2u) {
        l2 = (volatile uint64_t *)(gBlob + kArenaL2);
    } else {
        if (!gExtraL2Va[l1Slot]) {
            IOBufferMemoryDescriptor *l2d = nullptr;
            uint64_t l2pa = 0;
            vm_offset_t l2va = 0;
            if (!allocCachedPage(&l2d, &l2pa, &l2va)) return nullptr;
            gExtraL2Desc[l1Slot] = l2d;
            gExtraL2Pa[l1Slot] = l2pa;
            gExtraL2Va[l1Slot] = l2va;
            volatile uint64_t *l1 = (volatile uint64_t *)(gBlob + kGmemL1);
            l1[l1i] = l2pa | kGpuPteTable;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        l2 = (volatile uint64_t *)gExtraL2Va[l1Slot];
        l2Cached = true;
    }

    IOBufferMemoryDescriptor *d = nullptr;
    uint64_t pa = 0;
    vm_offset_t va = 0;
    if (!allocCachedPage(&d, &pa, &va)) return nullptr;
    gExtraL3Desc[l1Slot][l2i] = d;
    gExtraL3Pa[l1Slot][l2i] = pa;
    gExtraL3Va[l1Slot][l2i] = va;
    l2[l2i] = pa | kGpuPteTable;
    if (l2Cached) dcacheClean((const void *)&l2[l2i], sizeof(uint64_t));
    else __asm__ volatile("dsb sy" ::: "memory");
    if (isCachedOut) *isCachedOut = true;
    return (volatile uint64_t *)va;
}

uint32_t gVaFreeCount = 0;

void vaInsertAtLocked(uint32_t idx, uint64_t off, uint64_t size) {
    if (gVaFreeCount >= kMaxVaExtents) return;
    if (idx < gVaFreeCount) {
        memmove(&gVaFree[idx + 1], &gVaFree[idx], (gVaFreeCount - idx) * sizeof(gVaFree[0]));
    }
    gVaFree[idx].off = off;
    gVaFree[idx].size = size;
    gVaFreeCount++;
}

void vaRemoveAtLocked(uint32_t idx) {
    if (idx >= gVaFreeCount) return;
    if (idx + 1 < gVaFreeCount) {
        memmove(&gVaFree[idx], &gVaFree[idx + 1], (gVaFreeCount - idx - 1u) * sizeof(gVaFree[0]));
    }
    gVaFreeCount--;
    gVaFree[gVaFreeCount] = {};
}

bool vaTakeLocked(uint64_t winOff, uint64_t winEnd, uint64_t size, uint64_t align, uint64_t *offOut) {
    uint64_t need = size;
    if (align < 0x1000ULL) align = 0x1000ULL;
    for (uint32_t i = 0; i < gVaFreeCount; i++) {
        uint64_t es = gVaFree[i].off, ez = gVaFree[i].size;
        if (ez < need) continue;
        uint64_t lo = es < winOff ? winOff : es;
        uint64_t hi = es + ez;
        if (hi > winEnd) hi = winEnd;
        if (hi <= lo || hi - lo < need) continue;
        uint64_t base = kVaClientBase + lo;
        uint64_t aligned = (base + align - 1ULL) & ~(align - 1ULL);
        uint64_t alignedOff = aligned - kVaClientBase;
        if (alignedOff + need > hi) continue;
        *offOut = alignedOff;
        uint64_t headSz = alignedOff - es;
        uint64_t remOff = alignedOff + need;
        uint64_t remSz = es + ez - remOff;
        if (headSz == 0 && remSz == 0) {
            vaRemoveAtLocked(i);
        } else if (headSz == 0) {
            gVaFree[i].off = remOff;
            gVaFree[i].size = remSz;
        } else {
            gVaFree[i].size = headSz;
            if (remSz > 0) {
                vaInsertAtLocked(i + 1u, remOff, remSz);
            }
        }
        return true;
    }
    return false;
}

void vaGiveLocked(uint64_t off, uint64_t size) {
    uint64_t start = off;
    uint64_t end = off + size;
    if (end > kVaClientSize) end = kVaClientSize;
    if (end <= start) return;

    uint32_t at = 0;
    while (at < gVaFreeCount && gVaFree[at].off < start) at++;
    if (at > 0 && gVaFree[at - 1u].off + gVaFree[at - 1u].size == start) {
        gVaFree[at - 1u].size += (end - start);
        if (at < gVaFreeCount && end == gVaFree[at].off) {
            gVaFree[at - 1u].size += gVaFree[at].size;
            vaRemoveAtLocked(at);
        }
        return;
    }
    if (at < gVaFreeCount && end == gVaFree[at].off) {
        gVaFree[at].off = start;
        gVaFree[at].size += (end - start);
        return;
    }
    vaInsertAtLocked(at, start, end - start);
}

bool bringupGpu() {
    setDiag("mapping-mmio");
    gGcc    = ml_io_map((vm_offset_t)kGpuGccPa, 0x80000);
    gCc     = ml_io_map((vm_offset_t)kGpuCcPa, 0x9000);
    gDbgc   = ml_io_map((vm_offset_t)kGpuCxDbgcPa, 0x800);
    gMisc   = ml_io_map((vm_offset_t)kGpuCxMiscPa, 0x1000);
    gGmu    = ml_io_map((vm_offset_t)kGpuGmuPa, 0x30000);
    gSmmu   = ml_io_map((vm_offset_t)kGpuSmmuPa, 0x10000);
    gCore   = ml_io_map((vm_offset_t)kGpuPa, 0x40000);
    gPdcCfg = ml_io_map((vm_offset_t)kGpuPdcCfgPa, 0x10000);
    gPdcSeq = ml_io_map((vm_offset_t)kGpuPdcSeqPa, 0x10000);
    if (!gGcc || !gCc || !gGmu || !gSmmu || !gCore || !gPdcCfg || !gPdcSeq) {
        setDiag("mmio-map-failed");
        return false;
    }

    if (!allocContigBlob(kBlobBytes, &gBlobDesc, &gBlobPa, &gBlob)) {
        setDiag("blob-alloc-failed");
        return false;
    }
    if (!allocContigBlob((size_t)kL3SlabTables * 0x1000u, &gL3SlabDesc, &gL3SlabPa, &gL3Slab)) {
        setDiag("l3-slab-alloc-failed");
        return false;
    }

    // Copy SQE (+4 header skip per adreno_fw_create_bo) + ZAP firmware into blob
    const uint32_t sqeSkip = (kA630SqeFwSize > 4u && (kA630SqeFwSize % 8u) == 4u) ? 4u : 0u;
    for (uint32_t o = sqeSkip; o < kA630SqeFwSize; o += 4) {
        uint32_t w = 0;
        for (uint32_t b = 0; b < 4 && o + b < kA630SqeFwSize; b++) w |= (uint32_t)kA630SqeFw[o + b] << (8 * b);
        wr32(gBlob, kCpSqe + (o - sqeSkip), w);
    }
    for (uint32_t o = 0; o < kA630ZapMdtSize; o += 4) {
        uint32_t w = 0;
        for (uint32_t b = 0; b < 4 && o + b < kA630ZapMdtSize; b++) w |= (uint32_t)kA630ZapMdt[o + b] << (8 * b);
        wr32(gBlob, kZapMdtOff + o, w);
    }
    for (uint32_t o = 0; o < kA630ZapB02Size; o += 4) {
        uint32_t w = 0;
        for (uint32_t b = 0; b < 4 && o + b < kA630ZapB02Size; b++) w |= (uint32_t)kA630ZapB02[o + b] << (8 * b);
        wr32(gBlob, kZapSegOff + o, w);
    }

    // Stage 2a-2c: CX power + clocks
    setDiag("power-cx-clocks");
    uint32_t ahb = rd32(gGcc, kGccCfgAhb);
    if (ahb & kCbcrOff) {
        wr32(gGcc, kGccCfgAhb, ahb | 1u);
        for (int i = 0; i < 50 && (rd32(gGcc, kGccCfgAhb) & kCbcrOff); i++) waitMs(1);
    }
    uint32_t cx = rd32(gCc, kGpuccCxGdscr);
    uint32_t hw = rd32(gCc, kGpuccCxHwCtrl);
    if (((cx | hw) & kGdscPowerOn) == 0 && !(cx & kGdscHwControl)) {
        wr32(gCc, kGpuccCxGdscr, cx & ~kGdscSwCollapse);
        for (int i = 0; i < 500 && !((rd32(gCc, kGpuccCxGdscr) | rd32(gCc, kGpuccCxHwCtrl)) & kGdscPowerOn); i++) waitMs(1);
    }

    static const struct { bool gcc; uint32_t off; } branches[] = {
        { true, kGccMemnocGfx }, { true, kGccSnocDvm }, { true, kGccDdrssGpuAxi },
        { false, 0x109cu }, { false, 0x1078u }, { false, 0x1098u },
    };
    for (auto &b : branches) {
        vm_offset_t base = b.gcc ? gGcc : gCc;
        uint32_t v = rd32(base, b.off);
        if ((v & kCbcrOff) || !(v & 1u)) wr32(base, b.off, (v & ~kCbcrOff) | 1u);
    }
    uint32_t vote = rd32(gGcc, kGccPllVote);
    if (!(vote & kGccPllVoteGpuDiv)) wr32(gGcc, kGccPllVote, (vote & ~kCbcrOff) | kGccPllVoteGpuDiv);
    static const struct { uint32_t rcgr; uint32_t sel; } roots[] = {
        { kGpuccGmuRcgr, kRcgGpll0Div3 }, { kGpuccHubRcgr, kRcgGpll0Div4 },
    };
    for (auto &r : roots) {
        uint32_t was = rd32(gCc, r.rcgr + 4u);
        if ((was & kRcgSourceMask) != r.sel) {
            wr32(gCc, r.rcgr + 4u, (was & ~kRcgSourceMask) | r.sel);
            wr32(gCc, r.rcgr, rd32(gCc, r.rcgr) | kRcgUpdate);
        }
    }

    // Stage 3a: Hold GMU in reset & load a630_gmu.bin
    setDiag("gmu-fw-load");
    if (rd32(gGmu, kGmuSysReset) != 1u) {
        wr32(gGmu, kGmuSysReset, 1u);
        uint32_t held = 0;
        for (int i = 0; i < 100 && held != 1u; i++) { waitMs(1); held = rd32(gGmu, kGmuSysReset); }
        if (held != 1u) {
            uint32_t gdscr = rd32(gCc, kGpuccCxGdscr);
            wr32(gCc, kGpuccCxGdscr, (gdscr | kGdscSwCollapse) & ~kGdscHwControl);
            for (int i = 0; i < 100 && (rd32(gCc, kGpuccCxGdscr) & kGdscPowerOn); i++) waitMs(1);
            wr32(gCc, kGpuccCxGdscr, rd32(gCc, kGpuccCxGdscr) & ~kGdscSwCollapse);
            for (int i = 0; i < 100 && !(rd32(gCc, kGpuccCxGdscr) & kGdscPowerOn); i++) waitMs(1);
            wr32(gGmu, kGmuSysReset, 1u);
            for (int i = 0; i < 100 && rd32(gGmu, kGmuSysReset) != 1u; i++) waitMs(1);
        }
    }
    for (uint32_t o = 0; o < kGmuFwBytes && o < kA630GmuFwSize; o += 4) {
        uint32_t w = u32le(kA630GmuFw + o);
        *(volatile uint32_t *)(gGmu + kGmuItcm + o) = w;
    }
    __asm__ volatile("dmb oshst" ::: "memory");
    static const uint32_t probeAt[] = {0x0u, 0x4000u, 0x7ffcu};
    for (uint32_t p : probeAt) {
        if (*(volatile uint32_t *)(gGmu + kGmuItcm + p) != u32le(kA630GmuFw + p)) {
            setDiag("gmu-tcm-mismatch@0x%x", p);
            return false;
        }
    }

    // Stage 3d: RPMh/PDC + GMU boot
    setDiag("gmu-boot");
    if (!rpmhUcodeAndStart()) { setDiag("rpmh-init-failed"); return false; }
    wr32(gGmu, kGmuGeneral7, 1u);
    wr32(gGmu, kGmuHfiSfr, kGmuChipId);
    wr32(gGmu, kGmuHfiQtblInfo, 1u);
    wr32(gGmu, kGmuHfiQtblAddr, kVaHfi);
    wr32(gGmu, kGmuPwrColCpMsg, kVaLog);
    wr32(gGmu, kGmuSysbusCfg, 1u);
    wr32(gGmu, kGmuIcacheCfg, 1u);
    wr32(gGmu, kGmuDcacheCfg, 1u);
    wr32(gGmu, kGmuPwrColInterFr, 0x9c40400u);
    wr32(gGmu, kGmuRpmhCtrl, 0xf11u);
    wr32(gGmu, kGmuBootConfig, 0x02u);
    wr32(gGmu, kGmuAhbFenceRange, 0x80000000u | (0xau << 18) | 0xa0u);
    wr32(gGmu, kGmuCm3Cfg, 0x4052u);
    wr32(gGmu, kGmuFwInit, 0u);
    wr32(gGmu, kGmuWfiConfig, 0u);
    wr32(gGmu, kGmuSysReset, 1u);
    wr32(gGmu, kGmuPwrColCpResp, 0u);
    wr32(gGmu, kGmuSysReset, 0u);

    uint32_t fwInit = 0;
    for (int i = 0; i < 50; i++) {
        fwInit = rd32(gGmu, kGmuFwInit);
        if (fwInit == kGmuFwRunning) break;
        waitMs(1);
    }
    if (fwInit != kGmuFwRunning) { setDiag("gmu-fw-timeout=0x%x", fwInit); return false; }

    // Stage 3e: SMMU page tables + HFI tables + SMMU contexts CB0/CB1
    setDiag("smmu-hfi-init");
    {
        volatile uint64_t *l1  = (volatile uint64_t *)(gBlob + kGmemL1);
        volatile uint64_t *l2  = (volatile uint64_t *)(gBlob + kGmemL2);
        volatile uint64_t *l3a = (volatile uint64_t *)(gBlob + kGmemL3a);
        volatile uint64_t *l3b = (volatile uint64_t *)(gBlob + kGmemL3b);
        l1[(kVaHfi >> 30) & 0x1ff]   = (gBlobPa + kGmemL2) | kGpuPteTable;
        l2[(kVaDummy >> 21) & 0x1ff] = (gBlobPa + kGmemL3a) | kGpuPteTable;
        l2[(kVaDump >> 21) & 0x1ff]  = (gBlobPa + kGmemL3b) | kGpuPteTable;
        l3a[(kVaDummy >> 12) & 0x1ff] = (gBlobPa + kGmemDummy) | kGpuPtePage;
        for (uint32_t i = 0; i < kGmemHfiBytes / 0x1000u; i++) {
            l3a[((kVaHfi >> 12) & 0x1ff) + i] = (gBlobPa + kGmemHfi + 0x1000u * i) | kGpuPtePage;
        }
        for (uint32_t i = 0; i < kGmemDumpBytes / 0x1000u; i++) {
            l3b[((kVaDump >> 12) & 0x1ff) + i] = (gBlobPa + kGmemDump + 0x1000u * i) | kGpuPtePage;
        }
        l3b[(kVaLog >> 12) & 0x1ff] = (gBlobPa + kGmemLog) | kGpuPtePage;

        volatile uint64_t *l3cp = (volatile uint64_t *)(gBlob + kCpL3);
        l2[(kVaCpRing >> 21) & 0x1ff] = (gBlobPa + kCpL3) | kGpuPteTable;
        for (uint32_t i = 0; i < kCpRingBytes / 0x1000u; i++) {
            l3cp[((kVaCpRing >> 12) & 0x1ff) + i] = (gBlobPa + kCpRing + 0x1000u * i) | kGpuPtePage;
        }
        for (uint32_t i = 0; i < kCpSqeBytes / 0x1000u; i++) {
            l3cp[((kVaCpSqe >> 12) & 0x1ff) + i] = (gBlobPa + kCpSqe + 0x1000u * i) | kGpuPtePage | kGpuPteRoBit;
        }
        l3cp[(kVaCpScratch >> 12) & 0x1ff] = (gBlobPa + kCpScratch) | kGpuPtePage;

        // Client aperture L1[2] -> Arena L2, L1[3..15] allocated on demand, Arena L2[0] -> Arena L3
        volatile uint64_t *al2 = (volatile uint64_t *)(gBlob + kArenaL2);
        volatile uint64_t *al3 = (volatile uint64_t *)(gBlob + kArenaL3);
        l1[(kVaClientTest >> 30) & 0x1ff]  = (gBlobPa + kArenaL2) | kGpuPteTable;
        al2[(kVaClientTest >> 21) & 0x1ff] = (gBlobPa + kArenaL3) | kGpuPteTable;
        al3[(kVaClientTest >> 12) & 0x1ff] = (gBlobPa + kArenaData) | kGpuPtePage;
        al3[(kVaClientIb >> 12) & 0x1ff]   = (gBlobPa + kArenaData + 0x1000u) | kGpuPtePage;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    {
        volatile uint32_t *t = (volatile uint32_t *)(gBlob + kGmemHfi);
        static const struct { uint32_t id, pri; } q[4] = {{0, 10}, {4, 10}, {5, 40}, {1, 20}};
        t[0] = 0u; t[1] = 4u * (kHfiQtblHdrDw + 4u * kHfiQhdrDw); t[2] = kHfiQtblHdrDw; t[3] = kHfiQhdrDw; t[4] = 4u; t[5] = 4u;
        for (uint32_t i = 0; i < 4; i++) {
            volatile uint32_t *qh = t + kHfiQtblHdrDw + i * kHfiQhdrDw;
            qh[0] = (i == 3) ? 0u : 1u;
            qh[1] = kVaHfi + 0xe0u + 0x1000u * i;
            qh[2] = ((i == 0 ? 10u : q[i].pri) << 8) | q[i].id;
            qh[3] = 1024u;
            qh[6] = 1u; qh[7] = 1u; qh[8] = 1u; qh[10] = 0u; qh[11] = 0u;
        }
        __asm__ volatile("dmb oshst" ::: "memory");
    }

    // SMMU micro-MMU halt + attach-impl-defs
    {
        static const uint32_t implDefs[][2] = {
            {0x6000, 0x2378}, {0x6060, 0x1055}, {0x678c, 0x8}, {0x6794, 0x28},
            {0x6800, 0x6}, {0x6900, 0x3ff}, {0x6924, 0x204}, {0x6928, 0x11000},
            {0x6930, 0x800}, {0x6960, 0xffffffff}, {0x6b64, 0x1a5551}, {0x6b68, 0x9a82a382},
        };
        uint32_t ctrl = rd32(gSmmu, kSmmuMicroCtrl);
        wr32(gSmmu, kSmmuMicroCtrl, ctrl | kSmmuMicroHalt);
        for (int i = 0; i < 300 && !(rd32(gSmmu, kSmmuMicroCtrl) & kSmmuMicroIdle); i++) waitMs(1);
        for (auto &d : implDefs) wr32(gSmmu, d[0], d[1]);
        wr32(gSmmu, kSmmuMicroCtrl, rd32(gSmmu, kSmmuMicroCtrl) & ~kSmmuMicroHalt);
        __asm__ volatile("dmb oshst" ::: "memory");
    }

    auto setupCb = [](uint32_t cb, uint64_t asid) {
        vm_offset_t b = gSmmu + kSmmuCb(cb);
        uint64_t ttbr = (gBlobPa + kGmemL1) | (asid << 48);
        wr32(gSmmu, kSmmuGr1 + kSmmuCba2r(cb), 1u);
        wr32(gSmmu, kSmmuGr1 + kSmmuCbar(cb), kCbarS1);
        wr32(b, kSmmuCbTtbcr2, kTcr2Cb);
        wr32(b, kSmmuCbTcr, kTcrCb);
        __asm__ volatile("dmb oshst" ::: "memory");
        *(volatile uint64_t *)(b + kSmmuCbTtbr0) = ttbr;
        __asm__ volatile("dsb osh" ::: "memory");
        wr32(b, kSmmuCbMair0, kMair0Cb);
        wr32(b, kSmmuCbMair1, 0u);
        wr32(b, kSmmuCbActlr, kActlrCb);
        wr32(b, kSmmuCbFsr, rd32(b, kSmmuCbFsr));
        wr32(b, kSmmuCbTlbiall, 0u);
        tlbSyncCb(b);
        wr32(b, kSmmuCbSctlr, kSctlrCb);
        __asm__ volatile("dmb oshst" ::: "memory");
    };
    setupCb(0, 1);
    setupCb(1, 2);

    uint32_t preSmr0 = rd32(gSmmu, kSmmuSmr(0));
    uint32_t preSmr2 = rd32(gSmmu, kSmmuSmr(2));
    uint32_t preS2cr2 = rd32(gSmmu, kSmmuS2cr(2));
    uint32_t preScr0 = rd32(gSmmu, kSmmuScr0);
    static const struct { uint32_t slot, cb, sid; } streams[] = {{0, 0, 5}, {1, 0, 4}, {2, 1, 0}};
    for (auto &s : streams) {
        wr32(gSmmu, kSmmuS2cr(s.slot), kS2crTrans(s.cb));
        wr32(gSmmu, kSmmuSmr(s.slot), kSmrValid | s.sid);
        __asm__ volatile("dmb oshst" ::: "memory");
        if (rd32(gSmmu, kSmmuSmr(s.slot)) != (kSmrValid | s.sid)) {
            setDiag("smmu-smr%u-failed", s.slot);
            return false;
        }
    }
    uint32_t postS2cr2 = rd32(gSmmu, kSmmuS2cr(2));
    uint32_t postSmr2 = rd32(gSmmu, kSmmuSmr(2));
    tlbInvalidate();

    // Stage 5a: GX rail + SPTPRAC (matches dipper-xnu / Linux a6xx_gmu_start ordering)
    setDiag("gx-rail-clocks");
    if (!gxRailOn()) return false;
    if (!sptpracOn()) { setDiag("sptprac-failed"); return false; }

    // Stage 5b: HFI queues start + INIT + FW_VER + PERF_TABLE + BW_TABLE + TEST
    setDiag("hfi-handshake");
    wr32(gGmu, kGmuHfiCtrlInit, 1u);
    uint32_t hfiSt = 0;
    for (int i = 0; i < 100; i++) {
        hfiSt = rd32(gGmu, kGmuHfiStatus);
        if (hfiSt & 1u) break;
        waitMs(1);
    }
    if (!(hfiSt & 1u)) {
        setDiag("hfi-status-timeout st=0x%x sgfsr=0x%x fsr0=0x%x",
                hfiSt, rd32(gSmmu, kSmmuSgfsr), rd32(gSmmu + kSmmuCb(0), kSmmuCbFsr));
        return false;
    }

    gHfiCmdQh = (volatile uint32_t *)(gBlob + kGmemHfi + 4u * kHfiQtblHdrDw);
    gHfiMsgQh = (volatile uint32_t *)(gBlob + kGmemHfi + 4u * (kHfiQtblHdrDw + kHfiQhdrDw));
    gHfiCmdData = (volatile uint32_t *)(gBlob + kGmemHfi + 0xe0u);
    gHfiMsgData = (volatile uint32_t *)(gBlob + kGmemHfi + 0x10e0u);

    uint32_t h2fInit[5] = {hfiHdr(kHfiH2fInit, 5u, 0u), 0u, kVaDump, kGmemDumpBytes, 1u};
    if (hfiSend(h2fInit, 5) != (int)kHfiH2fInit) { setDiag("hfi-init-msg-failed"); return false; }
    uint32_t h2fVer[2] = {hfiHdr(kHfiH2fFwVer, 2u, 0u), 0x100a0000u};
    if (hfiSend(h2fVer, 2) != (int)kHfiH2fFwVer) { setDiag("hfi-ver-failed"); return false; }
    bool perfOk = gmuSendPerfAndBwTables();
    g_perseus_gpu_perf_ok = perfOk ? 1u : 0u;
    if (!perfOk) {
        IOLog("PerseusAdreno630: HFI perf/bw table setup failed (non-fatal)\n");
    }
    uint32_t h2fTest[4] = {hfiHdr(kHfiH2fTest, 4u, 0u), 0x12345678u, 0x9abcdef0u, 0u};
    if (hfiSend(h2fTest, 4) != (int)kHfiH2fTest) { setDiag("hfi-test-failed"); return false; }
    if (!gmuOobSet(kGmuOobGpuSet)) { setDiag("oob-gpu-set-failed"); return false; }
    uint32_t gx = rd32(gCc, kGpuccGxGdscr);
    if (!(gx & kGdscPowerOn)) {
        wr32(gCc, kGpuccGxGdscr, (gx & ~kGdscSwCollapse) & ~kGdscHwControl);
        for (int i = 0; i < 100 && !(rd32(gCc, kGpuccGxGdscr) & kGdscPowerOn); i++) waitMs(1);
    }
    if (!(rd32(gCc, kGpuccGxGdscr) & kGdscPowerOn)) { setDiag("gx-gdscr-off"); return false; }

    static const uint32_t gxClks[] = {0x1088u, 0x108cu, 0x1090u, 0x1060u, 0x1064u, 0x1054u};
    for (uint32_t off : gxClks) {
        uint32_t v = rd32(gCc, off);
        if (!(v & 1u) || (v & kCbcrOff)) {
            wr32(gCc, off, (v & ~kCbcrOff) | 1u);
            for (int k = 0; k < 20 && (rd32(gCc, off) & kCbcrOff); k++) waitMs(1);
        }
    }
    if (void *blobKva = gBlobDesc->getBytesNoCopy()) {
        dcacheCleanInval(blobKva, kBlobBytes);
    }

    auto tryCpInit = [&]() -> bool {
        cpWr(A6XX_RBBM_SW_RESET_CMD, 1u);
        delay(100);
        cpWr(A6XX_RBBM_SW_RESET_CMD, 0u);
        delay(50);

        const bool secvidDone = (cpRd(A6XX_RBBM_SECVID_TRUST_CNTL) == 0u);
        if (!secvidDone) {
            cpWr(A6XX_RBBM_SECVID_TSB_CNTL, 0u);
            cpWr64(A6XX_RBBM_SECVID_TSB_TRUSTED_BASE, 0ULL);
            cpWr(A6XX_RBBM_SECVID_TSB_TRUSTED_SIZE, 0u);
        }
        static const uint32_t addrMode[] = {
            A6XX_CP_ADDR_MODE_CNTL, A6XX_VSC_ADDR_MODE_CNTL, A6XX_GRAS_ADDR_MODE_CNTL,
            A6XX_RB_ADDR_MODE_CNTL, A6XX_PC_ADDR_MODE_CNTL, A6XX_HLSQ_ADDR_MODE_CNTL,
            A6XX_VFD_ADDR_MODE_CNTL, A6XX_VPC_ADDR_MODE_CNTL, A6XX_UCHE_ADDR_MODE_CNTL,
            A6XX_SP_ADDR_MODE_CNTL, A6XX_TPL1_ADDR_MODE_CNTL,
        };
        for (uint32_t r : addrMode) cpWr(r, 1u);
        if (!secvidDone) {
            cpWr(A6XX_RBBM_SECVID_TSB_ADDR_MODE, 1u);
        }
        wr32(gGmu, kGmuAoCgcMode, 0x20202u);
        wr32(gGmu, kGmuAoCgcDelay, 0x10111u);
        wr32(gGmu, kGmuAoCgcHyst, 0x5555u);

        cpWr(A6XX_RBBM_VBIF_CLIENT_QOS_CNTL, 3u);
        cpWr(A6XX_VBIF_GATE_OFF_WRREQ_EN, 9u);
        cpWr(A6XX_RBBM_PERFCTR_GPU_BUSY, 0xffffffffu);
        cpWr64(A6XX_UCHE_WRITE_RANGE_MAX, 0x0001ffffffffffc0ULL);
        cpWr64(A6XX_UCHE_TRAP_BASE, 0x0001fffffffff000ULL);
        cpWr64(A6XX_UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ULL);
        cpWr64(A6XX_UCHE_GMEM_RANGE_MIN, 0x00100000ULL);
        cpWr64(A6XX_UCHE_GMEM_RANGE_MAX, 0x00100000ULL + 0x100000ULL - 1ULL);
        cpWr(A6XX_UCHE_FILTER_CNTL, 0x804u);
        cpWr(A6XX_UCHE_CACHE_WAYS, 0x4u);
        cpWr(A6XX_CP_ROQ_THRESHOLDS_2, 0x010000c0u);
        cpWr(A6XX_CP_ROQ_THRESHOLDS_1, 0x8040362cu);
        cpWr(A6XX_CP_MEM_POOL_SIZE, 128u);
        cpWr(A6XX_PC_DBG_ECO_CNTL, 0x00180000u);
        cpWr(A6XX_CP_AHB_CNTL, 1u);
        cpWr(A6XX_RBBM_PERFCTR_CNTL, 1u);
        // SDM845 A630 UBWC / NC_MODE_CNTL profile
        cpWr(A6XX_RB_NC_MODE_CNTL, 4u);
        cpWr(A6XX_TPL1_NC_MODE_CNTL, 4u);
        cpWr(A6XX_SP_NC_MODE_CNTL, 4u);
        cpWr(A6XX_UCHE_MODE_CNTL, 0x00400000u);
        cpWr(A6XX_RBBM_NC_MODE_CNTL, 0u);
        cpWr(A6XX_RBBM_INTERFACE_HANG_CNTL, (1u << 30) | 0x1fffffu);
        cpWr(A6XX_UCHE_CLIENT_PF, (1u << 7) | 1u);
        wr32(gGmu, kGmuAoBusyMask, 0xff000000u);
        wr32(gGmu, kGmuPwrCntSel0, (rd32(gGmu, kGmuPwrCntSel0) & ~0xffu) | (1u << 5));
        wr32(gGmu, kGmuPowerCounter, 1u);
        cpWr64(A6XX_CP_SQE_INSTR_BASE, kVaCpSqe);
        cpWr64(A6XX_CP_RB_BASE, kVaCpRing);
        cpWr(A6XX_CP_RB_CNTL, kCpRbCntlValue);
        cpWr64(A6XX_CP_RB_RPTR_ADDR, kVaCpScratch);
        __asm__ volatile("dsb sy" ::: "memory");

        cpWr(A6XX_RBBM_INT_CLEAR_CMD, 0x00ffffffu);
        cpWr(A6XX_CP_RB_WPTR, 0u);
        gCpWptr = 0;
        cpWr(A6XX_CP_SQE_CNTL, 1u);
        ringEmit(pkt7(kCpMeInit, 8u));
        ringEmit(0x0000002fu);
        ringEmit(0x00000003u);
        ringEmit(0x20000000u);
        for (int i = 0; i < 5; i++) ringEmit(0u);
        ringFlush();
        return ringWaitIdle(1500);
    };

    // Stage 7: CP hw_init + SQE + CP_ME_INIT (CB1; if stalled, try PAS13 zap before CP_ME_INIT)
    setDiag("cp-hw-init");
    uint32_t preRbbm = cpRd(A6XX_RBBM_STATUS);
    uint32_t preCp1  = cpRd(A6XX_CP_STATUS_1);
    bool cpReady = tryCpInit();
    uint32_t firstR = cpRd(A6XX_CP_RB_RPTR);
    bool zapDone = false;
    bool zapTryOk = false;
    if (!cpReady) {
        zapTryOk = loadZap();
        zapDone = zapTryOk;
        if (zapTryOk) {
            cpReady = tryCpInit();
        }
    }
    if (!cpReady) {
        vm_offset_t cb1 = gSmmu + kSmmuCb(1);
        cpWr(A6XX_CP_SQE_STAT_ADDR, 0u);
        uint32_t sqp0 = cpRd(A6XX_CP_SQE_STAT_DATA);
        cpWr(A6XX_CP_SQE_STAT_ADDR, 1u);
        uint32_t sqp1 = cpRd(A6XX_CP_SQE_STAT_DATA);
        snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2),
                 "cx=%x zap=%d r0=%u sq=%x/%x cntl=%x am=%x f1=%x far1=%x gf=%x",
                 cx, zapTryOk ? 1 : 0, firstR, sqp0, sqp1,
                 cpRd(A6XX_CP_RB_CNTL), cpRd(A6XX_CP_ADDR_MODE_CNTL),
                 rd32(cb1, kSmmuCbFsr), rd32(cb1, 0x060u), rd32(gSmmu, kSmmuSgfsr));
        setDiag("cp-to r=%u/%u s=%x c1=%x pre=%x/%x hwf=%x pr=%x",
                cpRd(A6XX_CP_RB_RPTR), cpRd(A6XX_CP_RB_WPTR),
                cpRd(A6XX_RBBM_STATUS), cpRd(A6XX_CP_STATUS_1),
                preRbbm, preCp1, cpRd(A6XX_CP_HW_FAULT), cpRd(A6XX_CP_PROTECT_STATUS));
        (void)preSmr0; (void)preScr0; (void)preS2cr2; (void)postS2cr2; (void)preSmr2; (void)postSmr2;
        return false;
    }

    setDiag("zap-pas13");
    if (cpRd(A6XX_RBBM_SECVID_TRUST_CNTL) != 0u) {
        if (!zapDone && !loadZap()) { setDiag("zap-load-failed"); return false; }
        ringEmit(pkt7(kCpSetSecureMode, 1u));
        ringEmit(0u);
        ringFlush();
        if (!ringWaitIdle(2000)) { setDiag("secure-mode0-timeout"); return false; }
    }

    // Self-test stage A: direct ring NOP + MEM_WRITE + CACHE_FLUSH_TS in L1[1] (scratch)
    setDiag("cp-selftest");
    volatile uint32_t *memWr = (volatile uint32_t *)(gBlob + kCpScratch + kScratchMemWrOff);
    volatile uint32_t *tsWr  = (volatile uint32_t *)(gBlob + kCpScratch + kScratchTsOff);
    *memWr = 0u;
    *tsWr  = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    ringEmit(pkt7(kCpNop, 1u));
    ringEmit(0u);
    ringEmit(pkt7(kCpMemWrite, 3u));
    ringEmit(kVaCpScratch + kScratchMemWrOff);
    ringEmit(0u);
    ringEmit(0x5ee70001u);
    ringEmit(pkt7(kCpEventWrite, 4u));
    ringEmit(kCpEventWriteIrq | kCpCacheFlushTs);
    ringEmit(kVaCpScratch + kScratchTsOff);
    ringEmit(0u);
    ringEmit((uint32_t)(++gCpSeq));
    ringFlush();
    bool nopIdle = ringWaitIdle(3000);
    for (int i = 0; i < 500 && (*memWr != 0x5ee70001u || *tsWr != (uint32_t)gCpSeq); i++) waitMs(1);

    // Self-test stage B: client IB in L1[2]
    volatile uint32_t *ib   = (volatile uint32_t *)(gBlob + kArenaData + 0x1000u);
    volatile uint32_t *out1 = (volatile uint32_t *)(gBlob + kArenaData + 0x40u);
    volatile uint32_t *fenceSlot = (volatile uint32_t *)(gBlob + kCpScratch + kScratchFenceOff);
    *out1 = 0u;
    *fenceSlot = 0u;
    ib[0] = pkt7(kCpNop, 1u);
    ib[1] = 0u;
    ib[2] = pkt7(kCpMemWrite, 3u);
    ib[3] = kVaClientTest + 0x40u;
    ib[4] = 0u;
    ib[5] = 0x6030a630u;
    __asm__ volatile("dsb sy" ::: "memory");

    bool ibIdle = false;
    if (nopIdle && *memWr == 0x5ee70001u && *tsWr == (uint32_t)gCpSeq) {
        ringEmit(pkt7(kCpIndirectBufferPfe, 3u));
        ringEmit(kVaClientIb);
        ringEmit(0u);
        ringEmit(6u);
        ringEmit(pkt7(kCpEventWrite, 4u));
        ringEmit(kCpCacheFlushTs);
        ringEmit(kVaCpScratch + kScratchFenceOff);
        ringEmit(0u);
        ringEmit((uint32_t)(++gCpSeq));
        ringFlush();
        ibIdle = ringWaitIdle(3000);
        for (int i = 0; i < 500 && (*fenceSlot != (uint32_t)gCpSeq || *out1 != 0x6030a630u); i++) waitMs(1);
    }

    if (!nopIdle || *memWr != 0x5ee70001u || !ibIdle || *fenceSlot != (uint32_t)gCpSeq || *out1 != 0x6030a630u) {
        vm_offset_t cb1 = gSmmu + kSmmuCb(1);
        cpWr(A6XX_CP_SQE_STAT_ADDR, 0u);
        uint32_t sqp0 = cpRd(A6XX_CP_SQE_STAT_DATA);
        cpWr(A6XX_CP_SQE_STAT_ADDR, 1u);
        uint32_t sqp1 = cpRd(A6XX_CP_SQE_STAT_DATA);
        snprintf(g_perseus_gpu_diag2, sizeof(g_perseus_gpu_diag2),
                 "sq=%x/%x f1=%x far1=%x fs1=%x gf=%x syn=%x hwf=%x pr=%x c1=%x",
                 sqp0, sqp1, rd32(cb1, kSmmuCbFsr), rd32(cb1, 0x060u), rd32(cb1, 0x068u),
                 rd32(gSmmu, kSmmuSgfsr), rd32(gSmmu, 0x050u),
                 cpRd(A6XX_CP_HW_FAULT), cpRd(A6XX_CP_PROTECT_STATUS), cpRd(A6XX_CP_STATUS_1));
        setDiag("cp-st-fail ni=%d mw=%x ts=%x ib=%d out=%x f=%u/%u r=%u/%u rb=%x",
                nopIdle ? 1 : 0, *memWr, *tsWr, ibIdle ? 1 : 0, *out1,
                *fenceSlot, (uint32_t)gCpSeq, cpRd(A6XX_CP_RB_RPTR), cpRd(A6XX_CP_RB_WPTR),
                cpRd(A6XX_RBBM_STATUS));
        return false;
    }

    gVaFree[0].off = 0;
    gVaFree[0].size = kVaClientSize;
    gVaFreeCount = 1u;

    // Release boot OOB votes, boost GPU to max perf level (710 MHz) and vote DDR/LLCC bandwidth.
    gmuOobClear(kGmuOobGpuSet);
    gmuOobClear(kGmuOobBootSlumb);
    waitMs(1);
    bool freqOk = gmuSetFreq(7u, true);
    g_perseus_gpu_mhz = freqOk ? 710u : 257u;
    g_perseus_gpu_ddr_ok = voteDdrBandwidth();

    initStatusPage();
    gFenceWakeLock = IOLockAlloc();
    gFenceCall = thread_call_allocate(&adrenoFenceWakeCall, nullptr);
    cpWr(A6XX_RBBM_INT_CLEAR_CMD, 0x00ffffffu);
    cpWr(A6XX_RBBM_INT_0_MASK, 0u);
    if (&armcpu_spi_attach && gFenceWakeLock && gFenceCall) {
        if (armcpu_spi_attach(kGpuGicSpiIntId, false, &adrenoIrqHandler, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            cpWr(A6XX_RBBM_INT_0_MASK, kRbbmIntCpCacheFlushTs);
            __asm__ volatile("dsb sy" ::: "memory");
            gIrqAttached = true;
        }
    }
    publishStatusPage();

    gGpuLive = true;
    uint32_t t0 = rd32(gGmu, kGmuAoCounterL);
    waitMs(1);
    uint32_t t1 = rd32(gGmu, kGmuAoCounterL);
    setDiag("live A630 (0x06030001) fence=%llu tick=%u->%u slab=%uMiB",
            (unsigned long long)gCpSeq, t0, t1, (kL3SlabTables * 2u));
    return true;
}

void adrenoStartThread(void *, wait_result_t) {
    // Wait until PerseusGopDisplay has finished IOGPUFamily preModLoad so MMIO & Kext init never contend.
    for (int i = 0; i < 100 && !g_perseus_gop_premod_done; i++) {
        IOSleep(100);
    }
    IOSleep(200);
    uint32_t off = 0;
    (void)PE_parse_boot_argn("nogpu", &off, sizeof(off));
    if (off) {
        setDiag("disabled (nogpu)");
        thread_terminate(current_thread());
        return;
    }
    IOLockLock(gGpuLock);
    bool ok = bringupGpu();
    IOLockUnlock(gGpuLock);
    if (ok) {
        perseus_adreno_publish_service();
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void start_perseus_adreno(void) {
    if (gStarted) return;
    gStarted = true;
    gGpuLock = IOLockAlloc();
    thread_t th = nullptr;
    if (kernel_thread_start(adrenoStartThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}

extern "C" bool perseus_adreno_is_live(void) {
    return gGpuLive;
}

IOReturn perseus_adreno_get_device_info(NativeAdrenoAbiDeviceInfo *out) {
    if (!out) return kIOReturnBadArgument;
    if (!gGpuLive) return kIOReturnNotReady;
    memset(out, 0, sizeof(*out));
    out->chip_id = 0x06030001u;
    out->gmem_bytes = 1u << 20;               // 1 MiB A630 GMEM
    out->gmem_base = 0x00100000ULL;
    out->uche_trap_base = 0x0001fffffffff000ULL;
    out->va_start = kVaClientBase;
    out->va_size = kVaClientSize;
    out->highest_bank_bit = 15u;              // SDM845 4-channel LPDDR4x
    out->ubwc_swizzle = 6u;                   // SDM845 UBWC 2.0 levels 2+3
    out->macrotile_mode = 0u;                 // FDL_MACROTILE_4_CHANNEL
    out->ubwc_version = 2u;                   // UBWC 2.0
    out->flags = NativeAdrenoDeviceClientIova | NativeAdrenoDeviceCachedCoherent;
    return kIOReturnSuccess;
}

void perseus_adreno_window_acquire(int pid, const char *proc, uint64_t *outStart, uint64_t *outSize) {
    if (!outStart || !outSize) return;
    IOLockLock(gGpuLock);
    uint32_t seq = ++gWinSeq;
    if (proc && strcmp(proc, "backboardd") == 0) {
        gWinSlots[0].pid = pid;
        gWinSlots[0].openRefs++;
        gWinSlots[0].lastSeq = seq;
        IOLockUnlock(gGpuLock);
        *outStart = kVaServerStart;
        *outSize = kVaServerSize;
        return;
    }
    int32_t match = -1, empty = -1, idle = -1;
    uint32_t bestIdleSeq = UINT32_MAX;
    for (uint32_t k = 1; k < kNumWindowSlots; k++) {
        if (pid > 0 && gWinSlots[k].pid == pid) {
            match = (int32_t)k;
            break;
        }
        if (empty < 0 && gWinSlots[k].pid == 0) empty = (int32_t)k;
        if (gWinSlots[k].openRefs == 0 && gWinSlots[k].lastSeq < bestIdleSeq) {
            bestIdleSeq = gWinSlots[k].lastSeq;
            idle = (int32_t)k;
        }
    }
    uint32_t chosen = (match >= 0) ? (uint32_t)match
                    : (empty >= 0) ? (uint32_t)empty
                    : (idle >= 0)  ? (uint32_t)idle
                                   : (kNumWindowSlots - 1u);
    gWinSlots[chosen].pid = pid;
    gWinSlots[chosen].openRefs++;
    gWinSlots[chosen].lastSeq = seq;
    IOLockUnlock(gGpuLock);
    *outStart = kVaOtherBase + (uint64_t)(chosen - 1u) * kVaOtherStride;
    *outSize = kVaOtherStride;
}

void perseus_adreno_window_release(int pid) {
    if (pid <= 0 || !gGpuLock) return;
    IOLockLock(gGpuLock);
    for (uint32_t k = 0; k < kNumWindowSlots; k++) {
        if (gWinSlots[k].pid == pid && gWinSlots[k].openRefs > 0) {
            gWinSlots[k].openRefs--;
        }
    }
    IOLockUnlock(gGpuLock);
}

bool perseus_adreno_iova_alloc_range(uint64_t winStart, uint64_t winSize, uint64_t bytes, uint64_t align, uint64_t *iovaOut) {
    if (!gGpuLive || !bytes || (bytes & 0xfffULL) || !iovaOut) return false;
    if (winStart < kVaClientBase || winStart + winSize < winStart ||
        (winStart - kVaClientBase) + winSize > kVaClientSize) {
        return false;
    }
    uint64_t winOff = winStart - kVaClientBase;
    uint64_t winEnd = winOff + winSize;
    IOLockLock(gGpuLock);
    uint64_t off = 0;
    bool ok = vaTakeLocked(winOff, winEnd, bytes, align, &off);
    IOLockUnlock(gGpuLock);
    if (ok) *iovaOut = kVaClientBase + off;
    return ok;
}

bool perseus_adreno_iova_alloc(uint64_t bytes, uint64_t align, uint64_t *iovaOut) {
    return perseus_adreno_iova_alloc_range(kVaClientBase, kVaClientSize, bytes, align, iovaOut);
}

bool perseus_adreno_iova_reserve(uint64_t iova, uint64_t bytes) {
    if (!gGpuLive || !bytes || (iova & 0xfffULL) || (bytes & 0xfffULL)) return false;
    if (iova < kVaClientBase || iova + bytes < iova || (iova - kVaClientBase) + bytes > kVaClientSize) return false;
    uint64_t off = iova - kVaClientBase;
    uint64_t need = bytes;
    IOLockLock(gGpuLock);
    bool ok = false;
    for (uint32_t i = 0; i < gVaFreeCount; i++) {
        uint64_t es = gVaFree[i].off, ez = gVaFree[i].size;
        if (ez == 0 || off < es || off + need > es + ez) continue;
        uint64_t headSz = off - es;
        uint64_t tailOff = off + need;
        uint64_t tailSz = es + ez - tailOff;
        if (headSz == 0 && tailSz == 0) {
            vaRemoveAtLocked(i);
        } else if (headSz == 0) {
            gVaFree[i].off = tailOff;
            gVaFree[i].size = tailSz;
        } else {
            gVaFree[i].size = headSz;
            if (tailSz > 0) {
                vaInsertAtLocked(i + 1u, tailOff, tailSz);
            }
        }
        ok = true;
        break;
    }
    IOLockUnlock(gGpuLock);
    return ok;
}

void perseus_adreno_iova_free(uint64_t iova, uint64_t bytes) {
    if (!bytes || (iova & 0xfffULL) || (bytes & 0xfffULL)) return;
    if (iova < kVaClientBase || (iova - kVaClientBase) + bytes > kVaClientSize) return;
    IOLockLock(gGpuLock);
    vaGiveLocked(iova - kVaClientBase, bytes);
    IOLockUnlock(gGpuLock);
}

bool perseus_adreno_vm_map_md(uint64_t iova, IOMemoryDescriptor *md, uint64_t bytes, bool readonly, bool coherent) {
    if (!gGpuLive || !md || !bytes || (iova & 0xfffULL) || (bytes & 0xfffULL)) return false;
    if (iova < kVaClientBase || iova + bytes < iova || (iova - kVaClientBase) + bytes > kVaClientSize) return false;

    const uint64_t pteFlags = (coherent ? kGpuPtePageWbIs : kGpuPtePage) | (readonly ? kGpuPteRoBit : 0ULL);
    IOLockLock(gGpuLock);
    uint64_t off = 0;
    uint64_t mappedBytes = 0;
    bool ok = true;
    while (off < bytes && ok) {
        IOByteCount segLen = 0;
        addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffULL) || (pa >= (1ULL << 40)) || segLen < 0x1000u) {
            ok = false;
            break;
        }
        uint64_t chunk = segLen & ~0xfffULL;
        if (chunk > bytes - off) chunk = bytes - off;
        uint64_t curVa = iova + off;
        uint64_t curPa = pa;
        uint64_t rem = chunk;
        while (rem > 0) {
            bool cached = false;
            volatile uint64_t *l3 = getL3TableLocked(curVa, true, &cached);
            if (!l3) { ok = false; break; }
            uint32_t idx = (uint32_t)((curVa >> 12) & 0x1ffu);
            uint32_t avail = 512u - idx;
            uint64_t pages = rem >> 12;
            uint32_t span = pages < avail ? (uint32_t)pages : avail;
            for (uint32_t i = 0; i < span; i++) {
                l3[idx + i] = (curPa + ((uint64_t)i << 12)) | pteFlags;
            }
            if (cached) dcacheClean((const void *)&l3[idx], (size_t)span * sizeof(uint64_t));
            uint64_t step = (uint64_t)span << 12;
            curVa += step;
            curPa += step;
            rem -= step;
            mappedBytes += step;
        }
        off += chunk;
    }
    if (!ok && mappedBytes > 0) {
        uint64_t curVa = iova;
        uint64_t rem = mappedBytes;
        while (rem > 0) {
            bool cached = false;
            volatile uint64_t *l3 = getL3TableLocked(curVa, false, &cached);
            uint32_t idx = (uint32_t)((curVa >> 12) & 0x1ffu);
            uint32_t avail = 512u - idx;
            uint64_t pages = rem >> 12;
            uint32_t span = pages < avail ? (uint32_t)pages : avail;
            if (l3) {
                for (uint32_t i = 0; i < span; i++) l3[idx + i] = 0ULL;
                if (cached) dcacheClean((const void *)&l3[idx], (size_t)span * sizeof(uint64_t));
            }
            uint64_t step = (uint64_t)span << 12;
            curVa += step;
            rem -= step;
        }
    }
    tlbInvalidateClient();
    if (!ok) gFaultCount++;
    IOLockUnlock(gGpuLock);
    return ok;
}

void perseus_adreno_vm_unmap(uint64_t iova, uint64_t bytes) {
    if (!gGpuLive || !bytes || (iova & 0xfffULL) || (bytes & 0xfffULL)) return;
    if (iova < kVaClientBase || (iova - kVaClientBase) + bytes > kVaClientSize) return;
    IOLockLock(gGpuLock);
    uint64_t curVa = iova;
    uint64_t rem = bytes;
    while (rem > 0) {
        bool cached = false;
        volatile uint64_t *l3 = getL3TableLocked(curVa, false, &cached);
        uint32_t idx = (uint32_t)((curVa >> 12) & 0x1ffu);
        uint32_t avail = 512u - idx;
        uint64_t pages = rem >> 12;
        uint32_t span = pages < avail ? (uint32_t)pages : avail;
        if (l3) {
            for (uint32_t i = 0; i < span; i++) l3[idx + i] = 0ULL;
            if (cached) dcacheClean((const void *)&l3[idx], (size_t)span * sizeof(uint64_t));
        }
        uint64_t step = (uint64_t)span << 12;
        curVa += step;
        rem -= step;
    }
    tlbInvalidateClient();
    IOLockUnlock(gGpuLock);
}

extern "C" void perseus_adreno_vm_unmap_batch(const uint64_t *iovas, const uint64_t *bytes, uint32_t count) {
    if (!gGpuLive || !iovas || !bytes || !count) return;
    IOLockLock(gGpuLock);
    bool any = false;
    for (uint32_t n = 0; n < count; n++) {
        uint64_t iova = iovas[n], sz = bytes[n];
        if (!sz || (iova & 0xfffULL) || (sz & 0xfffULL)) continue;
        if (iova < kVaClientBase || (iova - kVaClientBase) + sz > kVaClientSize) continue;
        uint64_t curVa = iova, rem = sz;
        while (rem > 0) {
            bool cached = false;
            volatile uint64_t *l3 = getL3TableLocked(curVa, false, &cached);
            uint32_t i0 = (uint32_t)((curVa >> 12) & 0x1ffu), av = 512u - i0;
            uint64_t pg = rem >> 12;
            uint32_t sp = pg < av ? (uint32_t)pg : av;
            if (l3) {
                for (uint32_t i = 0; i < sp; i++) l3[i0 + i] = 0ULL;
                if (cached) dcacheClean((const void *)&l3[i0], (size_t)sp * sizeof(uint64_t));
                any = true;
            }
            uint64_t st = (uint64_t)sp << 12;
            curVa += st; rem -= st;
        }
    }
    if (any) tlbInvalidateClient();
    IOLockUnlock(gGpuLock);
}

extern "C" void perseus_cpu_note_gpu_submit(void) __attribute__((weak_import));
static const uint32_t kGpuOppMhz[8] = { 0u, 257u, 342u, 414u, 520u, 596u, 675u, 710u };
static uint32_t gGpuFreqIdx = 7u;
static volatile uint64_t gLastSubmitAbs = 0, gTouchBoostUntilAbs = 0, gDispWaitAbs = 0, gWakeKickUntilAbs = 0;
static uint64_t gBootEndAbs = 0, gLastDcvsAbs = 0;
static uint32_t gBusyWin[3] = { 0u, 0u, 0u }, gBusyWinIdx = 0u, gDownHoldTicks = 0u;
static volatile uint32_t gSubmitsInTick = 0u;

extern "C" void perseus_adreno_touch_boost(void) {
    uint64_t nowAbs = mach_absolute_time(), b = 0;
    nanoseconds_to_absolutetime(1000000000ULL, &b);
    __atomic_store_n(&gTouchBoostUntilAbs, nowAbs + b, __ATOMIC_RELEASE);
}

extern "C" void perseus_gpu_note_display_wait(void) {
    __atomic_store_n(&gDispWaitAbs, mach_absolute_time(), __ATOMIC_RELEASE);
}

IOReturn perseus_adreno_submit(const uint64_t *ibIova, const uint32_t *ibDwords, uint32_t count, uint64_t *fenceOut) {
    if (!gGpuLive) return kIOReturnNotReady;
    if (!ibIova || !ibDwords || count == 0 || !fenceOut) return kIOReturnBadArgument;
    constexpr uint32_t kRingDwords = kCpRingBytes / 4u;
    const uint32_t wanted = 12u + 4u * count;
    if (wanted >= kRingDwords) return kIOReturnBadArgument;
    uint64_t nowAbs = mach_absolute_time();
    uint64_t prevSub = __atomic_exchange_n(&gLastSubmitAbs, nowAbs, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&gSubmitsInTick, 1u, __ATOMIC_RELAXED);
    if (&perseus_cpu_note_gpu_submit) perseus_cpu_note_gpu_submit();
    if (gBootEndAbs == 0) { uint64_t b = 0; nanoseconds_to_absolutetime(45000000000ULL, &b); gBootEndAbs = nowAbs + b; }
    // Mainline 50ms wake-from-idle kick if returning from >200ms idle
    if (prevSub && nowAbs > prevSub) {
        uint64_t gapNs = 0; absolutetime_to_nanoseconds(nowAbs - prevSub, &gapNs);
        if (gapNs >= 200000000ULL) {
            uint64_t wk = 0; nanoseconds_to_absolutetime(50000000ULL, &wk);
            __atomic_store_n(&gWakeKickUntilAbs, nowAbs + wk, __ATOMIC_RELEASE);
        }
    }
    bool boostTop = (nowAbs < gBootEndAbs) || (nowAbs < __atomic_load_n(&gTouchBoostUntilAbs, __ATOMIC_ACQUIRE));
    uint64_t dw = __atomic_load_n(&gDispWaitAbs, __ATOMIC_ACQUIRE);
    if (!boostTop && dw && nowAbs >= dw) {
        uint64_t dwNs = 0; absolutetime_to_nanoseconds(nowAbs - dw, &dwNs);
        if (dwNs <= 250000000ULL) boostTop = true;
    }
    IOLockLock(gGpuLock);
    if (boostTop && gGpuFreqIdx < 7u) {
        if (gmuSetFreq(7u, false)) { gGpuFreqIdx = 7u; g_perseus_gpu_mhz = kGpuOppMhz[7u]; gDownHoldTicks = 0u; }
    } else if (nowAbs < __atomic_load_n(&gWakeKickUntilAbs, __ATOMIC_ACQUIRE) && gGpuFreqIdx < 6u) {
        if (gmuSetFreq(6u, false)) { gGpuFreqIdx = 6u; g_perseus_gpu_mhz = kGpuOppMhz[6u]; gDownHoldTicks = 0u; }
    }
    uint32_t room = (cpRd(A6XX_CP_RB_RPTR) + kRingDwords - gCpWptr - 1u) % kRingDwords;
    for (int i = 0; i < 50 && room < wanted; i++) {
        delay(20);
        room = (cpRd(A6XX_CP_RB_RPTR) + kRingDwords - gCpWptr - 1u) % kRingDwords;
    }
    if (room < wanted) {
        IOLockUnlock(gGpuLock);
        return kIOReturnBusy;
    }

    ringEmit(pkt7(kCpEventWrite, 1u));
    ringEmit(kCpCcuInvDepth);
    ringEmit(pkt7(kCpEventWrite, 1u));
    ringEmit(kCpCcuInvColor);
    ringEmit(pkt7(kCpEventWrite, 1u));
    ringEmit(kCpCacheInvalidate);
    ringEmit(pkt7(kCpWaitForIdle, 0u));
    for (uint32_t i = 0; i < count; i++) {
        ringEmit(pkt7(kCpIndirectBufferPfe, 3u));
        ringEmit((uint32_t)ibIova[i]);
        ringEmit((uint32_t)(ibIova[i] >> 32));
        ringEmit(ibDwords[i]);
    }
    uint64_t fence = ++gCpSeq;
    if ((uint32_t)fence == 0) fence = ++gCpSeq;
    ringEmit(pkt7(kCpEventWrite, 4u));
    ringEmit((gIrqAttached ? kCpEventWriteIrq : 0u) | kCpCacheFlushTs);
    ringEmit(kVaCpScratch + kScratchFenceOff);
    ringEmit(0u);
    ringEmit((uint32_t)fence);
    ringFlush();
    publishStatusPage();
    IOLockUnlock(gGpuLock);

    *fenceOut = fence;
    return kIOReturnSuccess;
}

bool perseus_adreno_fence_done(uint64_t fence) {
    if (!gGpuLive || fence == 0) return false;
    uint32_t done = *(volatile uint32_t *)(gBlob + kCpScratch + kScratchFenceOff);
    __asm__ volatile("dsb ld" ::: "memory");
    return (uint32_t)(done - (uint32_t)fence) < 0x80000000u;
}

uint64_t perseus_adreno_fence_last(void) { return gCpSeq; }

IOReturn perseus_adreno_wait_fence(uint64_t fence, uint64_t timeoutNs) {
    if (!gGpuLive) return kIOReturnNotReady;
    if (fence == 0) return kIOReturnSuccess;
    if (perseus_adreno_fence_done(fence)) { publishStatusPage(); return kIOReturnSuccess; }
    if (timeoutNs == 0) return kIOReturnTimeout;

    uint64_t deadline = 0;
    uint64_t clampNs = timeoutNs > 5000000000ULL ? 5000000000ULL : timeoutNs;
    uint64_t waitUs = clampNs / 1000ULL;
    if (waitUs == 0) waitUs = 1;
    clock_interval_to_deadline(waitUs > UINT32_MAX ? UINT32_MAX : (uint32_t)waitUs, NSEC_PER_USEC, &deadline);
    for (int spin = 0; spin < 8; spin++) {
        if (perseus_adreno_fence_done(fence)) { publishStatusPage(); return kIOReturnSuccess; }
        if (mach_absolute_time() >= deadline) return kIOReturnTimeout;
        delay(10);
    }
    uint64_t waitStartAbs = mach_absolute_time();
    uint64_t slowThreshAbs = 0; nanoseconds_to_absolutetime(12000000ULL, &slowThreshAbs);
    if (gIrqAttached && gFenceWakeLock) {
        uint64_t safetyTick = 0;
        nanoseconds_to_absolutetime(5000000ULL, &safetyTick); // 5ms safety cap
        while (mach_absolute_time() < deadline) {
            if (perseus_adreno_fence_done(fence)) { publishStatusPage(); return kIOReturnSuccess; }
            if (mach_absolute_time() - waitStartAbs >= slowThreshAbs) perseus_gpu_note_display_wait();
            IOLockLock(gFenceWakeLock);
            if (perseus_adreno_fence_done(fence)) {
                IOLockUnlock(gFenceWakeLock);
                publishStatusPage();
                return kIOReturnSuccess;
            }
            uint64_t now = mach_absolute_time();
            uint64_t wakeAt = (now + safetyTick < deadline) ? (now + safetyTick) : deadline;
            IOLockSleepDeadline(gFenceWakeLock, &gFenceWakeEvent, wakeAt, THREAD_ABORTSAFE);
            IOLockUnlock(gFenceWakeLock);
        }
    } else {
        while (mach_absolute_time() < deadline) {
            if (perseus_adreno_fence_done(fence)) { publishStatusPage(); return kIOReturnSuccess; }
            IOSleep(1);
        }
    }
    if (perseus_adreno_fence_done(fence)) { publishStatusPage(); return kIOReturnSuccess; }
    if (clampNs >= 500000000ULL) {
        static volatile uint32_t sHangLogs = 0;
        if (__atomic_fetch_add(&sHangLogs, 1u, __ATOMIC_RELAXED) < 4u) {
            uint32_t done = *(volatile uint32_t *)(gBlob + kCpScratch + kScratchFenceOff);
            IOLog("PERSEUS GPU HANG: wait fence=%llu done=%u r=%u/%u rbbm=0x%x smmu=0x%x cp_fault=0x%x\n",
                  (unsigned long long)fence, done, cpRd(A6XX_CP_RB_RPTR), gCpWptr,
                  cpRd(A6XX_RBBM_STATUS), gSmmu ? rd32(gSmmu, kSmmuSgfsr) : 0u, cpRd(A6XX_CP_HW_FAULT));
            if (&perseus_diag_draw_overlay) perseus_diag_draw_overlay("GPU HANG");
        }
    }
    return kIOReturnTimeout;
}

uint64_t perseus_adreno_timestamp(void) {
    if (!gGmu) return 0;
    uint32_t h1 = rd32(gGmu, kGmuAoCounterH);
    uint32_t l  = rd32(gGmu, kGmuAoCounterL);
    uint32_t h2 = rd32(gGmu, kGmuAoCounterH);
    if (h1 != h2) l = rd32(gGmu, kGmuAoCounterL);
    return ((uint64_t)h2 << 32) | l;
}


extern "C" void perseus_adreno_set_idle_power(bool) {}

// Mainline GpuPowerProbe (~16ms cadence): 3-window busy ratio + 250ms display-wait + 400ms idle hysteresis
extern "C" void perseus_adreno_dcvs_tick(void) {
    if (!gGpuLive || !gGpuLock) return;
    uint64_t nowAbs = mach_absolute_time();
    if (gBootEndAbs == 0) { uint64_t b = 0; nanoseconds_to_absolutetime(45000000000ULL, &b); gBootEndAbs = nowAbs + b; }
    bool fenceDone = perseus_adreno_fence_done(gCpSeq);
    uint32_t subs = __atomic_exchange_n(&gSubmitsInTick, 0u, __ATOMIC_ACQ_REL);
    // Estimate busy % in this ~16ms tick: active fence in flight = 100%, submits without still-busy = min(60, subs*15)
    uint32_t samplePct = !fenceDone ? 100u : (subs ? ((subs * 15u > 60u) ? 60u : subs * 15u) : 0u);
    gBusyWin[gBusyWinIdx] = samplePct;
    gBusyWinIdx = (gBusyWinIdx + 1u) % 3u;
    uint32_t avgBusy = (gBusyWin[0] + gBusyWin[1] + gBusyWin[2]) / 3u;

    uint64_t lastSub = __atomic_load_n(&gLastSubmitAbs, __ATOMIC_ACQUIRE);
    uint64_t idleNs = (lastSub && nowAbs > lastSub) ? 0ULL : 0ULL;
    if (lastSub && nowAbs > lastSub) absolutetime_to_nanoseconds(nowAbs - lastSub, &idleNs);

    bool inBoot = (nowAbs < gBootEndAbs);
    bool inTouch = (nowAbs < __atomic_load_n(&gTouchBoostUntilAbs, __ATOMIC_ACQUIRE));
    bool inWake = (nowAbs < __atomic_load_n(&gWakeKickUntilAbs, __ATOMIC_ACQUIRE));
    uint64_t dw = __atomic_load_n(&gDispWaitAbs, __ATOMIC_ACQUIRE);
    bool dispBound = false;
    if (dw && nowAbs >= dw && (!fenceDone || subs > 0u)) {
        uint64_t dwNs = 0; absolutetime_to_nanoseconds(nowAbs - dw, &dwNs);
        if (dwNs <= 250000000ULL) dispBound = true;
    }

    uint32_t cur = __atomic_load_n(&gGpuFreqIdx, __ATOMIC_RELAXED);
    uint32_t want = cur;
    if (inBoot || inTouch || dispBound || avgBusy >= 45u) {
        want = 7u; gDownHoldTicks = 0u;
    } else if (avgBusy >= 25u) {
        want = (cur + 2u <= 7u) ? (cur + 2u) : 7u; gDownHoldTicks = 0u;
    } else if (inWake && cur < 6u) {
        want = 6u; gDownHoldTicks = 0u;
    } else if (avgBusy >= 12u) {
        want = cur; gDownHoldTicks = 0u;
    } else if (fenceDone && idleNs >= 400000000ULL) {
        want = 1u; gDownHoldTicks = 0u;
    } else if (cur > 1u) {
        if (++gDownHoldTicks >= 8u) { want = cur - 1u; gDownHoldTicks = 0u; }
    }

    if (want == cur) return;
    IOLockLock(gGpuLock);
    if (gGpuLive && gGpuFreqIdx != want) {
        if (gmuSetFreq(want, false)) { gGpuFreqIdx = want; g_perseus_gpu_mhz = kGpuOppMhz[want]; }
    }
    IOLockUnlock(gGpuLock);
}

extern "C" void perseus_adreno_debug_snapshot(uint64_t *seqOut, uint32_t *doneOut, uint32_t *rptrOut, uint32_t *wptrOut,
                                              uint32_t *rbbmOut, uint32_t *smmuOut, uint32_t *cpFaultOut) {
    if (seqOut) *seqOut = gCpSeq;
    if (doneOut) *doneOut = gBlob ? *(volatile uint32_t *)(gBlob + kCpScratch + kScratchFenceOff) : 0u;
    if (rptrOut) *rptrOut = (gGpuLive && gCore) ? cpRd(A6XX_CP_RB_RPTR) : 0u;
    if (wptrOut) *wptrOut = gCpWptr;
    if (rbbmOut) *rbbmOut = (gGpuLive && gCore) ? cpRd(A6XX_RBBM_STATUS) : 0u;
    if (smmuOut) *smmuOut = (gGpuLive && gSmmu) ? rd32(gSmmu, kSmmuSgfsr) : 0u;
    if (cpFaultOut) *cpFaultOut = (gGpuLive && gCore) ? cpRd(A6XX_CP_HW_FAULT) : 0u;
}

uint64_t perseus_adreno_faults(void) { return gFaultCount; }

IOMemoryDescriptor *perseus_adreno_status_page(void) {
    return gStatusPageDesc;
}
