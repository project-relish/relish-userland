/*
 * radio: the WLAN radio after WLFW mission mode, from userland. A port of ios-topaz's TopazModem
 * (patches 0123 and 0125: ath10k snoc.c/ce.c/htc.c/wmi-tlv.c/htt.c for WCN3990) to /dev/pmem:
 *  - apps SMMU: the WLAN stream 0x640 (mask 1) gets a context bank with translation off, the way
 *    ABL's own streams and our USB stream run (sweet_usb.c ud_smmu_setup): the WLAN DMA then uses
 *    physical addresses. Must be in place before the WLAN firmware touches host memory.
 *  - copy engines at 0x18800000 + 0x240000, polled (no interrupts); rings and buffers in RAM below
 *    4 GB that XNU does not manage (0xE0000000: /dev/pmem maps it as device memory, so no cache
 *    maintenance is needed; WMI host memory chunks only take 32-bit addresses).
 *  - HTC: READY on ep0, connect HTT_DATA and WMI_CONTROL, SETUP_COMPLETE_EX.
 *  - WMI (TLV): SERVICE_READY -> INIT -> READY; HTT version, frag bank, rx ring, aggr (without the
 *    host rx ring no beacon reaches the scan); then a channel list, a station vdev and a passive
 *    scan (nothing is transmitted). Every beacon/probe response heard is kept; radio_summary()
 *    prints them.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonSymmetricKeywrap.h>
#include "pmem.h"
#include "link.h"
#include "smmulock.h"
#include "radio.h"
#include "ht.h"

#define LOG(fmt, ...)	printf("[%6llu] radio: " fmt "\n", (unsigned long long)link_ms(), ##__VA_ARGS__)
#define MIN(a, b)	((a) < (b) ? (a) : (b))

/* guacamole: the firmware's own MAC, taken from WMI READY (flame's 02:50:49:58:45:4c stayed here while
 * wlfw.c gave the firmware another one: the vdev was created with a MAC the firmware did not have) */
uint8_t radio_mac[6] = { 0x02, 0x53, 0x57, 0x45, 0x45, 0x01 };

/* ---------------------------------------------------------------- host memory */

#define POOL_PA		0xE0000000ull
#define POOL_SIZE	0x01000000ull
static uint64_t pool_next = POOL_PA;

static void pool_zero(uint64_t pa, uint64_t len)
{
	static const uint8_t z[65536];
	for (uint64_t o = 0; o < len; o += sizeof(z))
		pm_wr(pa + o, z, MIN(len - o, (uint64_t)sizeof(z)));
}

/* zeroed, page aligned; 0 when the pool is used up */
static uint64_t pool_alloc(uint64_t size)
{
	size = (size + 0xfff) & ~0xfffull;
	if (pool_next + size > POOL_PA + POOL_SIZE)
		return 0;
	uint64_t pa = pool_next;
	pool_next += size;
	pool_zero(pa, size);
	return pa;
}

/* pmem device accesses are 32-bit: lengths round up to 4 */
static void mem_rd(uint64_t pa, void *buf, uint32_t len)
{
	pm_rd(pa, buf, (len + 3) & ~3u);
}

static void mem_wr(uint64_t pa, const void *buf, uint32_t len)
{
	pm_wr(pa, buf, (len + 3) & ~3u);
}

/* ---------------------------------------------------------------- apps SMMU */

#define SMMU_PA		0x15000000ull
#define SMMU_SIZE	0x00100000u
#define WLAN_SID	0x640
#define WLAN_SID_MASK	0x1
#define CB_CBAR		0x0001f000u	/* S1 translation, S2 bypass, as ABL's banks */
#define CB_CBA2R	0x00000001u	/* AArch64 */
#define CB_SCTLR	0x000000e0u	/* CFCFG | CFIE | CFRE, M = 0: no translation */

static int smmu_done;

static int sid_match(uint32_t smr, uint32_t sid, uint32_t mask)
{
	uint32_t id = smr & 0x7fff, m = (smr >> 16) & 0x7fff;
	return ((id ^ sid) & ~(m | mask) & 0x7fff) == 0;
}

/*
 * A DMA stream SID/MASK through a translation-off context bank (device addresses = physical), the way ABL's
 * own streams and our USB stream run. An SMR that already covers SID is kept and checked instead. 0 = in place.
 * 2026-11-28: also hotdogg's PCIe RC1 (SDX55 MHI), whose SIDs 0x1e00..0x1e0f the bootloader leaves unmatched while
 * sCR0.USFCFG makes unmatched streams fault.
 */
static int smmu_identity_locked(const char *name, uint32_t sid, uint32_t sid_mask)
{
	int ok;
	uint64_t s = SMMU_PA;
	uint32_t id0 = rd32(s + 0x20), id1 = rd32(s + 0x24);
	uint32_t nsmr = id0 & 0xff, ncb = id1 & 0xff;
	uint32_t psize = (id1 >> 31) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
	uint64_t used[4] = { 0 };
	int slot = -1, cb = -1;

	printf("smmu: sCR0 %08x ID0 %08x ID1 %08x: %u SMRs, %u context banks, page %#x x %u\n", rd32(s), id0, id1, nsmr,
	       ncb, psize, npage);
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		if (!(smr >> 31)) {
			if (slot < 0)
				slot = (int)i;
			continue;
		}
		if (((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
		if (sid_match(smr, sid, sid_mask)) {
			uint32_t c = s2cr & 0xff;
			uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
			printf("smmu: %s: SMR%u %08x already matches %#x: S2CR %08x, CB%u SCTLR %08x CBAR %08x\n", name, i, smr,
			       sid, s2cr, c, rd32(cbp), rd32(s + psize + 4 * c));
			ok = ((s2cr >> 16) & 3) == 0 && !(rd32(cbp) & 1);
			return ok ? 0 : -1;
		}
	}
	/* lowest free bank that nothing points at and nobody set up (the top ones may be secure) */
	for (uint32_t c = 0; c < ncb && c < 256; c++) {
		uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
		if (!(used[c / 64] & (1ull << (c % 64))) && !(rd32(cbp) & 1) && rd32(s + psize + 4 * c) == 0) {
			cb = (int)c;
			break;
		}
	}
	if (slot < 0 || cb < 0 || (uint64_t)(npage + cb + 1) * psize > SMMU_SIZE) {
		printf("smmu: %s: no free SMR/bank (SMR %d, bank %d)\n", name, slot, cb);
		return -1;
	}
	uint64_t gr1 = s + psize, cbp = s + (uint64_t)npage * psize + (uint64_t)cb * psize;
	wr32(cbp + 0x58, 0xffffffff);			/* FSR: clear */
	wr32(cbp + 0x20, 0);				/* TTBR0 */
	wr32(cbp + 0x24, 0);
	wr32(cbp + 0x30, 0);				/* TCR */
	wr32(cbp + 0x10, 0);				/* TCR2 */
	wr32(cbp + 0x38, 0);				/* MAIR */
	wr32(cbp + 0x3c, 0);
	wr32(gr1 + 0x800 + 4 * cb, CB_CBA2R);
	wr32(gr1 + 4 * cb, CB_CBAR);
	wr32(cbp, CB_SCTLR);				/* SCTLR last */
	wr32(s + 0xc00 + 4 * slot, (uint32_t)cb);	/* S2CR: translate (type 0) through this bank */
	wr32(s + 0x800 + 4 * slot, (1u << 31) | (sid_mask << 16) | sid);	/* SMR valid last */
	wr32(s + 0x70, 0);				/* sTLBGSYNC */
	for (int i = 0; i < 1000 && (rd32(s + 0x74) & 1); i++)
		delay_ms(1);
	uint32_t smr = rd32(s + 0x800 + 4 * slot), s2cr = rd32(s + 0xc00 + 4 * slot);
	ok = (smr >> 31) && sid_match(smr, sid, sid_mask) && ((s2cr >> 16) & 3) == 0 &&
		    (s2cr & 0xff) == (uint32_t)cb;
	printf("smmu: %s %#x/%#x -> CB%d via SMR%d: SMR %08x S2CR %08x SCTLR %08x CBAR %08x -> %s\n", name, sid,
	       sid_mask, cb, slot, smr, s2cr, rd32(cbp), rd32(gr1 + 4 * cb), ok ? "ok" : "NOT as written");
	return ok ? 0 : -1;
}

int smmu_identity(const char *name, uint32_t sid, uint32_t sid_mask)
{
	const int lock = smmu_lock();		/* not beside slpid's or adspd's claim */
	const int rc = smmu_identity_locked(name, sid, sid_mask);
	smmu_unlock(lock);
	return rc;
}

int smmu_wlan_identity(void)
{
	smmu_done = smmu_identity("WLAN", WLAN_SID, WLAN_SID_MASK) == 0;
	return smmu_done ? 0 : -1;
}

/*
 * Read-only: the SMMU's global fault state (sGFSR 0x48, sGFSYNR0-2 0x50-0x58, sGFAR 0x40) and the FSR/FAR of every
 * bank an SMR for SID..SID+N-1 points at. An unmatched stream (sCR0.USFCFG) shows as sGFSR bit 1 (USF) with its
 * stream ID in sGFSYNR1 [15:0].
 */
void smmu_fault_dump(const char *why, uint32_t sid, unsigned n)
{
	uint64_t s = SMMU_PA;
	uint32_t id0 = rd32(s + 0x20), id1 = rd32(s + 0x24), nsmr = id0 & 0xff;
	uint32_t psize = (id1 >> 31) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
	printf("smmu fault (%s): sGFSR %08x sGFSYNR0 %08x sGFSYNR1 %08x sGFSYNR2 %08x sGFAR %08x%08x\n", why,
	       rd32(s + 0x48), rd32(s + 0x50), rd32(s + 0x54), rd32(s + 0x58), rd32(s + 0x44), rd32(s + 0x40));
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i);
		if (!(smr >> 31) || (smr & 0x7fff) < sid || (smr & 0x7fff) >= sid + n)
			continue;
		uint32_t c = rd32(s + 0xc00 + 4 * i) & 0xff;
		uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
		printf("smmu fault (%s): SMR%u %08x CB%u FSR %08x FSYNR0 %08x FAR %08x%08x\n", why, i, smr, c, rd32(cbp + 0x58),
		       rd32(cbp + 0x68), rd32(cbp + 0x64), rd32(cbp + 0x60));
	}
}

/* ---------------------------------------------------------------- copy engines */

#define WLAN_PA		0x18800000ull
#define CE_PA		(WLAN_PA + 0x240000)
#define SHADOW_PA	(WLAN_PA + 0x32000)
#define CE_COUNT	12
#define SR_BASE_LO	0x00
#define SR_BASE_HI	0x04
#define SR_SIZE		0x08
#define DR_BASE_LO	0x0c
#define DR_BASE_HI	0x10
#define DR_SIZE		0x14
#define CTRL1		0x18
#define SR_WR_IDX	0x3c
#define DR_WR_IDX	0x40
#define CUR_DRRI	0x48
#define SRC_WM		0x4c
#define DST_WM		0x50
#define WRAP_RRI_LO	0xc004		/* ce wrapper 0x24c000 + 4, from CE0 */
#define WRAP_RRI_HI	0xc008
#define CTRL1_DMAX	0x0000ffffu
#define CTRL1_SRC_SWAP	(1u << 17)
#define CTRL1_DST_SWAP	(1u << 18)
#define CTRL1_RRI_UPD	(1u << 19)
#define ADDR_HI_MASK	0x1fu
#define ATTR_DIS_INTR	0x08
#define RX_BUF_SIZE	2048
#define RX_POST		32
#define TX_SLOTS_MAX	256
#define DESC		16		/* u64 addr, u16 nbytes, u16 flags, u32 toeplitz */

struct ce_attr { uint16_t src_n, src_max, dst_n, flags; };

/* host_ce_config_wlan (ath10k snoc.c) */
static const struct ce_attr ce_attr[CE_COUNT] = {
	{ 16, 2048, 0, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 64, 0 }, { 32, 2048, 0, 0 },
	{ 2048, 256, 0, ATTR_DIS_INTR }, { 0, 512, 512, 0 }, { 0, 0, 0, 0 }, { 2, 2048, 2, 0 },
	{ 0, 2048, 128, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 512, 0 },
};

struct ce_state {
	uint64_t src_pa, dst_pa, rx_pa, tx_pa;
	uint32_t src_n, dst_n, src_wr, dst_wr, dst_sw;
	uint32_t rx, tx, tx_full;
};
static struct ce_state ce[CE_COUNT];
static uint64_t rri_pa;
static int ce_up;

static int ce_host_rx(uint32_t c) { return ce_attr[c].dst_n != 0 && c != 7; }
static int ce_host_tx(uint32_t c) { return c == 0 || c == 3 || c == 4; }
static uint32_t ce_tx_slots(uint32_t c) { return MIN(ce[c].src_n, (uint32_t)TX_SLOTS_MAX); }
static uint32_t ce_tx_sz(uint32_t c) { return ce_attr[c].src_max; }
static uint32_t pow2(uint32_t n) { uint32_t p = 1; while (p < n) p <<= 1; return p; }
static uint32_t ce_rd(uint32_t c, uint32_t o) { return rd32(CE_PA + c * 0x1000ull + o); }
static void ce_wr(uint32_t c, uint32_t o, uint32_t v) { wr32(CE_PA + c * 0x1000ull + o, v); }

static void desc_put(uint64_t pa, uint64_t addr, uint16_t nbytes, uint16_t flags)
{
	uint32_t w[4] = { (uint32_t)addr, (uint32_t)(addr >> 32) & ADDR_HI_MASK, nbytes | (uint32_t)flags << 16, 0 };
	pm_wr(pa, w, sizeof(w));
}

static void ce_post(uint32_t c)
{
	struct ce_state *s = &ce[c];
	uint32_t slot = s->dst_wr;
	desc_put(s->dst_pa + (uint64_t)slot * DESC, s->rx_pa + (uint64_t)(slot % RX_POST) * RX_BUF_SIZE, 0, 0);
	s->dst_wr = (slot + 1) & (s->dst_n - 1);
}

/*
 * relish82: the copy engines' interrupts (sm8150.dtsi: CE n = SPI 414 + n, level), one for each that brings us something, as
 * ath10k has them: HOST_IE 0x2c and HOST_IS 0x30, bit 0 "copy complete" (hw.c wcn3990_ce_regs).
 */
#define HOST_IE		0x2c
#define HOST_IS		0x30
static unsigned ce_irq[CE_COUNT], ce_irq_n;

static void ce_irq_start(void)
{
	unsigned spi[CE_COUNT], n = 0;
	for (uint32_t c = 0; c < CE_COUNT; c++)
		if (ce_host_rx(c)) {
			ce_irq[n] = c;
			spi[n++] = 414 + c;
		}
	for (unsigned i = 0; i < n; i++)
		ce_wr(ce_irq[i], HOST_IS, 1);
	if (link_irqs(spi, n))
		return;
	for (unsigned i = 0; i < n; i++)
		ce_wr(ce_irq[i], HOST_IE, ce_rd(ce_irq[i], HOST_IE) | 1);
	ce_irq_n = n;
	LOG("ce: %u interrupts on", n);
}

static void ce_irq_clear(void)
{
	for (unsigned i = 0; i < ce_irq_n; i++)
		if (link_irq >> (2 + i) & 1)
			ce_wr(ce_irq[i], HOST_IS, 1);
}

static int ce_start(void)
{
	if (ce_up)
		return 0;
	if (!smmu_done) {
		LOG("ce: the WLAN SMMU stream is not set up: no DMA, not starting");
		return -1;
	}
	rri_pa = pool_alloc(0x1000);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		s->src_n = ce_attr[c].src_n ? pow2(ce_attr[c].src_n) : 0;
		s->dst_n = ce_attr[c].dst_n ? pow2(ce_attr[c].dst_n) : 0;
		if (s->src_n)
			s->src_pa = pool_alloc((uint64_t)s->src_n * DESC);
		if (s->dst_n)
			s->dst_pa = pool_alloc((uint64_t)s->dst_n * DESC);
		if (ce_host_rx(c))
			s->rx_pa = pool_alloc(RX_POST * RX_BUF_SIZE);
		if (ce_host_tx(c))
			s->tx_pa = pool_alloc((uint64_t)ce_tx_slots(c) * ce_tx_sz(c));
		if ((s->src_n && !s->src_pa) || (s->dst_n && !s->dst_pa) || (ce_host_rx(c) && !s->rx_pa) ||
		    (ce_host_tx(c) && !s->tx_pa) || !rri_pa) {
			LOG("ce: out of host memory");
			return -1;
		}
	}
	LOG("ce: host memory %llx..%llx", (unsigned long long)POOL_PA, (unsigned long long)pool_next);
	/* the CE writes its read indices to rri[ce] (source [15:0], destination [31:16]) */
	wr32(CE_PA + WRAP_RRI_LO, (uint32_t)rri_pa);
	wr32(CE_PA + WRAP_RRI_HI, (uint32_t)(rri_pa >> 32) & ADDR_HI_MASK);
	for (uint32_t c = 0; c < CE_COUNT; c++)
		ce_wr(c, CTRL1, ce_rd(c, CTRL1) | CTRL1_RRI_UPD);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (s->src_n) {				/* ath10k_ce_init_src_ring */
			s->src_wr = ce_rd(c, SR_WR_IDX) & (s->src_n - 1);
			ce_wr(c, SR_BASE_LO, (uint32_t)s->src_pa);
			ce_wr(c, SR_BASE_HI, (uint32_t)(s->src_pa >> 32) & ADDR_HI_MASK);
			ce_wr(c, SR_SIZE, s->src_n);
			ce_wr(c, CTRL1, (ce_rd(c, CTRL1) & ~(CTRL1_DMAX | CTRL1_SRC_SWAP)) | ce_attr[c].src_max);
			ce_wr(c, SRC_WM, s->src_n);
		}
		if (s->dst_n) {				/* ath10k_ce_init_dest_ring */
			s->dst_sw = ce_rd(c, CUR_DRRI) & (s->dst_n - 1);
			s->dst_wr = ce_rd(c, DR_WR_IDX) & (s->dst_n - 1);
			ce_wr(c, DR_BASE_LO, (uint32_t)s->dst_pa);
			ce_wr(c, DR_BASE_HI, (ce_rd(c, DR_BASE_HI) & ~ADDR_HI_MASK) | ((uint32_t)(s->dst_pa >> 32) & ADDR_HI_MASK));
			ce_wr(c, DR_SIZE, s->dst_n);
			ce_wr(c, CTRL1, ce_rd(c, CTRL1) & ~CTRL1_DST_SWAP);
			ce_wr(c, DST_WM, s->dst_n);
		}
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {	/* ath10k_snoc_rx_post */
		if (!ce_host_rx(c))
			continue;
		for (uint32_t i = 0; i < RX_POST; i++)
			ce_post(c);
		ce_wr(c, DR_WR_IDX, ce[c].dst_wr);
	}
	ce_up = 1;
	ce_irq_start();
	LOG("ce: %u rings programmed, rx buffers posted", CE_COUNT);
	return 0;
}

static void htc_rx(uint32_t c, const uint8_t *d, uint32_t len);

