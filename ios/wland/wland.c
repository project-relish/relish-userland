/*
 * guacamole (OnePlus 7 Pro, SM8150 + WCN3990 like the Pixel 4): taken from
 * ios-flame (NWylynko/ios-flame) phone/wifi, MIT. Changes for guacamole are
 * marked "guacamole:"; the board facts were checked against its live DT
 * (same SMEM, MSA, WCSS, SMMU stream 0x640, WLAN rails ldoa1/ldoa7/ldoc2/
 * ldoc11 at the same voltages; the modem region is smaller).
 *
 * wland: WLAN bring-up for the Pixel 4 from userland (/dev/pmem), the way
 * the GPU was brought up: the modem DSP hosts the WLAN firmware (icnss /
 * WCN3990 family), so: power votes, PAS-boot the modem, SMP2P, then GLINK +
 * QRTR + QMI to the WLFW service, then the WLAN copy engines for WMI.
 *
 *   wland smem              SMEM partitions and the items we care about
 *   wland smp2p             modem SMP2P state (in: 435, out: 428)
 *   wland vote RES LVL      RPMh ARC level vote (index) for RES (e.g. mss.lvl)
 *   wland levels RES        cmd-db levels of an ARC resource
 *   wland bcm RES X [Y]     RPMh BCM (bus bandwidth) vote, e.g. MC0 (DDR) / SH0 (memory NoC); 0x3fff = top
 *   wland smp2p-init        our outbound SMP2P item + doorbell; shows the modem's entries
 *   wland qmp MSG           message to the AOP over QMP (opens the link if needed)
 *   wland shutdown          PAS shutdown of the modem
 *   wland boot              power votes + PAS boot of the modem + wait for ready
 *   wland smmu              the WLAN DMA stream through a translation-off SMMU bank (radio.c)
 *   wland vregs             read-only: PMIC state of the WCN3990 supplies and RF clocks (mdm.c)
 *   wland mdm-sbl           hotdogg: PCIe1 SMMU streams, then the SDX55 SBL through /dev/sweetmhi (mdm.c)
 *   wland up [SECS]         all of it from a fresh boot, then the radio: copy engines, WMI, passive scans
 *   wland auto              the boot job (launchd org.iosonpixel.wland): `up 0` once per phone boot, log in
 *                           /var/local/wland.log (last boot's: .prev); off with /var/local/wland.off or sweetwifi=0
 * While joined, SIGUSR1 drops the link (tests the rejoin).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <notify.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <spawn.h>
/* macOS has no iOS wifid behind /dev/wlan: its build (macos/build-macos.sh, -DWLAND_MACOS, from these same files) joins by itself, from
 * wlan.conf, and never through wifid's bridge; elsewhere WLAND_NO_BRIDGE in the environment does the same */
static int no_bridge(void)
{
#ifdef WLAND_MACOS
	return 1;
#else
	return getenv("WLAND_NO_BRIDGE") != NULL;
#endif
}
#include "logcap.h"
#include "pmem.h"
#include "smem.h"
#include "link.h"
#include "rmtfs.h"
#include "bootprio.h"
#include "pdmapper.h"
#include "tftp.h"
#include "wlfw.h"
#include "radio.h"
#include "ipnet.h"
#include "bridge.h"
#include "dms.h"
#include "gps5g.h"
#include "gnss.h"
#include "mdm.h"

/* cmd-db aux levels (as in the GPU's arc votes) */
/* Every cmd-db entry: name, RPMh slave (3 ARC, 4 VRM, 5 BCM), address. */
static void cmddb_list(void)
{
	uint64_t db = rd32(0x0c3f000cull);
	if (rd32(db + 4) != 0x0c0330db)
		return;
	uint64_t data = db + 4 + 4 + 8 * 16 + 4 + 4;
	for (uint32_t r = 0; r < 8; r++) {
		uint64_t rh = db + 8 + 16 * r;
		uint32_t w0 = rd32(rh), w1 = rd32(rh + 4);
		uint32_t hoff = w0 >> 16, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt; e++) {
			uint64_t ent = data + hoff + 24 * e;
			char name[9];
			for (uint32_t i = 0; i < 8; i++)
				name[i] = (char)(rd32(ent + (i & ~3u)) >> (8 * (i & 3)));
			name[8] = 0;
			printf("%-8s slave %u addr %05x\n", name, w0 & 0xffff, rd32(ent + 16));
		}
	}
}

static int cmddb_aux(const char *id, uint64_t *aux, uint32_t *len)
{
	uint64_t db = rd32(0x0c3f000cull);
	if (rd32(db + 4) != 0x0c0330db)
		return -1;
	uint64_t data = db + 4 + 4 + 8 * 16 + 4 + 4;
	for (uint32_t r = 0; r < 8; r++) {
		uint64_t rh = db + 8 + 16 * r;
		uint32_t w0 = rd32(rh), w1 = rd32(rh + 4);
		uint32_t hoff = w0 >> 16, doff = w1 & 0xffff, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt; e++) {
			uint64_t ent = data + hoff + 24 * e;
			char name[9];
			for (uint32_t i = 0; i < 8; i++)
				name[i] = (char)(rd32(ent + (i & ~3u)) >> (8 * (i & 3)));
			name[8] = 0;
			if (strncmp(name, id, 8))
				continue;
			uint32_t w5 = rd32(ent + 20);
			*len = w5 & 0xffff;
			*aux = data + doff + (w5 >> 16);
			return 0;
		}
	}
	return -1;
}

static uint32_t aux16(uint64_t aux, uint32_t i)
{
	return (rd32(aux + 2 * (i & ~1u)) >> (16 * (i & 1))) & 0xffff;
}

static int levels(const char *res, int print)
{
	uint64_t aux;
	uint32_t len;
	if (cmddb_aux(res, &aux, &len)) {
		fprintf(stderr, "%s: not in cmd-db\n", res);
		return -1;
	}
	if (print) {
		printf("%s:", res);
		for (uint32_t i = 0; i < len / 2; i++)
			printf(" [%u]=%u", i, aux16(aux, i));
		printf("\n");
	}
	return (int)(len / 2);
}

static int vote(const char *res, uint32_t level_index)
{
	uint32_t off[1] = { 0 }, val[1] = { level_index };
	int rc = pm_rpmh(res, 1, off, val);
	printf("vote %s level index %u -> %d\n", res, level_index, rc);
	return rc;
}

/*
 * The WLAN supplies (icnss in the stock DT: vdd-cx-mx, vdd-1.8-xo, vdd-1.3-rfa, vdd-3.3-ch0), RPMh VRM
 * votes as Linux qcom-rpmh-regulator: voltage (mV) at 0, enable at 4, mode at 8 (PMIC5 LDO HPM = 7).
 * Without them the WLAN firmware takes an exception once calibration starts (after the cal report).
 */
static int qmp_send(const char *msg);

static int wlan_power(void)
{
	static const struct { const char *res; uint32_t mv; } ldo[] = {
		{ "ldoa1", 752 }, { "ldoa7", 1800 }, { "ldoc2", 1304 }, { "ldoc11", 3104 },
	};
	for (unsigned i = 0; i < sizeof(ldo) / sizeof(ldo[0]); i++) {
		uint32_t off[3] = { 0, 8, 4 }, val[3] = { ldo[i].mv, 7, 1 };
		int rc = pm_rpmh(ldo[i].res, 3, off, val);
		printf("wlan power: %s %u mV on -> %d\n", ldo[i].res, ldo[i].mv, rc);
		if (rc)
			return -1;
	}
	/* the WCN399x reference clock (mainline: clocks = <&rpmhcc RPMH_RF_CLK2>, "cxo_ref_clk_pin"): VRM enable */
	uint32_t off[1] = { 4 }, val[1] = { 1 };
	int rc = pm_rpmh("rfclka2", 1, off, val);
	printf("wlan power: rfclka2 on -> %d\n", rc);
	if (rc)
		return -1;
	/* mainline sm8150 wifi: clocks "cxo_ref_clk_pin", "qdss" = <&aoss_qmp>: the QDSS clock is an AOSS message */
	return qmp_send("{class: clock, res: qdss, val: 1}") ? -1 : 0;
}

