#pragma once
#include <stdint.h>
#include <stddef.h>
#include <IOKit/IOReturn.h>

class IOMemoryDescriptor;
struct NativeAdrenoAbiDeviceInfo;

extern "C" {
extern char g_perseus_gpu_diag[160];
void start_perseus_adreno(void);
bool perseus_adreno_is_live(void);
}

IOReturn perseus_adreno_get_device_info(NativeAdrenoAbiDeviceInfo *out);
void     perseus_adreno_window_acquire(int pid, const char *proc, uint64_t *outStart, uint64_t *outSize);
void     perseus_adreno_window_release(int pid);
bool     perseus_adreno_iova_alloc_range(uint64_t winStart, uint64_t winSize, uint64_t bytes, uint64_t align, uint64_t *iovaOut);
bool     perseus_adreno_iova_alloc(uint64_t bytes, uint64_t align, uint64_t *iovaOut);
bool     perseus_adreno_iova_reserve(uint64_t iova, uint64_t bytes);
void     perseus_adreno_iova_free(uint64_t iova, uint64_t bytes);
bool     perseus_adreno_vm_map_md(uint64_t iova, IOMemoryDescriptor *md, uint64_t bytes, bool readonly, bool coherent = false);
void     perseus_adreno_vm_unmap(uint64_t iova, uint64_t bytes);
IOReturn perseus_adreno_submit(const uint64_t *ibIova, const uint32_t *ibDwords, uint32_t count, uint64_t *fenceOut);
bool     perseus_adreno_fence_done(uint64_t fence);
uint64_t perseus_adreno_fence_last(void);
IOReturn perseus_adreno_wait_fence(uint64_t fence, uint64_t timeoutNs);
uint64_t perseus_adreno_timestamp(void);
uint64_t perseus_adreno_faults(void);

IOMemoryDescriptor *perseus_adreno_status_page(void);
extern "C" {
extern volatile uint32_t g_perseus_gpu_perf_ok;
extern volatile uint32_t g_perseus_gpu_dcvs_ok;
extern volatile uint32_t g_perseus_gpu_dcvs_ret;
extern volatile uint32_t g_perseus_gpu_ddr_ok;
extern volatile uint32_t g_perseus_gpu_irq_cnt;
}