static void ce_poll(void)
{
	uint32_t rri[CE_COUNT];
	static uint8_t buf[RX_BUF_SIZE];
	if (!ce_up)
		return;
	mem_rd(rri_pa, rri, sizeof(rri));
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (!ce_host_rx(c) || ((rri[c] >> 16) & (s->dst_n - 1)) == s->dst_sw)
			continue;
		int posted = 0;
		for (int k = 0; k < 16; k++) {
			uint32_t slot = s->dst_sw, w = rd32(s->dst_pa + (uint64_t)slot * DESC + 8), n = w & 0xffff;
			if (n == 0)
			{
				link_activity++;	/* index ahead of the descriptor: next round, and soon */
				break;
			}
			if (n > RX_BUF_SIZE)
				n = RX_BUF_SIZE;
			mem_rd(s->rx_pa + (uint64_t)(slot % RX_POST) * RX_BUF_SIZE, buf, n);
			wr32(s->dst_pa + (uint64_t)slot * DESC + 8, 0);
			s->dst_sw = (slot + 1) & (s->dst_n - 1);
			s->rx++;
			htc_rx(c, buf, n);
			ce_post(c);
			posted = 1;
		}
		if (posted) {
			ce_wr(c, DR_WR_IDX, s->dst_wr);
			link_activity++;
		}
	}
}

static int ce_send(uint32_t c, const void *data, uint32_t len, uint32_t transfer_id)
{
	if (!ce_up || c >= CE_COUNT || !ce_host_tx(c) || len > ce_tx_sz(c))
		return -1;
	struct ce_state *s = &ce[c];
	uint32_t mask = s->src_n - 1, sw = rd32(rri_pa + 4 * c) & 0xffff;
	if (((sw - 1 - s->src_wr) & mask) == 0 || ((s->src_wr - sw) & mask) >= ce_tx_slots(c) - 1) {
		s->tx_full++;
		return -1;
	}
	uint32_t slot = s->src_wr;
	uint64_t bpa = s->tx_pa + (uint64_t)(slot % ce_tx_slots(c)) * ce_tx_sz(c);
	mem_wr(bpa, data, len);
	desc_put(s->src_pa + (uint64_t)slot * DESC, bpa, (uint16_t)len, (uint16_t)((transfer_id << 4) & 0xfff0));
	s->src_wr = (slot + 1) & mask;
	s->tx++;
	link_activity++;
	wr32(SHADOW_PA + 4 * c, s->src_wr);		/* shadow SR write index of CE c */
	return 0;
}

/* ---------------------------------------------------------------- HTC (ath10k htc.c) */

#define HTC_MSG_READY		1
#define HTC_MSG_CONNECT		2
#define HTC_MSG_CONNECT_RESP	3
#define HTC_MSG_SETUP_COMPLETE_EX 5
#define HTC_FLAG_NEED_CREDIT_UPDATE 0x01
#define HTC_FLAG_TRAILER	0x02
#define HTC_CONN_NO_CREDIT_FLOW	0x0008
#define SVC_RSVD_CTRL		0x0001
#define SVC_WMI_CONTROL		0x0100
#define SVC_HTT_DATA		0x0300
#define EP_MAX			8

struct htc_hdr { uint8_t eid, flags; uint16_t len; uint8_t trailer, seq; uint16_t pad; } __attribute__((packed));
struct htc_ep { uint16_t svc, max_msg; uint8_t ul, dl, seq, credits, up, credit_flow; uint32_t rx; };
static struct htc_ep ep[EP_MAX];
static uint8_t wmi_eid = 0xff, htt_eid = 0xff;
static int htc_ready, htc_setup;

static int htc_send(uint8_t eid, const void *payload, uint32_t len)
{
	static uint8_t b[2048];
	struct htc_hdr *h = (struct htc_hdr *)b;
	if (eid >= EP_MAX || len + sizeof(*h) > sizeof(b))
		return -1;
	struct htc_ep *e = &ep[eid];
	if (e->credit_flow) {
		if (e->credits == 0)
			return -1;
		e->credits--;
	}
	memset(h, 0, sizeof(*h));
	h->eid = eid;
	h->len = (uint16_t)len;
	h->flags = e->credit_flow ? HTC_FLAG_NEED_CREDIT_UPDATE : 0;
	h->seq = e->seq++;
	memcpy(b + sizeof(*h), payload, len);
	if (ce_send(e->ul, b, (uint32_t)sizeof(*h) + len, eid)) {
		LOG("htc: send on ep %u (ce%u) FAILED", eid, e->ul);
		return -1;
	}
	return 0;
}

static void htc_connect(uint16_t svc)
{
	uint8_t m[8] = { 0 };
	uint16_t id = HTC_MSG_CONNECT, flags = svc == SVC_WMI_CONTROL ? (uint16_t)(1u << 8) : HTC_CONN_NO_CREDIT_FLOW;
	memcpy(m, &id, 2);
	memcpy(m + 2, &svc, 2);
	memcpy(m + 4, &flags, 2);
	htc_send(0, m, sizeof(m));
}

/* WMI waits here while its endpoint has no credit */
#define WMIQ_LEN	32	/* guacamole: the pdev setup before the scan is more than 8 messages (as ios-sunfish) */
#define WMIQ_MAX	2040
static uint8_t wmiq[WMIQ_LEN][WMIQ_MAX];
static uint16_t wmiq_len[WMIQ_LEN];
static uint32_t wmiq_head, wmiq_tail;

static void wmiq_pump(void)
{
	while (wmiq_head != wmiq_tail && wmi_eid != 0xff && ep[wmi_eid].credits != 0) {
		uint32_t i = wmiq_head % WMIQ_LEN;
		if (htc_send(wmi_eid, wmiq[i], wmiq_len[i]))
			break;
		wmiq_head++;
	}
}

static int htc_wmi_send(const void *data, uint32_t len)
{
	if (wmi_eid == 0xff || len > WMIQ_MAX)
		return -1;
	if (wmiq_head == wmiq_tail && ep[wmi_eid].credits != 0)
		return htc_send(wmi_eid, data, len);
	if (wmiq_tail - wmiq_head >= WMIQ_LEN) {
		LOG("htc: wmi queue full, message dropped");
		return -1;
	}
	uint32_t i = wmiq_tail++ % WMIQ_LEN;
	memcpy(wmiq[i], data, len);
	wmiq_len[i] = (uint16_t)len;
	return 0;
}

static void wmi_rx(const uint8_t *d, uint32_t len);
static void htt_rx(const uint8_t *p, uint32_t len);

static void htc_rx(uint32_t c, const uint8_t *d, uint32_t len)
{
	struct htc_hdr h;
	if (len < sizeof(h))
		return;
	memcpy(&h, d, sizeof(h));
	const uint8_t *p = d + sizeof(h);
	uint32_t plen = MIN((uint32_t)h.len, len - (uint32_t)sizeof(h));
	if ((h.flags & HTC_FLAG_TRAILER) && h.trailer <= plen) {
		const uint8_t *t = p + plen - h.trailer;	/* records {id, len, data}; id 1 = credits */
		for (uint32_t o = 0; o + 2 <= h.trailer && o + 2 + t[o + 1] <= h.trailer; o += 2 + t[o + 1]) {
			if (t[o] != 1)
				continue;
			for (uint32_t i = 0; i + 1 < t[o + 1]; i += 2)
				if (t[o + 2 + i] < EP_MAX)
					ep[t[o + 2 + i]].credits = (uint8_t)(ep[t[o + 2 + i]].credits + t[o + 3 + i]);
		}
		plen -= h.trailer;
		wmiq_pump();
	}
	if (h.eid < EP_MAX)
		ep[h.eid].rx++;
	if (h.eid == 0) {
		uint16_t msg = 0;
		if (plen >= 2)
			memcpy(&msg, p, 2);
		if (msg == HTC_MSG_READY && plen >= 8) {
			uint16_t cc, cs;
			memcpy(&cc, p + 2, 2);
			memcpy(&cs, p + 4, 2);
			htc_ready = 1;
			ep[0].svc = SVC_RSVD_CTRL;
			ep[0].ul = 0;
			ep[0].dl = 2;
			ep[0].up = 1;
			LOG("*** HTC READY on ce%u: credits %u x %u, %u endpoints ***", c, cc, cs, p[6]);
			htc_connect(SVC_HTT_DATA);		/* ath10k_core_start: htt, then wmi */
		} else if (msg == HTC_MSG_CONNECT_RESP && plen >= 8) {
			uint16_t svc, max;
			memcpy(&svc, p + 2, 2);
			memcpy(&max, p + 6, 2);
			uint8_t status = p[4], eid = p[5];
			LOG("htc: connect resp svc %#x status %u eid %u max_msg %u", svc, status, eid, max);
			if (status != 0 || eid >= EP_MAX)
				return;
			ep[eid].svc = svc;
			ep[eid].max_msg = max;
			ep[eid].ul = svc == SVC_WMI_CONTROL ? 3 : 4;
			ep[eid].dl = svc == SVC_WMI_CONTROL ? 2 : 1;
			ep[eid].up = 1;
			ep[eid].credit_flow = svc == SVC_WMI_CONTROL;
			ep[eid].credits = ep[eid].credit_flow ? 1 : 0;
			if (svc == SVC_HTT_DATA) {
				htt_eid = eid;
				htc_connect(SVC_WMI_CONTROL);
			} else if (svc == SVC_WMI_CONTROL) {
				wmi_eid = eid;
				uint8_t m[12] = { 0 };
				uint16_t id = HTC_MSG_SETUP_COMPLETE_EX;
				memcpy(m, &id, 2);
				htc_setup = !htc_send(0, m, sizeof(m));
				LOG("htc: SETUP_COMPLETE_EX %s", htc_setup ? "sent" : "FAILED");
			}
		} else if (plen) {				/* (empty ones only carry credit trailers) */
			LOG("htc: ep0 message %u (%u bytes)", msg, plen);
		}
	} else if (h.eid == wmi_eid) {
		wmi_rx(p, plen);
	} else if (h.eid == htt_eid) {
		htt_rx(p, plen);
	}
}

/* ---------------------------------------------------------------- WMI (TLV, ath10k wmi-tlv.c) */

#define WMI_EV_SERVICE_READY	0x1
#define WMI_EV_READY		0x2
#define WMI_EV_SERVICE_AVAILABLE 0x3
#define WMI_EV_SCAN		0x3001
#define WMI_EV_MGMT_RX		0x7001
#define WMI_CMD_INIT		0x1
#define CMD_START_SCAN		0x3001
#define CMD_SCAN_CHAN_LIST	0x3003
#define CMD_VDEV_CREATE		0x5001
#define CMD_VDEV_DELETE		0x5002
#define TAG_ARRAY_UINT32	0x10
#define TAG_ARRAY_BYTE		0x11
#define TAG_ARRAY_STRUCT	0x12
#define TAG_ARRAY_FIXED_STRUCT	0x13
#define TAG_SERVICE_READY	0x20
#define TAG_HAL_REG_CAP		0x21	/* guacamole */
#define TAG_HOST_MEM_REQ	0x22
#define TAG_READY_EVENT		0x23
#define TAG_SCAN_EVENT		0x24
#define TAG_MGMT_RX_HDR		0x2c
#define TAG_INIT_CMD		0x4a
#define TAG_RESOURCE_CONFIG	0x4b
#define TAG_HOST_MEM_CHUNK	0x4c
#define TAG_START_SCAN_CMD	0x4d
#define TAG_SCAN_CHAN_LIST_CMD	0x4f
#define TAG_CHANNEL		0x50
#define TAG_VDEV_CREATE_CMD	0x56
#define TAG_VDEV_DELETE_CMD	0x57
#define TAG_PDEV_SET_REGDOMAIN	0x51	/* guacamole */
#define TAG_VDEV_TXRX_STREAMS	0x19b	/* guacamole */
#define TAG_PDEV_SET_PARAM	0x52	/* guacamole */
#define TAG_VDEV_SET_PARAM	0x5f
#define CMD_PDEV_SET_PARAM	0x4003
#define CMD_VDEV_SET_PARAM	0x5008
#define CMD_DBGLOG_CFG		0x1d003	/* guacamole: qcacld WMI_DBGLOG_CFG_CMDID (WMI_GRP_MISC) */
#define TAG_DEBUG_LOG_CONFIG	0xbe
#define EV_DEBUG_MESG		0x1d003	/* WMI_DEBUG_MESG_EVENTID */
#define CMD_PDEV_SET_REGDOMAIN	0x4001
#define CMD_PDEV_SET_HW_MODE	0x401e	/* guacamole: qcacld/ath11k WMI_PDEV_SET_HW_MODE_CMDID */
#define TAG_PDEV_SET_HW_MODE	0x203
#define TAG_SERVICE_AVAILABLE	0x22f
#define ABI_VER0		0x01000000u
#define ABI_VER1		53
#define ABI_NS0			0x5f414351u	/* "QCA_" */
#define ABI_NS1			0x00004c4du	/* "ML" */
#define SVC_RX_FULL_REORDER	65
#define SVC_EXTEND_ADDRESS	179
#define NUM_PEERS		33
#define NUM_VDEVS		4
#define MAX_MEM_REQS		8
#define MAX_MEM_TOTAL		(4u << 20)

struct wmi_mem_req { uint32_t req_id, unit_size, num_unit_info, num_units; };
static uint32_t wmi_svc_map[32], wmi_svc_ext[4], wmi_nreq;
static struct wmi_mem_req wmi_req[MAX_MEM_REQS];
static int wmi_init_sent, wmi_ready, wmi_seen_bmap, wmi_seen_reqs;
static uint64_t svc_ready_ms;		/* guacamole: SERVICE_READY seen, INIT waits for SERVICE_READY_EXT */
static uint32_t wmi_eeprom_rd;		/* guacamole: hal_reg_capabilities.eeprom_rd (from the board file) */
static uint64_t fwlog_until;		/* guacamole: print firmware log records until this link_ms() */
static uint32_t fwlog_records, fwlog_shown;
static uint8_t wmi_mac[6], want_mac[6];	/* the phone's own; that of the next join */
static int vdev_moving;			/* the station changes its address (vdev_move): no scan meanwhile */

/* ath10k WMI_SERVICE_IS_ENABLED: 4 service bits per 32-bit word (sizeof(u32)) */
static int wmi_svc(uint32_t bit)
{
	if (bit < 128)
		return (wmi_svc_map[bit / 4] & (1u << (bit % 4))) != 0;
	bit -= 128;
	return bit < 128 && (wmi_svc_ext[bit / 32] & (1u << (bit % 32))) != 0;
}

static uint8_t *put_tlv(uint8_t *p, uint16_t tag, uint32_t len)
{
	uint16_t l = (uint16_t)len;
	memcpy(p, &l, 2);
	memcpy(p + 2, &tag, 2);
	return p + 4;
}

static uint8_t *put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); return p + 2; }
static uint8_t *put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); return p + 4; }
static uint8_t *put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); return p + 8; }

static int wmi_send(uint32_t cmd, const void *tlvs, uint32_t len)
{
	static uint8_t m[2048];
	if (len + 4 > sizeof(m))
		return -1;
	put32(m, cmd & 0xffffff);
	memcpy(m + 4, tlvs, len);
	return htc_wmi_send(m, len + 4);
}

/* the TLVs of SERVICE_READY (ath10k_wmi_tlv_svc_rdy_parse) */
static void wmi_svc_ready(const uint8_t *p, uint32_t len)
{
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, p + o, 2);
		memcpy(&tag, p + o + 2, 2);
		if (o + 4 + l > len)
			break;
		const uint8_t *v = p + o + 4;
		if (tag == TAG_SERVICE_READY && l >= 40) {
			uint32_t fw, a0, rf;
			memcpy(&fw, v, 4);
			memcpy(&a0, v + 4, 4);
			memcpy(&rf, v + 36, 4);
			LOG("wmi: fw %08x abi %08x rf chains %u", fw, a0, rf);
		} else if (tag == TAG_HAL_REG_CAP && l >= 36) {
			uint32_t r[9];
			memcpy(r, v, sizeof(r));
			wmi_eeprom_rd = r[0];
			LOG("wmi: eeprom rd %#x ext %#x, 2 GHz %u-%u, 5 GHz %u-%u", r[0], r[1], r[5], r[6], r[7], r[8]);
		} else if (tag == TAG_ARRAY_UINT32 && !wmi_seen_bmap) {
			wmi_seen_bmap = 1;
			memcpy(wmi_svc_map, v, MIN((uint32_t)l, (uint32_t)sizeof(wmi_svc_map)));
		} else if (tag == TAG_ARRAY_STRUCT && !wmi_seen_reqs) {
			wmi_seen_reqs = 1;
			for (uint32_t q = 0; q + 4 <= l;) {
				uint16_t ql, qt;
				memcpy(&ql, v + q, 2);
				memcpy(&qt, v + q + 2, 2);
				if (q + 4 + ql > l)
					break;
				if (qt == TAG_HOST_MEM_REQ && ql >= sizeof(struct wmi_mem_req) && wmi_nreq < MAX_MEM_REQS) {
					memcpy(&wmi_req[wmi_nreq], v + q + 4, sizeof(struct wmi_mem_req));
					LOG("wmi: mem_req %u: id %u unit %u info %#x units %u", wmi_nreq, wmi_req[wmi_nreq].req_id,
					    wmi_req[wmi_nreq].unit_size, wmi_req[wmi_nreq].num_unit_info, wmi_req[wmi_nreq].num_units);
					wmi_nreq++;
				}
				q += 4 + ql;
			}
		}
		o += 4 + l;
	}
}

