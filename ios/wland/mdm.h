#pragma once
/* hotdogg: the SDX55 out of reset, no PCIe/MHI/firmware (mdm.c). 0 = sequence done. */
int mdm_power_on(void);
/* and back into reset, held there; only a boot (or Wi-Fi Reset) brings it up again. 0 = done */
int mdm_power_off(void);
/* our side of the link to it: PCIe1's PHY, clocks and power domain off (a boot brings them back). 0 = done */
int mdm_link_off(void);
/* the rest of its firmware, on top of the SBL that mdm_load_sbl left it in. 0 = it runs */
int mdm_firmware(int quick);
/* its own firmware, then its link to rest: at every start */
int mdm_rest(void);
/* hotdogg stage 2a: PCIe1 SMMU streams identity, then sbl1.mbn through /dev/sweetmhi (BHI). 0 = submitted. */
int mdm_load_sbl(void);
/* read-only: PMIC status of the WCN3990 supplies (L1, L7, L2c, L11c) and RF_CLK1/2 */
void mdm_vregs(void);
/* the SDX55's mdm2ap status and errfatal levels (TLMM reads) */
void mdm_lines(int *status, int *errfatal);