/* SMP2P item: magic "$SMP", version/features, local/remote pid, total/valid entries, flags, entries[16+4] */
static void smp2p_show(const char *what, unsigned item)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_MODEM, item, &pa, &sz)) {
		printf("smp2p %s (item %u): absent\n", what, item);
		return;
	}
	uint32_t w1 = rd32(pa + 4), pids = rd32(pa + 8), counts = rd32(pa + 12);
	printf("smp2p %s (item %u) at %llx: magic %08x ver %u feat %x pids %u->%u entries %u/%u flags %x\n", what, item,
	       (unsigned long long)pa, rd32(pa), w1 & 0xff, w1 >> 8, pids & 0xffff, pids >> 16, counts >> 16,
	       counts & 0xffff, rd32(pa + 16));
	for (uint32_t i = 0; i < (counts >> 16) && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char name[17];
		for (int k = 0; k < 16; k++)
			name[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		name[16] = 0;
		printf("  entry %u: %-16s value %08x\n", i, name, rd32(e + 16));
	}
}

/* ---- SMP2P outbound (Linux qcom_smp2p_alloc_outbound_item) and the APCS doorbell ---- */

#define APCS_IPC	0x17c0000cull	/* apss_shared + 12: write BIT(n) */
#define IPC_MODEM_SMP2P	14
#define IPC_MODEM_GLINK	12
#define SMP2P_OUT	428
#define SMP2P_IN	435

static void kick(unsigned bit)
{
	wr32(APCS_IPC, 1u << bit);
}

static void wr_name(uint64_t pa, const char *name)
{
	char n[16] = { 0 };
	strncpy(n, name, sizeof(n));
	for (int i = 0; i < 16; i += 4) {
		uint32_t w;
		memcpy(&w, n + i, 4);
		wr32(pa + i, w);
	}
}

static uint64_t smp2p_out_pa;

/* Our outbound item (Linux allocates it at probe, before the modem boots: the modem needs it). */
static int smp2p_create(void)
{
	uint64_t pa;
	if (smem_alloc(SMEM_HOST_MODEM, SMP2P_OUT, 20 + 16 * 20, &pa)) {
		fprintf(stderr, "smp2p: cannot allocate item %u\n", SMP2P_OUT);
		return -1;
	}
	if (rd32(pa) != 0x504d5324) {
		wr32(pa + 8, 0 | (1u << 16));		/* local pid 0, remote pid 1 */
		wr32(pa + 12, 16 | (1u << 16));		/* total 16 entries, 1 valid */
		wr32(pa + 16, 0);			/* flags */
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr32(pa + 0, 0x504d5324);		/* "$SMP" */
		__asm__ volatile("dsb sy" ::: "memory");
		wr32(pa + 4, 1 | (1u << 8));		/* version 1 last, features: SSR ack */
	}
	smp2p_out_pa = pa;
	kick(IPC_MODEM_SMP2P);
	return 0;
}

/* Address of the value of the modem's inbound entry NAME (0 = found). */
static int smp2p_in_entry(const char *name, uint64_t *va)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_MODEM, SMP2P_IN, &pa, &sz))
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char nm[17];
		for (int k = 0; k < 16; k++)
			nm[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		nm[16] = 0;
		if (!strcmp(nm, name)) {
			*va = e + 16;
			return 0;
		}
	}
	return -1;
}

static int smp2p_in_value(const char *name, uint32_t *v)
{
	uint64_t va;
	if (smp2p_in_entry(name, &va))
		return -1;
	*v = rd32(va);
	return 0;
}

/*
 * Keep the SMP2P side going: SSR ack (Linux qcom_smp2p_do_ssr_ack: after a
 * restart the modem flips RESTART_DONE, flags bit 0, and waits for the same
 * in our RESTART_ACK, bit 1), and report changes of the modem's state bits
 * (slave-kernel: 0 err-fatal, 1 ready, 2 handover, 3 stop-ack).
 */
static uint32_t modem_state = 0xffffffff;
static void smp2p_service(void)
{
	uint64_t ip;
	uint32_t sz, v;
	static uint64_t looked;
	if (looked && link_ms() - looked < 50)		/* relish82: its state, not its data: 20 times a second is plenty */
		return;
	looked = link_ms() + (link_ms() == 0);
	if (!smp2p_out_pa && smem_get(SMEM_HOST_MODEM, SMP2P_OUT, &smp2p_out_pa, &sz))
		return;
	if (smem_get(SMEM_HOST_MODEM, SMP2P_IN, &ip, &sz) == 0) {
		uint32_t want = (rd32(ip + 16) & 1) ? 2 : 0;
		if ((rd32(smp2p_out_pa + 16) & 2) != want) {
			wr32(smp2p_out_pa + 16, (rd32(smp2p_out_pa + 16) & ~2u) | want);
			kick(IPC_MODEM_SMP2P);
			printf("smp2p: restart %s\n", want ? "acked" : "ack cleared");
		}
	}
	if (smp2p_in_value("slave-kernel", &v) == 0 && v != modem_state) {
		printf("[%6llu] smp2p: modem state %x%s%s%s%s\n", (unsigned long long)link_ms(), v, v & 1 ? " ERR-FATAL" : "", v & 2 ? " ready" : "",
		       v & 4 ? " handover" : "", v & 8 ? " stop-ack" : "");
		modem_state = v;
	}
}

static int smp2p_init(void)
{
	if (smp2p_create())
		return -1;
	printf("smp2p: outbound item %u at %llx ready, modem kicked\n", SMP2P_OUT, (unsigned long long)smp2p_out_pa);
	for (int t = 0; t < 50; t++) {
		smp2p_service();
		usleep(100000);
	}
	smp2p_show("in", SMP2P_IN);
	return 0;
}

/* ---- AOSS QMP (Linux qcom_aoss.c): messages to the always-on processor ---- */

#define QMP_RAM		0x0c300000ull
#define IPC_AOSS	0
#define QMP_UP		0x0000ffffu

static int wait_eq(uint64_t pa, uint32_t want, int ms)
{
	for (int i = 0; i < ms; i++) {
		if (rd32(pa) == want)
			return 0;
		usleep(1000);
	}
	return -1;
}

static int qmp_open(void)
{
	if (rd32(QMP_RAM) != 0x4d41494c || rd32(QMP_RAM + 4) != 1) {
		fprintf(stderr, "qmp: magic %08x version %u\n", rd32(QMP_RAM), rd32(QMP_RAM + 4));
		return -1;
	}
	if (rd32(QMP_RAM + 0x24) == QMP_UP && rd32(QMP_RAM + 0x2c) == QMP_UP && rd32(QMP_RAM + 0x30) == QMP_UP)
		return 0;	/* already open */
	wr32(QMP_RAM + 0x10, rd32(QMP_RAM + 0x0c));	/* ack ucore link state */
	wr32(QMP_RAM + 0x24, QMP_UP);			/* mcore link up */
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x28, QMP_UP, 1000)) {
		fprintf(stderr, "qmp: link not acked\n");
		return -1;
	}
	wr32(QMP_RAM + 0x2c, QMP_UP);			/* mcore channel up */
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x14, QMP_UP, 1000)) {
		fprintf(stderr, "qmp: ucore channel not up\n");
		return -1;
	}
	wr32(QMP_RAM + 0x18, QMP_UP);			/* ack ucore channel */
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x30, QMP_UP, 1000)) {
		fprintf(stderr, "qmp: mcore channel not acked\n");
		return -1;
	}
	return 0;
}

static int qmp_send(const char *msg)
{
	if (qmp_open())
		return -1;
	uint32_t off = rd32(QMP_RAM + 0x38), buf[16] = { 0 };
	strncpy((char *)buf, msg, sizeof(buf) - 1);
	for (int i = 0; i < 16; i++)
		wr32(QMP_RAM + off + 4 + 4 * i, buf[i]);
	wr32(QMP_RAM + off, sizeof(buf));
	(void)rd32(QMP_RAM + off);
	kick(IPC_AOSS);
	int rc = wait_eq(QMP_RAM + off, 0, 1000);
	printf("qmp: \"%s\" -> %s\n", msg, rc ? "TIMEOUT" : "acked");
	return rc;
}

