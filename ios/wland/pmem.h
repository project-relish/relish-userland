/*
 * Userland side of /dev/pmem (kernel: work/dxb/xnu/bsd/dev/sweet_pmem.c).
 * Offsets are physical addresses. MMIO and carve-outs: 32-bit aligned
 * accesses only. Managed DRAM (pm_alloc buffers): any size, kept coherent
 * with devices by the kernel (cache clean+invalidate around each access).
 */
#ifndef PMEM_H
#define PMEM_H
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>

struct pmem_alloc {
	uint64_t size;
	uint64_t align;
	uint64_t pa;
};
struct pmem_smc {
	uint64_t x[8];
};
#define PMEM_LIST_MAX	64
struct pmem_list {
	uint32_t count;
	uint32_t pad;
	struct {
		uint64_t pa, size;
	} ent[PMEM_LIST_MAX];
};
#define PMEM_ALLOC	_IOWR('P', 1, struct pmem_alloc)
#define PMEM_FREE	_IOW('P', 2, uint64_t)
#define PMEM_SMC	_IOWR('P', 3, struct pmem_smc)
#define PMEM_LIST	_IOR('P', 4, struct pmem_list)
struct pmem_rpmh {
	char res[16];
	uint32_t n;
	uint32_t offset[4];
	uint32_t value[4];
};
#define PMEM_RPMH	_IOW('P', 5, struct pmem_rpmh)

void pm_init(void);			/* exits if /dev/pmem is missing */
uint32_t rd32(uint64_t pa);
void wr32(uint64_t pa, uint32_t v);
void wr64(uint64_t pa, uint64_t v);	/* two 32-bit stores, low first */
int pm_rd(uint64_t pa, void *buf, size_t len);
int pm_wr(uint64_t pa, const void *buf, size_t len);
uint64_t pm_alloc(uint64_t size, uint64_t align);	/* 0 on failure */
int pm_free(uint64_t pa);
void pm_smc(uint64_t x[8]);		/* x0..x7 in, x0..x3 out */
int pm_list(struct pmem_list *l);
int pm_rpmh(const char *res, unsigned n, const uint32_t *off, const uint32_t *val);	/* errno or 0 */
void delay_ms(unsigned ms);
/*
 * relish82: wait for the hardware's interrupts instead of asking it every ms. pm_irqs names them (GIC INTIDs: SPI + 32;
 * from 1024 up soft ones: PM_SOFT_WLAN is /dev/wlan's, others are for pm_poke); bit i of EDGE: id[i] is pulsed. 0: ok;
 * -1: an older kernel, or refused: go on asking. pm_wait_irq: which came (bits, as named) within MS, 0 none, -1 no
 * interrupts here. Naming a longer list later (same first one) replaces the list.
 */
#define PM_SPI(n)	((n) + 32u)
#define PM_SOFT_WLAN	2000u
#define PM_SOFT_ADSPD	2001u
int pm_irqs(const unsigned *id, unsigned n, uint32_t edge);
int pm_wait_irq(unsigned ms);
void pm_irqs_off(const char *why);	/* they do not come: back to asking */
void pm_poke(unsigned id);		/* any thread: end the wait that named ID */
int pm_display_off(void);
/* 2026-11-26: direct mapped access (pmem.c) only after the program says its hardware is up AND PMEM_DIRECT=1 is in the
 * environment; bring-up always goes through the kernel (wland's direct bring-up crash-dumped the SoC). */
void pm_direct_on(const char *why);
int wait_bit(uint64_t pa, uint32_t mask, int set, unsigned ms);	/* 0 = ok */

#endif
