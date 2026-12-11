#pragma once
/* hotdogg: the SDX55 out of reset, no PCIe/MHI/firmware (mdm.c). 0 = sequence done. */
int mdm_power_on(void);
/* hotdogg stage 2a: PCIe1 SMMU streams identity, then sbl1.mbn through /dev/sweetmhi (BHI). 0 = submitted. */
int mdm_load_sbl(void);
/* read-only: PMIC status of the WCN3990 supplies (L1, L7, L2c, L11c) and RF_CLK1/2 */
void mdm_vregs(void);
/* the SDX55's mdm2ap status and errfatal levels (TLMM reads) */
void mdm_lines(int *status, int *errfatal);