/* ---- modem boot: TrustZone PAS (Linux qcom_q6v5_pas + qcom_mdt_loader) ---- */

#define PAS_MODEM	4
#define MPSS_PA		0x8dc00000ull	/* flame modem_region */
#define MPSS_SIZE	mpss_size()	/* guacamole: modem_region is 0x9600000 (flame 0xb400000) */

/*
 * hotdogg (OnePlus 7T Pro 5G McLaren, 2026-11-28): its modem_region is 0x8dc00000 + 0x3200000 (live DT; the 5G
 * modem is an external SDX55, the SoC's own modem only carries WLAN and friends: hotdogg's modem.mdt loads
 * 0x8dc00000-0x90c00000), with pil_video_region right behind it at 0x90e00000. TrustZone's PAS memory setup must get
 * that region, not guacamole's 150 MiB. The board is the ADT's /sweet-board (mkadt.py --hotdogg); none = guacamole.
 */
/* 2026-11-29: milliseconds since wland started, for the "up: +N ms" timing lines (where Wi-Fi's boot time goes). */
static long up_ms(void)
{
	static struct timespec t0;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	if (!t0.tv_sec && !t0.tv_nsec)
		t0 = t;
	return (long)(t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
}

/*
 * 2026-11-29: /var/run/wland.radio-up holds this boot's kern.boottime (seconds) once WLFW and the radio are up.
 * btbridge waits for it before it pulses the WCN399x's enable: on hotdogg the SDX55 step makes Wi-Fi start
 * several seconds later than on guacamole, and btbridge's boot job reset the chip in the middle of it (no Wi-Fi,
 * no Bluetooth). The boot time keeps a file left from an earlier boot from counting.
 */
static void radio_up_mark(void)
{
	struct timeval bt;
	size_t len = sizeof(bt);
	if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0) != 0)
		return;
	FILE *f = fopen("/var/run/wland.radio-up.new", "w");
	if (!f)
		return;
	fprintf(f, "%ld\n", (long)bt.tv_sec);
	fclose(f);
	rename("/var/run/wland.radio-up.new", "/var/run/wland.radio-up");
}

static int is_hotdogg(void)
{
	static int board = -1;
	if (board >= 0)
		return board;
	board = 0;
	io_registry_entry_t e = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/sweet-board");
	if (e) {
		CFTypeRef b = IORegistryEntryCreateCFProperty(e, CFSTR("board"), kCFAllocatorDefault, 0);
		if (b && CFGetTypeID(b) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)b) >= 7 &&
		    !memcmp(CFDataGetBytePtr((CFDataRef)b), "hotdogg", 7))
			board = 1;
		if (b)
			CFRelease(b);
		IOObjectRelease(e);
	}
	return board;
}

static uint64_t mpss_size(void)
{
	return is_hotdogg() ? 0x03200000ull : 0x09600000ull;
}
#define FW_DIR		"/var/local/fw/modem"
#define SCM_PIL(cmd)	(0x42000000ull | (2u << 8) | (cmd))

static int64_t scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *r1)
{
	uint64_t x[8] = { SCM_PIL(cmd), arginfo, a, b, c, 0, 0, 0 };
	pm_smc(x);
	if (r1)
		*r1 = x[1];
	return (int64_t)x[0];
}

static uint8_t *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*len + 1);
	if (b && fread(b, 1, *len, f) != *len) {
		free(b);
		b = NULL;
	}
	fclose(f);
	return b;
}

struct phdr { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; };

/*
 * 2026-11-30: /var/run/wland.modem-up holds this boot's kern.boottime once the modem DSP said ready. A wland that finds
 * it was started again in the same boot (launchd, after a crash or a jetsam kill): the modem it booted is still running,
 * and a second PAS boot over it never got "ready" (no Wi-Fi until a reboot). So it is shut down through TrustZone
 * first (PAS_SHUTDOWN, as Linux's qcom_q6v5_pas stop) and booted again, which reloads its firmware and the WLAN firmware
 * with it. WLAND_NO_MODEM_RESTART=1 turns it off.
 */
#define MODEM_UP_MARK	"/var/run/wland.modem-up"
/* 2026-11-30: this boot by kern.bootsessionuuid. kern.boottime moves whenever the clock is set (XNU keeps uptime and
 * shifts boottime), and the clock is set from the network right after Wi-Fi first joins: the first reset from the
 * phone did not see its own boot's mark, booted the modem over the running one, and never got "ready". */
static long boot_seconds(void)
{
	struct timeval bt;
	size_t len = sizeof(bt);
	return sysctlbyname("kern.boottime", &bt, &len, NULL, 0) == 0 ? (long)bt.tv_sec : -1;
}

static int boot_id(char *out, size_t cap)
{
	size_t len = cap;
	if (sysctlbyname("kern.bootsessionuuid", out, &len, NULL, 0) == 0 && len > 1)
		return 0;
	struct timeval bt;
	len = sizeof(bt);
	if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0))
		return -1;
	snprintf(out, cap, "%ld", (long)bt.tv_sec);
	return 0;
}

static int modem_up_this_boot(void)
{
	char want[64] = "", have[64] = "";
	FILE *f = fopen(MODEM_UP_MARK, "r");
	if (!f)
		return 0;
	if (!fgets(have, sizeof(have), f))
		have[0] = 0;
	fclose(f);
	have[strcspn(have, "\n")] = 0;
	return boot_id(want, sizeof(want)) == 0 && want[0] && !strcmp(want, have);
}

static void modem_up_mark(void)
{
	char id[64];
	FILE *f = fopen(MODEM_UP_MARK ".new", "w");
	if (!f || boot_id(id, sizeof(id))) {
		if (f)
			fclose(f);
		printf("boot: could not write %s\n", MODEM_UP_MARK);
		return;
	}
	fprintf(f, "%s\n", id);
	fclose(f);
	rename(MODEM_UP_MARK ".new", MODEM_UP_MARK);
}

static void modem_stop_leftover(void)
{
	static int done;
	int reset = getenv("WLAND_RESET") != NULL;	/* set by on_reset for the wland it starts */
	if (done || (!reset && !modem_up_this_boot()) || getenv("WLAND_NO_MODEM_RESTART"))
		return;
	done = 1;
	/* 2026-11-30 (reset2: a bare PAS shutdown, then no "ready" from the reload): stop it as Linux does first
	 * (qcom_q6v5_request_stop: master-kernel bit 0 "stop", wait up to 5 s for slave-kernel bit 3 "stop-ack") */
	uint64_t op = 0;
	uint32_t osz, v = 0;
	if (smem_get(SMEM_HOST_MODEM, SMP2P_OUT, &op, &osz) == 0) {
		wr32(op + 36, rd32(op + 36) | 1);
		kick(IPC_MODEM_SMP2P);
		for (int t = 0; t < 50; t++) {
			if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 8))
				break;
			usleep(100000);
		}
		printf("boot: stop request -> %s (state %x)\n", (v & 8) ? "stop-ack" : "no ack in 5 s", v);
	}
	uint64_t r1 = 0;
	int64_t rc = scm(6, 1, PAS_MODEM, 0, 0, &r1);	/* PAS_SHUTDOWN */
	if (op) {
		wr32(op + 36, rd32(op + 36) & ~1u);	/* stop cleared for the next run (Linux: after the stop) */
		kick(IPC_MODEM_SMP2P);
	}
	printf("boot: the modem was left running by %s: PAS shutdown -> %lld/%llx\n",
	       reset ? "the wland before this reset" : "an earlier wland in this boot", (long long)rc, (unsigned long long)r1);
	qmp_send("{class: image, res: load_state, name: modem, val: off}");
	usleep(500000);
	unlink(MODEM_UP_MARK);
}

