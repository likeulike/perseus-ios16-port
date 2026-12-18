#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Shared thread-safe SDM845 SPMI PMIC Arbiter v5 observer interface
// Hardware addresses verified from perseus boot_dtb_1.dtb:
//   core=0x0c440000, obsrvr=0x0e600000, cnfg=0x0c40a000, EE=0
static constexpr uint16_t kPerseusSpmiNoApid = 0xffffU;

bool perseus_spmi_init(void);
uint16_t perseus_spmi_find_apid(uint16_t ppid, uint8_t *out_owner);
bool perseus_spmi_obs_read8(uint16_t apid, uint8_t reg, uint8_t *out, uint32_t *last_sts);
uint32_t perseus_spmi_version(void);
uint32_t perseus_spmi_apid_count(void);

#ifdef __cplusplus
}
#endif