static void wmi_send_init(void)
{
	static uint8_t m[1024];
	uint8_t *p = m;
	uint32_t total = 0, n = wmi_nreq, len[MAX_MEM_REQS];
	uint64_t pa = 0;

	for (uint32_t i = 0; i < n; i++) {
		uint32_t units = wmi_req[i].num_units;
		if (wmi_req[i].num_unit_info & 6)
			units = NUM_PEERS + 1;
		else if (wmi_req[i].num_unit_info & 1)
			units = NUM_VDEVS + 1;
		len[i] = units * ((wmi_req[i].unit_size + 3) & ~3u);
		total += (len[i] + 0xfff) & ~0xfffu;
	}
	if (total && (total > MAX_MEM_TOTAL || !(pa = pool_alloc(total)))) {
		LOG("wmi: host memory %u bytes not given", total);
		n = 0;
	}
	memset(m, 0, sizeof(m));
	p = put_tlv(p, TAG_INIT_CMD, 24 + 4);
	p = put32(p, ABI_VER0);
	p = put32(p, ABI_VER1);
	p = put32(p, ABI_NS0);
	p = put32(p, ABI_NS1);
	p = put32(p, 0);
	p = put32(p, 0);
	p = put32(p, n);
	/* wmi_tlv_resource_config, 44 x u32, ath10k's values for wcn3990 */
	uint32_t rc[44] = { 0 };
	rc[0] = NUM_VDEVS;
	rc[1] = NUM_PEERS;
	if (wmi_svc(SVC_RX_FULL_REORDER)) {
		rc[2] = NUM_VDEVS;
		rc[3] = NUM_VDEVS;
	}
	rc[4] = 2;					/* peer keys */
	rc[5] = NUM_PEERS * 2;				/* tids */
	rc[6] = 16;					/* ast skid limit */
	rc[7] = 0x3;					/* tx chain mask (guacamole: SERVICE_READY_EXT says 0x3; ath10k 0x7) */
	rc[8] = 0x3;					/* rx chain mask */
	rc[9] = 0x64; rc[10] = 0x64; rc[11] = 0x64; rc[12] = 0x28;
	rc[13] = 1;					/* rx decap: native wifi */
	rc[14] = 4;					/* scan max pending */
	rc[15] = NUM_VDEVS;				/* bmiss offload */
	rc[16] = NUM_VDEVS;				/* roam offload */
	rc[17] = 8;					/* roam ap profiles */
	rc[21] = 0x400;					/* tx dbglog size */
	rc[22] = 2;					/* wds entries */
	rc[27] = 2;					/* gtk offload */
	rc[28] = 1024 + 32;				/* msdu descs */
	rc[29] = 2;					/* frag entries */
	rc[30] = 1;					/* tdls vdevs */
	rc[31] = 0x20;					/* tdls conn table */
	rc[32] = 2;					/* beacon tx offload */
	rc[33] = 5;					/* mcast filter entries */
	rc[34] = 22;					/* wow filters */
	rc[35] = 6;					/* keepalive patterns */
	rc[37] = 1;
	rc[38] = 1;
	rc[43] = 1u << 9;				/* MGMT_BUNDLE_TX_COMPL */
	p = put_tlv(p, TAG_RESOURCE_CONFIG, sizeof(rc));
	memcpy(p, rc, sizeof(rc));
	p += sizeof(rc);
	p = put_tlv(p, TAG_ARRAY_STRUCT, n * 20);
	for (uint32_t i = 0, off = 0; i < n; i++) {
		uint64_t cpa = pa + off;
		off += (len[i] + 0xfff) & ~0xfffu;
		uint8_t *c = put_tlv(p, TAG_HOST_MEM_CHUNK, 16);
		c = put32(c, wmi_req[i].req_id);
		c = put32(c, (uint32_t)cpa);
		c = put32(c, len[i]);
		put32(c, wmi_svc(SVC_EXTEND_ADDRESS) ? (uint32_t)(cpa >> 32) : 0);
		p += 20;
	}
	wmi_init_sent = !wmi_send(WMI_CMD_INIT, m, (uint32_t)(p - m));
	LOG("wmi: INIT (%u chunks, %u bytes host memory) %s", n, total, wmi_init_sent ? "sent" : "FAILED");
}

/* ---------------------------------------------------------------- the passive scan */

/* 2.4 GHz 1-13, 5 GHz UNII-1/2/2e/3 */
static const uint16_t scan_freqs[] = {
	2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
	5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
	5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
	5745, 5765, 5785, 5805, 5825,
};
#define NFREQ ((uint32_t)(sizeof(scan_freqs) / sizeof(scan_freqs[0])))
#define NBSS 128	/* 2026-11-30: 64 filled up at an office (dozens of APs), see below */

struct bss {
	uint8_t bssid[6];
	char ssid[33];				/* printable */
	uint8_t raw_ssid[32], raw_ssid_len;
	uint8_t chan;
	int8_t rssi;
	uint16_t seen, capab, freq, bintval, ie_len;
	char sec[12];
	uint8_t ie[768];			/* the last beacon's elements */
	uint64_t last_ms;			/* link_ms() it was last heard */
};
static struct bss bss[NBSS];
static uint32_t nbss, scans, scan_frames;
static int scan_started, scanning;
static uint64_t next_scan_ms;
static int scan_asked;

/*
 * guacamole: the regulatory domain, as ath10k_regd_update() sends it after the channel list
 * (Linux mac.c; wmi-tlv.c ath10k_wmi_tlv_op_gen_pdev_set_rd). Without it this firmware
 * (WLAN.HL.3.2.0.c2) answers every VDEV_START with status -1 (phone runs wifi2, wifi3); flame's
 * c9 did not need it. The pair comes from the board file's eeprom_rd like ath/regd.c does it:
 * 0x8000 | country -> that country's regdomain pair (regd_common.h); a plain regdomain as is.
 */
static void pdev_set_regdomain(void)
{
	uint32_t rd = 0x3a, ctl2 = 0x10, ctl5 = 0x10;	/* FCC3_FCCA, CTL_FCC: the US (the b0a board file) */
	if (wmi_eeprom_rd == (0x8000 | 156)) {		/* CN: APL1_WORLD, CTL_FCC/CTL_ETSI */
		rd = 0x52;
		ctl5 = 0x30;
	} else if (wmi_eeprom_rd && !(wmi_eeprom_rd & 0x8000)) {
		rd = wmi_eeprom_rd;
	}
	uint8_t m[4 + 24] = { 0 }, *c = put_tlv(m, TAG_PDEV_SET_REGDOMAIN, 24);
	c = put32(c, 0);				/* pdev */
	c = put32(c, rd);
	c = put32(c, rd);
	c = put32(c, rd);
	c = put32(c, ctl2);
	put32(c, ctl5);
	int r = wmi_send(CMD_PDEV_SET_REGDOMAIN, m, sizeof(m));
	LOG("regdomain: eeprom %#x -> rd %#x ctl %#x/%#x %s", wmi_eeprom_rd, rd, ctl2, ctl5, r ? "FAILED" : "sent");
}

/* guacamole: pdev and vdev parameters (wmi-tlv: {pdev or vdev, param, value}) */
static int w_set_param(uint32_t cmd, uint16_t tag, uint32_t id, uint32_t value)
{
	uint8_t m[4 + 12], *c = put_tlv(m, tag, 12);
	c = put32(c, 0);
	c = put32(c, id);
	put32(c, value);
	return wmi_send(cmd, m, sizeof(m));
}

static uint64_t scan_ms;		/* link_ms() the last scan was asked for */
static int scan_send_start(void)
{
	static uint8_t m[512];
	scan_ms = link_ms();
	uint8_t *p = m, *c;
	memset(m, 0, sizeof(m));
	c = put_tlv(p, TAG_START_SCAN_CMD, 100);
	c = put32(c, 0xa000 | (scans + 1));		/* scan_id */
	c = put32(c, 0xa000 | 1);			/* scan_req_id */
	c = put32(c, 0);				/* vdev */
	c = put32(c, 1);				/* priority low */
	c = put32(c, 0x001 | 0x002 | 0x004 | 0x008 | 0x100 | 0x010);	/* events */
	c = put32(c, 50);				/* dwell active */
	c = put32(c, 150);				/* dwell passive */
	c = put32(c, 50);				/* min rest */
	c = put32(c, 500);				/* max rest */
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 20000);				/* max scan time */
	c = put32(c, 5);				/* probe delay */
	c = put32(c, (0x01 | 0x10) ^ 0x20);		/* passive, chan stat; probe-req filter inverted on TLV */
	c = put32(c, 0);
	c = put32(c, NFREQ);
	c = put32(c, 1);				/* bssids */
	c = put32(c, 0);				/* ssids */
	c = put32(c, 0);				/* ie_len */
	c = put32(c, 3);				/* num_probes */
	p = c + 16;					/* mac addr + mask: zero */
	c = put_tlv(p, TAG_ARRAY_UINT32, NFREQ * 4);
	for (uint32_t i = 0; i < NFREQ; i++)
		c = put32(c, scan_freqs[i]);
	p = put_tlv(c, TAG_ARRAY_FIXED_STRUCT, 0);
	c = put_tlv(p, TAG_ARRAY_FIXED_STRUCT, 8);	/* bssid: broadcast */
	memset(c, 0xff, 6);
	p = put_tlv(c + 8, TAG_ARRAY_BYTE, 0);
	return wmi_send(CMD_START_SCAN, m, (uint32_t)(p - m));
}

/* our station in the firmware, vdev 0, with the address radio_mac */
static int vdev_create(void)
{
	uint8_t *c;
	/*
	 * guacamole: with num_cfg_txrx_streams and one vdev_txrx_streams per band (2 GHz = 0,
	 * 5 GHz = 1), as ath11k_wmi_vdev_create and qcacld send them: without them this firmware
	 * answered every VDEV_START with status -1 and chain mask 0 (phone runs wifi2-wifi6).
	 */
	uint8_t v[4 + 28 + 4 + 2 * (4 + 12)] = { 0 };
	c = put_tlv(v, TAG_VDEV_CREATE_CMD, 28);
	c = put32(c, 0);				/* vdev 0 */
	c = put32(c, 2);				/* station */
	c = put32(c, 0);
	memcpy(c, radio_mac, 6);
	c = put32(c + 8, 2);				/* num_cfg_txrx_streams */
	/*
	 * guacamole: pdev_id (qcacld wmi_vdev_create_cmd_fixed_param). We leave the resource config's
	 * use_pdev_id at 0, so the firmware reads it as a MAC id: MAC 0 (1 did not help in wifi11).
	 */
	c = put32(c, 0);
	c = put_tlv(c, TAG_ARRAY_STRUCT, 2 * (4 + 12));
	for (uint32_t band = 0; band < 2; band++) {
		c = put_tlv(c, TAG_VDEV_TXRX_STREAMS, 12);
		c = put32(c, band);
		c = put32(c, 2);			/* tx streams: 2 rf chains */
		c = put32(c, 2);			/* rx streams */
	}
	return wmi_send(CMD_VDEV_CREATE, v, sizeof(v));
}

static void scan_start(void)
{
	static uint8_t m[1536];
	uint8_t *p = m, *c;

	if (scan_started)
		return;
	scan_started = 1;
	/* channel list, every channel passive: nothing is transmitted */
	p = put32(put_tlv(p, TAG_SCAN_CHAN_LIST_CMD, 4), NFREQ);
	p = put_tlv(p, TAG_ARRAY_STRUCT, NFREQ * (4 + 24));
	for (uint32_t i = 0; i < NFREQ; i++) {
		uint32_t mode = scan_freqs[i] < 4000 ? 1 : 0;
		/*
		 * guacamole: passive (bit 7) only where the firmware's own rules (REG_CHAN_LIST_CC, US)
		 * say DFS: 5250-5730 MHz, also flagged DFS (bit 10), and 2.4 GHz 12-13. Flame marked every
		 * channel passive; this firmware then never started a vdev to join (wifi2-wifi12). The
		 * scan stays passive by its own flags.
		 */
		int dfs = scan_freqs[i] > 5250 && scan_freqs[i] < 5730;
		int passive = dfs || scan_freqs[i] > 2462 && scan_freqs[i] < 4000;
		uint32_t flags = mode | (passive ? 1u << 7 : 0) | (dfs ? 1u << 10 : 0) | (1u << 11) |
		    (scan_freqs[i] < 4000 ? 0 : (1u << 12));
		c = put_tlv(p, TAG_CHANNEL, 24);
		c = put32(c, scan_freqs[i]);
		c = put32(c, scan_freqs[i]);
		c = put32(c, 0);
		c = put32(c, flags);
		c = put32(c, (40u << 8) | (40u << 16));
		p = put32(c, 40u << 8);
	}
	int a = wmi_send(CMD_SCAN_CHAN_LIST, m, (uint32_t)(p - m));
	/* guacamole: no pdev_set_regdomain(): this firmware keeps its own (REG_CHAN_LIST_CC), and
	 * qcacld does not send the legacy regdomain to such firmware */
	if (getenv("WLAND_SET_REGDOMAIN"))
		pdev_set_regdomain();
	/*
	 * guacamole: ath10k_start's pdev setup (Linux mac.c; wmi-tlv.h pdev params), which flame's wland
	 * skipped: above all the pdev chain masks, narrowed from INIT's 0x7 to the firmware's 2 chains
	 * (ath10k: (1 << num_rf_chains) - 1). ios-sunfish (Yofuness, MIT) sends the same set before its
	 * working joins. VDEV_START answered -1 with chain mask 0 without them (wifi2-wifi14).
	 */
	static const uint32_t pdev[][2] = {
		{ 0x01, 0x3 },				/* TX_CHAIN_MASK */
		{ 0x02, 0x3 },				/* RX_CHAIN_MASK */
		{ 0x22, 1 },				/* PMF_QOS */
		{ 0x0a, 1 },				/* DYNAMIC_BW */
		{ 0x2c, 1 },				/* IDLE_PS_CONFIG */
		{ 0x23, 0 },				/* ARP_AC_OVERRIDE */
		{ 0x25, 1 },				/* ANI_ENABLE */
	};
	int pe = 0;
	for (uint32_t i = 0; i < sizeof(pdev) / sizeof(pdev[0]); i++)
		pe |= w_set_param(CMD_PDEV_SET_PARAM, TAG_PDEV_SET_PARAM, pdev[i][0], pdev[i][1]);
	LOG("pdev: chain masks 0x3, pmf/dynamic bw/idle ps/arp ac/ani %s", pe ? "FAILED" : "sent");
	int b = vdev_create();
	/*
	 * guacamole: what ath10k_add_interface and ath10k_mac_txpower_setup set next: the vdev's
	 * spatial streams (VDEV_PARAM_NSS 0x22, from the 2-chain mask) and the tx power limits
	 * (PDEV_PARAM_TXPOWER_LIMIT2G/5G 3/4, half dBm: 20 dBm). VDEV_START still answered -1 with
	 * chain mask 0 without them (phone runs wifi2-wifi8).
	 */
	int n = w_set_param(CMD_VDEV_SET_PARAM, TAG_VDEV_SET_PARAM, 0x22, 2);
	int t2 = w_set_param(CMD_PDEV_SET_PARAM, TAG_PDEV_SET_PARAM, 3, 40);
	int t5 = w_set_param(CMD_PDEV_SET_PARAM, TAG_PDEV_SET_PARAM, 4, 40);
	LOG("vdev: nss 2 %s, tx power limits %s/%s", n ? "FAILED" : "sent", t2 ? "FAILED" : "sent", t5 ? "FAILED" : "sent");
	scanning = !scan_send_start();
	LOG("scan: channel list (%u) %s, vdev %s, passive scan %s", NFREQ, a ? "FAILED" : "ok", b ? "FAILED" : "ok",
	    scanning ? "requested" : "FAILED");
}

static void scan_event(const uint8_t *t, uint32_t len)
{
	uint16_t tag;
	uint32_t e[6];
	if (len < 4 + sizeof(e))
		return;
	memcpy(&tag, t + 2, 2);
	if (tag != TAG_SCAN_EVENT)
		return;
	memcpy(e, t + 4, sizeof(e));
	if (e[0] == 0x008 || e[0] == 0x100 || e[0] == 0x004)
		return;					/* foreign channel / exit / bss channel */
	if (e[0] == 0x001)
		LOG("scan: STARTED");
	if (e[0] == 0x002 || e[0] == 0x040 || e[0] == 0x010) {
		scanning = 0;
		scans++;
		LOG("*** scan %u done (event %#x): %u networks, %u beacons/probe responses ***", scans, e[0], nbss,
		    scan_frames);
		radio_summary();
		next_scan_ms = scans < 3 ? link_ms() + 10000 : 0;
	}
}

/* what the beacon says about protection: RSN (AKM 8 = SAE), the WPA vendor IE, the privacy bit */
static void scan_security(const uint8_t *ie, uint32_t len, uint16_t capab, char *out, size_t n)
{
	int rsn = 0, wpa = 0, sae = 0, psk = 0, eap = 0;
	for (uint32_t o = 0; o + 2 <= len && o + 2 + ie[o + 1] <= len; o += 2 + ie[o + 1]) {
		const uint8_t *v = ie + o + 2;
		uint8_t l = ie[o + 1];
		if (ie[o] == 48 && l >= 8) {
			rsn = 1;
			uint32_t q = 2 + 4;			/* version, group cipher */
			uint16_t np = 0, na = 0;
			if (q + 2 <= l) {
				memcpy(&np, v + q, 2);
				q += 2 + 4u * np;
			}
			if (q + 2 <= l) {
				memcpy(&na, v + q, 2);
				q += 2;
				for (uint16_t i = 0; i < na && q + 4 <= l; i++, q += 4) {
					sae |= v[q + 3] == 8;
					psk |= v[q + 3] == 2 || v[q + 3] == 6;
					eap |= v[q + 3] == 1 || v[q + 3] == 5;
				}
			}
		} else if (ie[o] == 221 && l >= 4 && v[0] == 0x00 && v[1] == 0x50 && v[2] == 0xf2 && v[3] == 1) {
			wpa = 1;
		}
	}
	if (rsn)
		snprintf(out, n, "%s%s", sae ? (psk ? "WPA2/3" : "WPA3") : eap ? "WPA2-EAP" : "WPA2", wpa ? "+WPA" : "");
	else if (wpa)
		snprintf(out, n, "WPA");
	else
		snprintf(out, n, (capab & 0x10) ? "WEP" : "open");
}

static void sta_mgmt_rx(const uint8_t *f, uint32_t len);

static void scan_mgmt_rx(const uint8_t *t, uint32_t len)
{
	uint32_t hdr[6];
	const uint8_t *f = NULL;
	uint32_t flen = 0;
	int have_hdr = 0;

	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, t + o, 2);
		memcpy(&tag, t + o + 2, 2);
		if (o + 4 + l > len)
			break;
		if (tag == TAG_MGMT_RX_HDR && l >= 24 && !have_hdr) {
			memcpy(hdr, t + o + 4, sizeof(hdr));
			have_hdr = 1;
		} else if (tag == TAG_ARRAY_BYTE && !f) {
			f = t + o + 4;
			flen = l;
		}
		o += 4 + l;
	}
	if (!have_hdr || !f)
		return;
	flen = MIN(hdr[4], flen);
	if (flen >= 24 && (f[0] & 0x0c) == 0 && (f[0] >> 4) != 8 && (f[0] >> 4) != 5) {
		sta_mgmt_rx(f, flen);			/* auth, assoc response, deauth, disassoc */
		return;
	}
	if (flen < 36 || (f[0] & 0x0c) != 0 || ((f[0] >> 4) != 8 && (f[0] >> 4) != 5))
		return;					/* beacons and probe responses only */
	scan_frames++;
	int32_t rssi = (int32_t)hdr[1] - 95;		/* snr over ath10k's default noise floor */
	uint32_t chan = hdr[0];
	char ssid[33] = "";
	for (uint32_t o = 36; o + 2 <= flen && o + 2 + f[o + 1] <= flen; o += 2 + f[o + 1]) {
		if (f[o] == 0) {
			uint32_t n = MIN((uint32_t)f[o + 1], 32u);
			for (uint32_t i = 0; i < n; i++) {
				uint8_t ch = f[o + 2 + i];
				ssid[i] = (ch >= 0x20 && ch != 0x7f) ? (char)ch : '?';
			}
			ssid[n] = 0;
			if (n == 0 || f[o + 2] == 0)
				snprintf(ssid, sizeof(ssid), "<hidden>");
		} else if (f[o] == 3 && f[o + 1] == 1) {
			chan = f[o + 2];
		}
	}
	struct bss *b = NULL;
	int fresh = 0;
	for (uint32_t i = 0; i < nbss && !b; i++)
		if (!memcmp(bss[i].bssid, f + 16, 6))
			b = &bss[i];
	if (!b) {
		/* 2026-11-30 (watch2): a full table took nothing new, so after leaving an office whose APs had filled it,
		 * no network at home ever got in, every one already in it aged out of wifid's list, and every scan gave
		 * wifid 0 networks until a reboot. Full: the network heard longest ago makes room. */
		if (nbss >= NBSS) {
			uint32_t old = 0;
			for (uint32_t i = 1; i < nbss; i++)
				if (bss[i].last_ms < bss[old].last_ms)
					old = i;
			b = &bss[old];
		} else {
			b = &bss[nbss++];
		}
		memset(b, 0, sizeof(*b));
		memcpy(b->bssid, f + 16, 6);
		fresh = 1;
	}
	b->seen++;
	b->last_ms = link_ms();
	b->rssi = (int8_t)rssi;
	b->chan = (uint8_t)chan;
	b->freq = (uint16_t)(chan == 14 ? 2484 : chan < 14 ? 2407 + 5 * chan : 5000 + 5 * chan);
	memcpy(&b->bintval, f + 32, 2);
	memcpy(&b->capab, f + 34, 2);
	b->ie_len = (uint16_t)MIN(flen - 36, (uint32_t)sizeof(b->ie));
	memcpy(b->ie, f + 36, b->ie_len);
	snprintf(b->ssid, sizeof(b->ssid), "%s", ssid);
	for (uint32_t o = 36; o + 2 <= flen && o + 2 + f[o + 1] <= flen; o += 2 + f[o + 1]) {
		if (f[o] == 0) {
			b->raw_ssid_len = (uint8_t)MIN((uint32_t)f[o + 1], 32u);
			memcpy(b->raw_ssid, f + o + 2, b->raw_ssid_len);
			break;
		}
	}
	scan_security(b->ie, b->ie_len, b->capab, b->sec, sizeof(b->sec));
	if (fresh)
		LOG("net %2u: %02x:%02x:%02x:**:**:** ch %3u %4d dBm %-8s '%s'", nbss, b->bssid[0], b->bssid[1],
		    b->bssid[2], b->chan, b->rssi, b->sec, b->ssid);
}