static int boot_modem(void)
{
	/* 1. proxy votes as downstream (vdd_cx/vdd_mss >= 385): the top levels */
	int ncx = levels("cx.lvl", 0), nmss = levels("mss.lvl", 0);
	uint64_t aux;
	uint32_t len, top_cx = 0, top_mss = 0;
	if (!cmddb_aux("cx.lvl", &aux, &len))
		for (uint32_t i = 0; i < len / 2; i++)
			if (aux16(aux, i))
				top_cx = i;
	if (!cmddb_aux("mss.lvl", &aux, &len))
		for (uint32_t i = 0; i < len / 2; i++)
			if (aux16(aux, i))
				top_mss = i;
	/*
	 * hotdogg (2026-11-28): its modem node's proxy votes are vdd_cx only (guacamole: "vdd_cx\0vdd_mss"); on the
	 * 5G McLaren the apps side never votes mss.lvl, and our vote there never completes (RPMh TCS timeout, the TCS
	 * quarantined, wland exit 1). Vote cx alone there, as its Linux does.
	 */
	const int vote_mss = !is_hotdogg();
	printf("boot: cx %d levels, mss %d levels: voting cx[%u]%s mss[%u]\n", ncx, nmss, top_cx,
	    vote_mss ? "" : ", not", top_mss);
	if (vote("cx.lvl", top_cx) || (vote_mss && vote("mss.lvl", top_mss)))
		return -1;

	modem_stop_leftover();

	/* 2. metadata: ELF header + program headers + hash segment */
	size_t mlen;
	uint8_t *mdt = slurp(FW_DIR "/modem.mdt", &mlen);
	if (!mdt) {
		fprintf(stderr, "boot: no %s/modem.mdt\n", FW_DIR);
		return -1;
	}
	uint32_t phoff, phnum = 0;
	memcpy(&phoff, mdt + 0x1c, 4);
	memcpy(&phnum, mdt + 0x2c, 2);
	struct phdr *ph = (struct phdr *)(mdt + phoff);
	int hash = -1;
	for (uint32_t i = 0; i < phnum; i++)
		if (((ph[i].flags >> 24) & 7) == 2)
			hash = (int)i;
	if (hash < 0) {
		fprintf(stderr, "boot: no hash segment\n");
		return -1;
	}
	size_t ehsz = phoff + 32ull * phnum, meta_len = ehsz + ph[hash].filesz;
	uint8_t *meta = malloc(meta_len);
	memcpy(meta, mdt, ehsz);
	if (ph[hash].offset + ph[hash].filesz <= mlen) {
		memcpy(meta + ehsz, mdt + ph[hash].offset, ph[hash].filesz);
	} else {
		char path[128];
		size_t hl;
		snprintf(path, sizeof(path), FW_DIR "/modem.b%02d", hash);
		uint8_t *h = slurp(path, &hl);
		if (!h || hl < ph[hash].filesz) {
			fprintf(stderr, "boot: hash segment %s missing\n", path);
			return -1;
		}
		memcpy(meta + ehsz, h, ph[hash].filesz);
		free(h);
	}
	uint64_t meta_pa = pm_alloc(meta_len, 0x1000);
	if (!meta_pa)
		return -1;
	pm_wr(meta_pa, meta, meta_len);
	uint64_t r1 = 0;
	int64_t rc = scm(1, 2 | (2u << 6), PAS_MODEM, meta_pa, 0, &r1);
	printf("boot: init image (%zu bytes metadata at %llx) -> %lld/%llx\n", meta_len, (unsigned long long)meta_pa,
	       (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;

	/* 3. memory setup for the relocatable image, then the segments at their addresses */
	rc = scm(2, 3, PAS_MODEM, MPSS_PA, MPSS_SIZE, &r1);
	printf("boot: mem setup %llx+%llx -> %lld/%llx\n", MPSS_PA, MPSS_SIZE, (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;
	uint64_t total = 0;
	static uint8_t zeros[0x10000];
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		uint64_t pa = ph[i].paddr;
		if (pa < MPSS_PA || pa + ph[i].memsz > MPSS_PA + MPSS_SIZE) {
			fprintf(stderr, "boot: segment %u at %llx outside the region\n", i, (unsigned long long)pa);
			return -1;
		}
		if (ph[i].filesz) {
			char path[128];
			size_t sl;
			snprintf(path, sizeof(path), FW_DIR "/modem.b%02u", i);
			uint8_t *seg = slurp(path, &sl);
			if (!seg || sl < ph[i].filesz) {
				fprintf(stderr, "boot: %s missing or short\n", path);
				return -1;
			}
			pm_wr(pa, seg, (ph[i].filesz + 3) & ~3u);
			free(seg);
			total += ph[i].filesz;
		}
		for (uint64_t o = (ph[i].filesz + 3) & ~3ull; o < ph[i].memsz; o += sizeof(zeros)) {
			uint64_t n = ph[i].memsz - o < sizeof(zeros) ? ph[i].memsz - o : sizeof(zeros);
			pm_wr(pa + o, zeros, (n + 3) & ~3ull);
		}
	}
	printf("boot: %llu bytes of segments loaded\n", (unsigned long long)total);

	/* 4. tell the AOP (Linux q6v5_prepare: before the Q6 runs), then authenticate and release reset */
	qmp_send("{class: image, res: load_state, name: modem, val: on}");
	/* a restart keeps the last run's state bits until the modem rewrites them: forget them */
	uint64_t ve;
	if (smp2p_in_entry("slave-kernel", &ve) == 0)
		wr32(ve, 0);
	modem_state = 0xffffffff;
	rc = scm(5, 1, PAS_MODEM, 0, 0, &r1);
	printf("boot: auth and reset -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;

	/* 5. wait for SMP2P in: "ready" (bit 1) from the modem */
	for (int t = 0; t < 300; t++) {
		uint32_t v;
		smp2p_service();
		/* after a crash the old entry still says ready + fatal until the modem rewrites it */
		if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 1)) {
			printf("boot: modem ready after %d00 ms\n", t);
			modem_up_mark();
			return 0;
		}
		usleep(100000);
	}
	printf("boot: no ready from the modem in 30 s\n");
	smp2p_show("in", 435);
	return -1;
}

static void net_cb(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	uint32_t w[5] = { 0 };
	memcpy(w, d, n < sizeof(w) ? n : sizeof(w));
	if (h->type == QRTR_TYPE_DATA) {
		if (h->confirm_rx)
			qrtr_resume_tx(h);
		if (h->dst_port == RMTFS_PORT) {
			rmtfs_handle(h, d, n);
			return;
		}
		if (h->dst_port == WLFW_PORT) {
			wlfw_handle(h, d, n);
			return;
		}
		if (h->dst_port == PDMAPPER_PORT) {
			pdmapper_handle(h, d, n);
			return;
		}
		if (h->dst_port == DMS_PORT) {
			dms_handle(h, d, n);	/* cell3: the IMEI for the kernel's baseband stand-in */
			return;
		}
		if (h->dst_port == GNSS_PORT) {
			gnss_handle(h, d, n);	/* gnss1: the modem's GNSS fixes for Location Services */
			return;
		}
		if (h->dst_port == TFTP_PORT || (h->dst_port >= TFTP_XFER_PORT0 && h->dst_port < TFTP_XFER_PORT0 + TFTP_XFERS)) {
			tftp_handle(h, d, n);
			return;
		}
		printf("qrtr: < DATA %u:%x -> %u:%x, %u bytes\n", h->src_node, h->src_port, h->dst_node, h->dst_port, n);
		return;
	}
	printf("[%6llu] qrtr: < ctrl type %u (cmd %u) from %u:%x: %x %x %x %x\n", (unsigned long long)link_ms(), h->type, w[0], h->src_node, h->src_port,
	       w[1], w[2], w[3], w[4]);
	if (w[0] == QRTR_TYPE_HELLO) {
		uint32_t hello[5] = { QRTR_TYPE_HELLO };	/* struct qrtr_ctrl_pkt: always 20 bytes */
		qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, h->src_node, QRTR_PORT_CTRL, hello, sizeof(hello));
	} else if (w[0] == QRTR_TYPE_NEW_SERVER) {
		printf("qrtr:   server service %#x instance %#x at %u:%x\n", w[1], w[2], w[3], w[4]);
		if (w[1] == WLFW_SERVICE)
			wlfw_new_server(w[3], w[4]);
		else if (w[1] == DMS_SERVICE)
			dms_new_server(w[3], w[4]);
		else if (w[1] == GNSS_SERVICE)
			gnss_new_server(w[3], w[4]);
	}
}

/*
 * The networks to join: "ssid=NAME" and "psk=PASSPHRASE" lines (on the phone only, never in a repo). Several
 * networks: one ssid= line each, its psk= after it (none = open); wland joins the strongest one it hears.
 */
#define WLAN_CONF	"/var/local/wlan.conf"
#define CONF_MAX	16
static struct { char ssid[33], psk[65]; unsigned fails; } conf[CONF_MAX];
static unsigned nconf;
static char conf_ssid[33];	/* nonzero when wlan.conf names at least one network (bridge/ipnet setup) */

static void read_conf(void)
{
	char line[128];
	FILE *f = fopen(WLAN_CONF, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "ssid=", 5) && nconf < CONF_MAX) {
			snprintf(conf[nconf].ssid, sizeof(conf[nconf].ssid), "%s", line + 5);
			conf[nconf].psk[0] = 0;
			conf[nconf].fails = 0;
			nconf++;
		} else if (!strncmp(line, "psk=", 4) && nconf > 0) {
			snprintf(conf[nconf - 1].psk, sizeof(conf[nconf - 1].psk), "%s", line + 4);
		}
	}
	fclose(f);
	for (unsigned i = 0; i < nconf; i++)
		printf("net: known network %u: '%s' (%s)\n", i, conf[i].ssid, conf[i].psk[0] ? "WPA2-PSK" : "open");
	if (nconf)
		snprintf(conf_ssid, sizeof(conf_ssid), "%s", conf[0].ssid);
}

