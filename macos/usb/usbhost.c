/*
 * usbhost: hotdogg USB host bring-up, step 2 (2026-12-08). Over /dev/pmem.
 *   usbhost host     DWC3 port capability -> HOST, xHCI reset, port power on, then watch PORTSC for 3 s and
 *                    reset a connected USB 2 port once (shows the device's speed). No DMA, controller stays halted.
 *   usbhost device   port capability back to DEVICE (as the bootloader left it)
 *   usbhost ring     read-only: the running driver's interrupter-0 event ring (ERSTBA/ERDP, the segment table, the
 *                    events around the dequeue pointer with their cycle bits) and the command ring pointer.
 *   usbhost dmatest  HOST + reset as above, then the xHCI's own DMA: DCBAA, scratchpad, command and event rings in
 *                    /dev/pmem memory, run, one No-Op command, wait for its Command Completion event. Tells whether the
 *                    SMMU lets the controller's stream (SID 0x140) reach DRAM untranslated. Stops the controller after.
 * Only DWC3/xHCI registers; refuses unless the USB GDSC and its master/NoC clocks are on (usbprobe checks the same).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include "pmem.h"

#define GCC	0x00100000ull
#define DWC3	0x0a600000ull
#define GCTL	(DWC3 + 0xc110)
/* PORTSC bits that a plain read-modify-write must not write back as 1 (W1C / W1S) */
#define PORTSC_KEEP_MASK 0x0e00c3e0u	/* RW: PLS(8:5, ignored without LWS) PP(9) PIC(15:14) WCE/WDE/WOE(27:25); never LWS(16) */
#define PED	(1u << 1)
#define PR	(1u << 4)
#define PP	(1u << 9)
#define CSC	(1u << 17)
#define PRC	(1u << 21)

static const char *speed(unsigned s)
{
	switch (s) { case 1: return "full"; case 2: return "low"; case 3: return "high"; case 4: return "super";
	case 5: return "super+"; default: return "-"; }
}

static void show(const char *when, uint64_t op, unsigned nports)
{
	printf("%-12s USBCMD 0x%08x USBSTS 0x%08x", when, rd32(op), rd32(op + 4));
	for (unsigned p = 0; p < nports; p++) {
		uint32_t v = rd32(op + 0x400 + 0x10 * p);
		printf(" | P%u 0x%08x CCS %u PED %u PLS %u speed %s", p + 1, v, v & 1, (v >> 1) & 1, (v >> 5) & 0xf,
		    (v & 1) ? speed((v >> 10) & 0xf) : "-");
	}
	printf("\n");
}

/* ---- apps SMMU: USB's stream (SID 0x140, Linux sm8150 "iommus = <&apps_smmu 0x140 0>") through a context bank with
 * translation off: the hypervisor refuses S2CR bypass, so (as Linux's arm-smmu-qcom and userland/adsp/adspd.c do)
 * an S1 bank with SCTLR.M = 0. One SMR, no mask; every write read back. ---- */
#define SMMU		0x15000000ull
#define SMMU_SIZE	0x00100000u
#define USB_SID		0x140u
#define CB_CBAR		0x0001f000u	/* S1 translation, S2 bypass, as ABL's banks */
#define CB_CBA2R	0x00000001u	/* AArch64 */
#define CB_SCTLR	0x000000e0u	/* CFCFG | CFIE | CFRE, M = 0: no translation */

static void smmu_gfault(const char *when)
{
	uint32_t gfsr = rd32(SMMU + 0x48);
	printf("smmu (%s): sGFSR %08x sGFSYNR0 %08x sGFSYNR1 %08x (stream %#x) sGFAR %08x%08x\n", when, gfsr,
	    rd32(SMMU + 0x50), rd32(SMMU + 0x54), rd32(SMMU + 0x54) & 0xffff, rd32(SMMU + 0x44), rd32(SMMU + 0x40));
	if (gfsr)
		wr32(SMMU + 0x48, gfsr);
}