void radio_summary(void)
{
	printf("radio: %u networks heard (%u scans, %u frames)\n", nbss, scans, scan_frames);
	for (uint32_t i = 0; i < nbss; i++) {
		const struct bss *b = &bss[i];
		printf("  %-32s ch %3u %4d dBm %-9s %02x:%02x:%02x:**:**:** (%u frames)\n", b->ssid, b->chan, b->rssi, b->sec,
		       b->bssid[0], b->bssid[1], b->bssid[2], b->seen);
	}
}

/* ---------------------------------------------------------------- HTT setup (ath10k htt.c, 64-bit, WCN3990) */

/*
 * Without the host rx ring the radio receives but no frame reaches the firmware's rx path: no
 * beacon, no scan result (topaz). So after WMI READY and before the scan: VERSION_REQ ->
 * VERSION_CONF (or 2 s), FRAG_DESC_BANK_CFG, RX_RING_CFG (host ring of buffer addresses + a
 * host-written alloc index), AGGR_CFG. All on the HTT endpoint (CE4).
 */
#define H2T_VERSION_REQ		0
#define H2T_RX_RING_CFG		2
#define H2T_AGGR_CFG		5
#define H2T_FRAG_DESC_BANK_CFG	6
#define T2H_VERSION_CONF	0x00
#define T2H_TX_COMPL_IND	0x07
#define T2H_RX_IN_ORD_PADDR_IND	0x12
#define HTT_RING_SIZE		1024	/* 2026-12-28: 256 was 7 ms of 802.11ac */
#define HTT_BUF_SIZE		2048
#define HTT_MAX_PENDING_TX	(1024 + 32)
#define HTT_EXT_DESC_SIZE	72
/* wcn3990 htt_rx_desc_v2 offsets in 4-byte words */
#define OFF_ATTENTION		1
#define OFF_FRAG_INFO		2
#define OFF_MPDU_START		4
#define OFF_MSDU_START		7
#define OFF_MSDU_END		12
#define OFF_MPDU_END		26
#define OFF_PPDU_START		27
#define OFF_PPDU_END		37
#define OFF_HDR_STATUS		74
#define OFF_MSDU_PAYLOAD	90

static uint64_t htt_ring_pa, htt_idx_pa, htt_bank_pa, htt_buf_pa;
static uint32_t htt_alloc, htt_state, htt_msgs, htt_msdus;
static uint64_t htt_req_ms;

static int htt_send(const void *d, uint32_t len) { return htt_eid == 0xff ? -1 : htc_send(htt_eid, d, len); }

static void htt_post(uint64_t pa)
{
	wr32(pa + 4 * OFF_ATTENTION, 0);
	mem_wr(htt_ring_pa + 8ull * htt_alloc, &pa, 8);
	htt_alloc = (htt_alloc + 1) & (HTT_RING_SIZE - 1);
}

static void htt_publish(void)
{
	wr32(htt_idx_pa, htt_alloc);			/* device memory: ordered after the entries */
}

static void htt_configure(const char *why)
{
	uint8_t m[64] = { 0 }, *p = m;

	htt_state = 2;
	/* ath10k_htt_send_frag_desc_bank_cfg_64 */
	*p++ = H2T_FRAG_DESC_BANK_CFG;
	*p++ = 0;
	*p++ = 1;					/* num_banks */
	*p++ = HTT_EXT_DESC_SIZE;
	p = put64(p, htt_bank_pa);
	p += 3 * 8;
	p = put16(p, 0);
	p = put16(p, HTT_MAX_PENDING_TX - 1);
	p += 3 * 4;
	p += 4 + 2 + 2;
	*p++ = 1;
	*p++ = 0;
	int a = htt_send(m, sizeof(m));
	/* ath10k_htt_send_rx_ring_cfg_64 */
	for (uint32_t i = 0; i < HTT_RING_SIZE - 1; i++)
		htt_post(htt_buf_pa + (uint64_t)i * HTT_BUF_SIZE);
	uint8_t r[48] = { 0 };
	p = r;
	*p++ = H2T_RX_RING_CFG;
	*p++ = 1;
	p = put16(p, 0);
	p = put64(p, htt_idx_pa);
	p = put64(p, htt_ring_pa);
	p = put16(p, HTT_RING_SIZE);
	p = put16(p, HTT_BUF_SIZE);
	p = put16(p, 0xffff);				/* every frame type, management included */
	p = put16(p, 0);				/* fw_idx_init_val */
	p = put16(p, OFF_HDR_STATUS);
	p = put16(p, OFF_MSDU_PAYLOAD);
	p = put16(p, OFF_PPDU_START);
	p = put16(p, OFF_PPDU_END);
	p = put16(p, OFF_MPDU_START);
	p = put16(p, OFF_MPDU_END);
	p = put16(p, OFF_MSDU_START);
	p = put16(p, OFF_MSDU_END);
	p = put16(p, OFF_ATTENTION);
	p = put16(p, OFF_FRAG_INFO);
	htt_publish();
	int b = htt_send(r, sizeof(r));
	uint8_t g[4] = { H2T_AGGR_CFG, 64, 3, 0 };
	int c = htt_send(g, sizeof(g));
	LOG("htt (%s): frag bank %s, rx ring cfg %s (%u buffers), aggr cfg %s", why, a ? "FAILED" : "ok",
	    b ? "FAILED" : "ok", HTT_RING_SIZE - 1, c ? "FAILED" : "ok");
	scan_start();
}

static void htt_start(void)
{
	uint32_t ring = (HTT_RING_SIZE * 8 + 64 + 0xfff) & ~0xfffu;
	uint32_t bank = (HTT_MAX_PENDING_TX * HTT_EXT_DESC_SIZE + 0xfff) & ~0xfffu;
	uint64_t pa;

	if (htt_state != 0)
		return;
	if (!(pa = pool_alloc(ring + bank + (uint64_t)HTT_RING_SIZE * HTT_BUF_SIZE))) {
		LOG("htt: no memory, scanning without it");
		scan_start();
		return;
	}
	htt_ring_pa = pa;
	htt_idx_pa = pa + HTT_RING_SIZE * 8;
	htt_bank_pa = pa + ring;
	htt_buf_pa = pa + ring + bank;
	htt_state = 1;
	htt_req_ms = link_ms();
	uint8_t m[4] = { H2T_VERSION_REQ, 0, 0, 0 };
	LOG("htt: VERSION_REQ %s", htt_send(m, sizeof(m)) ? "FAILED" : "sent");
}

static void sta_rx_native(const uint8_t *f, uint32_t len);
static void htt_tx_compl(const uint8_t *p, uint32_t len);

static void htt_rx(const uint8_t *p, uint32_t len)
{
	static uint8_t frame[HTT_BUF_SIZE];
	uint8_t type = len ? p[0] : 0xff;
	htt_msgs++;
	if (type == T2H_TX_COMPL_IND && len >= 4) {
		htt_tx_compl(p, len);
		return;
	}
	if (type == T2H_VERSION_CONF && len >= 3) {
		LOG("*** HTT VERSION_CONF %u.%u ***", p[2], p[1]);
		if (htt_state == 1)
			htt_configure("version conf");
		return;
	}
	if (type == T2H_RX_IN_ORD_PADDR_IND && len >= 8) {
		uint16_t n;
		memcpy(&n, p + 6, 2);
		const int offload = p[1] & 0x20;		/* of another shape, not for us: only the buffers go back */
		const uint8_t *d = p + 8;
		for (uint32_t i = 0; i < n && 8 + (i + 1) * 12 <= len; i++, d += 12) {
			uint64_t pa;
			memcpy(&pa, d, 8);
			if (pa < htt_buf_pa || pa >= htt_buf_pa + (uint64_t)HTT_RING_SIZE * HTT_BUF_SIZE ||
			    (pa - htt_buf_pa) % HTT_BUF_SIZE)
				continue;
			htt_msdus++;
			uint16_t mlen;
			memcpy(&mlen, d + 8, 2);
			if (!offload && mlen && mlen <= HTT_BUF_SIZE - 4 * OFF_MSDU_PAYLOAD) {
				mem_rd(pa + 4 * OFF_MSDU_PAYLOAD, frame, mlen);
				sta_rx_native(frame, mlen);
			}
			htt_post(pa);				/* recycle the same buffer */
		}
		htt_publish();
	}
}

/* ---------------------------------------------------------------- station: association, WPA2-PSK, data */

/*
 * Port of ios-topaz 0129/0130 (topaz-woa assoc.c and the TX half of htt.c, plus the 4-way
 * handshake): VDEV_START on the AP's channel, PEER_CREATE, open-system AUTH and ASSOC REQ as WMI
 * management frames, PEER_ASSOC + VDEV_UP, then EAPOL over the data path, keys by
 * VDEV_INSTALL_KEY. Frames to and from the IP side (ipnet.c) are Ethernet; the radio's are native
 * wifi (802.11 header without QoS, then LLC/SNAP). Crypto from CommonCrypto.
 */
#define CMD_VDEV_START		0x5003
#define CMD_VDEV_UP		0x5005
#define CMD_VDEV_STOP		0x5006
#define CMD_VDEV_DOWN		0x5007
#define CMD_VDEV_INSTALL_KEY	0x5009
#define CMD_PEER_CREATE		0x6001
#define CMD_PEER_DELETE		0x6002
#define CMD_PEER_SET_PARAM	0x6004
#define CMD_PEER_ASSOC		0x6005
#define CMD_MGMT_TX_SEND	0x7008
#define CMD_STA_PS_MODE		0x9001
#define CMD_STA_PS_PARAM	0x9002
#define EV_VDEV_START_RESP	0x5001
#define EV_PEER_STA_KICKOUT	0x6001
#define EV_ROAM			0xb001	/* {vdev, reason, rssi}; reason 2 = beacon miss */
#define TAG_VDEV_START		0x58
#define TAG_VDEV_UP		0x5c
#define TAG_VDEV_STOP		0x5d
#define TAG_VDEV_DOWN		0x5e
#define TAG_VDEV_INSTALL_KEY	0x60
#define TAG_PEER_CREATE		0x61
#define TAG_PEER_DELETE		0x62
#define TAG_PEER_SET_PARAM	0x64
#define TAG_PEER_ASSOC		0x65
#define TAG_VHT_RATE_SET	0x66
#define TAG_STA_PS_MODE		0x6c
#define TAG_STA_PS_PARAM	0x6d
#define TAG_MGMT_TX		0x1a6
#define PEER_FLAG_AUTH		0x1
#define PEER_FLAG_NEED_PTK_4WAY	0x4
#define PEER_PARAM_AUTHORIZE	3
#define WMI_CIPHER_TKIP		2
#define WMI_CIPHER_CCMP		4
#define FC_ASSOC_REQ		0x00
#define FC_ASSOC_RESP		0x10
#define FC_DISASSOC		0xa0
#define FC_AUTH			0xb0
#define FC_DEAUTH		0xc0
/* HTT data TX (ath10k_htt_tx_64, native wifi) */
#define TX_SLOTS		256
#define TX_SLOT_SIZE		2048
#define H2T_TX_FRM		1
#define TXF0_MAC_HDR		0x01
#define TXF0_NO_ENCRYPT		0x04
#define TXF0_NATIVE		(1u << 5)
#define TXF1_POSTPONED		(1u << 11)
#define PREFETCH_LEN		50

enum sta_state { S_IDLE, S_START, S_AUTH, S_ASSOC, S_4WAY, S_UP };
static enum sta_state s_state;
static int s_join_asked, s_result = -1;
/* auto-rejoin after the AP drops the link (wifid only scans then): the same network, quietly; WLAND_NO_REJOIN=1 turns it off */
static int s_rejoin, s_rejoin_tries, s_quiet_down, s_pmk_ok;
static uint64_t s_rejoin_next, s_rejoin_until, s_quiet_until;
static uint8_t s_ssid[32], s_ssid_len, s_bssid[6], s_pmk[32];
static uint8_t s_body[768];				/* the AP's beacon elements */
static uint32_t s_body_len, s_freq, s_aid, s_tries, s_desc, s_msg1s;
static uint64_t s_deadline;
static int s_rsn, s_start_resp, s_ptk_set;
static int32_t s_start_status;
static uint8_t s_assoc_req[512];
static uint32_t s_assoc_req_len;
static uint8_t s_rsn_ie[22];
static struct ht_bss s_ap;				/* what the AP says of 802.11n and ac, and what we make of it */
static struct ht_link s_link;
static uint32_t s_uni_rx, s_uni_tx;			/* frames to us and from us since the join */
static int s_flow_ok;					/* they pass both ways */
static uint64_t s_flow_from;				/* link_ms() the wait for an answer began */
static uint32_t s_ask[2];				/* after a broadcast DHCP answer: the router's and the server's address, as in the frames */
static int s_dhcp_seen;					/* bit 0: an offer to us came by broadcast, bit 1: the lease */
/* how much each AP has had: a step less after each failure, until wland starts again */
static struct { uint8_t bssid[6]; int8_t most; uint64_t at; } s_steps[16];
static int s_try = -1;		/* the simpler way this join tries now; remembered only if it works */
static unsigned s_nsteps;

static int ht_most(void)
{
	if (access("/var/local/wifi-legacy", F_OK) == 0)
		return HT_LEGACY;			/* 802.11a and g only, as before 2026-12-28 */
	if (s_try >= 0)
		return s_try;
	for (unsigned i = 0; i < s_nsteps && i < 16; i++)
		if (!memcmp(s_steps[i].bssid, s_bssid, 6) && link_ms() - s_steps[i].at < 3600000)
			return s_steps[i].most;
	return HT_80;
}

/* it was not 802.11n or ac: tried again at the next join */
static void ht_forget(void)
{
	for (unsigned i = 0; i < s_nsteps && i < 16; i++)
		if (!memcmp(s_steps[i].bssid, s_bssid, 6)) {
			s_steps[i] = s_steps[MIN(s_nsteps, 16u) - 1];
			s_nsteps = MIN(s_nsteps, 16u) - 1;
			return;
		}
}

static void ht_step(int most)
{
	unsigned i = 0;
	while (i < s_nsteps && i < 16 && memcmp(s_steps[i].bssid, s_bssid, 6))
		i++;
	if (i == s_nsteps || i == 16)
		i = s_nsteps++ % 16;
	memcpy(s_steps[i].bssid, s_bssid, 6);
	s_steps[i].most = (int8_t)most;
	s_steps[i].at = link_ms();
	LOG("802.11n/ac: not like that with this AP: next time %s", most == HT_40 ? "40 MHz" : most == HT_20 ? "20 MHz" : "802.11a/g");
}

/* for the kernel (Settings): 0 a/g, 1 n, 2 ac; MHz */
void radio_phy(uint8_t *phy, uint8_t *mhz)
{
	*phy = s_link.mode == HT_LEGACY ? 0 : s_link.vht ? 2 : 1;
	*mhz = s_link.mode == HT_80 ? 80 : s_link.mode == HT_40 ? 40 : 20;
}
static uint8_t s_ptk[48], s_anonce[32], s_snonce[32], s_group_cipher;
static uint64_t s_replay, s_mgmt_pa, tx_pool_pa;
static uint8_t tx_busy[TX_SLOTS];
static uint32_t tx_inflight, tx_next;
static uint64_t tx_moved;		/* link_ms() of the last completion, or of the first frame after none was out */
static uint32_t tx_sent, tx_done, tx_fail, rx_up;

void (*radio_rx_hook)(const uint8_t *frame, uint32_t len);
void (*radio_link_hook)(int up);

static uint8_t *put_mac(uint8_t *p, const uint8_t *mac) { memset(p, 0, 8); memcpy(p, mac, 6); return p + 8; }

static uint8_t *w_channel(uint8_t *p, uint32_t freq, uint32_t center, uint32_t phymode)
{
	uint8_t *c = put_tlv(p, TAG_CHANNEL, 24);
	c = put32(c, freq);
	c = put32(c, center);
	c = put32(c, 0);
	c = put32(c, phymode);
	c = put32(c, (40u << 8) | (40u << 16));
	return put32(c, 40u << 8);
}

static const uint8_t *find_ie(const uint8_t *ies, uint32_t len, uint8_t id)
{
	for (uint32_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2 + ies[o + 1])
		if (ies[o] == id)
			return ies + o;
	return NULL;
}

/* ---- crypto: PBKDF2/HMAC-SHA1/PRF/AES key unwrap */

static void hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *d, size_t dlen, uint8_t out[20])
{
	CCHmac(kCCHmacAlgSHA1, key, klen, d, dlen, out);
}

/* IEEE 802.11 PRF-SHA1 */
static void prf(const uint8_t *key, size_t klen, const char *label, const uint8_t *data, size_t dlen, uint8_t *out,
		size_t olen)
{
	uint8_t buf[128], h[20];
	size_t ll = strlen(label);
	for (uint8_t i = 0; olen > 0; i++) {
		memcpy(buf, label, ll);
		buf[ll] = 0;
		memcpy(buf + ll + 1, data, dlen);
		buf[ll + 1 + dlen] = i;
		hmac_sha1(key, klen, buf, ll + 2 + dlen, h);
		size_t take = MIN(olen, (size_t)20);
		memcpy(out, h, take);
		out += take;
		olen -= take;
	}
}