/* the known network heard most strongly in the last minute, skipping ones that failed 3 times in a row; -1 none */
static int pick_conf(void)
{
	struct radio_bss b;
	int best = -1, best_rssi = -1000;
	for (unsigned i = 0; radio_heard(i, &b) == 0; i++) {
		if (b.age_ms > 60000)
			continue;
		for (unsigned k = 0; k < nconf; k++) {
			if (conf[k].fails >= 3 || strlen(conf[k].ssid) != b.ssid_len ||
			    memcmp(conf[k].ssid, b.ssid, b.ssid_len))
				continue;
			if (b.rssi > best_rssi) {
				best_rssi = b.rssi;
				best = (int)k;
			}
		}
	}
	if (best < 0) {
		for (unsigned k = 0; k < nconf; k++)
			conf[k].fails = 0;	/* nothing usable heard: give every network its chances again */
	}
	return best;
}

/*
 * Join after a scan and stay joined: the strongest known network heard; a failed try again after 5 s (a network
 * that failed 3 times in a row is skipped until nothing else is heard), with nothing known in range a fresh scan
 * every 30 s; a lost link (deauth, kickout, beacon miss, moving away) picks again after 3 s.
 */
static void join_poll(void)
{
	static int asked, joined, cur = -1;
	static uint64_t next;
	if (!nconf || !radio_scans() || bridge_joins)
		return;				/* (wifid has taken over: bridge.c) */
	uint64_t now = link_ms();
	int r = radio_join_result();
	if (asked) {
		if (r == -1)
			return;				/* running */
		asked = 0;
		if (r == 0) {
			joined = 1;
			conf[cur].fails = 0;
			return;
		}
		conf[cur].fails++;
		next = now + 5000;
		printf("[%6llu] net: join '%s' failed (%s), %u in a row\n", (unsigned long long)now, conf[cur].ssid,
		       strerror(r), conf[cur].fails);
		return;
	}
	if (joined) {
		if (r != ENOTCONN)
			return;
		joined = 0;
		next = now + 3000;
		printf("[%6llu] net: link lost, picking a network again in 3 s\n", (unsigned long long)now);
		return;
	}
	if (next && now < next)
		return;
	cur = pick_conf();
	if (cur < 0) {
		radio_rescan(1000);
		next = now + 30000;
		printf("[%6llu] net: no known network heard; scanning again\n", (unsigned long long)now);
		return;
	}
	r = radio_join(conf[cur].ssid, conf[cur].psk);
	printf("[%6llu] net: join '%s' -> %d\n", (unsigned long long)now, conf[cur].ssid, r);
	if (r == EINVAL || r == EIO) {
		printf("net: cannot join '%s' with its wlan.conf entry; skipped\n", conf[cur].ssid);
		conf[cur].fails = 3;
		next = now + 1000;
		return;
	}
	asked = 1;
}

static volatile sig_atomic_t drop_asked;

static void on_usr1(int sig)
{
	drop_asked = 1;
}

/*
 * 2026-11-30: reset from the phone (the WlandReset app, or `notify_post com.sweet.wland.reset`): notifyd sends
 * SIGUSR2, and wland starts over in the same process: every descriptor (/dev/wlan, /dev/pmem, ...) closes on exec,
 * so the kernel sees the radio side go and en0's link drop, and the new wland finds the modem it started this boot
 * and reloads it (modem_stop_leftover). Done from the handler itself, with only async-signal-safe calls, so it
 * works while the main loop is stuck too (fail6: wland hung behind a stalled modem). The com.sweet.wland job has
 * no KeepAlive, so exiting would leave no wland at all. WLAND_NO_RESET=1 does not listen.
 */
static char **wland_argv;
static int reset_reload;	/* WLAND_RESET_RELOAD=1, read before the signal can come (no getenv in a handler) */
static char **reset_envp;	/* environ + WLAND_RESET=1, built before the signal can come (execve is all the handler does) */
extern char **environ;
static void reset_env_build(void)
{
	size_t n = 0;
	while (environ[n])
		n++;
	reset_envp = calloc(n + 2, sizeof(char *));
	if (!reset_envp)
		return;
	size_t k = 0;
	for (size_t i = 0; i < n; i++)
		if (strncmp(environ[i], "WLAND_RESET=", 12))
			reset_envp[k++] = environ[i];
	reset_envp[k++] = "WLAND_RESET=1";
	reset_envp[k] = NULL;
}

static void on_reset(int sig)
{
	/* 2026-11-30 (reset3): a warm modem reload cannot work yet (after the SDX55 reset pulse its PCIe1 link is gone
	 * until the kernel trains it again), so a reset drops the link instead: wifid sees it gone and joins again
	 * (seconds, the modem untouched). WLAND_RESET_RELOAD=1 keeps the full reload for testing. */
	if (!reset_reload) {
		static const char d[] = "wland: reset asked (com.sweet.wland.reset): dropping the link, iOS joins again\n";
		write(1, d, sizeof(d) - 1);
		drop_asked = 1;
		return;
	}
	static const char m[] = "wland: reset asked (com.sweet.wland.reset): starting over, the modem is reloaded\n";
	write(1, m, sizeof(m) - 1);
	int ev = open("/var/local/wifi-events.log", O_WRONLY | O_APPEND);
	if (ev >= 0) {
		static const char e[] = "---- reset from the phone: wland starts over, the modem is reloaded\n";
		write(ev, e, sizeof(e) - 1);
		close(ev);
	}
	for (int fd = 3; fd < 1024; fd++)
		fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (wland_argv && reset_envp)
		execve("/var/local/bin/wland", wland_argv, reset_envp);
	else if (wland_argv)
		execv("/var/local/bin/wland", wland_argv);
	_exit(75);
}

/*
 * hotdogg 2026-11-30: launchd puts wland back in jetsam's idle band (0) whenever it thinks the job idle, over both the
 * job's JetsamProperties and wland's own call (JetsamEvents showed it at 0, idle, killed for vm-compressor-thrashing
 * while backboardd took ~10 GB). Set the band again every 2 s: one syscall.
 * hotdogg 2026-12-01: band 210 (JETSAM_PRIORITY_MAX), not 19. 19 was taken for JETSAM_PRIORITY_CRITICAL, but that is 190
 * on iOS 27 (kern_memorystatus.h): band 19 sits under background apps (30), the foreground app (100) and backboardd
 * (170), so jetsam still killed wland near the start of every shortage. 210 is above every system daemon: Wi-Fi goes last.
 */