static int smmu_usb_identity(void)
{
	uint32_t id0 = rd32(SMMU + 0x20), id1 = rd32(SMMU + 0x24);
	uint32_t nsmr = id0 & 0xff, ncb = id1 & 0xff;
	uint32_t psize = (id1 >> 31) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
	uint64_t gr1 = SMMU + psize, cb0 = SMMU + (uint64_t)npage * psize;
	printf("smmu: sCR0 %08x IDR0 %08x IDR1 %08x: %u SMRs, %u context banks\n", rd32(SMMU), id0, id1, nsmr, ncb);
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(SMMU + 0x800 + 4 * i), s2cr = rd32(SMMU + 0xc00 + 4 * i);
		uint32_t id = smr & 0x7fff, m = (smr >> 16) & 0x7fff;
		if ((smr >> 31) && ((id ^ USB_SID) & ~m) == 0) {
			uint32_t c = s2cr & 0xff;
			int good = ((s2cr >> 16) & 3) == 0 && c < ncb && rd32(gr1 + 4 * c) == CB_CBAR &&
			    !(rd32(cb0 + (uint64_t)c * psize) & 1);
			printf("smmu: SID %#x already in SMR%u %08x S2CR %08x (CB%u SCTLR %08x CBAR %08x)%s\n", USB_SID, i, smr,
			    s2cr, c, rd32(cb0 + (uint64_t)c * psize), rd32(gr1 + 4 * c), good ? ": identity, ok" : "");
			if (good)
				return 0;
			printf("smmu: that entry does not pass the stream through untranslated; not changing someone else's SMR\n");
			return -1;
		}
	}
	int cb = -1;
	for (uint32_t c = 5; c < ncb && c < 256 && cb < 0; c++)	/* a bank already set up this way (ours from an earlier run) */
		if (rd32(gr1 + 4 * c) == CB_CBAR && rd32(cb0 + (uint64_t)c * psize) == CB_SCTLR)
			cb = (int)c;
	uint64_t used[4] = { 0 };
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(SMMU + 0x800 + 4 * i), s2cr = rd32(SMMU + 0xc00 + 4 * i);
		if ((smr >> 31) && ((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
	}
	for (uint32_t c = 0; c < ncb && c < 256 && cb < 0; c++)
		if (!(used[c / 64] & (1ull << (c % 64))) && !(rd32(cb0 + (uint64_t)c * psize) & 1) && rd32(gr1 + 4 * c) == 0)
			cb = (int)c;
	if (cb < 0 || (uint64_t)(npage + cb + 1) * psize > SMMU_SIZE) {
		printf("smmu: no free context bank\n");
		return -1;
	}
	uint64_t cbp = cb0 + (uint64_t)cb * psize;
	if (rd32(gr1 + 4 * cb) != CB_CBAR || rd32(cbp) != CB_SCTLR) {
		wr32(cbp + 0x58, 0xffffffff);	/* FSR */
		wr32(cbp + 0x20, 0);		/* TTBR0 */
		wr32(cbp + 0x24, 0);
		wr32(cbp + 0x30, 0);		/* TCR */
		wr32(cbp + 0x10, 0);		/* TCR2 */
		wr32(cbp + 0x38, 0);		/* MAIR */
		wr32(cbp + 0x3c, 0);
		wr32(gr1 + 0x800 + 4 * cb, CB_CBA2R);
		wr32(gr1 + 4 * cb, CB_CBAR);
		wr32(cbp, CB_SCTLR);
	}
	int slot = -1;
	for (uint32_t i = 0; i < nsmr && i < 128 && slot < 0; i++)
		if (!(rd32(SMMU + 0x800 + 4 * i) >> 31))
			slot = (int)i;
	if (slot < 0) {
		printf("smmu: no free SMR\n");
		return -1;
	}
	wr32(SMMU + 0xc00 + 4 * slot, (uint32_t)cb);
	wr32(SMMU + 0x800 + 4 * slot, (1u << 31) | USB_SID);
	uint32_t smr = rd32(SMMU + 0x800 + 4 * slot), s2cr = rd32(SMMU + 0xc00 + 4 * slot);
	int good = (smr >> 31) && (smr & 0x7fff) == USB_SID && (s2cr & 0xff) == (uint32_t)cb && ((s2cr >> 16) & 3) == 0;
	if (!good)
		wr32(SMMU + 0xc00 + 4 * slot, 2u << 16);	/* nothing half-written: fault */
	wr32(SMMU + 0x70, 0);				/* TLBGSYNC */
	for (int i = 0; i < 1000 && (rd32(SMMU + 0x74) & 1); i++)
		usleep(1000);
	printf("smmu: SID %#x -> CB%d via SMR%d: SMR %08x S2CR %08x, CB SCTLR %08x CBAR %08x -> %s\n", USB_SID, cb, slot, smr,
	    s2cr, rd32(cbp), rd32(gr1 + 4 * cb), good ? "ok" : "NOT as written (hypervisor refused)");
	return good ? 0 : -1;
}

/* ---- GIC: which SPI does the xHCI raise? (GICD_ISPENDR shows a level line as pending even while disabled) ---- */
#define GICD		0x17a00000ull
static void gic_pending(uint32_t p[32])
{
	for (int i = 0; i < 32; i++)
		p[i] = rd32(GICD + 0x200 + 4 * i);
}
static void gic_diff(const char *what, const uint32_t a[32], const uint32_t b[32])
{
	int n = 0;
	printf("GIC %s:", what);
	for (int i = 1; i < 32; i++)	/* word 0 = SGIs/PPIs (per CPU) */
		for (int k = 0; k < 32; k++)
			if (((b[i] ^ a[i]) >> k) & 1) {
				printf(" INTID %d %s", 32 * i + k, (b[i] >> k) & 1 ? "became pending" : "cleared");
				n++;
			}
	printf("%s\n", n ? "" : " no change");
}

/* ---- dmatest ---- */
struct trb { uint32_t p0, p1, status, control; };
#define TRB_TYPE(c)	(((c) >> 10) & 0x3f)
#define TRB_LINK	6
#define TRB_NOOP_CMD	23
#define TRB_CMD_DONE	33
#define TRB_PORT_CHG	34

static int dmatest(uint64_t op, unsigned caplen)
{
	uint32_t hcs1 = rd32(DWC3 + 4), hcs2 = rd32(DWC3 + 8), hcc1 = rd32(DWC3 + 0x10);
	uint32_t dboff = rd32(DWC3 + 0x14) & ~3u, rtsoff = rd32(DWC3 + 0x18) & ~0x1fu;
	unsigned slots = hcs1 & 0xff, nsp = ((hcs2 >> 27) & 0x1f) | (((hcs2 >> 21) & 0x1f) << 5);
	uint32_t pagesize = rd32(op + 8) << 12;
	printf("HCSPARAMS1 0x%08x (%u slots) HCSPARAMS2 0x%08x (%u scratchpad bufs) HCCPARAMS1 0x%08x (AC64 %u CSZ %u) "
	    "PAGESIZE %u DBOFF 0x%x RTSOFF 0x%x\n", hcs1, slots, hcs2, nsp, hcc1, hcc1 & 1, (hcc1 >> 2) & 1, pagesize, dboff,
	    rtsoff);
	if (!(rd32(op + 4) & 1)) {
		printf("controller not halted: not touching it\n");
		return 1;
	}
	smmu_gfault("before");
	if (smmu_usb_identity())
		printf("smmu: carrying on anyway, to see the fault\n");
	uint64_t dcbaa = pm_alloc(4096, 4096), cmd = pm_alloc(4096, 4096), evt = pm_alloc(4096, 4096),
	    erst = pm_alloc(4096, 4096), spa = 0, sp[32] = { 0 };
	if (!dcbaa || !cmd || !evt || !erst) {
		printf("pm_alloc failed\n");
		return 1;
	}
	printf("DMA memory: DCBAA 0x%llx cmd ring 0x%llx event ring 0x%llx ERST 0x%llx\n", (unsigned long long)dcbaa,
	    (unsigned long long)cmd, (unsigned long long)evt, (unsigned long long)erst);
	if (nsp) {
		if (nsp > 32) {
			printf("%u scratchpad buffers: more than this test handles\n", nsp);
			return 1;
		}
		spa = pm_alloc(4096, 4096);
		for (unsigned i = 0; i < nsp; i++) {
			sp[i] = pm_alloc(pagesize, pagesize);
			if (!sp[i]) {
				printf("pm_alloc scratchpad failed\n");
				return 1;
			}
		}
		pm_wr(spa, sp, 8 * nsp);
		pm_wr(dcbaa, &spa, 8);
	}
	/* command ring: TRB 0 = No-Op (cycle 1), TRB 15 = Link back to the start (toggle cycle) */
	struct trb ring[16];
	memset(ring, 0, sizeof(ring));
	ring[0].control = (TRB_NOOP_CMD << 10) | 1;
	ring[15].p0 = (uint32_t)cmd;
	ring[15].p1 = (uint32_t)(cmd >> 32);
	ring[15].control = (TRB_LINK << 10) | (1u << 1);	/* TC, cycle 0: not yet valid */
	pm_wr(cmd, ring, sizeof(ring));
	uint32_t e[4] = { (uint32_t)evt, (uint32_t)(evt >> 32), 16, 0 };	/* ERST entry: base, 16 TRBs */
	pm_wr(erst, e, sizeof(e));

	wr32(op + 0x38, slots ? 1 : 0);				/* CONFIG.MaxSlotsEn */
	wr64(op + 0x30, dcbaa);					/* DCBAAP */
	wr64(op + 0x18, cmd | 1);				/* CRCR, RCS 1 */
	uint64_t ir0 = DWC3 + rtsoff + 0x20;
	wr32(ir0 + 8, 1);					/* ERSTSZ */
	wr64(ir0 + 0x18, evt);					/* ERDP */
	wr64(ir0 + 0x10, erst);					/* ERSTBA (last) */
	wr32(op, rd32(op) | 1);					/* USBCMD.RS */
	int i;
	for (i = 0; i < 100 && (rd32(op + 4) & 1); i++)
		usleep(1000);
	printf("run: USBSTS 0x%08x after %d ms (HCH %u HSE %u HCE %u)\n", rd32(op + 4), i, rd32(op + 4) & 1,
	    (rd32(op + 4) >> 2) & 1, (rd32(op + 4) >> 12) & 1);
	uint32_t g0[32], g1[32], g2[32];
	wr32(ir0, 2);						/* IMAN.IE (IP W1C stays 0) */
	wr32(op, rd32(op) | (1u << 2));				/* USBCMD.INTE */
	gic_pending(g0);
	wr32(DWC3 + dboff, 0);					/* doorbell 0: host controller command */
	int ok = 0;
	struct trb ev;
	for (i = 0; i < 1000; i++) {
		for (unsigned k = 0; k < 16; k++) {
			pm_rd(evt + 16 * k, &ev, sizeof(ev));
			if (!(ev.control & 1))
				break;
			printf("event %u: type %u completion code %u param 0x%08x%08x (%s)\n", k, TRB_TYPE(ev.control),
			    ev.status >> 24, ev.p1, ev.p0, TRB_TYPE(ev.control) == TRB_CMD_DONE ? "Command Completion" :
			    TRB_TYPE(ev.control) == TRB_PORT_CHG ? "Port Status Change" : "other");
			if (TRB_TYPE(ev.control) == TRB_CMD_DONE) {
				ok = (ev.status >> 24) == 1 && ev.p0 == (uint32_t)cmd ? 1 : -1;
			}
		}
		if (ok || (rd32(op + 4) & (1u << 2)))
			break;
		usleep(1000);
	}
	usleep(2000);
	gic_pending(g1);
	printf("IMAN 0x%08x (IP %u) USBSTS.EINT %u\n", rd32(ir0), rd32(ir0) & 1, (rd32(op + 4) >> 3) & 1);
	gic_diff("after the completion event", g0, g1);
	wr32(ir0, rd32(ir0) | 1);				/* IMAN.IP W1C */
	wr32(op + 4, 1u << 3);					/* USBSTS.EINT W1C */
	wr64(ir0 + 0x18, (evt + 16) | (1u << 3));		/* ERDP past the event, EHB W1C */
	usleep(2000);
	gic_pending(g2);
	gic_diff("after IMAN.IP/EINT cleared", g1, g2);
	uint32_t sts = rd32(op + 4);
	printf("after %d ms: USBSTS 0x%08x (HSE %u HCE %u) CRCR.CRR %u\n", i, sts, (sts >> 2) & 1, (sts >> 12) & 1,
	    (rd32(op + 0x18) >> 3) & 1);
	wr32(op, rd32(op) & ~((1u << 2) | 1u));		/* stop, INTE off */
	wr32(ir0, 0);
	for (i = 0; i < 100 && !(rd32(op + 4) & 1); i++)
		usleep(1000);
	printf("stopped: USBSTS 0x%08x\n", rd32(op + 4));
	smmu_gfault("after");
	if (ok == 1)
		printf("RESULT: xHCI DMA WORKS (No-Op command read from DRAM, completion event written to DRAM)\n");
	else if (ok == -1)
		printf("RESULT: completion event arrived but not as expected (see above)\n");
	else
		printf("RESULT: NO completion event: the controller could not read or write DRAM (SMMU?)\n");
	pm_free(dcbaa), pm_free(cmd), pm_free(evt), pm_free(erst);
	if (spa) {
		pm_free(spa);
		for (unsigned k = 0; k < nsp; k++)
			pm_free(sp[k]);
	}
	return ok == 1 ? 0 : 2;
}

/* ---- ring: read-only look at the event ring the running xHCI driver set up ---- */
static const char *trbname(unsigned t)
{
	switch (t) { case 32: return "Transfer"; case 33: return "CommandCompletion"; case 34: return "PortStatusChange";
	case 35: return "BandwidthRequest"; case 37: return "HostController"; case 38: return "DeviceNotification";
	case 39: return "MFINDEXWrap"; default: return "?"; }
}

static unsigned ring_ir;	/* "ring N": interrupter N's event ring (default 0) */

static int ring(uint64_t op)
{
	uint32_t rtsoff = rd32(DWC3 + 0x18) & ~0x1fu;
	uint64_t ir0 = DWC3 + rtsoff + 0x20 + 0x20 * ring_ir;
	printf("interrupter %u\n", ring_ir);
	uint64_t erstba = rd32(ir0 + 0x10) | ((uint64_t)rd32(ir0 + 0x14) << 32);
	uint64_t erdp = rd32(ir0 + 0x18) | ((uint64_t)rd32(ir0 + 0x1c) << 32);
	uint32_t erstsz = rd32(ir0 + 8) & 0xffff;
	printf("USBCMD %08x USBSTS %08x CRCR %08x%08x DCBAAP %08x%08x CONFIG %08x\n", rd32(op), rd32(op + 4),
	    rd32(op + 0x1c), rd32(op + 0x18), rd32(op + 0x34), rd32(op + 0x30), rd32(op + 0x38));
	printf("IR0 IMAN %08x IMOD %08x ERSTSZ %u ERSTBA %llx ERDP %llx (EHB %u)\n", rd32(ir0), rd32(ir0 + 4), erstsz,
	    (unsigned long long)erstba, (unsigned long long)(erdp & ~0xfull), (unsigned)(erdp >> 3) & 1);
	for (unsigned i = 1; i < 4 && ring_ir == 0; i++)
		if (rd32(ir0 + 0x20 * i) || rd32(ir0 + 0x20 * i + 8))
			printf("IR%u IMAN %08x ERSTSZ %u ERDP %08x%08x\n", i, rd32(ir0 + 0x20 * i), rd32(ir0 + 0x20 * i + 8) & 0xffff,
			    rd32(ir0 + 0x20 * i + 0x1c), rd32(ir0 + 0x20 * i + 0x18));
	if (!erstba || !erstsz || erstsz > 8) {
		printf("no event ring set up\n");
		return 1;
	}
	uint32_t erst[4 * 8];
	pm_rd(erstba, erst, 16 * erstsz);
	for (unsigned sgi = 0; sgi < erstsz; sgi++) {
		uint64_t base = erst[4 * sgi] | ((uint64_t)erst[4 * sgi + 1] << 32);
		uint32_t n = erst[4 * sgi + 2] & 0xffff;
		printf("segment %u: %llx, %u TRBs%s\n", sgi, (unsigned long long)base, n,
		    ((erdp & ~0xfull) >= base && (erdp & ~0xfull) < base + 16ull * n) ? "  <- ERDP is in this one" : "");
		if (n > 256) n = 256;
		struct trb t[256];
		pm_rd(base, t, 16 * n);
		int deq = ((erdp & ~0xfull) >= base && (erdp & ~0xfull) < base + 16ull * n) ? (int)(((erdp & ~0xfull) - base) / 16) : -1;
		unsigned shown = 0;
		for (unsigned k = 0; k < n; k++) {
			unsigned type = TRB_TYPE(t[k].control);
			int near = deq >= 0 && (int)k >= deq - 3 && (int)k <= deq + 6;
			if (type == 0 && !near)
				continue;
			if (shown++ > 40 && !near)
				continue;
			printf("  [%3u]%s C%u type %2u %-17s cc %3u param %08x%08x status %08x ctl %08x\n", k, (int)k == deq ? "*" : " ",
			    t[k].control & 1, type, trbname(type), t[k].status >> 24, t[k].p1, t[k].p0, t[k].status, t[k].control);
		}
	}
	return 0;
}

/*
 * portwatch: port 1 only, on the running driver's controller. Writes CSC (W1C) once with the RW bits kept and
 * reads it straight back, then reads PORTSC1 in a tight loop for 1 s: every distinct value with its count and the
 * number of CCS (connect) and CSC transitions. Tells a CSC that will not clear from a line that keeps flapping.
 */
static int portwatch(uint64_t op)
{
	uint64_t ps = op + 0x400;
	uint32_t v0 = rd32(ps);
	printf("PORTSC1 %08x (CCS %u CSC %u PLS %u speed %s) USBSTS %08x GUSB2PHYCFG %08x\n", v0, v0 & 1, (v0 >> 17) & 1,
	    (v0 >> 5) & 0xf, speed((v0 >> 10) & 0xf), rd32(op + 4), rd32(DWC3 + 0xc200));
	wr32(ps, (v0 & PORTSC_KEEP_MASK) | CSC);
	uint32_t v1 = rd32(ps), v2 = rd32(ps);
	printf("wrote %08x (CSC W1C): read back %08x then %08x\n", (v0 & PORTSC_KEEP_MASK) | CSC, v1, v2);
	uint32_t vals[32], cnt[32];
	unsigned nv = 0, ccsT = 0, cscSet = 0, reads = 0;
	uint32_t prev = v2;
	struct timeval t0, t;
	gettimeofday(&t0, NULL);
	do {
		uint32_t v = rd32(ps);
		reads++;
		if ((v ^ prev) & 1) ccsT++;
		if ((v & CSC) && !(prev & CSC)) cscSet++;
		prev = v;
		unsigned k;
		for (k = 0; k < nv && vals[k] != v; k++)
			;
		if (k == nv && nv < 32) { vals[nv] = v; cnt[nv++] = 0; }
		if (k < nv) cnt[k]++;
		gettimeofday(&t, NULL);
	} while ((t.tv_sec - t0.tv_sec) * 1000000 + (t.tv_usec - t0.tv_usec) < 1000000);
	printf("1 s, %u reads: CCS transitions %u, CSC 0->1 %u, %u distinct values:\n", reads, ccsT, cscSet, nv);
	for (unsigned k = 0; k < nv; k++)
		printf("  %08x x%u (CCS %u PED %u CSC %u PLS %u)\n", vals[k], cnt[k], vals[k] & 1, (vals[k] >> 1) & 1,
		    (vals[k] >> 17) & 1, (vals[k] >> 5) & 0xf);
	return 0;
}

/*
 * w1ctest: are write-1-to-clear bits in the operational registers honoured? (v29: CSC on PORTSC1 never clears, so
 * no further Port Status Change Event is ever generated.) One W1C on USBSTS.EINT, a plain RW bit on PORTSC1 (WCE, set
 * then cleared), PORTSC1's own value written back (CSC=1 in it; PED/PR/LWS are 0 in it), each read back; DWC3 globals.
 */
static int w1ctest(uint64_t op)
{
	uint64_t ps = op + 0x400;
	printf("DWC3 GCTL %08x GSTS %08x GUCTL %08x GUCTL1 %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GSBUSCFG0 %08x GRXTHRCFG %08x\n",
	    rd32(DWC3 + 0xc110), rd32(DWC3 + 0xc118), rd32(DWC3 + 0xc12c), rd32(DWC3 + 0xc11c), rd32(DWC3 + 0xc200),
	    rd32(DWC3 + 0xc2c0), rd32(DWC3 + 0xc100), rd32(DWC3 + 0xc10c));
	uint32_t s0 = rd32(op + 4);
	wr32(op + 4, 0x8);
	printf("USBSTS %08x, wrote 00000008 (EINT W1C): %08x\n", s0, rd32(op + 4));
	uint32_t s1 = rd32(op + 4);
	wr32(op + 4, 0x10);
	printf("USBSTS %08x, wrote 00000010 (PCD W1C): %08x\n", s1, rd32(op + 4));
	uint32_t v0 = rd32(ps);
	wr32(ps, (v0 & PORTSC_KEEP_MASK) | (1u << 25));
	uint32_t v1 = rd32(ps);
	wr32(ps, (v1 & PORTSC_KEEP_MASK) & ~(1u << 25));
	uint32_t v2 = rd32(ps);
	printf("PORTSC1 %08x: WCE set -> %08x, WCE clear -> %08x (RW bit %s)\n", v0, v1, v2,
	    ((v1 >> 25) & 1) && !((v2 >> 25) & 1) ? "works" : "IGNORED");
	uint32_t v3 = rd32(ps);
	wr32(ps, v3 & ~(PED | PR | (1u << 16)));
	printf("PORTSC1 %08x, wrote %08x back (CSC=%u in it): %08x\n", v3, v3 & ~(PED | PR | (1u << 16)), (v3 >> 17) & 1, rd32(ps));
	uint32_t p2 = rd32(op + 0x410);
	printf("PORTSC2 %08x (for comparison)\n", p2);
	return 0;
}

/*
 * phydump (read-only): the HS PHY is a Synopsys femto PHY (DT hsphy@88e2000 "qcom,usb-hsphy-snps-femto", Linux
 * phy-msm-snps-hs.c), not a QUSB2. Its UTMI clock clocks the xHCI USB 2 port logic; v29 showed PORTSC1 ignoring every
 * write (CSC W1C and a plain RW bit) while PORTSC2 and USBSTS take writes. Named registers per phy-msm-snps-hs.c, the
 * whole 0x110 block, the Qualcomm wrapper (QSCRATCH, core + 0xf8800) and the GCC USB clocks.
 */
static int phydump(uint64_t op)
{
	const uint64_t phy = 0x088e2000ull, qs = DWC3 + 0xf8800;
	uint32_t ctrl0 = rd32(phy + 0x3c), ctrl5 = rd32(phy + 0x50), com0 = rd32(phy + 0x54), com1 = rd32(phy + 0x58);
	uint32_t ctl1 = rd32(phy + 0x60), ctl2 = rd32(phy + 0x64), cfg0 = rd32(phy + 0x94), ref = rd32(phy + 0xa0);
	printf("femto PHY: UTMI_CTRL0 %08x (SLEEPM %u OPMODE %u) UTMI_CTRL5 %08x (POR %u)\n", ctrl0, ctrl0 & 1, (ctrl0 >> 3) & 3,
	    ctrl5, (ctrl5 >> 1) & 1);
	printf("  HS_PHY_CTRL_COMMON0 %08x (SIDDQ %u RETENABLEN %u FSEL %u) COMMON1 %08x (VBUSVLDEXTSEL0 %u) COMMON2 %08x\n",
	    com0, (com0 >> 2) & 1, (com0 >> 3) & 1, (com0 >> 4) & 7, com1, (com1 >> 4) & 1, rd32(phy + 0x5c));
	printf("  HS_PHY_CTRL1 %08x (VBUSVLDEXT0 %u) HS_PHY_CTRL2 %08x (AUTO_RESUME %u SUSPEND_N %u SUSPEND_N_SEL %u)\n",
	    ctl1, ctl1 & 1, ctl2, ctl2 & 1, (ctl2 >> 2) & 1, (ctl2 >> 3) & 1);
	printf("  CFG0 %08x (DATAPATH_OVERRIDE %u CMN_OVERRIDE %u) REFCLK_CTRL %08x\n", cfg0, cfg0 & 1, (cfg0 >> 1) & 1, ref);
	for (unsigned o = 0; o < 0x110; o += 0x20) {
		printf("  phy+%03x:", o);
		for (unsigned k = 0; k < 0x20; k += 4)
			printf(" %08x", rd32(phy + o + k));
		printf("\n");
	}
	printf("QSCRATCH (0x%llx):\n", (unsigned long long)qs);
	for (unsigned o = 0; o < 0x100; o += 0x20) {
		printf("  qs+%03x:", o);
		for (unsigned k = 0; k < 0x20; k += 4)
			printf(" %08x", rd32(qs + o + k));
		printf("\n");
	}
	printf("GCC USB30_PRIM: GDSC %08x master %08x sleep %08x mock_utmi %08x com_aux %08x phy_aux %08x phy_pipe %08x\n",
	    rd32(GCC + 0xf004), rd32(GCC + 0xf00c), rd32(GCC + 0xf010), rd32(GCC + 0xf014), rd32(GCC + 0xf050),
	    rd32(GCC + 0xf04c), rd32(GCC + 0xf054));
	printf("DWC3 GUSB2PHYCFG %08x GDBGLSP %08x GDBGLTSSM %08x GDBGFIFOSPACE %08x PORTSC1 %08x\n", rd32(DWC3 + 0xc200),
	    rd32(DWC3 + 0xc174), rd32(DWC3 + 0xc164), rd32(DWC3 + 0xc160), rd32(op + 0x400));
	return 0;
}

/*
 * phyfix: v29 phydump showed the femto PHY left in Linux's charger-detection (DPDM) state: CFG0 0x03 (UTMI data path
 * and common control overrides on) and UTMI_CTRL0 OPMODE 1 (non-driving), so the PHY ignores the DWC3 controller and
 * cannot drive the bus, and the xHCI USB 2 port logic ignores writes. Undo it the way phy-msm-snps-hs.c does when it
 * leaves that state (msm_hsphy_dpdm_regulator_disable, and the end of msm_hsphy_init for the common override):
 * CFG0 overrides off, OPMODE normal. 8-bit registers. Then check that PORTSC1 takes a write again (CSC W1C).
 */
static int phyfix(uint64_t op)
{
	const uint64_t phy = 0x088e2000ull;
	uint64_t ps = op + 0x400;
	uint32_t cfg0 = rd32(phy + 0x94) & 0xff, ctrl0 = rd32(phy + 0x3c) & 0xff;
	printf("before: CFG0 %02x UTMI_CTRL0 %02x (OPMODE %u) HS_PHY_CTRL2 %02x PORTSC1 %08x\n", cfg0, ctrl0, (ctrl0 >> 3) & 3,
	    rd32(phy + 0x64) & 0xff, rd32(ps));
	wr32(phy + 0x94, cfg0 & ~1u);			/* UTMI_PHY_DATAPATH_CTRL_OVERRIDE_EN off */
	wr32(phy + 0x3c, ctrl0 & ~0x18u);		/* OPMODE normal */
	wr32(phy + 0x94, rd32(phy + 0x94) & 0xff & ~2u);	/* UTMI_PHY_CMN_CTRL_OVERRIDE_EN off */
	usleep(10000);
	printf("after:  CFG0 %02x UTMI_CTRL0 %02x (OPMODE %u) HS_PHY_CTRL2 %02x PORTSC1 %08x GDBGLSP %08x\n",
	    rd32(phy + 0x94) & 0xff, rd32(phy + 0x3c) & 0xff, (rd32(phy + 0x3c) >> 3) & 3, rd32(phy + 0x64) & 0xff, rd32(ps),
	    rd32(DWC3 + 0xc174));
	uint32_t v = rd32(ps);
	wr32(ps, (v & PORTSC_KEEP_MASK) | CSC);
	usleep(1000);
	printf("PORTSC1 %08x, CSC W1C -> %08x (%s)\n", v, rd32(ps), (rd32(ps) & CSC) ? "still IGNORED" : "port takes writes again");
	return 0;
}

/*
 * phywake: after phyfix the PHY follows the controller again but PORTSC1 still ignores writes, so the USB 2 port's UTMI
 * clock is still stopped. Force the PHY out of suspend through its own override (HS_PHY_CTRL2 SUSPEND_N_SEL + SUSPEND_N,
 * as msm_hsphy_init does while it brings the PHY up), keep SLEEPM 1, and check PORTSC1 again.
 */
static int phywake(uint64_t op)
{
	const uint64_t phy = 0x088e2000ull;
	uint64_t ps = op + 0x400;
	uint32_t ctl2 = rd32(phy + 0x64) & 0xff;
	printf("before: HS_PHY_CTRL2 %02x UTMI_CTRL0 %02x CFG0 %02x GCTL %08x GUSB2PHYCFG %08x PORTSC1 %08x\n", ctl2,
	    rd32(phy + 0x3c) & 0xff, rd32(phy + 0x94) & 0xff, rd32(DWC3 + 0xc110), rd32(DWC3 + 0xc200), rd32(ps));
	wr32(phy + 0x3c, (rd32(phy + 0x3c) & 0xff) | 1u);	/* SLEEPM */
	wr32(phy + 0x64, ctl2 | 0x0cu);				/* SUSPEND_N_SEL + SUSPEND_N: PHY forced awake */
	usleep(10000);
	uint32_t v = rd32(ps);
	printf("after:  HS_PHY_CTRL2 %02x PORTSC1 %08x\n", rd32(phy + 0x64) & 0xff, v);
	wr32(ps, (v & PORTSC_KEEP_MASK) | CSC);
	usleep(1000);
	printf("PORTSC1 %08x, CSC W1C -> %08x (%s)\n", v, rd32(ps), (rd32(ps) & CSC) ? "still IGNORED" : "port takes writes again");
	return 0;
}

/*
 * u2reset: the PHY now matches msm_hsphy_init's end state and is forced awake, yet PORTSC1 still ignores writes, so the
 * stuck part is DWC3's own USB 2 side. Two steps, PORTSC1 write-tested after each:
 *   1. GCTL.DSBLCLKGTNG (bit 0) = 1: the DT has snps,disable-clk-gating (Linux sets it; ours is 0)
 *   2. GUSB2PHYCFG.PHYSOFTRST (bit 31) pulsed 10 ms: resets the controller's UTMI interface, as dwc3_core_init does
 *      (never done here: sweet_usbhost switched PRTCAPDIR from the bootloader's device mode and reset only the xHCI)
 */
static int u2test(uint64_t ps, const char *what)
{
	uint32_t v = rd32(ps);
	wr32(ps, (v & PORTSC_KEEP_MASK) | CSC);
	usleep(1000);
	uint32_t w = rd32(ps);
	printf("%s: PORTSC1 %08x, CSC W1C -> %08x (%s)\n", what, v, w, !(v & CSC) ? "CSC was clear: no test" :
	    (w & CSC) ? "still IGNORED" : "port takes writes again");
	return !(w & CSC);
}

static int u2reset(uint64_t op)
{
	uint64_t ps = op + 0x400;
	uint32_t gctl = rd32(DWC3 + 0xc110);
	printf("GCTL %08x GUSB2PHYCFG %08x PORTSC1 %08x\n", gctl, rd32(DWC3 + 0xc200), rd32(ps));
	wr32(DWC3 + 0xc110, gctl | 1u);
	usleep(1000);
	printf("GCTL -> %08x\n", rd32(DWC3 + 0xc110));
	if (u2test(ps, "1 clock gating off"))
		return 0;
	uint32_t u2 = rd32(DWC3 + 0xc200);
	wr32(DWC3 + 0xc200, u2 | (1u << 31));
	usleep(10000);
	wr32(DWC3 + 0xc200, u2 & ~(1u << 31));
	usleep(10000);
	printf("GUSB2PHYCFG %08x -> PHYSOFTRST pulse -> %08x\n", u2, rd32(DWC3 + 0xc200));
	u2test(ps, "2 UTMI interface reset");
	return 0;
}

/*
 * portregs: both ports' four registers (PORTSC, PORTPMSC with the USB 2 Port Test Control field, PORTLI, PORTHLPMC),
 * then the same plain RW write test (WCE set, read, clear) on PORTSC2 as on PORTSC1, through /dev/pmem.
 */
static int portregs(uint64_t op)
{
	for (unsigned p = 0; p < 2; p++) {
		uint64_t b = op + 0x400 + 0x10 * p;
		uint32_t pm = rd32(b + 4);
		printf("port %u: PORTSC %08x PORTPMSC %08x (test mode PTC %u, HLE %u, L1S %u) PORTLI %08x PORTHLPMC %08x\n", p + 1,
		    rd32(b), pm, pm >> 28, (pm >> 16) & 1, pm & 7, rd32(b + 8), rd32(b + 12));
	}
	for (unsigned p = 0; p < 2; p++) {
		uint64_t ps = op + 0x400 + 0x10 * p;
		uint32_t v0 = rd32(ps);
		wr32(ps, (v0 & PORTSC_KEEP_MASK) | (1u << 25));
		uint32_t v1 = rd32(ps);
		wr32(ps, (v1 & PORTSC_KEEP_MASK) & ~(1u << 25));
		uint32_t v2 = rd32(ps);
		printf("PORTSC%u %08x: WCE set -> %08x, clear -> %08x (RW bit %s)\n", p + 1, v0, v1, v2,
		    ((v1 >> 25) & 1) && !((v2 >> 25) & 1) ? "works" : "IGNORED");
	}
	return 0;
}

/*
 * utmiswitch: v30 showed the first write to PORTSC2 (the USB 3 port) never completing and wedging every later port
 * register write (PORTSC1 too, even across HCRST). The USB 3 port logic runs on the SS PHY's PIPE clock, and the QMP
 * SS/DP PHY is never brought up here. dwc3-msm runs high-speed-only like this by clocking the PIPE domain from UTMI
 * (dwc3_msm_switch_utmi: QSCRATCH GENERAL_CFG PIPE_UTMI_CLK_DIS 1, PIPE_UTMI_CLK_SEL + PIPE3_PHYSTATUS_SW, CLK_DIS 0).
 * Then the write tests again and a port 1 reset.
 */
static int utmiswitch(uint64_t op)
{
	const uint64_t gcfg = DWC3 + 0xf8800 + 0x08;
	uint32_t g = rd32(gcfg);
	wr32(gcfg, g | (1u << 8));			/* PIPE_UTMI_CLK_DIS */
	usleep(10);
	wr32(gcfg, rd32(gcfg) | 1u | (1u << 3));	/* PIPE_UTMI_CLK_SEL, PIPE3_PHYSTATUS_SW */
	usleep(10);
	wr32(gcfg, rd32(gcfg) & ~(1u << 8));
	usleep(1000);
	printf("QSCRATCH GENERAL_CFG %08x -> %08x\n", g, rd32(gcfg));
	portregs(op);
	uint64_t ps = op + 0x400;
	uint32_t v = rd32(ps);
	if ((v & 1) && !(v & PED)) {
		wr32(ps, (v & PORTSC_KEEP_MASK) | PR | CSC);
		int k;
		for (k = 0; k < 200 && !(rd32(ps) & PRC); k++)
			usleep(1000);
		v = rd32(ps);
		printf("port 1 reset %s after %d ms: PORTSC %08x PED %u speed %s\n", k < 200 ? "done" : "TIMED OUT", k, v,
		    (v >> 1) & 1, speed((v >> 10) & 0xf));
		wr32(ps, (v & PORTSC_KEEP_MASK) | PRC);
	} else {
		printf("port 1: PORTSC %08x, no reset (needs CCS 1, PED 0)\n", v);
	}
	usleep(2000);
	portregs(op);
	return 0;
}

/*
 * slot N (read-only): the controller's device context for slot N (DCBAA[N]): slot context, endpoint 0 context (state,
 * TR dequeue pointer) and the transfer ring around that pointer, to see whether a control transfer reached the xHC.
 * 64-byte contexts (HCCPARAMS1.CSZ = 1 here).
 */
static int slotdump(uint64_t op, unsigned slot)
{
	uint64_t dcbaa = (rd32(op + 0x30) | ((uint64_t)rd32(op + 0x34) << 32)) & ~0x3full;
	uint32_t csz = (rd32(DWC3 + 0x10) >> 2) & 1 ? 64 : 32;
	uint64_t ent[2];
	if (!dcbaa || slot == 0 || slot > 64 || pm_rd(dcbaa + 8 * slot, ent, 8)) {
		printf("DCBAAP %llx: no slot %u\n", (unsigned long long)dcbaa, slot);
		return 1;
	}
	uint64_t dc = ent[0] & ~0x3full;
	printf("DCBAAP %llx, slot %u device context %llx (%u-byte contexts)\n", (unsigned long long)dcbaa, slot,
	    (unsigned long long)dc, csz);
	if (!dc)
		return 1;
	uint32_t c[32];
	pm_rd(dc, c, 2 * csz);
	printf("slot ctx: %08x %08x %08x %08x (speed %u, root port %u, address %u, state %u)\n", c[0], c[1], c[2], c[3],
	    (c[0] >> 20) & 0xf, (c[1] >> 16) & 0xff, c[3] & 0xff, c[3] >> 27);
	uint32_t *e = c + csz / 4;
	uint64_t deq = e[2] | ((uint64_t)e[3] << 32);
	printf("EP0 ctx:  %08x %08x %08x %08x %08x (state %u, MPS %u, CErr %u, type %u, TR dequeue %llx DCS %u)\n", e[0],
	    e[1], e[2], e[3], e[4], e[0] & 7, e[1] >> 16, (e[1] >> 1) & 3, (e[1] >> 3) & 7,
	    (unsigned long long)(deq & ~0xfull), (unsigned)(deq & 1));
	uint64_t at = (deq & ~0xfull) >= 0x40 ? (deq & ~0xfull) - 0x40 : (deq & ~0xfull);
	struct trb t[12];
	pm_rd(at, t, sizeof(t));
	for (unsigned k = 0; k < 12; k++)
		printf("  %llx%s C%u type %2u param %08x%08x status %08x ctl %08x\n", (unsigned long long)(at + 16 * k),
		    at + 16 * k == (deq & ~0xfull) ? "*" : " ", t[k].control & 1, TRB_TYPE(t[k].control), t[k].p1, t[k].p0,
		    t[k].status, t[k].control);
	return 0;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "";
	pm_init();
	uint32_t gdsc = rd32(GCC + 0xf004), master = rd32(GCC + 0xf00c), noc = rd32(GCC + 0xf078);
	if (!(gdsc >> 31) || (master >> 31) || (noc >> 31)) {
		printf("USB controller unpowered or unclocked (GDSC 0x%08x master 0x%08x noc 0x%08x): not touching it\n",
		    gdsc, master, noc);
		return 1;
	}
	uint32_t gctl = rd32(GCTL);
	if (!strcmp(cmd, "device")) {
		wr32(GCTL, (gctl & ~(3u << 12)) | (2u << 12));
		printf("GCTL 0x%08x -> 0x%08x (DEVICE)\n", gctl, rd32(GCTL));
		return 0;
	}
	if (!strcmp(cmd, "hsonly")) {
		/*
		 * Qualcomm dwc3-msm's sequence for a controller working without its SS PHY (high/full/low speed only): PIPE
		 * domain on UTMI (GENERAL_CFG PIPE_UTMI_CLK_SEL + PIPE3_PHYSTATUS_SW, gated by PIPE_UTMI_CLK_DIS), then
		 * GUSB3PIPECTL.SUSPHY (bit 17) and GCTL.SOFITPSYNC (bit 10): the SOF/ITP counter on ref_clk instead of the
		 * (now UTMI) PIPE clock. v36-v40: without SOFITPSYNC, full-size HS packets end in babble + EOF2 port disables.
		 */
		const uint64_t gcfg = DWC3 + 0xf8800 + 0x08;
		uint32_t g = rd32(gcfg), p3 = rd32(DWC3 + 0xc2c0), gc = rd32(DWC3 + 0xc110);
		wr32(gcfg, g | (1u << 8));
		usleep(10);
		wr32(gcfg, rd32(gcfg) | 1u | (1u << 3));
		usleep(10);
		wr32(gcfg, rd32(gcfg) & ~(1u << 8));
		wr32(DWC3 + 0xc2c0, rd32(DWC3 + 0xc2c0) | (1u << 17));
		wr32(DWC3 + 0xc110, rd32(DWC3 + 0xc110) | (1u << 10));
		printf("GENERAL_CFG %08x -> %08x, GUSB3PIPECTL %08x -> %08x (SUSPHY), GCTL %08x -> %08x (SOFITPSYNC)\n", g,
		    rd32(gcfg), p3, rd32(DWC3 + 0xc2c0), gc, rd32(DWC3 + 0xc110));
		return 0;
	}
	if (!strcmp(cmd, "gencfg") && argc > 2) {
		/*
		 * v40: without QSCRATCH GENERAL_CFG's PIPE_UTMI_CLK_SEL (bit 0) + PIPE3_PHYSTATUS_SW (bit 3) no root port register
		 * takes writes (PORTSC1 stuck at 206e1, CSC never clears), with both set full-size HS packets end in babble.
		 * Set GENERAL_CFG to VALUE (bits 0 and 3 only; PIPE_UTMI_CLK_DIS around the change as dwc3_msm_switch_utmi),
		 * then try a PORTSC1 write (CSC W1C) and report.
		 */
		const uint64_t gcfg = DWC3 + 0xf8800 + 0x08;
		uint64_t op = DWC3 + (rd32(DWC3) & 0xff), ps = op + 0x400;
		uint32_t want = (uint32_t)strtoul(argv[2], NULL, 0) & 9u, g = rd32(gcfg);
		wr32(gcfg, g | (1u << 8));
		usleep(10);
		wr32(gcfg, (rd32(gcfg) & ~9u) | want);
		usleep(10);
		wr32(gcfg, rd32(gcfg) & ~(1u << 8));
		usleep(1000);
		uint32_t v = rd32(ps);
		wr32(ps, (v & PORTSC_KEEP_MASK) | CSC);
		usleep(1000);
		printf("GENERAL_CFG %08x -> %08x; PORTSC1 %08x, CSC W1C -> %08x (%s)\n", g, rd32(gcfg), v, rd32(ps),
		    !(v & CSC) ? "CSC was clear: no test" : (rd32(ps) & CSC) ? "port IGNORES writes" : "port takes writes");
		return 0;
	}
	if (!strcmp(cmd, "rxfifo")) {
		/*
		 * v38: GRXFIFOSIZ0 is the bootloader's device-mode 0x28 words (320 bytes, 64-bit RAM) at 0: a 512-byte HS
		 * bulk packet does not fit (READ(10) from the SSD: babble, EOF2 port disable). RX FIFO 1 (0x28, 0x88 words)
		 * belongs to the USB 3 port, which cannot link here. Grow FIFO 0 over it: start 0, depth N (default 0xb0 =
		 * 1408 bytes, up to where FIFO 2 starts). Live; replug the device after.
		 */
		uint32_t was = rd32(DWC3 + 0xc380), depth = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 0xb0u;
		if (depth > 0xb0u)
			depth = 0xb0u;
		wr32(DWC3 + 0xc380, depth);
		printf("GRXFIFOSIZ0 %08x -> %08x (start 0, %u words = %u bytes)\n", was, rd32(DWC3 + 0xc380), depth, depth * 8);
		return 0;
	}
	if (!strcmp(cmd, "fifo")) {
		/*
		 * v38: multi-packet HS bulk IN (READ(10) from the SSD) ends in babble + EOF2 port disable; small transfers work.
		 * The core was switched from the bootloader's device mode (DT tx-fifo-resize) to host without a core soft
		 * reset, so its FIFO sizing may still be device mode's. Read-only: TX/RX FIFO sizes, hardware parameters.
		 */
		for (int i = 0; i < 4; i++)
			printf("GTXFIFOSIZ%d %08x  ", i, rd32(DWC3 + 0xc300 + 4 * i));
		printf("\n");
		for (int i = 0; i < 3; i++)
			printf("GRXFIFOSIZ%d %08x  ", i, rd32(DWC3 + 0xc380 + 4 * i));
		printf("\n");
		for (int i = 0; i < 8; i++)
			printf("GHWPARAMS%d %08x%s", i, rd32(DWC3 + 0xc140 + 4 * i), i == 3 ? "\n" : "  ");
		printf("\nGHWPARAMS8 %08x GRXTHRCFG %08x GTXTHRCFG %08x GSBUSCFG0 %08x GSBUSCFG1 %08x GFLADJ %08x GUCTL1 %08x GUCTL2 %08x\n",
		    rd32(DWC3 + 0xc600), rd32(DWC3 + 0xc10c), rd32(DWC3 + 0xc108), rd32(DWC3 + 0xc100), rd32(DWC3 + 0xc104),
		    rd32(DWC3 + 0xc630), rd32(DWC3 + 0xc11c), rd32(DWC3 + 0xc608));
		return 0;
	}
	if (!strcmp(cmd, "phytune")) {
		/*
		 * v36: the dock's hub drops off the root port and reconnects every ~0.4 s at high speed, no VBUS fault.
		 * The femto PHY's tuning (PARAMETER_OVERRIDE_X0..X2 at 0x6c/0x70/0x74: HS disconnect, squelch, TX levels)
		 * is the bootloader's 61/83/2e; the DT's qcom,param-override-seq (applied by phy-msm-snps-hs.c init) is
		 * 67/06/28. Write the DT values live and read them back.
		 */
		const uint64_t phy = 0x088e2000ull;
		static const uint32_t off[3] = { 0x6c, 0x70, 0x74 }, val[3] = { 0x67, 0x06, 0x28 };
		for (int i = 0; i < 3; i++) {
			uint32_t was = rd32(phy + off[i]) & 0xff;
			wr32(phy + off[i], val[i]);
			printf("PHY +0x%02x: %02x -> %02x\n", off[i], was, rd32(phy + off[i]) & 0xff);
		}
		return 0;
	}
	if (!strcmp(cmd, "poke") && argc > 3) {
		uint32_t off = (uint32_t)strtoul(argv[2], NULL, 0), v = (uint32_t)strtoul(argv[3], NULL, 0);
		if (off >= 0x100000u || (off & 3)) {
			printf("poke: offset must be a 4-byte-aligned DWC3 offset below 0x100000\n");
			return 1;
		}
		uint32_t was = rd32(DWC3 + off);
		wr32(DWC3 + off, v);
		printf("DWC3+%#x %08x -> %08x\n", off, was, rd32(DWC3 + off));
		return 0;
	}
	if (!strcmp(cmd, "refclk60")) {
		/*
		 * mfindex: with GENERAL_CFG PIPE_UTMI_CLK_SEL the SOF/ITP counter runs from the 60 MHz UTMI clock but is set up
		 * for the 19.2 MHz ref_clk (GUCTL REFCLKPER 52 ns, GFLADJ FLADJ 200 / DECR 12 / PLS1): 40 us microframes, so a
		 * 512-byte HS packet hits EOF2 (babble). Program for 60 MHz as dwc3_ref_clk_period() would: period 16 ns,
		 * FLADJ = 125000*1e9/(60e6*16) - 125000 = 5208, decr = 480/60 = 8 -> 240MHZDECR 4, PLS1 0.
		 */
		uint32_t gu = rd32(DWC3 + 0xc12c), gf = rd32(DWC3 + 0xc630);
		uint32_t nu = (gu & 0x003fffffu) | (16u << 22);
		uint32_t nf = (gf & 0x004000ffu) | (4u << 24) | (1u << 23) | (5208u << 8);
		wr32(DWC3 + 0xc12c, nu);
		wr32(DWC3 + 0xc630, nf);
		printf("GUCTL %08x -> %08x (REFCLKPER %u -> %u ns), GFLADJ %08x -> %08x (FLADJ %u, DECR %u, PLS1 %u)\n", gu,
		    rd32(DWC3 + 0xc12c), gu >> 22, rd32(DWC3 + 0xc12c) >> 22, gf, rd32(DWC3 + 0xc630),
		    (rd32(DWC3 + 0xc630) >> 8) & 0x3fff, (rd32(DWC3 + 0xc630) >> 24) & 0x7f, rd32(DWC3 + 0xc630) >> 31);
		return 0;
	}
	if (!strcmp(cmd, "mfindex")) {
		/*
		 * Babble + EOF2 on full-size HS packets only, while Linux on the same PHY/hub/drive is clean: check the xHC's
		 * microframe clock. MFINDEX (runtime + 0, 14 bits) must advance 8000/s (125 us microframes). Sampled every
		 * 50 ms for 2 s against gettimeofday. Too fast = short microframes = long packets overrun EOF2.
		 */
		uint32_t rtsoff = rd32(DWC3 + 0x18) & ~0x1fu;
		uint64_t mf = DWC3 + rtsoff;
		printf("GCTL %08x GUCTL %08x GUCTL1 %08x GFLADJ %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GENERAL_CFG %08x USBSTS %08x\n",
		    rd32(DWC3 + 0xc110), rd32(DWC3 + 0xc12c), rd32(DWC3 + 0xc11c), rd32(DWC3 + 0xc630), rd32(DWC3 + 0xc200),
		    rd32(DWC3 + 0xc2c0), rd32(DWC3 + 0xf8808), rd32(DWC3 + (rd32(DWC3) & 0xff) + 4));
		struct timeval t0, t1;
		uint32_t prev = rd32(mf) & 0x3fff, total = 0;
		gettimeofday(&t0, NULL);
		for (int i = 0; i < 40; i++) {
			usleep(50000);
			uint32_t now = rd32(mf) & 0x3fff;
			total += (now - prev) & 0x3fff;
			prev = now;
		}
		gettimeofday(&t1, NULL);
		double us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_usec - t0.tv_usec);
		printf("MFINDEX advanced %u in %.0f us: %.1f microframes/s (expect 8000), microframe %.2f us (expect 125)\n",
		    total, us, total * 1e6 / us, total ? us / total : 0.0);
		return 0;
	}
	if (!strcmp(cmd, "gfladj") && argc > 2) {
		uint32_t g = rd32(DWC3 + 0xc630), n = (uint32_t)strtoul(argv[2], NULL, 0);
		wr32(DWC3 + 0xc630, n);
		printf("GFLADJ %08x -> %08x\n", g, rd32(DWC3 + 0xc630));
		return 0;
	}
	if (!strcmp(cmd, "guctl")) {
		/*
		 * v35: high-speed devices behind the dock's hub fail SET_ADDRESS with Transaction Error, full-speed ones
		 * (split transactions through the hub's TT) and the hub itself work. GUCTL here is 0d014802: DTCT (10:9) 0
		 * = use DTFT (8:0), and DTFT = 2, a tiny device response timeout (the core's reset value is 0x10) that an
		 * HS reply delayed by a hub's repeater misses. Restore DTFT 0x10 (live; the xHC keeps running).
		 */
		uint32_t g = rd32(DWC3 + 0xc12c);
		uint32_t n = (g & ~0x7ffu) | 0x10u;
		if (argc > 2)
			n = (g & ~0x7ffu) | ((uint32_t)strtoul(argv[2], NULL, 0) & 0x7ffu);
		wr32(DWC3 + 0xc12c, n);
		printf("GUCTL %08x (DTCT %u DTFT %#x) -> %08x (DTCT %u DTFT %#x)\n", g, (g >> 9) & 3, g & 0x1ff,
		    rd32(DWC3 + 0xc12c), (rd32(DWC3 + 0xc12c) >> 9) & 3, rd32(DWC3 + 0xc12c) & 0x1ff);
		return 0;
	}
	if (!strcmp(cmd, "slot") && argc > 2)
		return slotdump(DWC3 + (rd32(DWC3) & 0xff), (unsigned)atoi(argv[2]));
	if (!strcmp(cmd, "ring")) {
		ring_ir = argc > 2 ? (unsigned)atoi(argv[2]) & 3 : 0;
		return ring(DWC3 + (rd32(DWC3) & 0xff));
	}
	if (!strcmp(cmd, "utmiswitch"))
		return utmiswitch(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "portregs"))
		return portregs(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "u2reset"))
		return u2reset(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "phywake"))
		return phywake(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "phyfix"))
		return phyfix(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "phydump"))
		return phydump(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "w1ctest"))
		return w1ctest(DWC3 + (rd32(DWC3) & 0xff));
	if (!strcmp(cmd, "portwatch"))
		return portwatch(DWC3 + (rd32(DWC3) & 0xff));
	if (strcmp(cmd, "host") && strcmp(cmd, "dmatest")) {
		printf("usage: usbhost host | device | dmatest | ring | portwatch | w1ctest | phydump | phyfix | phywake | u2reset | portregs | utmiswitch | ring [N] | slot N | guctl [DTCT:DTFT] | phytune | fifo | rxfifo [words] | gencfg VALUE | hsonly | mfindex | gfladj VALUE | refclk60 | poke OFFSET VALUE\n");
		return 1;
	}
	unsigned caplen = rd32(DWC3) & 0xff, nports = rd32(DWC3 + 4) >> 24;
	uint64_t op = DWC3 + caplen;
	if (caplen < 0x20 || nports == 0 || nports > 4) {
		printf("xHCI capability registers look wrong (CAPLENGTH %u, %u ports)\n", caplen, nports);
		return 1;
	}
	show("before", op, nports);
	wr32(GCTL, (gctl & ~(3u << 12)) | (1u << 12));
	usleep(10000);
	printf("GCTL 0x%08x -> 0x%08x (HOST)\n", gctl, rd32(GCTL));
	/* xHCI reset: halted first (USBSTS.HCH), then USBCMD.HCRST; wait for HCRST and USBSTS.CNR to clear */
	if (rd32(op) & 1)
		wr32(op, rd32(op) & ~1u);
	for (int i = 0; i < 100 && !(rd32(op + 4) & 1); i++)
		usleep(1000);
	wr32(op, 1u << 1);
	int i;
	for (i = 0; i < 500 && ((rd32(op) & 2) || (rd32(op + 4) & (1u << 11))); i++)
		usleep(1000);
	printf("xHCI reset %s after %d ms\n", i < 500 ? "done" : "TIMED OUT", i);
	show("after reset", op, nports);
	if (!strcmp(cmd, "dmatest"))
		return dmatest(op, caplen);
	for (unsigned p = 0; p < nports; p++) {
		uint64_t ps = op + 0x400 + 0x10 * p;
		uint32_t v = rd32(ps);
		if (!(v & PP))
			wr32(ps, (v & PORTSC_KEEP_MASK) | PP);
	}
	for (int t = 0; t < 6; t++) {
		usleep(500000);
		char w[16];
		snprintf(w, sizeof(w), "+%d ms", (t + 1) * 500);
		show(w, op, nports);
	}
	for (unsigned p = 0; p < nports; p++) {
		uint64_t ps = op + 0x400 + 0x10 * p;
		uint32_t v = rd32(ps);
		if (!(v & 1) || (v & PED))
			continue;
		printf("port %u: connected, not enabled: port reset\n", p + 1);
		wr32(ps, (v & PORTSC_KEEP_MASK) | PR | CSC);
		int k;
		for (k = 0; k < 200 && !(rd32(ps) & PRC); k++)
			usleep(1000);
		v = rd32(ps);
		printf("port %u: reset %s after %d ms: PORTSC 0x%08x PED %u speed %s\n", p + 1, k < 200 ? "done" : "TIMED OUT",
		    k, v, (v >> 1) & 1, speed((v >> 10) & 0xf));
		wr32(ps, (v & PORTSC_KEEP_MASK) | PRC);
	}
	show("final", op, nports);
	printf("controller left in HOST mode, halted ('usbhost device' puts the role back)\n");
	return 0;
}