static void pbkdf2_pmk(const char *pass, size_t plen, const uint8_t *ssid, size_t slen, uint8_t pmk[32])
{
	CCKeyDerivationPBKDF(kCCPBKDF2, pass, plen, ssid, slen, kCCPRFHmacAlgSHA1, 4096, pmk, 32);
}

static int aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t len, uint8_t *out)
{
	size_t olen = len - 8;
	return CCSymmetricKeyUnwrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, 16, in, len, out, &olen) == 0;
}

static int crypto_selftest(void)
{
	static const uint8_t kek[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	static const uint8_t ct[24] = { 0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8,
					0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5 };
	static const uint8_t pt[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
					0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	static const uint8_t pmk_ref[4] = { 0xf4, 0x2c, 0x6f, 0xc5 };	/* "password"/"IEEE" (802.11 annex) */
	uint8_t out[16], pmk[32];
	int a = aes_unwrap(kek, ct, 24, out) && !memcmp(out, pt, 16);
	pbkdf2_pmk("password", 8, (const uint8_t *)"IEEE", 4, pmk);
	int b = !memcmp(pmk, pmk_ref, 4);
	LOG("wpa: crypto self-test: key unwrap %s, pbkdf2 %s", a ? "ok" : "FAILED", b ? "ok" : "FAILED");
	return a && b;
}

/* ---- HTT data TX */

/* room for another frame; the kernel keeps the rest meanwhile (bridge.c) */
int radio_tx_room(void)
{
	if (tx_inflight >= TX_SLOTS && link_ms() - tx_moved > 5000) {
		LOG("htt tx: %u frames never completed: their places are free again", tx_inflight);
		memset(tx_busy, 0, sizeof(tx_busy));
		tx_inflight = 0;
	}
	return tx_inflight < TX_SLOTS && ((ce[4].src_wr - rd32(rri_pa + 16)) & (ce[4].src_n - 1)) < TX_SLOTS_MAX - 8;
}

/* TID: 0-7 (with QoS: these go out together, as A-MPDUs) or TID_NONQOS */
#define TID_NONQOS		16u
static int htt_tx_frame(const uint8_t *f, uint32_t len, int clear, uint32_t tid)
{
	uint8_t m[20 + 52] = { 0 }, ext[HTT_EXT_DESC_SIZE] = { 0 }, *p = m;
	uint32_t id, pf = (MIN(len, (uint32_t)PREFETCH_LEN) + 3) & ~3u;
	if (!tx_pool_pa)
		tx_pool_pa = pool_alloc(TX_SLOTS * TX_SLOT_SIZE);
	if (!tx_pool_pa || !htt_bank_pa || htt_state != 2 || len > TX_SLOT_SIZE)
		return -1;
	if (tx_inflight >= TX_SLOTS)
		return -1;
	for (id = tx_next; tx_busy[id]; id = (id + 1) % TX_SLOTS)
		;
	uint64_t pa = tx_pool_pa + (uint64_t)id * TX_SLOT_SIZE;
	mem_wr(pa, f, len);
	uint32_t lo = (uint32_t)pa;			/* frags[0] at +24: paddr_lo, paddr_hi16, len16 */
	uint16_t hi = (uint16_t)(pa >> 32), l16 = (uint16_t)len;
	memcpy(ext + 24, &lo, 4);
	memcpy(ext + 28, &hi, 2);
	memcpy(ext + 30, &l16, 2);
	mem_wr(htt_bank_pa + (uint64_t)id * HTT_EXT_DESC_SIZE, ext, sizeof(ext));
	*p++ = H2T_TX_FRM;
	*p++ = (uint8_t)(TXF0_MAC_HDR | TXF0_NATIVE | (clear ? TXF0_NO_ENCRYPT : 0));
	p = put16(p, (uint16_t)(tid << 6 | TXF1_POSTPONED));	/* vdev 0 */
	p = put16(p, (uint16_t)len);
	p = put16(p, (uint16_t)id);
	p = put64(p, htt_bank_pa + (uint64_t)id * HTT_EXT_DESC_SIZE);
	p = put32(p, 0xffff);				/* peer id: invalid */
	memcpy(p, f, MIN(len, pf));
	if (htt_send(m, 20 + pf))
		return -1;
	tx_busy[id] = 1;
	if (tx_inflight++ == 0)
		tx_moved = link_ms();
	tx_next = (id + 1) % TX_SLOTS;
	tx_sent++;
	return 0;
}

static void htt_tx_compl(const uint8_t *p, uint32_t len)
{
	uint32_t n = p[2], st = p[1] & 7;
	for (uint32_t i = 0; i < n && 4 + 2 * (i + 1) <= len; i++) {
		uint16_t id;
		memcpy(&id, p + 4 + 2 * i, 2);
		if (id < TX_SLOTS && tx_busy[id]) {
			tx_busy[id] = 0;
			tx_inflight--;
		}
	}
	tx_moved = link_ms();
	tx_done += n;
	if (st != 0 && (tx_fail += n) <= 8)
		LOG("htt tx: %u frame(s) status %u", n, st);
}

/* ---- WMI commands for the join (layouts: ath10k wmi-tlv) */

static int w_vdev_start(uint32_t freq, uint32_t bcn, uint32_t dtim)
{
	uint8_t m[4 + 72 + 4 + 24 + 4] = { 0 }, *p;
	p = put_tlv(m, TAG_VDEV_START, 72);
	p = put32(p, 0);
	p = put32(p, 0);
	p = put32(p, bcn);
	p = put32(p, dtim);
	p = put32(p, 0);
	/* guacamole: the AP's SSID, as qcacld's wma_vdev_start fills it for a station too (ath10k: AP only) */
	put32(p, s_ssid_len);
	memcpy(p + 4, s_ssid, s_ssid_len);
	p += 36 + 16;					/* ssid, tx rate/power, noa, hw ack */
	p = w_channel(p, freq, s_link.center, s_link.phymode);
	p = put_tlv(p, TAG_ARRAY_STRUCT, 0);
	LOG("join: vdev start; firmware log so far: %u records", fwlog_records);
	fwlog_until = link_ms() + 10000;	/* the firmware flushes its log buffer when full */
	return wmi_send(CMD_VDEV_START, m, (uint32_t)(p - m));
}

static int w_vdev_simple(uint32_t cmd, uint16_t tag)
{
	uint8_t m[8], *p = put_tlv(m, tag, 4);
	put32(p, 0);
	return wmi_send(cmd, m, sizeof(m));
}

static int w_peer(uint32_t cmd, uint16_t tag, int create)
{
	uint8_t m[4 + 16] = { 0 }, *p = put_tlv(m, tag, create ? 16 : 12);
	p = put32(p, 0);
	p = put_mac(p, s_bssid);
	if (create)
		put32(p, 0);
	return wmi_send(cmd, m, create ? 20 : 16);
}

static int w_peer_param(uint32_t param, uint32_t value)
{
	uint8_t m[4 + 20], *p = put_tlv(m, TAG_PEER_SET_PARAM, 20);
	p = put32(p, 0);
	p = put_mac(p, s_bssid);
	p = put32(p, param);
	put32(p, value);
	return wmi_send(CMD_PEER_SET_PARAM, m, sizeof(m));
}

static int s_ps;				/* 1: the radio sleeps between the AP's beacons */

static int w_ps(int on)
{
	uint8_t m[12], *p = put_tlv(m, TAG_STA_PS_MODE, 8);
	p = put32(p, 0);
	put32(p, on ? 1 : 0);
	s_ps = on;
	return wmi_send(CMD_STA_PS_MODE, m, sizeof(m));
}

static int w_ps_param(uint32_t id, uint32_t value)
{
	uint8_t m[16], *p = put_tlv(m, TAG_STA_PS_PARAM, 12);
	p = put32(p, 0);
	p = put32(p, id);
	put32(p, value);
	return wmi_send(CMD_STA_PS_PARAM, m, sizeof(m));
}

/*
 * 2026-12-27: power save while the display is off (until then the receiver was on all the time). Values as ath10k (mac.c): wake up
 * for what the AP holds for us and for every frame of ours, back to sleep after 200 ms without any. The AP keeps our frames
 * meanwhile, so what comes in waits for a beacon (0.1-0.3 s). /var/local/wifi-awake: never (sleep-test.sh compares with it).
 */
static void ps_poll(uint64_t now)
{
	static uint64_t looked, off_since;
	static unsigned said;
	if (now - looked < 300)
		return;
	looked = now;
	if (!pm_display_off())
		off_since = 0;
	else if (!off_since)
		off_since = now;
	const int want = off_since && now - off_since > 3000 && access("/var/local/wifi-awake", F_OK) != 0;
	if (want == s_ps)
		return;
	int e = 0;
	if (want) {
		e |= w_ps_param(0, 0);			/* rx wake policy: wake */
		e |= w_ps_param(1, 1);			/* tx wake threshold: always */
		e |= w_ps_param(2, 0);			/* ps-polls: no limit */
		e |= w_ps_param(3, 200);		/* inactivity, ms */
	}
	e |= w_ps(want);
	if (said++ < 40 || e)
		LOG("power save %s%s", want ? "on" : "off", e ? " FAILED" : "");
}

static int w_mgmt_tx(const uint8_t *f, uint32_t len)
{
	uint8_t m[4 + 28 + 4 + 64] = { 0 }, *p;
	uint32_t buf = (MIN(len, 64u) + 3) & ~3u;
	static uint8_t copy[0x1000];
	if (!s_mgmt_pa)
		s_mgmt_pa = pool_alloc(0x1000);
	if (!s_mgmt_pa || len > sizeof(copy) - 8)
		return -1;
	memset(copy, 0, ((len + 3) & ~3u) + 4);
	memcpy(copy, f, len);
	mem_wr(s_mgmt_pa, copy, len + 4);
	p = put_tlv(m, TAG_MGMT_TX, 28);
	p = put32(p, 0);
	p = put32(p, ++s_desc);
	p = put32(p, 0);
	p = put64(p, s_mgmt_pa);
	p = put32(p, len);
	p = put32(p, buf);
	p = put_tlv(p, TAG_ARRAY_BYTE, buf);
	memcpy(p, copy, buf);
	return wmi_send(CMD_MGMT_TX_SEND, m, 4 + 28 + 4 + buf);
}

static uint32_t w_ap_rates(uint8_t *out)
{
	static const uint8_t ids[2] = { 1, 50 };
	uint32_t n = 0;
	for (int k = 0; k < 2; k++) {
		const uint8_t *ie = find_ie(s_body, s_body_len, ids[k]);
		for (uint32_t i = 0; ie && i < ie[1] && n < 16; i++)
			if ((ie[2 + i] & 0x7f) <= 108)		/* 54 Mbit/s; above it are marks ("only with 802.11n": 127), no rates */
				out[n++] = ie[2 + i];
	}
	return n;
}

static int w_peer_assoc(uint32_t caps)
{
	uint8_t m[4 + 76 + 4 + 16 + 4 + 16 + 4 + 16] = { 0 }, *p, *r, rates[16];
	uint32_t n = w_ap_rates(rates), rl = (MIN(n, 16u) + 3) & ~3u;
	struct ht_peer h;
	ht_peer(&s_ap, &s_link, &h);
	p = put_tlv(m, TAG_PEER_ASSOC, 76);
	p = put_mac(p, s_bssid);
	p = put32(p, 0);
	p = put32(p, 1);				/* new assoc */
	p = put32(p, s_aid);
	p = put32(p, PEER_FLAG_AUTH | (s_rsn ? PEER_FLAG_NEED_PTK_4WAY : 0) | h.flags);
	p = put32(p, caps);
	p = put32(p, 1);				/* listen interval */
	p = put32(p, h.ht_caps);
	p = put32(p, h.max_mpdu);
	p = put32(p, h.density);
	p = put32(p, h.rate_caps);
	p = put32(p, h.nss);
	p = put32(p, h.vht_caps);
	p = put32(p, h.phymode);
	p += 8;
	p = put32(p, MIN(n, 16u));
	p = put32(p, h.nht);
	r = put_tlv(p, TAG_ARRAY_BYTE, rl);
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint8_t v = rates[i] & 0x7f;
		r[i] = (v == 2 || v == 4 || v == 11 || v == 22) ? (uint8_t)(v | 0x80) : v;
	}
	p = r + rl;
	const uint32_t hl = (h.nht + 3) & ~3u;
	p = put_tlv(p, TAG_ARRAY_BYTE, hl);
	memcpy(p, h.ht, h.nht);
	p = put_tlv(p + hl, TAG_VHT_RATE_SET, 16);
	for (int i = 0; i < 4; i++)
		p = put32(p, h.vht[i]);
	LOG("join: 802.11%s, %d MHz, %u stream%s, %u Mbit/s at most", s_link.vht ? "ac" : s_link.mode ? "n" : s_freq < 4000 ? "g" : "a",
	    s_link.mode == HT_80 ? 80 : s_link.mode == HT_40 ? 40 : 20, h.nss, h.nss > 1 ? "s" : "", ht_mbit(&s_link, &h));
	return wmi_send(CMD_PEER_ASSOC, m, (uint32_t)(p - m));
}

/* the access categories as the AP has them (ath10k_wmi_tlv_op_gen_vdev_wmm_conf: best effort, background, video, voice) */
#define CMD_VDEV_SET_WMM	0x500d
#define TAG_VDEV_SET_WMM	0xc7
static int w_wmm(void)
{
	uint8_t m[4 + 4 + 4 * 28] = { 0 }, *p = put_tlv(m, TAG_VDEV_SET_WMM, 4 + 4 * 28);
	p = put32(p, 0);
	for (int i = 0; i < 4; i++) {
		static const uint8_t usual[4][4] = { { 3, 0xa4, 0, 0 }, { 7, 0xa4, 0, 0 }, { 2, 0x43, 94, 0 }, { 2, 0x32, 47, 0 } };
		const uint8_t *a = s_ap.ac[i][0] || s_ap.ac[i][1] ? s_ap.ac[i] : usual[i];
		p = put32(p, 0);
		p = put32(p, (1u << (a[1] & 15)) - 1);
		p = put32(p, (1u << (a[1] >> 4)) - 1);
		p = put32(p, a[0] & 15);
		p = put32(p, 32u * (uint32_t)(a[2] | a[3] << 8));
		p = put32(p, a[0] >> 4 & 1);
		p = put32(p, 0);
	}
	return wmi_send(CMD_VDEV_SET_WMM, m, sizeof(m));
}

static int w_install_key(int group, uint32_t idx, uint32_t cipher, const uint8_t *key, uint32_t klen)
{
	uint8_t m[4 + 92 + 4 + 32] = { 0 }, *p;
	uint32_t kl = (klen + 3) & ~3u;
	p = put_tlv(m, TAG_VDEV_INSTALL_KEY, 92);
	p = put32(p, 0);
	p = put_mac(p, s_bssid);
	p = put32(p, idx);
	p = put32(p, group ? 1 : 0);
	p = put32(p, cipher);
	p += 3 * 8 + 16 + 16;
	p = put32(p, klen);
	p = put32(p, cipher == WMI_CIPHER_TKIP ? 8 : 0);
	p = put32(p, cipher == WMI_CIPHER_TKIP ? 8 : 0);
	p = put_tlv(p, TAG_ARRAY_BYTE, kl);
	memcpy(p, key, klen);
	return wmi_send(CMD_VDEV_INSTALL_KEY, m, 4 + 92 + 4 + kl);
}

/* ---- 802.11 management frames */

static uint8_t *w_mgmt_hdr(uint8_t *f, uint8_t fc)
{
	memset(f, 0, 24);
	f[0] = fc;
	memcpy(f + 4, s_bssid, 6);
	memcpy(f + 10, radio_mac, 6);
	memcpy(f + 16, s_bssid, 6);
	return f + 24;
}

static int w_send_auth(void)
{
	uint8_t f[30], *b = w_mgmt_hdr(f, FC_AUTH);
	memset(b, 0, 6);
	b[2] = 1;					/* open system, transaction 1 */
	return w_mgmt_tx(f, sizeof(f));
}

static void w_build_assoc_req(void)
{
	uint8_t *f = s_assoc_req, *p = w_mgmt_hdr(f, FC_ASSOC_REQ), rates[16];
	uint32_t n = w_ap_rates(rates), cap = 0x0001 | 0x0020 | 0x0400;	/* ESS, short preamble, short slot */
	if (s_rsn)
		cap |= 0x0010;
	*p++ = (uint8_t)cap;
	*p++ = (uint8_t)(cap >> 8);
	*p++ = 10;					/* listen interval */
	*p++ = 0;
	*p++ = 0;
	*p++ = s_ssid_len;
	memcpy(p, s_ssid, s_ssid_len);
	p += s_ssid_len;
	*p++ = 1;
	*p++ = (uint8_t)MIN(n, 8u);
	for (uint32_t k = 0; k < n && k < 8; k++)
		*p++ = rates[k];
	if (n > 8) {
		*p++ = 50;
		*p++ = (uint8_t)(n - 8);
		for (uint32_t k = 8; k < n; k++)
			*p++ = rates[k];
	}
	if (s_rsn) {
		memcpy(p, s_rsn_ie, sizeof(s_rsn_ie));
		p += sizeof(s_rsn_ie);
	}
	p += ht_elements(&s_link, p);
	s_assoc_req_len = (uint32_t)(p - f);
}

/* ---- Ethernet <-> native wifi */

/* an Ethernet frame (dst, src, type, payload) to the AP as a to-DS data frame */
static int w_tx_ether(const uint8_t *e, uint32_t len, int clear)
{
	static uint8_t f[TX_SLOT_SIZE];
	static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	if (len < 14 || len - 14 + 32 > sizeof(f))
		return -1;
	memset(f, 0, 24);
	f[0] = 0x08;					/* data */
	f[1] = (uint8_t)(0x01 | (s_ptk_set && !clear ? 0x40 : 0));	/* to DS (+ protected once keyed) */
	memcpy(f + 4, s_bssid, 6);			/* addr1: the AP */
	memcpy(f + 10, radio_mac, 6);			/* addr2: us */
	memcpy(f + 16, e, 6);				/* addr3: the destination */
	memcpy(f + 24, snap, 6);
	memcpy(f + 30, e + 12, 2);			/* ethertype */
	memcpy(f + 32, e + 14, len - 14);
	const int eapol = e[12] == 0x88 && e[13] == 0x8e;
	return htt_tx_frame(f, len - 14 + 32, clear, s_link.mode != HT_LEGACY && !eapol ? 0 : TID_NONQOS);
}

/* 2026-11-30 (hotdogg: link up, frames both ways, but iOS has no connectivity a minute in): what the frames are,
 * per 30 s stats line, each way: ARP (requests/replies), IPv4 TCP (SYN, SYN-ACK, RST, other), UDP (DNS, other),
 * ICMP, IPv6, other; unicast to/from the station vs broadcast/multicast. Tells an upstream silence (SYNs out, nothing
 * back) from frames that arrive and go nowhere. WLAND_NO_TRAFFIC=1 turns the line off. */
struct traffic { uint32_t arpq, arpr, syn, synack, rst, tcp, dns, udp, icmp, v6, other, mcast, eapol; };
static struct traffic tr_tx, tr_rx;
static void traffic_count(struct traffic *t, const uint8_t *e, uint32_t len)
{
	if (len < 14)
		return;
	if (e[0] & 1)
		t->mcast++;
	uint16_t et = (uint16_t)(e[12] << 8 | e[13]);
	if (et == 0x0806) {
		if (len >= 22 && e[21] == 2)
			t->arpr++;
		else
			t->arpq++;
	} else if (et == 0x86dd) {
		t->v6++;
	} else if (et == 0x888e) {
		t->eapol++;
	} else if (et == 0x0800 && len >= 34) {
		uint32_t ihl = (e[14] & 0xf) * 4, l4 = 14 + ihl;
		uint8_t pr = e[14 + 9];
		if (pr == 6 && len >= l4 + 14) {
			uint8_t fl = e[l4 + 13];
			if ((fl & 0x12) == 0x12)
				t->synack++;
			else if (fl & 0x02)
				t->syn++;
			else if (fl & 0x04)
				t->rst++;
			else
				t->tcp++;
		} else if (pr == 17 && len >= l4 + 4) {
			unsigned sp = e[l4] << 8 | e[l4 + 1], dp = e[l4 + 2] << 8 | e[l4 + 3];
			if (sp == 53 || dp == 53)
				t->dns++;
			else
				t->udp++;
		} else if (pr == 1) {
			t->icmp++;
		} else {
			t->other++;
		}
	} else {
		t->other++;
	}
}
static void traffic_line(const char *dir, struct traffic *t)
{
	LOG("traffic %s: arp req %u rep %u | tcp syn %u synack %u rst %u data %u | dns %u udp %u icmp %u | v6 %u other %u eapol %u | bcast/mcast %u",
	    dir, t->arpq, t->arpr, t->syn, t->synack, t->rst, t->tcp, t->dns, t->udp, t->icmp, t->v6, t->other, t->eapol,
	    t->mcast);
	memset(t, 0, sizeof(*t));
}

/*
 * 2026-12-28: is anything answered on this link? (sta_poll: if not, it is tried without 802.11n/ac.) A frame to our own address says yes. Broadcasts of
 * others say nothing: an AP sends them at the old rates, they arrive on a link that is otherwise broken. But some DHCP servers answer by broadcast only,
 * and that took a good link down after 8 s. Such an answer to our own request (our address in it) shows that what we send arrives; what is
 * sent to us at the new rates is still to be shown. So the wait starts over, once for the offer and once for the lease, and from the lease on only
 * frames count that somebody has to answer to us alone: those to one station, and ARP requests for the router or the DHCP server.
 */
static void flow_dhcp(const uint8_t *e, uint32_t len)
{
	if (len < 14 + 20 + 8 + 240 || !(e[0] & 1) || e[12] != 0x08 || e[13] != 0x00 || e[14 + 9] != 17)
		return;
	const uint32_t u = 14 + (e[14] & 0xf) * 4;
	if (len < u + 8 + 240 || e[u] != 0 || e[u + 1] != 67 || e[u + 2] != 0 || e[u + 3] != 68)
		return;
	const uint8_t *b = e + u + 8;
	const uint32_t n = len - u - 8;
	if (b[0] != 2 || memcmp(b + 28, radio_mac, 6) || memcmp(b + 236, "\x63\x82\x53\x63", 4))
		return;
	uint32_t ask[2] = { 0, 0 };
	int type = 0;
	for (uint32_t i = 240; i < n && b[i] != 255;) {
		if (b[i] == 0) {
			i++;
			continue;
		}
		if (i + 2 > n || i + 2 + b[i + 1] > n)
			break;
		if (b[i] == 53 && b[i + 1] >= 1)
			type = b[i + 2];
		if ((b[i] == 3 || b[i] == 54) && b[i + 1] >= 4)
			memcpy(&ask[b[i] == 54], b + i + 2, 4);
		i += 2 + b[i + 1];
	}
	const int bit = type == 2 ? 1 : type == 5 ? 2 : 0;
	if (!bit || (s_dhcp_seen & bit))
		return;
	s_dhcp_seen |= bit;
	if (bit == 2)
		memcpy(s_ask, ask, sizeof(s_ask));
	s_uni_tx = 0;
	s_flow_from = link_ms();
}

/* a frame of ours that somebody should answer */
static int flow_asks(const uint8_t *e, uint32_t len)
{
	if (!(s_dhcp_seen & 2))
		return 1;
	if (!(e[0] & 1))
		return 1;
	uint32_t to;
	if (len < 42 || e[12] != 0x08 || e[13] != 0x06 || e[21] != 1)
		return 0;
	memcpy(&to, e + 38, 4);
	return to != 0 && (to == s_ask[0] || to == s_ask[1]);
}

/* 2026-11-29 (hotdogg DHCP): one line per DHCP frame each way: message type (option 53), xid, ports, result */
static void dhcp_trace(const char *dir, const uint8_t *e, uint32_t len, int rc)
{
	if (len < 14 + 20 + 8 + 240 || e[12] != 0x08 || e[13] != 0x00 || e[14 + 9] != 17)
		return;
	uint32_t ihl = (e[14] & 0xf) * 4, u = 14 + ihl;
	if (len < u + 8 + 240)
		return;
	unsigned sp = e[u] << 8 | e[u + 1], dp = e[u + 2] << 8 | e[u + 3];
	if (!((sp == 67 || sp == 68) && (dp == 67 || dp == 68)))
		return;
	const uint8_t *b = e + u + 8;
	uint32_t blen = len - u - 8, type = 0, lease = 0;
	for (uint32_t i = 240; i + 1 < blen && b[i] != 255;) {
		if (b[i] == 0) { i++; continue; }
		if (b[i] == 53 && i + 2 < blen)
			type = b[i + 2];
		if (b[i] == 51 && b[i + 1] == 4 && i + 5 < blen)	/* 2026-11-30: lease time, to match a drop to the renewal */
			lease = (uint32_t)b[i + 2] << 24 | b[i + 3] << 16 | b[i + 4] << 8 | b[i + 5];
		i += 2 + b[i + 1];
	}
	static const char *names[] = { "?", "DISCOVER", "OFFER", "REQUEST", "DECLINE", "ACK", "NAK", "RELEASE", "INFORM" };
	LOG("dhcp %s: %s xid %02x%02x%02x%02x %u->%u len %u bcast %u%s lease %u s", dir, type < 9 ? names[type] : "?", b[4], b[5],
	    b[6], b[7], sp, dp, len, (e[0] & e[1] & e[2] & e[3] & e[4] & e[5]) == 0xff, rc < 0 ? " (tx refused)" : "", lease);
}

int radio_tx_ether(const uint8_t *e, uint32_t len)
{
	int rc = s_state == S_UP ? w_tx_ether(e, len, 0) : -1;
	dhcp_trace("tx", e, len, rc);
	if (rc >= 0) {
		s_uni_tx += (uint32_t)flow_asks(e, len);
		traffic_count(&tr_tx, e, len);
	}
	return rc;
}

/* ---- the join, step by step from the poll loop */

static void w_link(int up)
{
	if (radio_link_hook)
		radio_link_hook(up);
}

static void w_teardown(void)
{
	if (s_state >= S_START) {
		if (s_state >= S_4WAY)
			w_vdev_simple(CMD_VDEV_DOWN, TAG_VDEV_DOWN);
		w_peer(CMD_PEER_DELETE, TAG_PEER_DELETE, 0);	/* created before VDEV_START */
		w_vdev_simple(CMD_VDEV_STOP, TAG_VDEV_STOP);
	}
	if (s_state == S_UP && !s_quiet_down)
		w_link(0);			/* (an auto-rejoin holds it back: rejoin_poll) */
	s_state = S_IDLE;
	s_ptk_set = 0;
}

/*
 * 2026-11-29: /var/local/wifi-events.log, one line per join, failed join and lost link, with the reason decoded, how
 * long the link was up and the signal at the join, so a disconnect can be explained after the fact (wland.out has the
 * detail). No network names or addresses go in it. Rotated to wifi-events.log.1 past 64 KB.
 */
#define WIFI_EVENTS "/var/local/wifi-events.log"
static uint32_t s_up_ms;		/* link_ms() at the last join */
static int s_join_rssi;			/* dBm of the AP when the join began */

static const char *ieee_reason(unsigned r)	/* IEEE 802.11 reason codes (Table 9-49), the common ones */
{
	switch (r) {
	case 1: return "unspecified";
	case 2: return "previous authentication no longer valid";
	case 3: return "station is leaving (deauth)";
	case 4: return "inactivity (AP timed us out)";
	case 5: return "AP can't handle all associated stations";
	case 6: return "class 2 frame from non-authenticated station";
	case 7: return "class 3 frame from non-associated station";
	case 8: return "station is leaving (disassoc)";
	case 9: return "station not authenticated for (re)association";
	case 10: return "power capability not acceptable";
	case 11: return "supported channels not acceptable";
	case 13: return "invalid element";
	case 14: return "MIC failure";
	case 15: return "4-way handshake timeout";
	case 16: return "group key handshake timeout";
	case 17: return "4-way handshake element differs";
	case 18: return "invalid group cipher";
	case 19: return "invalid pairwise cipher";
	case 20: return "invalid AKMP";
	case 23: return "802.1X authentication failed";
	case 24: return "cipher suite rejected (policy)";
	case 34: return "too many lost frames / poor channel";
	case 252: return "vendor-specific (often the AP's band steering or load balancing)";
	default: return "other";
	}
}

static void wifi_event(const char *what, int reason, const char *detail)
{
	struct stat st;
	if (stat(WIFI_EVENTS, &st) == 0 && st.st_size > 64 * 1024)
		rename(WIFI_EVENTS, WIFI_EVENTS ".1");
	FILE *f = fopen(WIFI_EVENTS, "a");
	if (!f)
		return;
	char when[32];
	time_t now = time(NULL);
	struct tm tm;
	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&now, &tm));
	fprintf(f, "%s  %-12s", when, what);
	if (reason >= 0)
		fprintf(f, "  reason %d (%s)", reason, ieee_reason((unsigned)reason));
	if (detail && *detail)
		fprintf(f, "  %s", detail);
	if (s_up_ms && strcmp(what, "joined") != 0)
		fprintf(f, "  up %u s", (unsigned)((link_ms() - s_up_ms) / 1000));
	fprintf(f, "  join rssi %d dBm  %s  802.11%s %d MHz\n", s_join_rssi, s_freq < 4000 ? "2.4 GHz" : "5 GHz",
		s_link.vht ? "ac" : s_link.mode ? "n" : s_freq < 4000 ? "g" : "a", s_link.mode == HT_80 ? 80 : s_link.mode == HT_40 ? 40 : 20);
	fclose(f);
}