#define WLAND_JETSAM_BAND 210
int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);
static void jetsam_keep(void)
{
	static time_t last;
	time_t now = time(NULL);
	if (now - last < 2 || getenv("WLAND_NO_JETSAM_KEEP"))
		return;
	last = now;
	struct { int32_t priority; uint64_t user_data; } pp = { WLAND_JETSAM_BAND, 0 };
	(void)memorystatus_control(2, getpid(), 0, &pp, sizeof(pp));
}

/*
 * 2026-11-30: the kernel's own Wi-Fi lines ("flame wifi: join -> N", "flame wlan: ..."), kept in /var/local/flame-kmsg.log
 * across reboots. When iOS says "unable to join" and only a reboot helps, there is no SSH to read the kernel log; this
 * keeps what iOS's join attempts got from the kernel (an errno such as ENOBUFS 55, ETIMEDOUT 60). Every 10 s, new lines
 * only (by their uptime stamp); the file is restarted past 1 MB.
 */
int proc_kmsgbuf(void *buffer, uint32_t buffersize);
static void kmsg_keep(void)
{
	static time_t last;
	static double newest = -1;
	static char buf[256 * 1024];
	time_t now = time(NULL);
	if (now - last < 10)
		return;
	last = now;
	int n = proc_kmsgbuf(buf, sizeof(buf) - 1);
	if (n <= 0)
		return;
	buf[n] = 0;
	FILE *f = NULL;
	double top = newest;
	for (char *line = buf, *nl; (nl = strchr(line, '\n')); line = nl + 1) {
		*nl = 0;
		double t = line[0] == '[' ? strtod(line + 1, NULL) : -1;
		if (t > newest && (strstr(line, "flame w") || strstr(line, "]: net: ") || strstr(line, "apple80211: ") || strstr(line, "SWEET PCIE") || strstr(line, "sweetmhi"))) {
			if (!f) {
				struct stat st;
				if (stat("/var/local/flame-kmsg.log", &st) == 0 && st.st_size > 1024 * 1024)
					rename("/var/local/flame-kmsg.log", "/var/local/flame-kmsg.log.old");
				f = fopen("/var/local/flame-kmsg.log", "a");
				if (!f)
					return;
				if (newest < 0)
					fprintf(f, "--- boot %ld\n", (long)boot_seconds());
			}
			fprintf(f, "%s\n", line);
		}
		if (t > top)
			top = t;
	}
	newest = top;
	if (f)
		fclose(f);
}

/*
 * 2026-11-30 (fail6, fail7, fail10: wland's last line each time 270-300 s into its run, then nothing: not even the
 * reset signal's line, so it sat inside a kernel call): a thread of its own that goes on when the main loop is stuck.
 * Every 2 s, /var/local/wland-watch.log gets: seconds since boot, how long ago the main loop last ran, the SDX55's
 * mdm2ap status/errfatal lines and the modem DSP's SMP2P state; a stuck main loop is said once per stall. The kernel
 * log copy (kmsg_keep) runs here too, so the kernel's lines around a stall are kept. WLAND_NO_WATCH=1: off.
 */
static volatile uint64_t loop_ms;
static void *watch_thread(void *arg)
{
	(void)arg;
	uint64_t said_stall = 0;
	int last_st = -1, last_ef = -1;
	uint32_t last_ms = 0xffffffff;
	for (unsigned tick = 0;; tick++) {
		sleep(2);
		uint64_t now = link_ms(), age = loop_ms && now > loop_ms ? now - loop_ms : 0;
		int st = -1, ef = -1;
		if (is_hotdogg())
			mdm_lines(&st, &ef);
		uint32_t ms = 0xffffffff;
		smp2p_in_value("slave-kernel", &ms);
		int change = st != last_st || ef != last_ef || ms != last_ms;
		int stuck = age > 10000;
		if (change || stuck != (said_stall != 0) || tick % 15 == 0) {
			struct stat ws;
			if (stat("/var/local/wland-watch.log", &ws) == 0 && ws.st_size > 1024 * 1024)
				rename("/var/local/wland-watch.log", "/var/local/wland-watch.log.old");
			FILE *f = fopen("/var/local/wland-watch.log", "a");
			if (f) {
				struct timespec up;
				clock_gettime(CLOCK_MONOTONIC_RAW, &up);
				fprintf(f, "%ld up %lds wland %llus: main loop %llu ms ago%s, sdx55 status %d errfatal %d, modem %x\n",
					(long)time(NULL), (long)up.tv_sec, (unsigned long long)(now / 1000), (unsigned long long)age,
					stuck ? " (STUCK)" : "", st, ef, ms);
				fclose(f);
			}
			last_st = st, last_ef = ef, last_ms = ms;
			said_stall = stuck ? now : 0;
		}
		if (tick % 5 == 0)
			kmsg_keep();
	}
	return NULL;
}

static void watch_start(void)
{
	pthread_t t;
	if (getenv("WLAND_NO_WATCH") || pthread_create(&t, NULL, watch_thread, NULL))
		return;
	pthread_detach(t);
}

static void net_idle(void)
{
	loop_ms = link_ms();
	jetsam_keep();
	if (drop_asked) {
		drop_asked = 0;
		radio_disconnect();
	}
	smp2p_service();
	radio_poll();
	ipnet_poll();
	bridge_poll();
	join_poll();
	gnss_poll();
}

/*
 * relish83: once everything runs: the main supplies from their start-up vote (boot_modem) down to nominal, as Linux drops its proxy
 * votes, and on hotdogg our end of the link to the SDX55 off (~80 mA), which nothing uses after its SBL; the kernel turns it on again by
 * itself when it is needed (kern.sweet_pcie1_can_rest). Since 2026-12-27 the SDX55 gets its own firmware first (mdm_rest in mdm.c). /var/local/modem-test (helpers-install.sh --modem-test) keeps it on for one
 * boot, for `wland mdm-fw`.
 */
static void rest_after_start(void)
{
	static const char *const rail[] = { "cx.lvl", "mx.lvl" };
	uint64_t aux;
	uint32_t len;
	for (int k = 0; k < 2; k++) {
		uint32_t i = 0;
		if (cmddb_aux(rail[k], &aux, &len) || len < 4)
			continue;
		while (i + 1 < len / 2 && aux16(aux, i) < 256)
			i++;
		vote(rail[k], i);
	}
	if (!is_hotdogg())
		return;
	if (unlink("/var/local/modem-test") == 0) {
		printf("up: the link to the SDX55 stays on this time (modem-test)\n");
		return;
	}
	int can = 0;
	size_t n = sizeof(can);
	if (sysctlbyname("kern.sweet_pcie1_can_rest", &can, &n, NULL, 0) != 0 || !can)
		return;
	/* kernels before relish92 cannot put a running modem to rest: there only the link goes */
	if (sysctlbyname("kern.sweet_pcie1_rest", &can, &n, NULL, 0) != 0) {
		mdm_link_off();
		return;
	}
	extern char **environ;
	char *v[] = { "/var/local/bin/wland", "mdm-rest", NULL };
	pid_t pid;
	int e = posix_spawn(&pid, v[0], NULL, NULL, v, environ);
	if (e) {
		printf("up: mdm-rest: %s\n", strerror(e));
		mdm_link_off();
	} else
		printf("up: the 5G modem gets its own firmware, then rests (pid %d)\n", (int)pid);
}

static int net(unsigned secs)
{
	if (getenv("WLAND_VERBOSE"))
		verbose_link = atoi(getenv("WLAND_VERBOSE"));
	link_idle = net_idle;
	signal(SIGUSR1, on_usr1);
	signal(SIGCHLD, SIG_IGN);	/* netsvc children (ipnet.c) reap themselves */
	log_cap();
	watch_start();
	if (!getenv("WLAND_NO_RESET")) {
		int tok;
		reset_env_build();
		reset_reload = getenv("WLAND_RESET_RELOAD") != NULL;
		signal(SIGUSR2, on_reset);
		sigset_t ss;
		sigemptyset(&ss);
		sigaddset(&ss, SIGUSR2);
		sigprocmask(SIG_UNBLOCK, &ss, NULL);	/* exec keeps the mask: the handler's own exec left it blocked */
		printf("net: reset on com.sweet.wland.reset -> %u\n", notify_register_signal("com.sweet.wland.reset", SIGUSR2, &tok));
	}
	if (link_up(net_cb, 5000))
		return -1;
	(void)link_irqs(NULL, 0);
	if (rmtfs_init())
		printf("net: no rmtfs\n");
	if (pdmapper_init() || tftp_init())
		printf("net: no pd-mapper/tftp\n");
	read_conf();
	uint64_t end = link_ms() + (uint64_t)secs * 1000, stats = link_ms() + 30000;
	int prio_end = 0;
	uint64_t radio_ms = 0;		/* when the radio came up; 0: not yet, or seen to */
	while (!secs || link_ms() < end) {
		link_poll(prio_end && pm_display_off() ? 400 : 100);
		if (!prio_end && link_ms() > 90000) {	/* no radio by now: do not keep the boot priority for good */
			prio_end = 1;
			boot_prio("net", 0);
		}
		struct timespec up;
		if (radio_ms && link_ms() > radio_ms + 30000 && clock_gettime(CLOCK_MONOTONIC, &up) == 0 && up.tv_sec > 90) {
			radio_ms = 0;
			rest_after_start();
		}
		if (link_ms() > stats) {
			radio_stats();
			stats = link_ms() + 30000;
		}
		if (!wlfw_pending())
			continue;
		if (wlfw_start()) {
			printf("net: WLFW bring-up failed\n");
			boot_prio("net", 0);
		} else if (!getenv("WLAND_NO_RADIO")) {
			delay_ms(100);	/* topaz: only after mission mode; before it a CE access hangs the bus */
			int radio_failed = radio_start();
			boot_prio("net", 0);
			if (!radio_failed)
				pm_direct_on("wland: WLFW and radio up");	/* steady-state ring polling only */
			if (!radio_failed) {
				radio_up_mark();
				radio_ms = link_ms();
				printf("up: +%ld ms Wi-Fi radio up (wifid joins from here)\n", up_ms());
			}		/* btbridge waits for this (see radio_up_mark) */
			if (radio_failed)
				printf("net: radio start failed\n");
			else if (!no_bridge() && bridge_open() == 0)
				bridge_joins = 1;	/* guacamole: wifid joins (its saved networks); our own wlan.conf
							 * join before it showed as an "insecure network" (wifi28) */
			else if (conf_ssid[0] && ipnet_init())
				printf("net: no utun: joining without IP\n");
		}
	}
	radio_summary();
	radio_stats();
	return 0;
}

/* everything `up` does, from a fresh boot */
static int auto_memlimit(void);

static int up(unsigned secs)
{
	/* guacamole: run from autorun.sh too, so raise the jetsam limit here, not only in auto */
	(void)up_ms();
	printf("wland up: memory limit 2048 MB -> %d\n", auto_memlimit());
	boot_prio("up", 1);		/* until the radio is up, or did not come up (net) */
	if (smmu_wlan_identity())
		printf("up: no WLAN SMMU stream: the radio will not start\n");
	/*
	 * hotdogg: WLAN needs the SDX55 (5G modem) running. Proven on Android 2026-11-29: with the SDX55 node removed from
	 * the DT overlay, OOS12's icnss gets the same CAP error 119 ("RF card not present"). Power it, then load it (mdm.c:
	 * SBL over BHI, then Sahara; needs the kernel's PCIe1 bring-up, sweetpcie1dma=1).
	 */
	/* 2026-11-30: a reset from the phone reloads the SDX55 too (reset pulse, SBL over BHI), as at boot: the modem DSP
	 * did not come up again beside an SDX55 left from the run before (reset1, reset2); mdm_power_on pulses the reset
	 * even with ap2mdm already high when WLAND_RESET is set */
	const int sdx = is_hotdogg();
	if (getenv("WLAND_RESET"))
		modem_stop_leftover();	/* the modem DSP down first, then the SDX55 under it, then both up as at boot */
	if (sdx && mdm_power_on())
		printf("up: SDX55 power-on failed, going on without it\n");
	if (sdx)
		printf("up: +%ld ms SDX55 powered\n", up_ms());
	if (sdx && mdm_load_sbl())
		printf("up: SDX55 not loaded, going on without it\n");
	if (is_hotdogg())
		printf("up: +%ld ms SDX55 step done\n", up_ms());
	if (wlan_power())
		return 1;
	if (is_hotdogg())
		mdm_vregs();
	printf("up: +%ld ms WLAN rails on, booting the modem DSP\n", up_ms());
	if (smp2p_create() || boot_modem())
		return 1;
	printf("up: +%ld ms modem DSP started\n", up_ms());
	return net(secs) ? 1 : 0;
}

/*
 * The boot job: `up 0` at most once per phone boot (a second modem boot in the same phone boot is untested and
 * MSA/rmtfs hangs wedge a CPU), unless switched off. stdout/stderr go to /var/local/wland.log.
 */
#define WLAND_LOG	"/var/local/wland.log"
#define WLAND_STAMP	"/var/local/wland.boot"
/* libsystem_kernel: jetsam control (root may change its own limits); MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES */
int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);
struct memlimit_properties { int32_t active; uint32_t active_attr; int32_t inactive; uint32_t inactive_attr; };

static int auto_memlimit(void)
{
	/* launchd's per-process limit for a job killed us while the modem firmware loaded (jetsam reason 7) */
	struct memlimit_properties ml = { 2048, 0, 2048, 0 };
	int rc = memorystatus_control(7, getpid(), 0, &ml, sizeof(ml));
	/*
	 * hotdogg 2026-11-30: out of the idle band. launchd starts wland as an idle daemon (jetsam band 0), the first band
	 * killed under memory pressure: backboardd grew to ~10 GB resident and jetsam killed wland ("vm-compressor-
	 * thrashing"), and a wland started again cannot bring the modem DSP up a second time, so Wi-Fi was gone until a
	 * reboot. WLAND_JETSAM_BAND (210, JETSAM_PRIORITY_MAX) through MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES (2).
	 */
	struct { int32_t priority; uint64_t user_data; } pp = { WLAND_JETSAM_BAND, 0 };
	int prc = memorystatus_control(2, getpid(), 0, &pp, sizeof(pp));
	printf("wland: jetsam priority %d -> %d\n", WLAND_JETSAM_BAND, prc);
	return rc;
}

static int auto_up(void)
{
	int mrc = auto_memlimit();
	char args[1024] = "";
	size_t n = sizeof(args) - 1;
	sysctlbyname("kern.bootargs", args, &n, NULL, 0);
	if (!access("/var/local/wland.off", F_OK) || strstr(args, "sweetwifi=0")) {
		fprintf(stderr, "wland: off (/var/local/wland.off or sweetwifi=0)\n");
		return 0;
	}
	struct timeval bt = { 0 };
	n = sizeof(bt);
	sysctlbyname("kern.boottime", &bt, &n, NULL, 0);
	char stamp[32] = "", now[32];
	snprintf(now, sizeof(now), "%ld\n", (long)bt.tv_sec);
	FILE *f = fopen(WLAND_STAMP, "r");
	if (f) {
		if (!fgets(stamp, sizeof(stamp), f))
			stamp[0] = 0;
		fclose(f);
	}
	if (!strcmp(stamp, now)) {
		fprintf(stderr, "wland: already started in this boot\n");
		return 1;
	}
	if ((f = fopen(WLAND_STAMP, "w"))) {
		fputs(now, f);
		fclose(f);
	}
	rename(WLAND_LOG, WLAND_LOG ".prev");
	if (freopen(WLAND_LOG, "a", stdout))
		dup2(fileno(stdout), 2);
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("wland auto: boot %ld, memory limit 2048 MB -> %d\n", (long)bt.tv_sec, mrc);
	return up(0);
}

/*
 * 2026-11-28 (hotdogg bring-up): stdout and stderr also go to /dev/null, one whole line per write, so that with
 * boot-arg sweetnull=...,wland the kernel copies them into its log ring (bsd/dev/mem.c sweet_null_tee, "|wland|
 * text"), readable over EDL when Wi-Fi itself is what does not work. The file (StandardOutPath) still gets every
 * byte at once, unbuffered, as before.
 */