static void w_join_end(int result)
{
	/* 802.11n or ac may be what the AP or the firmware does not like (not when nothing was heard): once more, simpler. A wrong passphrase
	 * looks the same as handshake messages that do not get through, so it too is only believed without 802.11n/ac */
	if (result && result != ENOENT && s_link.mode != HT_LEGACY && s_state != S_IDLE) {
		LOG("join: failed (%s) in state %u with 802.11%s", strerror(result), s_state, s_link.vht ? "ac" : "n");
		s_try = s_state == S_START ? s_link.mode - 1 : HT_LEGACY;
		w_teardown();
		s_link.mode = HT_LEGACY;
		s_join_asked = 1;
		return;
	}
	if (!result && s_try >= 0 && s_state != S_UP)
		ht_step(s_try);
	s_try = -1;
	if (result) {
		LOG("join: failed (%s) in state %u", strerror(result), s_state);
		if (result != ECONNREFUSED && result != EAUTH) {	/* those two are logged with the AP's reason */
			char d[64];
			snprintf(d, sizeof(d), "%s (state %u)", strerror(result), s_state);
			wifi_event("join failed", -1, d);
		}
		w_teardown();
	} else {
		s_state = S_UP;
		LOG("*** joined '%.*s' ***", (int)s_ssid_len, s_ssid);
		s_up_ms = link_ms();
		s_flow_from = link_ms();
		wifi_event(s_rejoin ? "auto-rejoined" : "joined", -1, NULL);
		if (s_rejoin)
			LOG("join: auto-rejoin worked (try %d)", s_rejoin_tries);
		s_rejoin = 0;
		s_quiet_down = 0;
		w_link(1);
	}
	s_result = result;
}


/* a joined link went away: down, and the result says so (ENOTCONN) so the caller can join again; rescan first */
static void w_link_lost(const char *why)
{
	LOG("join: link lost (%s)", why);
	if (strcmp(why, "deauth/disassoc") != 0 && strcmp(why, "beacon miss") != 0)	/* logged with their detail */
		wifi_event("link lost", -1, why);
	s_up_ms = 0;
	if (strcmp(why, "asked") != 0 && s_state == S_UP && s_pmk_ok && !getenv("WLAND_NO_REJOIN")) {
		uint64_t now = link_ms();
		s_rejoin = 1;
		s_rejoin_tries = 0;
		s_rejoin_next = now + 2000;
		s_rejoin_until = now + 60000;
		s_quiet_down = 1;		/* iOS keeps the link (and its address) for up to 15 s while it rejoins */
		s_quiet_until = now + 15000;
		LOG("join: auto-rejoin '%.*s' in 2 s", (int)s_ssid_len, s_ssid);
		wifi_event("auto-rejoin", -1, why);
	}
	w_teardown();
	s_result = ENOTCONN;
	next_scan_ms = link_ms() + 1000;
}

static void rejoin_poll(uint64_t now)
{
	if (s_quiet_down && (!s_rejoin || now > s_quiet_until) && s_state != S_UP) {
		s_quiet_down = 0;
		LOG("join: auto-rejoin not done in 15 s; link down for wifid");
		w_link(0);
	}
	if (!s_rejoin)
		return;
	if (now > s_rejoin_until) {
		s_rejoin = 0;
		LOG("join: auto-rejoin gave up after %d tries", s_rejoin_tries);
		wifi_event("auto-rejoin gave up", -1, NULL);
		return;
	}
	if (s_state != S_IDLE || s_join_asked || now < s_rejoin_next)
		return;
	s_rejoin_tries++;
	s_rejoin_next = now + 4000;
	LOG("join: auto-rejoin try %d", s_rejoin_tries);
	s_result = -1;
	s_join_asked = 1;
}

static int self_peer;			/* the peer with our own address exists (w_join_begin) */
static int s_scanned_for;		/* the join asked for has had a scan of its own */

void radio_set_address(const uint8_t *address)
{
	memcpy(want_mac, address ? address : wmi_mac, 6);
}

int radio_address_kept(void)
{
	return !memcmp(radio_mac, want_mac, 6);
}

/*
 * 2026-12-28: iOS's private Wi-Fi address. The firmware's station has its address from its making, so another address is another station: the old
 * link, our own peer and the vdev go, one after the other (the firmware takes them in order; the pauses are for its peer's unmapping, which ath10k
 * waits for before the vdev's end), and the vdev is made again. From sta_poll while no scan runs; 1 while it goes on (about 0.25 s).
 */
static int vdev_move(uint64_t now)
{
	static uint64_t next;
	if (!vdev_moving && !memcmp(radio_mac, want_mac, 6))
		return 0;
	if (vdev_moving && now < next)
		return 1;
	switch (vdev_moving++) {
	case 0:
		w_teardown();
		next = now + 60;
		return 1;
	case 1:
		if (self_peer) {
			uint8_t m[4 + 12] = { 0 }, *p = put_tlv(m, TAG_PEER_DELETE, 12);
			p = put32(p, 0);
			put_mac(p, radio_mac);
			if (wmi_send(CMD_PEER_DELETE, m, sizeof(m)))
				LOG("address: our peer's end FAILED");
			self_peer = 0;
		}
		next = now + 60;
		return 1;
	case 2:
		if (w_vdev_simple(CMD_VDEV_DELETE, TAG_VDEV_DELETE_CMD))
			LOG("address: the vdev's end FAILED");
		next = now + 100;
		return 1;
	default:
		break;
	}
	vdev_moving = 0;
	memcpy(radio_mac, want_mac, 6);
	int e = vdev_create();
	e |= w_set_param(CMD_VDEV_SET_PARAM, TAG_VDEV_SET_PARAM, 0x22, 2);
	LOG("address: the station has %s address now%s", memcmp(radio_mac, wmi_mac, 6) ? "a private" : "the phone's own", e ? ": FAILED" : "");
	return 0;
}

/* how good an AP is: its signal, and 5 GHz before 2.4 while it is strong enough for its fast rates (2026-12-28: beside a router with both, 2.4 GHz
 * was 5 dB stronger and taken: 144 Mbit/s instead of 866) */
static int ap_worth(const struct bss *b)
{
	return b->rssi + (b->freq > 4000 && b->rssi >= -70 ? 40 : 0);
}

static void w_join_begin(void)
{
	/* the AP: the best one (ap_worth) with that name heard in the last minute; else the one heard most recently.
	 * 2026-11-30 (watch2): by signal alone, an AP left behind kept its old -57 dBm and the rejoin tried it 15 times. */
	int best = -1;
	uint64_t now = link_ms();
	for (uint32_t i = 0; i < nbss; i++) {
		if (bss[i].raw_ssid_len != s_ssid_len || memcmp(bss[i].raw_ssid, s_ssid, s_ssid_len))
			continue;
		int fresh_i = now - bss[i].last_ms < 60000;
		int fresh_b = best >= 0 && now - bss[best].last_ms < 60000;
		if (best < 0 || (fresh_i && !fresh_b) ||
		    (fresh_i == fresh_b && (fresh_i ? ap_worth(&bss[i]) > ap_worth(&bss[best]) : bss[i].last_ms > bss[best].last_ms)))
			best = (int)i;
	}
	if (best < 0 && !s_scanned_for) {
		/* 2026-12-28: a network that has just been switched on (a CarPlay screen, a hotspot) is in no scan yet: one more, then the join */
		s_scanned_for = 1;
		LOG("join: not heard yet: scanning once more");
		if ((scanning = !scan_send_start())) {
			s_join_asked = 1;
			return;
		}
	}
	if (best < 0) {
		LOG("join: '%.*s' not heard", (int)s_ssid_len, s_ssid);
		w_join_end(ENOENT);
		return;
	}
	memcpy(s_bssid, bss[best].bssid, 6);
	s_freq = bss[best].freq;
	s_join_rssi = bss[best].rssi;
	s_body_len = bss[best].ie_len;
	memcpy(s_body, bss[best].ie, s_body_len);
	const uint8_t *rsn = find_ie(s_body, s_body_len, 48);
	s_rsn = rsn != NULL;
	s_group_cipher = (rsn && rsn[1] >= 8) ? rsn[2 + 2 + 3] : 4;
	static const uint8_t hdr[4] = { 48, 20, 1, 0 };
	memcpy(s_rsn_ie, hdr, 4);
	uint8_t *q = s_rsn_ie + 4;
	*q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = s_group_cipher;
	*q++ = 1; *q++ = 0; *q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = 4;	/* pairwise CCMP */
	*q++ = 1; *q++ = 0; *q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = 2;	/* AKM PSK */
	*q++ = 0; *q++ = 0;
	uint32_t bcn = bss[best].bintval ? bss[best].bintval : 100, dtim = 1;
	const uint8_t *tim = find_ie(s_body, s_body_len, 5);
	if (tim && tim[1] >= 2 && tim[3])
		dtim = tim[3];
	ht_parse(s_body, s_body_len, &s_ap);
	ht_choose(&s_ap, s_freq, ht_most(), &s_link);
	s_uni_rx = s_uni_tx = 0;
	s_flow_ok = 0;
	s_dhcp_seen = 0;
	s_msg1s = 0;
	s_start_resp = 0;
	LOG("join: '%.*s' %02x:%02x:%02x:**:**:** %u MHz %d dBm %s", (int)s_ssid_len, s_ssid, s_bssid[0], s_bssid[1],
	    s_bssid[2], s_freq, bss[best].rssi, s_rsn ? "WPA2" : "open");
	w_ps(0);
	/*
	 * guacamole: qcacld creates a peer with the vdev's own MAC for a station vdev before it is
	 * started (wma_vdev_self_peer_create, mlme_vdev_uses_self_peer: STA); ath10k does not. wifi22/23:
	 * this firmware turns VDEV_START down straight after receiving it, with no vdev module record.
	 */
	if (!self_peer) {
		uint8_t m[4 + 16] = { 0 }, *p = put_tlv(m, TAG_PEER_CREATE, 16);
		p = put32(p, 0);
		p = put_mac(p, radio_mac);
		put32(p, 0);				/* WMI_PEER_TYPE_DEFAULT */
		self_peer = 1;
		LOG("join: self peer %02x:%02x:%02x:**:**:** %s", radio_mac[0], radio_mac[1], radio_mac[2], wmi_send(CMD_PEER_CREATE, m, sizeof(m)) ? "FAILED" : "created");
	}
	/*
	 * guacamole: the AP's peer before VDEV_START. This firmware's VDEV_START handler (wlanmdsp.mbn
	 * 0xb0039f88, from WMI table entry 0x5003) sends VDEV_START_RESP status -1 at once, without a
	 * log record, when the vdev is AP/STA and its word at +0xc is still 0 (0xb0039fd8..0xb0039ff0 ->
	 * 0xb0039f18): the BSS peer, which qcacld creates before VDEV_START (connection manager:
	 * bss peer create, then vdev start); ath10k creates it after.
	 */
	LOG("join: bss peer %s before vdev start", w_peer(CMD_PEER_CREATE, TAG_PEER_CREATE, 1) ? "FAILED" : "created");
	if (w_vdev_start(s_freq, bcn, dtim)) {
		w_join_end(EIO);
		return;
	}
	s_state = S_START;
	s_deadline = link_ms() + 1500;
}

static void sta_mgmt_rx(const uint8_t *f, uint32_t len)
{
	if (len < 26 || s_state == S_IDLE || memcmp(f + 10, s_bssid, 6))
		return;
	uint8_t fc = f[0];
	uint16_t v = (uint16_t)(f[24] | f[25] << 8);
	if (fc == FC_AUTH && s_state == S_AUTH && len >= 30 && f[26] == 2) {
		v = (uint16_t)(f[28] | f[29] << 8);
		LOG("join: auth reply status %u", v);
		if (v) {
			w_join_end(ECONNREFUSED);
			return;
		}
		s_state = S_ASSOC;
		s_tries = 1;
		w_build_assoc_req();
		w_mgmt_tx(s_assoc_req, s_assoc_req_len);
		s_deadline = link_ms() + 400;
	} else if (fc == FC_ASSOC_RESP && s_state == S_ASSOC && len >= 30) {
		v = (uint16_t)(f[26] | f[27] << 8);
		s_aid = (uint32_t)(f[28] | f[29] << 8) & 0x3fff;
		LOG("join: assoc reply status %u aid %u", v, s_aid);
		if (v) {
			w_join_end(ECONNREFUSED);
			return;
		}
		if (s_link.mode != HT_LEGACY) {		/* the answer has the last word; the channel stays as it was started */
			struct ht_bss a;
			struct ht_link l;
			ht_parse(f + 30, len - 30, &a);
			if (!a.wmm) {
				a.wmm = s_ap.wmm;
				memcpy(a.ac, s_ap.ac, sizeof(a.ac));
			}
			ht_choose(&a, s_freq, s_link.mode, &l);
			s_ap = a;
			s_link = l;
		}
		w_peer_assoc((uint32_t)(f[24] | f[25] << 8));
		if (s_link.mode != HT_LEGACY && w_wmm())
			LOG("join: WMM parameters FAILED");
		uint8_t m[20], *p = put_tlv(m, TAG_VDEV_UP, 16);
		p = put32(p, 0);
		p = put32(p, s_aid);
		put_mac(p, s_bssid);
		wmi_send(CMD_VDEV_UP, m, sizeof(m));
		s_state = S_4WAY;				/* (teardown order) */
		if (!s_rsn) {
			w_peer_param(PEER_PARAM_AUTHORIZE, 1);
			w_join_end(0);
		} else {
			s_deadline = link_ms() + 8000;
			LOG("join: associated, waiting for the 4-way handshake");
		}
	} else if (fc == FC_DEAUTH || fc == FC_DISASSOC) {
		LOG("join: the AP ended the link, reason %u (state %u)", v, s_state);
		wifi_event(s_state == S_UP ? (fc == FC_DEAUTH ? "AP deauth" : "AP disassoc") : "join refused", (int)v, NULL);
		if (s_state == S_UP)
			w_link_lost("deauth/disassoc");
		else
			w_join_end(s_state == S_4WAY ? EAUTH : ECONNREFUSED);
	}
}

static void sta_wmi_event(uint32_t id, const uint8_t *t, uint32_t len)
{
	uint16_t l = 0;
	uint32_t v[4] = { 0 };
	if (len >= 4)
		memcpy(&l, t, 2);
	if (len < 4u + l)
		return;
	memcpy(v, t + 4, MIN((uint32_t)l, (uint32_t)sizeof(v)));
	if (id == EV_VDEV_START_RESP) {			/* guacamole: the raw event, for the status -1 runs */
		char hex[3 * 48 + 1] = "";
		for (uint32_t i = 0; i < len && i < 48; i++)
			snprintf(hex + 3 * i, 4, " %02x", t[i]);
		LOG("join: vdev start resp (%u bytes):%s", len, hex);
	}
	if (id == EV_VDEV_START_RESP && l >= 16) {	/* {vdev, req, type, status} */
		s_start_status = (int32_t)v[3];
		s_start_resp = 1;
	} else if (id == EV_PEER_STA_KICKOUT && s_state == S_UP) {
		w_link_lost("peer kickout");
	} else if (id == EV_ROAM && l >= 12) {
		LOG("join: roam event, reason %u, rssi %d (state %u)", v[1], (int)v[2], s_state);
		if (v[1] == 2 && s_state == S_UP) {
			char d[48];
			snprintf(d, sizeof(d), "beacon miss, rssi now %d dBm", (int)v[2]);
			wifi_event("link lost", -1, d);
		}
		if (v[1] == 2 && s_state == S_UP)
			w_link_lost("beacon miss");
	}
}

/* ---- WPA2 4-way handshake (EAPOL-Key, descriptor version 2: HMAC-SHA1-128 MIC, AES key wrap) */

/*
 * clear: send without the pairwise key. The 4-way handshake's messages 2 and 4 go in the clear (no PTK yet, or it goes
 * in right after message 4). Everything after that, the group-key rekey's message 2 included, must go encrypted: an AP
 * drops an unprotected EAPOL frame from an authorized station, and after three unanswered rekeys it deauthenticates
 * with reason 16 (2026-11-29, hotdogg at work: acknowledged three times, then reason 16 at 649 s).
 */
static void w_eapol_send(uint16_t info, const uint8_t *nonce, const uint8_t *data, uint16_t dlen, int clear)
{
	uint8_t e[14 + 4 + 95 + 64] = { 0 }, *k = e + 14 + 4, mic[20];
	memcpy(e, s_bssid, 6);
	memcpy(e + 6, radio_mac, 6);
	e[12] = 0x88;
	e[13] = 0x8e;
	uint16_t body = (uint16_t)(95 + dlen);
	e[14] = 1;					/* EAPOL version */
	e[15] = 3;					/* key */
	e[16] = (uint8_t)(body >> 8);
	e[17] = (uint8_t)body;
	k[0] = 2;					/* RSN key descriptor */
	k[1] = (uint8_t)(info >> 8);
	k[2] = (uint8_t)info;
	for (int i = 0; i < 8; i++)
		k[5 + i] = (uint8_t)(s_replay >> (56 - 8 * i));
	if (nonce)
		memcpy(k + 13, nonce, 32);
	k[93] = (uint8_t)(dlen >> 8);
	k[94] = (uint8_t)dlen;
	if (dlen)
		memcpy(k + 95, data, dlen);
	hmac_sha1(s_ptk, 16, e + 14, 4 + body, mic);
	memcpy(k + 77, mic, 16);
	w_tx_ether(e, 14 + 4 + body, clear);
}

static int w_eapol_mic_ok(uint8_t *eapol, size_t len)
{
	uint8_t want[16], got[20];
	if (len < 4 + 95)
		return 0;
	memcpy(want, eapol + 4 + 77, 16);
	memset(eapol + 4 + 77, 0, 16);
	hmac_sha1(s_ptk, 16, eapol, len, got);
	memcpy(eapol + 4 + 77, want, 16);
	return !memcmp(want, got, 16);
}

static void w_eapol_rx(const uint8_t *e, size_t elen)
{
	uint8_t frame[512];
	if ((s_state != S_4WAY && s_state != S_UP) || elen < 14 + 4 + 95 || elen - 14 > sizeof(frame) ||
	    memcmp(e + 6, s_bssid, 6))
		return;
	size_t len = elen - 14;
	memcpy(frame, e + 14, len);
	uint8_t *k = frame + 4;
	if (frame[1] != 3 || k[0] != 2)
		return;
	uint16_t info = (uint16_t)(k[1] << 8 | k[2]), dlen = (uint16_t)(k[93] << 8 | k[94]);
	uint64_t replay = 0;
	for (int i = 0; i < 8; i++)
		replay = replay << 8 | k[5 + i];
	if (95 + (size_t)dlen > len - 4)
		return;
	int pairwise = info & 0x0008, ack = info & 0x0080, has_mic = info & 0x0100, install = info & 0x0040;
	if (pairwise && ack && !has_mic) {
		/* message 1: ANonce -> PTK, answer with message 2 */
		if (++s_msg1s > 3 && s_state == S_4WAY) {
			LOG("wpa: the AP keeps sending message 1: wrong passphrase");
			w_join_end(EAUTH);
			return;
		}
		s_replay = replay;
		memcpy(s_anonce, k + 13, 32);
		arc4random_buf(s_snonce, 32);
		uint8_t data[76];
		const uint8_t *aa = s_bssid, *spa = radio_mac;
		int amin = memcmp(aa, spa, 6) < 0, nmin = memcmp(s_anonce, s_snonce, 32) < 0;
		memcpy(data, amin ? aa : spa, 6);
		memcpy(data + 6, amin ? spa : aa, 6);
		memcpy(data + 12, nmin ? s_anonce : s_snonce, 32);
		memcpy(data + 44, nmin ? s_snonce : s_anonce, 32);
		prf(s_pmk, 32, "Pairwise key expansion", data, sizeof(data), s_ptk, 48);
		w_eapol_send(0x010a, s_snonce, s_rsn_ie, sizeof(s_rsn_ie), 1);
		LOG("wpa: message 1 -> message 2 sent");
		return;
	}
	if (pairwise && ack && has_mic && install) {
		/* message 3: check, unwrap the GTK, answer with message 4, install the keys */
		if (!w_eapol_mic_ok(frame, len)) {
			LOG("wpa: message 3 MIC wrong: wrong passphrase");
			w_join_end(EAUTH);
			return;
		}
		s_replay = replay;
		uint8_t plain[256], gtk[32], gtk_len = 0, gtk_idx = 1;
		if ((info & 0x1000) && dlen >= 24 && dlen <= sizeof(plain) + 8 && aes_unwrap(s_ptk + 16, k + 95, dlen, plain)) {
			for (uint32_t o = 0; o + 2 <= (uint32_t)dlen - 8 && o + 2 + plain[o + 1] <= (uint32_t)dlen - 8;
			     o += 2 + plain[o + 1]) {
				if (plain[o] == 0xdd && plain[o + 1] >= 6 && plain[o + 2] == 0x00 && plain[o + 3] == 0x0f &&
				    plain[o + 4] == 0xac && plain[o + 5] == 0x01) {
					gtk_idx = plain[o + 6] & 3;
					gtk_len = (uint8_t)MIN((uint32_t)plain[o + 1] - 6, 32u);
					memcpy(gtk, plain + o + 8, gtk_len);
				}
			}
		}
		w_eapol_send(0x030a, NULL, NULL, 0, 1);
		delay_ms(5);				/* message 4 out in the clear before the keys go in */
		w_install_key(0, 0, WMI_CIPHER_CCMP, s_ptk + 32, 16);
		if (gtk_len)
			w_install_key(1, gtk_idx, s_group_cipher == 2 ? WMI_CIPHER_TKIP : WMI_CIPHER_CCMP, gtk, gtk_len);
		w_peer_param(PEER_PARAM_AUTHORIZE, 1);
		s_ptk_set = 1;
		memset(gtk, 0, sizeof(gtk));
		LOG("*** WPA2 keys installed (group key %s, idx %u) ***", gtk_len ? "yes" : "NO", gtk_idx);
		w_join_end(0);
		return;
	}
	if (s_state == S_UP && !pairwise && ack && has_mic && (info & 0x0200)) {
		/* The AP's group-key rekey (WPA2 group message 1). Once joined, answer it with
		 * group message 2 and install the replacement GTK. Ignoring it makes the AP
		 * deauthenticate us with reason 16 (Group Key Handshake timeout). */
		if (!w_eapol_mic_ok(frame, len)) {
			LOG("wpa: group-key message MIC wrong");
			return;
		}
		if (replay < s_replay) {
			LOG("wpa: stale group-key message replay %llu (last %llu)", (unsigned long long)replay,
			    (unsigned long long)s_replay);
			return;
		}
		if (!(info & 0x1000) || dlen < 24 || dlen > 256 + 8) {
			LOG("wpa: group-key message has invalid key data (info %#x, %u bytes)", info, dlen);
			return;
		}
		uint8_t plain[256], gtk[32], gtk_len = 0, gtk_idx = 1;
		if (!aes_unwrap(s_ptk + 16, k + 95, dlen, plain)) {
			LOG("wpa: group-key message unwrap failed (%u bytes)", dlen);
			return;
		}
		for (uint32_t o = 0; o + 2 <= (uint32_t)dlen - 8 && o + 2 + plain[o + 1] <= (uint32_t)dlen - 8;
		     o += 2 + plain[o + 1]) {
			if (plain[o] == 0xdd && plain[o + 1] >= 6 && plain[o + 2] == 0x00 && plain[o + 3] == 0x0f &&
			    plain[o + 4] == 0xac && plain[o + 5] == 0x01) {
				gtk_idx = plain[o + 6] & 3;
				gtk_len = (uint8_t)MIN((uint32_t)plain[o + 1] - 6, 32u);
				memcpy(gtk, plain + o + 8, gtk_len);
				break;
			}
		}
		memset(plain, 0, sizeof(plain));
		if (!gtk_len) {
			LOG("wpa: group-key message has no GTK KDE");
			memset(gtk, 0, sizeof(gtk));
			return;
		}
		s_replay = replay;
		int rc = w_install_key(1, gtk_idx, s_group_cipher == 2 ? WMI_CIPHER_TKIP : WMI_CIPHER_CCMP, gtk, gtk_len);
		memset(gtk, 0, sizeof(gtk));
		if (rc) {
			LOG("wpa: group-key install failed (%d)", rc);
			return;
		}
		w_eapol_send(0x0302, NULL, NULL, 0, 0); /* group message 2: MIC + Secure, no pairwise bit; encrypted */
		LOG("wpa: group-key rekey acknowledged (idx %u, %u bytes, replay %llu)", gtk_idx, gtk_len,
		    (unsigned long long)replay);
	}
}

/* a received data frame (native wifi, from the HTT rx ring) */
static void sta_rx_native(const uint8_t *f, uint32_t len)
{
	static uint8_t e[14 + 2048];
	if (len < 24 + 8 || (f[0] & 0x0c) != 0x08)
		return;					/* data frames only */
	uint32_t hl = ((f[1] & 3) == 3) ? 30 : 24;
	/* native wifi decap leaves no QoS control (ath10k_htt_rx_h_undecap_nwifi); should this firmware leave it, or pad to 4, the LLC header is further on */
	for (uint32_t k = 0; k < 2 && len >= hl + 8 && (f[hl] != 0xaa || f[hl + 1] != 0xaa || f[hl + 2] != 0x03); k++)
		hl += 2;
	const uint8_t *da = f + 4, *sa = (f[1] & 2) ? f + 16 : f + 10;	/* from DS: addr3 is the source */
	const uint8_t *llc = f + hl;
	if (len < hl + 8 || llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 0x03)
		return;
	uint32_t plen = len - hl - 8;
	if (plen > sizeof(e) - 14)
		return;
	memcpy(e, da, 6);
	memcpy(e + 6, sa, 6);
	memcpy(e + 12, llc + 6, 2);
	memcpy(e + 14, llc + 8, plen);
	if (e[12] == 0x88 && e[13] == 0x8e) {
		w_eapol_rx(e, 14 + plen);
		return;
	}
	if (!(e[0] & 1))
		s_uni_rx++;
	dhcp_trace("rx", e, 14 + plen, 0);
	if (s_state == S_UP && !s_flow_ok)
		flow_dhcp(e, 14 + plen);
	if (s_state == S_UP && radio_rx_hook) {
		rx_up++;
		traffic_count(&tr_rx, e, 14 + plen);
		radio_rx_hook(e, 14 + plen);
	}
}

static void sta_poll(void)
{
	uint64_t now = link_ms();
	rejoin_poll(now);
	if (s_state == S_UP && !s_join_asked)
		ps_poll(now);
	if (s_join_asked && !scanning && scan_started) {
		if (vdev_move(now))
			return;
		s_join_asked = 0;
		w_teardown();
		w_join_begin();
		return;
	}
	if (s_state == S_UP && !s_flow_ok && !s_join_asked) {
		/* nothing comes back although we ask (DHCP, ARP): joined, but not in a way that works */
		if (s_uni_rx)
			s_flow_ok = 1;
		else if (now - s_flow_from > 8000 && s_uni_tx >= 4) {
			if (s_link.mode != HT_LEGACY) {
				ht_step(HT_LEGACY);
				w_link_lost("no answer with 802.11n/ac");
				return;
			}
			s_flow_ok = 1;			/* nor without: a network where nobody answers */
			ht_forget();
		}
	}
	if (s_state == S_START) {
		if (s_start_resp) {
			if (s_start_status) {
				LOG("join: vdev start status %d", s_start_status);
				w_join_end(EIO);
				return;
			}
			s_state = S_AUTH;
			s_tries = 1;
			w_send_auth();			/* the peer exists already (w_join_begin) */
			s_deadline = now + 400;
		} else if (now > s_deadline) {
			w_join_end(ETIMEDOUT);
		}
	} else if ((s_state == S_AUTH || s_state == S_ASSOC) && now > s_deadline) {
		if (s_tries >= 4) {
			w_join_end(ETIMEDOUT);
		} else {
			s_tries++;
			if (s_state == S_AUTH)
				w_send_auth();
			else
				w_mgmt_tx(s_assoc_req, s_assoc_req_len);
			s_deadline = now + 400;
		}
	} else if (s_state == S_4WAY && now > s_deadline) {
		LOG("join: no 4-way handshake (%u message 1s)", s_msg1s);
		w_join_end(s_msg1s ? EAUTH : ETIMEDOUT);
	}
}