static int null_fd = -1;
struct tee { int fd; size_t n; char line[512]; };
static struct tee tee_out = { 1 }, tee_err = { 2 };

static int tee_write(void *cookie, const char *buf, int len)
{
	struct tee *t = cookie;
	(void)write(t->fd, buf, (size_t)len);
	for (int i = 0; i < len; i++) {
		if (t->n < sizeof(t->line))
			t->line[t->n++] = buf[i];
		if (buf[i] == '\n' || t->n == sizeof(t->line)) {
			(void)write(null_fd, t->line, t->n);
			t->n = 0;
		}
	}
	return len;
}

int main(int argc, char **argv)
{
	wland_argv = argv;
	if (argc < 2) {
		fprintf(stderr, "usage: wland smem | smp2p | vote RES LVL | levels RES | boot\n");
		return 2;
	}
	null_fd = open("/dev/null", O_WRONLY);
	FILE *o = null_fd < 0 ? NULL : funopen(&tee_out, NULL, tee_write, NULL, NULL);
	FILE *e = null_fd < 0 ? NULL : funopen(&tee_err, NULL, tee_write, NULL, NULL);
	if (o && e) {
		stdout = o;
		stderr = e;
	}
	setvbuf(stdout, NULL, _IONBF, 0);	/* a stalled bus access must not swallow the output */
	setvbuf(stderr, NULL, _IONBF, 0);
	/*
	 * hotdogg (2026-11-28): its 2023 WLAN firmware accepts ath10k's HOST_CAP (guacamole's answers NOT_SUPPORTED)
	 * and then refuses CAP (QMI error 119): send what its own icnss sends, which never includes HOST_CAP.
	 */
	if (is_hotdogg()) {
		setenv("WLFW_NO_HOSTCAP", "1", 0);
		/*
		 * hotdogg's board file (2026-11-29): Android loads /mnt/vendor/persist/bdwlan.bin, whose md5
		 * (ro.vendor.oplus.wifi.bdfver f08240f6...) is the modem image's 2bdwlan.t0a, not guacamole's bdwlan.b0e:
		 * with b0e the join and WPA2 work but DHCP never gets an answer.
		 */
		setenv("WLFW_BDF", "2bdwlan.t0a", 0);
	}
	pm_init();
	if (!strcmp(argv[1], "gps5g"))
		return gps5g(argc > 2 ? argv[2] : NULL);
	if (smem_init())
		return 1;
	const char *c = argv[1];
	if (!strcmp(c, "smem")) {
		smem_dump();
	} else if (!strcmp(c, "smp2p")) {
		smp2p_show("in", 435);	/* qcom,smem = <435>, <428>: inbound, outbound */
		smp2p_show("out", 428);
	} else if (!strcmp(c, "levels") && argc > 2) {
		levels(argv[2], 1);
	} else if (!strcmp(c, "qmp") && argc > 2) {
		return qmp_send(argv[2]) ? 1 : 0;
	} else if (!strcmp(c, "smp2p-init")) {
		return smp2p_init() ? 1 : 0;
	} else if (!strcmp(c, "shutdown")) {
		uint64_t r1 = 0;
		int64_t rc = scm(6, 1, PAS_MODEM, 0, 0, &r1);	/* PAS_SHUTDOWN */
		printf("shutdown -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
		return rc ? 1 : 0;
	} else if (!strcmp(c, "items")) {
		smem_list();
	} else if (!strcmp(c, "item") && argc > 2) {
		uint64_t pa;
		uint32_t sz;
		unsigned host = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : SMEM_HOST_MODEM;
		if (smem_get(host, (unsigned)atoi(argv[2]), &pa, &sz)) {
			printf("item %s: not found\n", argv[2]);
			return 1;
		}
		printf("item %s: pa %llx size %u\n", argv[2], (unsigned long long)pa, sz);
		for (uint32_t o = 0; o < sz && o < 4096; o += 16) {
			uint8_t b[16];
			for (int k = 0; k < 16; k += 4) {
				uint32_t w = rd32(pa + o + k);
				memcpy(b + k, &w, 4);
			}
			printf("%04x:", o);
			for (int k = 0; k < 16; k++)
				printf(" %02x", b[k]);
			printf("  ");
			for (int k = 0; k < 16; k++)
				putchar(b[k] >= 32 && b[k] < 127 ? b[k] : '.');
			printf("\n");
		}
	} else if (!strcmp(c, "net")) {
		return net(argc > 2 ? (unsigned)atoi(argv[2]) : 10) ? 1 : 0;
	} else if (!strcmp(c, "auto")) {
		return auto_up();
	} else if (!strcmp(c, "up")) {
		/* everything from a fresh phone boot: SMP2P, the modem, GLINK + QRTR; the WLAN SMMU stream first */
		return up(argc > 2 ? (unsigned)atoi(argv[2]) : 20);
	} else if (!strcmp(c, "smmu")) {
		return smmu_wlan_identity() ? 1 : 0;
	} else if (!strcmp(c, "cmddb")) {
		cmddb_list();
	} else if (!strcmp(c, "mdm")) {
		return mdm_power_on() ? 1 : 0;
	} else if (!strcmp(c, "mdm-fw")) {
		return mdm_firmware(0) ? 1 : 0;
	} else if (!strcmp(c, "mdm-rest")) {
		return mdm_rest() ? 1 : 0;
	} else if (!strcmp(c, "mdm-lines")) {
		int st, ef;
		mdm_lines(&st, &ef);
		/* PCIe1 WAKE#, GPIO 104 (north): low when it wants its link back */
		printf("mdm: its lines: status %d (1: alive), errfatal %d (1: it crashed), wake %d (0: it wants its link)\n", st, ef,
		    (int)(rd32(0x3900000ull + 104 * 0x1000ull + 4) & 1));
		return 0;
	} else if (!strcmp(c, "pcie1-off")) {
		return mdm_link_off() ? 1 : 0;
	} else if (!strcmp(c, "level") && argc > 3) {
		/* a rail's lowest level of at least CORNER (256 nominal, 385: the DSPs' start) */
		uint64_t aux;
		uint32_t len, i = 0, min = (uint32_t)strtoul(argv[3], NULL, 0);
		if (cmddb_aux(argv[2], &aux, &len) || len < 4)
			return 1;
		while (i + 1 < len / 2 && aux16(aux, i) < min)
			i++;
		printf("%s [%u]=%u: ", argv[2], i, aux16(aux, i));
		return vote(argv[2], i) ? 1 : 0;
	} else if (!strcmp(c, "mdm-off")) {
		return mdm_power_off() ? 1 : 0;
	} else if (!strcmp(c, "vregs")) {
		mdm_vregs();
	} else if (!strcmp(c, "mdm-sbl")) {
		return mdm_load_sbl() ? 1 : 0;
	} else if (!strcmp(c, "wlan-power")) {
		return wlan_power() ? 1 : 0;
	} else if (!strcmp(c, "boot")) {
		return boot_modem() ? 1 : 0;
	} else if (!strcmp(c, "bcm") && argc > 3) {
		/* a BCM (bus) vote: x = average, y = peak, in the BCM's own units (0x3fff = its top level); commit + valid */
		uint32_t x = (uint32_t)strtoul(argv[2 + 1], NULL, 0) & 0x3fff, y = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 0) & 0x3fff : x;
		uint32_t off[1] = { 0 }, val[1] = { 1u << 30 | 1u << 29 | x << 14 | y };
		int rc = pm_rpmh(argv[2], 1, off, val);
		printf("bcm %s x %#x y %#x (%#x) -> %d\n", argv[2], x, y, val[0], rc);
		return rc ? 1 : 0;
	} else if (!strcmp(c, "vote") && argc > 3) {
		return vote(argv[2], (uint32_t)strtoul(argv[3], NULL, 0)) ? 1 : 0;
	} else {
		fprintf(stderr, "wland: unknown command\n");
		return 2;
	}
	return 0;
}