/* no auto-rejoin any more; the link it kept up for iOS meanwhile is down, and iOS is told (or it would take the old network for joined if the next join fails) */
static void rejoin_stop(void)
{
	s_rejoin = 0;
	if (s_quiet_down && s_state != S_UP) {
		s_quiet_down = 0;
		w_link(0);
	}
	s_quiet_down = 0;
}

/*
 * Join SSID with a passphrase (8-63 characters), 64 hex digits (the PMK itself) or "" (open).
 * Starts once the radio has scanned; radio_link_hook says when the link is up.
 */
int radio_join(const char *ssid, const char *pass)
{
	static int tested, crypto_ok;
	size_t sl = strlen(ssid), pl = strlen(pass);
	if (!sl || sl > 32)
		return EINVAL;
	if (!tested) {
		tested = 1;
		crypto_ok = crypto_selftest();
	}
	if (pl && (!crypto_ok || pl < 8 || pl > 64))
		return crypto_ok ? EINVAL : EIO;
	memset(s_pmk, 0, sizeof(s_pmk));
	if (pl == 64) {
		for (int i = 0; i < 32; i++) {
			unsigned v;
			if (sscanf(pass + 2 * i, "%2x", &v) != 1)
				return EINVAL;
			s_pmk[i] = (uint8_t)v;
		}
	} else if (pl) {
		pbkdf2_pmk(pass, pl, (const uint8_t *)ssid, sl, s_pmk);
	}
	memcpy(s_ssid, ssid, sl);
	s_ssid_len = (uint8_t)sl;
	s_pmk_ok = 1;
	rejoin_stop();			/* a join asked for replaces an auto-rejoin */
	s_scanned_for = 0;
	s_try = -1;
	s_result = -1;
	s_join_asked = 1;
	return 0;
}

int radio_join_result(void)	/* -1 while it runs, 0 joined, else an errno */
{
	return s_join_asked ? -1 : s_result;
}

/* ---------------------------------------------------------------- WMI events */

/*
 * guacamole: WMI_DEBUG_MESG_EVENTID: one byte array of {dropped count} then records
 * {timestamp, header, args[]}; header (qcacld dbglog.h): bits 0-9 message id, 10-17 module,
 * 18-25 vdev, 26-31 number of args. Printed in full around a join (fwlog_until), else counted.
 */
static void fwlog_event(const uint8_t *t, uint32_t len)
{
	uint16_t l, tag;
	if (len < 8)
		return;
	memcpy(&l, t, 2);
	memcpy(&tag, t + 2, 2);
	if (tag != TAG_ARRAY_BYTE || 4u + l > len || l < 4)
		return;
	const uint8_t *b = t + 8;
	uint32_t n = (l - 4) / 4, w[16];
	int show = (link_ms() < fwlog_until || fwlog_shown < 40) && fwlog_shown < 1500;
	for (uint32_t i = 0; i + 2 <= n;) {
		uint32_t ts, h;
		memcpy(&ts, b + 4 * i, 4);
		memcpy(&h, b + 4 * i + 4, 4);
		uint32_t na = h >> 26;
		if (na > 9 || i + 2 + na > n)
			break;
		memcpy(w, b + 4 * (i + 2), 4 * na);
		fwlog_records++;
		if (show) {
			char a[9 * 11 + 1] = "";
			for (uint32_t k = 0; k < na; k++)
				snprintf(a + 11 * k, 12, " %#010x", w[k]);
			LOG("fw: [%u] mod %u id %u vdev %u:%s", ts, (h >> 10) & 0xff, h & 0x3ff, (h >> 18) & 0xff, a);
			fwlog_shown++;
		}
		i += 2 + na;
	}
}

static void wmi_rx(const uint8_t *d, uint32_t len)
{
	uint32_t id;
	if (len < 4)
		return;
	memcpy(&id, d, 4);
	id &= 0xffffff;
	switch (id) {
	case WMI_EV_SERVICE_AVAILABLE: {
		uint16_t tag;
		if (len < 12 + sizeof(wmi_svc_ext))
			break;
		memcpy(&tag, d + 6, 2);
		if (tag == TAG_SERVICE_AVAILABLE)
			memcpy(wmi_svc_ext, d + 12, sizeof(wmi_svc_ext));
		break;
	}
	case WMI_EV_SERVICE_READY:
		LOG("wmi: SERVICE_READY, %u bytes", len);
		wmi_svc_ready(d + 4, len - 4);
		/*
		 * guacamole: INIT waits for SERVICE_READY_EXT (0x4009, the MAC/PHY and hw mode tables), as
		 * qcacld's wma_rx_service_ready_event does when the firmware has the EXT_MSG service, and as
		 * Bergamota's working WCN3990 join (INIT after 0x4009). Sent right away, INIT went out before
		 * 0x4009 and every VDEV_START came back -1 with chain mask 0 (wifi2-wifi17). 1 s at most.
		 */
		if (!wmi_init_sent && !svc_ready_ms)
			svc_ready_ms = link_ms();
		break;
	case WMI_EV_READY:
		for (uint32_t o = 4; o + 4 <= len;) {
			uint16_t l, tag;
			memcpy(&l, d + o, 2);
			memcpy(&tag, d + o + 2, 2);
			if (o + 4 + l > len)
				break;
			if (tag == TAG_READY_EVENT && l >= 24 + 8 + 4) {
				memcpy(wmi_mac, d + o + 4 + 24, 6);
				memcpy(radio_mac, wmi_mac, 6);
				memcpy(want_mac, wmi_mac, 6);
				wmi_ready = 1;
			}
			o += 4 + l;
		}
		LOG("*** WMI READY (fw MAC %02x:%02x:%02x:**:**:**) ***", wmi_mac[0], wmi_mac[1], wmi_mac[2]);
		if (wmi_ready) {
			/*
			 * guacamole: this firmware's SERVICE_READY_EXT lists two hardware modes (0 single
			 * MAC for both bands, 1 DBS) and no mode is in force until the host picks one, as
			 * Android's policy manager does at start (ath11k wmi.h layout). Without it every
			 * VDEV_START came back -1 with chain mask 0 (phone runs wifi2-wifi5).
			 */
			uint8_t m[4 + 12 + 4], *c = put_tlv(m, TAG_PDEV_SET_HW_MODE, 12);
			c = put32(c, 0);			/* pdev: the SoC */
			c = put32(c, 0);			/* hw_mode_index: single */
			c = put32(c, 0);			/* num_band_to_mac */
			put_tlv(c, TAG_ARRAY_STRUCT, 0);
			LOG("wmi: set hw mode 0 %s", wmi_send(CMD_PDEV_SET_HW_MODE, m, sizeof(m)) ? "FAILED" : "sent");
			/*
			 * guacamole: the firmware's own log (qcacld wmi_unified.h WMI_DBGLOG_CFG_CMDID): log
			 * level INFO (1) for every module (id 0xffff), then the fixed 16-word module bitmap.
			 * Records come back in WMI_DEBUG_MESG_EVENTID (fwlog_event).
			 */
			/*
			 * As qcacld's dbglog_set_log_lvl + dbglog_report_enable: level INFO for module ALL
			 * (WMI_DBGLOG_SET_MODULE_ID: low 16 bits, WMI_DBGLOG_SET_LOG_LEVEL: high 16; the
			 * first try had them swapped), every vdev, every module in the bitmap.
			 */
			static const uint32_t dbg[3][2] = {
				{ 1, (1u << 16) | 0xffff },	/* LOG_LEVEL: INFO, module ALL */
				{ 4, 0xffff },			/* VDEV_ENABLE_BITMAP */
				{ 5, 0 },			/* MOD_ENABLE_BITMAP (level 0), bitmap below */
			};
			int ge = 0;
			for (int k = 0; k < 3; k++) {
				uint8_t g[4 + 8 + 4 + 64] = { 0 }, *q = put_tlv(g, TAG_DEBUG_LOG_CONFIG, 8);
				q = put32(q, dbg[k][0]);
				q = put32(q, dbg[k][1]);
				q = put_tlv(q, TAG_ARRAY_UINT32, 64);
				if (dbg[k][0] == 5)
					memset(q, 0xff, 64);
				ge |= wmi_send(CMD_DBGLOG_CFG, g, sizeof(g));
			}
			LOG("wmi: firmware log %s", ge ? "FAILED" : "requested (level, vdev and module bitmaps)");
			htt_start();				/* the host rx ring first, then the scan */
		}
		break;
	case WMI_EV_SCAN:
		scan_event(d + 4, len - 4);
		break;
	case WMI_EV_MGMT_RX:
		scan_mgmt_rx(d + 4, len - 4);
		break;
	case EV_DEBUG_MESG:
		fwlog_event(d + 4, len - 4);
		break;
	case EV_VDEV_START_RESP:
	case EV_PEER_STA_KICKOUT:
	case EV_ROAM:
		sta_wmi_event(id, d + 4, len - 4);
		break;
	default: {
		/* guacamole: which other events this firmware sends (the first time each id comes) */
		static uint32_t seen[32];
		uint32_t i;
		/*
		 * guacamole: WMI_DIAG_EVENTID, the firmware's own log once WLFW INI enablefwlog=1 is sent
		 * (wifi19). Records (wifi20, 19448 of them, all in this shape): u32 0x07000000, u32 firmware
		 * timestamp, u8 payload length, u8 level (0xf8-0xfd), u16 message id, payload. Printed only in
		 * the 10 s after the first VDEV_START (the firmware flushes its buffer late), without the three
		 * ids that made up 63% of wifi20 (periodic): printing every event stalled wland for 2 minutes.
		 */
		/*
		 * wifi21: within the 10 s after VDEV_START only older buffers came (no "event 0x5001 sent").
		 * Record 6027 is "WMI event sent" (payload: the event id), so the firmware's handling of
		 * VDEV_START sits just before the 6027 carrying 0x5001 (VDEV_START_RESP): keep the last
		 * 80 records (the periodic three left out) and print them and the 20 after, 3 times.
		 */
		static struct { uint32_t ts, h, w[8]; } ring[80];
		static unsigned ring_n, diag_trig, diag_after, vdev_trig_open;
		if (id == 0x1d011 && len >= 8 && diag_trig < 3) {
			const uint8_t *b = d + 8;
			uint32_t n = len - 8, o = 0;
			while (o + 4 <= n && memcmp(b + o, "\0\0\0\7", 4))
				o += 4;
			while (o + 12 <= n && !memcmp(b + o, "\0\0\0\7", 4)) {
				uint32_t ts, h, w[8] = { 0 };
				memcpy(&ts, b + o + 4, 4);
				memcpy(&h, b + o + 8, 4);
				uint32_t pl = h & 0xff, mid = h >> 16;
				if (o + 12 + pl > n)
					break;
				memcpy(w, b + o + 12, pl < 32 ? pl : 32);
				o += 12 + pl;
				if (mid == 7289 || mid == 7290 || mid == 5956)
					continue;
				if (diag_after) {
					diag_after--;
					LOG("fw   +  %08x L%x id %u: %x %x %x %x %x %x %x %x", ts, (h >> 8) & 0xff, mid,
					    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
					if (!diag_after && vdev_trig_open)
						diag_trig++, vdev_trig_open = 0;
					continue;
				}
				unsigned r = ring_n++ % 80;
				ring[r].ts = ts, ring[r].h = h;
				memcpy(ring[r].w, w, sizeof(w));
				if (mid == 6027 && w[0] == 0x5001 && s_start_resp && s_start_status) {
					LOG("fw: VDEV_START_RESP sent: the %u records before it", ring_n < 80 ? ring_n : 80);
					for (unsigned k = ring_n < 80 ? 0 : ring_n - 80; k < ring_n; k++) {
						unsigned q = k % 80;
						LOG("fw  %3d %08x L%x id %u: %x %x %x %x %x %x %x %x", (int)k - (int)ring_n + 1,
						    ring[q].ts, (ring[q].h >> 8) & 0xff, ring[q].h >> 16, ring[q].w[0], ring[q].w[1],
						    ring[q].w[2], ring[q].w[3], ring[q].w[4], ring[q].w[5], ring[q].w[6], ring[q].w[7]);
					}
					diag_after = 20;
					vdev_trig_open = 1;
				}
			}
		}
		if (id == 0x4009 && svc_ready_ms && !wmi_init_sent) {
			LOG("wmi: SERVICE_READY_EXT %u ms after SERVICE_READY: INIT now", (unsigned)(link_ms() - svc_ready_ms));
			wmi_send_init();
		}
		for (i = 0; i < 32 && seen[i] && seen[i] != id; i++)
			;
		if (i < 32 && !seen[i]) {
			seen[i] = id;
			LOG("wmi: event %#x (%u bytes)", id, len);
			/* SERVICE_READY_EXT, SET_HW_MODE_RESP/HW_MODE_TRANSITION, REG_CHAN_LIST_CC (qcacld ids): the whole event */
			if (id == 0x4009 || id == 0x4010 || id == 0x4011 || id == 0x3a001)
				for (uint32_t o = 4; o < len && o < 4 + 512; o += 32) {
					char hex[3 * 32 + 1] = "";
					for (uint32_t j = 0; j < 32 && o + j < len; j++)
						snprintf(hex + 3 * j, 4, " %02x", d[o + j]);
					LOG("wmi: %#x +%03x:%s", id, o - 4, hex);
				}
		}
		break;
	}
	}
}

/* ---------------------------------------------------------------- start and poll */

static uint64_t start_ms;

int radio_start(void)
{
	if (ce_start())
		return -1;
	start_ms = link_ms();
	return 0;
}

void radio_poll(void)
{
	static uint64_t last;
	uint64_t now = link_ms();
	if (!ce_up || (now - last < 2 && (ce_irq_n == 0 || !(link_irq >> 2))))
		return;
	last = now;
	if (ce_irq_n)
		ce_irq_clear();				/* before the rings are read: what comes after rings again */
	ce_poll();
	now = link_ms();				/* what ce_poll started is stamped after the first now */
	if (svc_ready_ms && !wmi_init_sent && now > svc_ready_ms + 1000) {
		LOG("wmi: no SERVICE_READY_EXT in 1 s, INIT anyway");
		wmi_send_init();
	}
	if (htt_state == 1 && now > htt_req_ms + 2000) {
		LOG("htt: no VERSION_CONF in 2 s, configuring anyway");
		htt_configure("timeout");
	}
	if (!htc_ready && start_ms && now - start_ms > 5000) {
		start_ms = 0;
		uint32_t rri[CE_COUNT];
		mem_rd(rri_pa, rri, sizeof(rri));
		LOG("ce: no HTC READY in 5 s; rri ce1 %08x ce2 %08x, ce2 DRRI %u DR_WR %u, rx %u/%u",
		    rri[1], rri[2], ce_rd(2, CUR_DRRI), ce_rd(2, DR_WR_IDX), ce[1].rx, ce[2].rx);
	}
	if (scanning && now - scan_ms > 40000) {	/* the firmware ends one after 20 s itself; its word got lost: joins wait for it */
		LOG("scan: no end in 40 s: taken as done");
		scanning = 0;
		scans++;
		next_scan_ms = scans < 3 ? now + 10000 : 0;
	}
	if (scan_started && !scanning && !vdev_moving && next_scan_ms && now >= next_scan_ms) {
		next_scan_ms = 0;
		if (s_state == S_IDLE && !s_join_asked)	/* scans leave the channel: never while joining or joined */
			scanning = !scan_send_start();
	}
	/* asked for (wifid, bridge.c): also while joined, as a background scan (the firmware rests on the home
	 * channel between the others: min/max rest in scan_send_start), never in the middle of a join */
	if (scan_asked && scan_started && !scanning && !s_join_asked && (s_state == S_IDLE || s_state == S_UP)) {
		scan_asked = 0;
		scanning = !scan_send_start();
		if (s_state == S_UP)
			LOG("scan: in the background (joined)");
	}
	sta_poll();
}

void radio_disconnect(void)	/* test hook: drop the link as a deauth would */
{
	if (s_state == S_UP) {
		w_link_lost("asked");
	} else if (s_rejoin) {			/* asked to leave while we were on the way back by ourselves: no */
		rejoin_stop();
		s_join_asked = 0;
		s_try = -1;
		w_teardown();
		s_result = ENOTCONN;
	}
}

void radio_rescan(unsigned ms)
{
	uint64_t t = link_ms() + ms;
	if (!next_scan_ms || t < next_scan_ms)
		next_scan_ms = t;
}

unsigned radio_scans(void)
{
	return scans;
}

void radio_stats(void)
{
	LOG("stats: state %u, tx %u sent %u done %u failed, rx %u to the IP side, htt msdus %u, ce tx full %u/%u/%u",
	    s_state, tx_sent, tx_done, tx_fail, rx_up, htt_msdus, ce[0].tx_full, ce[3].tx_full, ce[4].tx_full);
	static int quiet = -1;
	if (quiet < 0)
		quiet = getenv("WLAND_NO_TRAFFIC") != NULL;
	if (!quiet) {
		traffic_line("tx", &tr_tx);
		traffic_line("rx", &tr_rx);
	}
}

/* the i-th network heard (any scan): 0, or -1 past the last */
int radio_heard(unsigned i, struct radio_bss *out)
{
	if (i >= nbss)
		return -1;
	const struct bss *b = &bss[i];
	memcpy(out->bssid, b->bssid, 6);
	memcpy(out->ssid, b->raw_ssid, b->raw_ssid_len);
	out->ssid_len = b->raw_ssid_len;
	out->freq = b->freq;
	out->rssi = b->rssi;
	out->bintval = b->bintval;
	out->capab = b->capab;
	out->age_ms = (uint32_t)MIN(link_ms() - b->last_ms, 0xffffffffull);
	out->ie_len = b->ie_len;
	memcpy(out->ie, b->ie, b->ie_len);
	return 0;
}

int radio_scanning(void)
{
	return scanning || (next_scan_ms != 0 && s_state == S_IDLE);
}

int radio_joined(void)
{
	return s_state == S_UP;
}

/* the SSID (and BSSID) of the network joined or being joined (length; 0 when idle) */
unsigned radio_ssid(uint8_t ssid[32], uint8_t bssid[6])
{
	if (s_state == S_IDLE)
		return 0;
	memcpy(ssid, s_ssid, s_ssid_len);
	if (bssid)
		memcpy(bssid, s_bssid, 6);
	return s_ssid_len;
}

/* a scan as soon as the radio can, also while joined (radio_rescan is only for an idle radio) */
void radio_scan_now(void)
{
	scan_asked = 1;
}
