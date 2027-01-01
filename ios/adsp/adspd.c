/*
 * adspd: the audio DSP (ADSP, "lpass") of guacamole (SM8150) from userland
 * over /dev/pmem, the way userland/wland brings up the modem: power vote,
 * TrustZone PAS boot of the firmware (modem_b image/adsp.*), SMP2P, then the
 * GLINK edge with two channels: IPCRTR (QRTR: pd-mapper for the ADSP's
 * protection domains) and apr_audio_svc (APR, Linux sound/soc/qcom/qdsp6:
 * q6core, later q6afe/q6asm/q6adm).
 *
 * Board facts (live DT of the stock firmware): PAS id 1, pil_adsp_region
 * 0x8be00000 + 0x1e00000, SMEM host / remote pid 2, SMP2P items 443 in and
 * 429 out with APCS IPC bit 10, GLINK IPC bit 8, vdd_cx >= 385, AOP signal.
 *
 *   adspd boot              power vote + PAS boot + wait for ready
 *   adspd up [SECS]         boot (unless running), GLINK + QRTR + pd-mapper, APR q6core queries, then poll SECS
 *   adspd afe [SECS]        boot (ADSP must be off), then the speakers' AFE port (QUAT MI2S RX) with its clocks for SECS
 *   adspd serve             boot once, then commands through /var/local/adspd.cmd (see serve())
 *   adspd shutdown          graceful stop (force-stop, stop-ack) + PAS shutdown
 *   adspd smp2p             the ADSP's SMP2P state
 * Firmware: /var/local/fw/adsp/adsp.mdt + adsp.bNN (lower case).
 */
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <dirent.h>
#include "dsplock.h"
#include "smmulock.h"
#include "bootprio.h"
#include "logcap.h"
#include "edge.h"
#include "../audio/sweetpcm.h"
#include "../wland/link.h"
#include "../wland/pmem.h"
#include "../wland/qmi.h"
#include "../wland/smem.h"

#ifdef SLPI
/*
 * 2026-11-30: the same program built with -DSLPI is slpid, for the sensor DSP (SLPI, "ssc", the step to sensors).
 * hotdogg's live DT: qcom,ssc@5c00000 PAS id 12, pil_slpi_region 0x91300000 + 0x1500000, vdd_cx and vdd_mx >= 385,
 * AOP signal; qcom,smp2p-dsps SMEM items 481 in / 430 out, remote pid 3, APCS IPC bit 26; GLINK edge "dsps"
 * (IPCRTR, fastrpcglink-apps-dsp) with IPC bit 24. Firmware: modem_a's image/slpi.* (backup/hotdogg-fw/modem-all).
 *   slpid boot | up [SECS] | shutdown | smp2p     (up: boot, GLINK IPCRTR, QRTR: which services the SLPI offers)
 */
#define HOST_ADSP	3
#define PAS_ADSP	12
/* pil_slpi_region from each phone's live DT: the 7 Pro's (guacamole: no /sweet-board) is 0x97700000 + 0x1400000, where
 * hotdogg's address is the middle of its running modem's memory */
#define ADSP_PA		(board_hotdogg() ? 0x91300000ull : 0x97700000ull)
#define ADSP_SIZE	(board_hotdogg() ? 0x01500000ull : 0x01400000ull)
/* kern.sweet_board (relish67+); an older kernel without it only ever ran slpid on hotdogg */
static int board_hotdogg(void)
{
	static int b = -1;
	if (b < 0) {
		char n[32] = "";
		size_t l = sizeof(n) - 1;
		b = sysctlbyname("kern.sweet_board", n, &l, NULL, 0) != 0 || strcmp(n, "hotdogg") == 0;
	}
	return b;
}
#define FW_DIR		"/var/local/fw/modem-all"
#define DSP_NAME	"slpi"
#define IPC_SMP2P	26
#define IPC_GLINK	24
#define SMP2P_IN	481
#define SMP2P_OUT	430
#else
#define HOST_ADSP	2
#define PAS_ADSP	1
#define ADSP_PA		0x8be00000ull
#define ADSP_SIZE	0x01e00000ull
#define FW_DIR		"/var/local/fw/adsp"
#define DSP_NAME	"adsp"
#define IPC_SMP2P	10
#define IPC_GLINK	8
#define SMP2P_IN	443
#define SMP2P_OUT	429
#endif
#define APCS_IPC	0x17c0000cull
#define SCM_PIL(cmd)	(0x42000000ull | (2u << 8) | (cmd))

static void kick(unsigned bit)
{
	wr32(APCS_IPC, 1u << bit);
}

/* ---- cmd-db + RPMh ARC vote (as wland) ---- */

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

/* the lowest level index whose hlvl is at least min */
static int vote_at_least(const char *res, uint32_t min)
{
	uint64_t aux;
	uint32_t len, idx = 0;
	if (cmddb_aux(res, &aux, &len))
		return -1;
	for (uint32_t i = 0; i < len / 2; i++) {
		idx = i;
		if (aux16(aux, i) >= min)
			break;
	}
	uint32_t off[1] = { 0 }, val[1] = { idx };
	int rc = pm_rpmh(res, 1, off, val);
	printf("vote %s [%u] (%u) -> %d\n", res, idx, aux16(aux, idx), rc);
	return rc;
}

/* ---- AOSS QMP (as wland) ---- */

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
	if (rd32(QMP_RAM) != 0x4d41494c || rd32(QMP_RAM + 4) != 1)
		return -1;
	if (rd32(QMP_RAM + 0x24) == QMP_UP && rd32(QMP_RAM + 0x2c) == QMP_UP && rd32(QMP_RAM + 0x30) == QMP_UP)
		return 0;
	wr32(QMP_RAM + 0x10, rd32(QMP_RAM + 0x0c));
	wr32(QMP_RAM + 0x24, QMP_UP);
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x28, QMP_UP, 1000))
		return -1;
	wr32(QMP_RAM + 0x2c, QMP_UP);
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x14, QMP_UP, 1000))
		return -1;
	wr32(QMP_RAM + 0x18, QMP_UP);
	kick(IPC_AOSS);
	return wait_eq(QMP_RAM + 0x30, QMP_UP, 1000);
}

static int qmp_send(const char *msg)
{
	if (qmp_open()) {
		printf("qmp: link not up\n");
		return -1;
	}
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

/* ---- SMP2P with the ADSP ---- */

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

static uint64_t smp2p_out;
static uint32_t adsp_state = 0xffffffff;

static int smp2p_create(void)
{
	uint64_t pa;
	if (smem_alloc(HOST_ADSP, SMP2P_OUT, 20 + 16 * 20, &pa)) {
		fprintf(stderr, "smp2p: cannot allocate item %u\n", SMP2P_OUT);
		return -1;
	}
	if (rd32(pa) != 0x504d5324) {
		wr32(pa + 8, 0 | (2u << 16));		/* local pid 0, remote pid 2 */
		wr32(pa + 12, 16 | (1u << 16));		/* 16 entries, 1 valid */
		wr32(pa + 16, 0);
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr32(pa + 0, 0x504d5324);
		__asm__ volatile("dsb sy" ::: "memory");
		wr32(pa + 4, 1 | (1u << 8));		/* version 1, features: SSR ack */
	}
	smp2p_out = pa;
	kick(IPC_SMP2P);
	return 0;
}

/* address of the value of the ADSP's inbound entry NAME (0 = found) */
static int smp2p_in_entry(const char *name, uint64_t *va)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(HOST_ADSP, SMP2P_IN, &pa, &sz))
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

/* a stopped ADSP leaves its last state bits (ready) until it runs again: forget them (as wland for the modem) */
static void smp2p_forget(void)
{
	uint64_t va;
	if (smp2p_in_entry("slave-kernel", &va) == 0)
		wr32(va, 0);
	adsp_state = 0xffffffff;
}

static int smp2p_in_value(const char *name, uint32_t *v)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(HOST_ADSP, SMP2P_IN, &pa, &sz))
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char nm[17];
		for (int k = 0; k < 16; k++)
			nm[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		nm[16] = 0;
		if (!strcmp(nm, name)) {
			*v = rd32(e + 16);
			return 0;
		}
	}
	return -1;
}

static void smp2p_show(void)
{
	uint64_t pa;
	uint32_t sz;
	for (int k = 0; k < 2; k++) {
		unsigned item = k ? SMP2P_OUT : SMP2P_IN;
		if (smem_get(HOST_ADSP, item, &pa, &sz)) {
			printf("smp2p %s (item %u): absent\n", k ? "out" : "in", item);
			continue;
		}
		uint32_t counts = rd32(pa + 12);
		printf("smp2p %s (item %u): magic %08x pids %x entries %u flags %x\n", k ? "out" : "in", item, rd32(pa),
		       rd32(pa + 8), counts >> 16, rd32(pa + 16));
		for (uint32_t i = 0; i < (counts >> 16) && i < 16; i++) {
			uint64_t e = pa + 20 + 20ull * i;
			char nm[17];
			for (int j = 0; j < 16; j++)
				nm[j] = (char)(rd32(e + (j & ~3)) >> (8 * (j & 3)));
			nm[16] = 0;
			printf("  %-16s %08x\n", nm, rd32(e + 16));
		}
	}
}

#ifdef SLPI
static void smmu_faults(const char *when);
#endif

static void smp2p_service(void)
{
	uint64_t ip;
	uint32_t sz, v;
	static uint64_t looked;
	if (!smp2p_out || (looked && edge_ms() - looked < 50))	/* its state, not its data: 20 times a second is plenty */
		return;
	looked = edge_ms() + (edge_ms() == 0);
	if (smem_get(HOST_ADSP, SMP2P_IN, &ip, &sz) == 0) {
		uint32_t want = (rd32(ip + 16) & 1) ? 2 : 0;
		if ((rd32(smp2p_out + 16) & 2) != want) {
			wr32(smp2p_out + 16, (rd32(smp2p_out + 16) & ~2u) | want);
			kick(IPC_SMP2P);
		}
	}
	if (smp2p_in_value("slave-kernel", &v) == 0 && v != adsp_state) {
		printf("[%6llu] smp2p: adsp state %x%s%s%s\n", (unsigned long long)edge_ms(), v, v & 1 ? " ERR-FATAL" : "",
		       v & 2 ? " ready" : "", v & 8 ? " stop-ack" : "");
		adsp_state = v;
#ifdef SLPI
		if (v & 1)
			smmu_faults("ERR-FATAL");	/* what the SLPI touched last, if the SMMU refused it */
#endif
	}
}

/* ---- PAS boot (Linux qcom_q6v5_pas + qcom_mdt_loader, as wland's modem) ---- */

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
	uint8_t *b = malloc(*len + 4);
	if (b && fread(b, 1, *len, f) != *len) {
		free(b);
		b = NULL;
	}
	fclose(f);
	return b;
}

struct phdr { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; };

static int adsp_running(void)
{
	uint32_t v;
	return smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 1);
}

static int boot_adsp(void)
{
	if (vote_at_least("cx.lvl", 385))
		return -1;
#ifdef SLPI
	if (vote_at_least("mx.lvl", 385))
		return -1;
#endif
	size_t mlen;
	uint8_t *mdt = slurp(FW_DIR "/" DSP_NAME ".mdt", &mlen);
	if (!mdt) {
		fprintf(stderr, "boot: no %s/" DSP_NAME ".mdt\n", FW_DIR);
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
		snprintf(path, sizeof(path), FW_DIR "/" DSP_NAME ".b%02d", hash);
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
	int64_t rc = scm(1, 2 | (2u << 6), PAS_ADSP, meta_pa, 0, &r1);
	printf("boot: init image (%zu bytes) -> %lld/%llx\n", meta_len, (long long)rc, (unsigned long long)r1);
	pm_free(meta_pa);
	if (rc || r1)
		return -1;
	rc = scm(2, 3, PAS_ADSP, ADSP_PA, ADSP_SIZE, &r1);
	printf("boot: mem setup %llx+%llx -> %lld/%llx\n", ADSP_PA, ADSP_SIZE, (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;
	uint64_t total = 0;
	static uint8_t zeros[0x10000];
	/*
	 * 2026-11-30 (slpid): a relocatable image (Linux qcom_mdt_load: QCOM_MDT_RELOCATABLE, bit 27 of a segment's
	 * flags) goes wherever its region is: segment at region + (paddr - lowest paddr). hotdogg's SLPI firmware is
	 * linked for 0x97300000 (SM8150's usual pil_slpi) while its region here is 0x91300000.
	 */
	uint64_t min_addr = UINT64_MAX;
	int relocatable = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || ((ph[i].flags >> 24) & 7) == 2 || !ph[i].memsz)
			continue;
		if (ph[i].flags & (1u << 27))
			relocatable = 1;
		if (ph[i].paddr < min_addr)
			min_addr = ph[i].paddr;
	}
	if (relocatable && min_addr != ADSP_PA)
		printf("boot: relocatable image linked at %llx, loaded at %llx\n", (unsigned long long)min_addr, ADSP_PA);
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		uint64_t pa = relocatable ? ADSP_PA + (ph[i].paddr - min_addr) : ph[i].paddr;
		if (pa < ADSP_PA || pa + ph[i].memsz > ADSP_PA + ADSP_SIZE) {
			fprintf(stderr, "boot: segment %u at %llx+%x outside the region\n", i, (unsigned long long)pa, ph[i].memsz);
			return -1;
		}
		if (ph[i].filesz) {
			char path[128];
			size_t sl;
			snprintf(path, sizeof(path), FW_DIR "/" DSP_NAME ".b%02u", i);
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
	qmp_send("{class: image, res: load_state, name: " DSP_NAME ", val: on}");
	smp2p_forget();
	rc = scm(5, 1, PAS_ADSP, 0, 0, &r1);
	printf("boot: auth and reset -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;
	for (int t = 0; t < 300; t++) {
		smp2p_service();
		if (adsp_running()) {
			printf("boot: adsp ready after %d00 ms\n", t);
			return 0;
		}
		usleep(100000);
	}
	printf("boot: no ready from the adsp in 30 s\n");
	smp2p_show();
	return -1;
}

/*
 * Linux qcom_q6v5_request_stop + qcom_scm_pas_shutdown: raise force-stop (our master-kernel entry, bit 0),
 * wait for stop-ack (the ADSP's slave-kernel, bit 3), then the PAS shutdown. 0153's crash: a plain PAS
 * shutdown of a running ADSP and a new boot right after it hung the phone (no log yet).
 */
static int shutdown_adsp(void)
{
	uint64_t r1 = 0;
	if (smp2p_out && adsp_running()) {
		wr32(smp2p_out + 36, rd32(smp2p_out + 36) | 1);
		kick(IPC_SMP2P);
		uint32_t v = 0;
		int t;
		for (t = 0; t < 50; t++) {
			if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 8))
				break;
			usleep(100000);
		}
		printf("shutdown: stop-ack %s (slave-kernel %x)\n", (v & 8) ? "received" : "NOT received in 5 s", v);
	}
#ifdef SLPI
	/* 2026-11-30: a PAS shutdown of an SLPI image that TrustZone set up but never started (an aborted boot) put the
	 * phone into crashdump. Only a running SLPI is shut down; SLPID_FORCE_SHUTDOWN=1 overrides. */
	if (!adsp_running() && !getenv("SLPID_FORCE_SHUTDOWN")) {
		printf("shutdown: the slpi is not running: no PAS shutdown (a reboot clears an aborted boot)\n");
		return 0;
	}
#endif
	int64_t rc = scm(6, 1, PAS_ADSP, 0, 0, &r1);
	if (smp2p_out)
		wr32(smp2p_out + 36, rd32(smp2p_out + 36) & ~1u);
	printf("shutdown: -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	smp2p_forget();
	qmp_send("{class: image, res: load_state, name: " DSP_NAME ", val: off}");
	return rc ? -1 : 0;
}

/* ---- QRTR on IPCRTR, pd-mapper for the ADSP's domains ---- */

#define PDMAPPER_SERVICE 0x40
#define PDMAPPER_PORT	0x11
#define GET_DOMAIN_LIST	0x21
#define PFR		0x24

static struct edge_chan chans[] = {
	{ .name = "IPCRTR" },
	{ .name = "apr_audio_svc" },
	{ .name = "apr_apps2" },
	{ .name = "fastrpcglink-apps-dsp" },
};
#define NCHAN	4
#define CH_RPC	(&chans[3])
#define CH_QRTR (&chans[0])
static struct edge_chan *CH_APR = &chans[1];	/* where APR commands go (aprch) */

static uint32_t adsp_node = 5;	/* learned from HELLO */

static int qrtr_tx(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *p, uint32_t len)
{
	uint8_t b[4096 + 64];
	struct qrtr_hdr hd = {
		.version = 1, .type = type, .src_node = QRTR_NODE_APPS, .src_port = src_port,
		.size = len, .dst_node = dst_node, .dst_port = dst_port,
	};
	uint32_t padded = (len + 3) & ~3u;
	if (sizeof(hd) + padded > sizeof(b))
		return -1;
	memset(b, 0, sizeof(hd) + padded);
	memcpy(b, &hd, sizeof(hd));
	memcpy(b + sizeof(hd), p, len);
	return edge_send(CH_QRTR, b, sizeof(hd) + padded);
}

/* the firmware's adspr.jsn and adspua.jsn */
static const struct { const char *service, *domain; uint32_t instance; } pd_db[] = {
	{ "tms/servreg", "msm/adsp/root_pd", 74 },
	{ "tms/servreg", "msm/adsp/audio_pd", 74 },
	{ "avs/audio", "msm/adsp/audio_pd", 74 },
};

static void pdmapper_handle(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	struct qmi_buf q;
	if (qmi_parse(d, n, &m) || m.type != QMI_REQUEST)
		return;
	qmi_start(&q, QMI_RESPONSE, m.txn, m.id);
	if (m.id == PFR) {
		uint16_t l1 = 0, l2 = 0;
		const uint8_t *svc = qmi_get(&m, 1, &l1), *why = qmi_get(&m, 2, &l2);
		printf("pd-mapper: PD FAILURE \"%.*s\": %.*s\n", svc ? l1 : 0, svc ? (const char *)svc : "",
		       why ? l2 : 0, why ? (const char *)why : "");
		qmi_tlv_result(&q, 0, 0);
	} else if (m.id != GET_DOMAIN_LIST) {
		qmi_dump(&m);
		qmi_tlv_result(&q, 1, 0x47);
	} else {
		uint16_t l = 0;
		const uint8_t *p = qmi_get(&m, 1, &l);
		char name[80] = { 0 };
		uint32_t offset = 0;
		if (p)
			memcpy(name, p, l < 79 ? l : 79);
		qmi_get_u32(&m, 0x10, &offset);
		uint8_t list[512];
		size_t o = 1;
		uint16_t total = 0;
		list[0] = 0;
		for (unsigned i = 0; i < sizeof(pd_db) / sizeof(pd_db[0]); i++) {
			if (strcmp(pd_db[i].service, name))
				continue;
			if (total++ < offset)
				continue;
			uint8_t nl = (uint8_t)strlen(pd_db[i].domain);
			list[o++] = nl;
			memcpy(list + o, pd_db[i].domain, nl);
			o += nl;
			memcpy(list + o, &pd_db[i].instance, 4);
			o += 4;
			list[o++] = 0;
			memset(list + o, 0, 4);
			o += 4;
			list[0]++;
		}
		printf("pd-mapper: \"%s\" -> %u domain(s)\n", name, total);
		qmi_tlv_result(&q, 0, 0);
		qmi_tlv(&q, 0x10, &total, 2);
		uint16_t rev = 1;
		qmi_tlv(&q, 0x11, &rev, 2);
		qmi_tlv(&q, 0x12, list, (uint16_t)o);
	}
	qrtr_tx(QRTR_TYPE_DATA, PDMAPPER_PORT, h->src_node, h->src_port, q.b, (uint32_t)qmi_finish(&q));
}

/*
 * PDR (Linux drivers/soc/qcom/pdr_interface.c): the ADSP's service registry notifier (QMI service 0x42) tells
 * the state of a protection domain: REGISTER_LISTENER for a service path answers with the current state.
 */
#define SERVREG_NOTIFIER_SERVICE	0x42
#define SERVREG_REGISTER_LISTENER	0x20
#define SERVREG_STATE_UPDATED		0x22
#define SERVREG_CLIENT_PORT		0x20
static uint32_t servreg_node, servreg_port;
static uint16_t servreg_txn = 1;

static void servreg_handle(const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	if (qmi_parse(d, n, &m))
		return;
	uint32_t state = 0;
	uint16_t l = 0;
	const uint8_t *r = qmi_get(&m, 2, &l);
	if (m.id == SERVREG_REGISTER_LISTENER && m.type == QMI_RESPONSE) {
		qmi_get_u32(&m, 0x10, &state);
		printf("pdr: register listener -> result %u error %u, state %#x (%s)\n", r && l >= 4 ? r[0] | r[1] << 8 : 0xffff,
		       r && l >= 4 ? r[2] | r[3] << 8 : 0xffff, state,
		       state == 0x1fffffff ? "UP" : state == 0x0fffffff ? "DOWN" : state == 0x7fffffff ? "UNINIT" : "?");
	} else if (m.id == SERVREG_STATE_UPDATED) {
		qmi_get_u32(&m, 1, &state);
		printf("pdr: state update %#x\n", state);
		qmi_dump(&m);
	} else {
		qmi_dump(&m);
	}
}

static void servreg_query(const char *path)
{
	if (!servreg_port) {
		printf("pdr: no servreg notifier announced\n");
		return;
	}
	struct qmi_buf q;
	qmi_start(&q, QMI_REQUEST, servreg_txn++, SERVREG_REGISTER_LISTENER);
	qmi_tlv_u8(&q, 1, 1);
	qmi_tlv(&q, 2, path, (uint16_t)strlen(path));
	printf("pdr: register listener for %s at %u:%x\n", path, servreg_node, servreg_port);
	qrtr_tx(QRTR_TYPE_DATA, SERVREG_CLIENT_PORT, servreg_node, servreg_port, q.b, (uint32_t)qmi_finish(&q));
}

#ifdef SLPI
/*
 * ---- the sensor client (SSC "sns_client", QMI service 0x190 on the SLPI) ----
 * 2026-11-30. As Android's sensors HAL and postmarketOS libssc: QMI SNS_CLIENT_REQ (0x20) carries a protobuf
 * sns_client_request_msg { suid=1 sns_std_suid{fixed64 low=1, high=2}, fixed32 msg_id=2,
 * susp_config=3 {client_proc_type=1 (APSS 1), delivery_type=2 (WAKEUP 0)}, request=4 sns_std_request{payload=2} };
 * events come back as indications (0x21 report / 0x22 jumbo: TLV 1 client id, TLV 2 payload) holding
 * sns_client_event_msg { suid=1, events=2 { fixed32 msg_id=1, fixed64 timestamp=2, bytes payload=3 } }.
 * First the SUID lookup (the "suid" sensor, SUID ab..ab; msg 512 sns_suid_req{data_type=1, register_updates=2},
 * answer msg 768 sns_suid_event{data_type=1, suid=2...}), then msg 513 sns_std_sensor_config{float sample_rate=1}
 * to the first SUID found; its samples are msg 1025 sns_std_sensor_event{repeated float data=1, status=2}.
 */
#define SNS_SERVICE	0x190
#define SNS_PORT	0x4031		/* our QRTR port for it */
static uint32_t sns_node, sns_port;
static uint16_t sns_txn = 1;
static uint64_t sns_found_lo, sns_found_hi;
static int sns_found, sns_events, sns_samples, sns_types;
static const char *sns_want = "accel";

/*
 * 2026-12-01: the sensors slpid daemon streams (SLPID_SENSORS, default accel,gyro,mag), each by its first SUID, and
 * the latest sample of each in /var/run/sweet-sensors.bin for the iOS side (a HID bridge to come): a fixed layout,
 * rewritten in place per sample. Layout: "SWSENS01", u32 version 1, u32 count, then count records of
 * { char type[16]; u64 seq; u64 ts (SLPI ticks, 19.2 MHz); float v[4]; u32 status; u32 nv; } (56 bytes).
 */
#define SNS_MAX	8
struct sns_sensor {
	char type[16];
	uint64_t lo, hi;
	int found, enabled;
	uint64_t seq, ts;
	float v[4];
	uint32_t status, nv;
	uint64_t count_window;
};
static struct sns_sensor sns_tab[SNS_MAX];
static unsigned sns_ntab;
static uint64_t sns_cur_lo, sns_cur_hi;	/* the SUID of the indication being parsed */
static int sns_file = -1;
#define SNS_FILE	"/var/run/sweet-sensors.bin"
#define SNS_REC		56

static void sns_file_open(void)
{
	sns_file = open(SNS_FILE ".new", O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (sns_file < 0)
		return;
	uint8_t hdr[16] = { 'S', 'W', 'S', 'E', 'N', 'S', '0', '1', 1, 0, 0, 0, (uint8_t)sns_ntab, 0, 0, 0 };
	uint8_t zero[SNS_REC * SNS_MAX] = { 0 };
	for (unsigned i = 0; i < sns_ntab; i++)
		memcpy(zero + i * SNS_REC, sns_tab[i].type, 16);
	if (pwrite(sns_file, hdr, 16, 0) != 16 || pwrite(sns_file, zero, SNS_REC * sns_ntab, 16) < 0) {
		close(sns_file);
		sns_file = -1;
		return;
	}
	rename(SNS_FILE ".new", SNS_FILE);
}

static void sns_file_put(unsigned i)
{
	if (sns_file < 0)
		return;
	uint8_t r[SNS_REC];
	struct sns_sensor *t = &sns_tab[i];
	memcpy(r, t->type, 16);
	memcpy(r + 16, &t->seq, 8);
	memcpy(r + 24, &t->ts, 8);
	memcpy(r + 32, t->v, 16);
	memcpy(r + 48, &t->status, 4);
	memcpy(r + 52, &t->nv, 4);
	(void)pwrite(sns_file, r, SNS_REC, 16 + (off_t)i * SNS_REC);
}

/*
 * 2026-12-01: the HID bridge, slpid side. Each sample also goes to the kernel through the root-only, write-only sysctl
 * kern.sweet_hid_motion (SweetHID.cpp motion services, which hand backboardd and locationd accelerometer, gyro,
 * compass and device-orientation HID events). The record is already in Apple's conventions:
 *   kind 1 accelerometer, g, iOS sign (lying face up reads z = -1): -(SLPI m/s^2) / 9.80665
 *   kind 2 gyro, rad/s, same axes and sign as the SLPI (both right-handed, x right, y up, z out of the screen)
 *   kind 3 compass (magnetic field), microtesla, same axes and sign
 *   kind 4 device orientation, UIDeviceOrientation numbering in orient (1 portrait, 2 upside down, 3 landscape left
 *          (top edge to the left), 4 landscape right (top edge to the right), 5 face up, 6 face down), from gravity
 *          with hysteresis; sent on change and once a second
 * ts is mach_absolute_time() at receipt. Without the sysctl (an older kernel) the first ENOENT is logged and the
 * bridge goes quiet. SLPID_NO_HID=1 turns it off.
 */
#include <sys/sysctl.h>
#include <mach/mach_time.h>
struct sweet_motion_sample {
	uint32_t kind, orient;
	uint64_t ts;
	float v[3];
	uint32_t status;
};
static int hid_off = -1;
static int hid_orient;
static uint64_t hid_orient_sent;

static void hid_send(struct sweet_motion_sample *r)
{
	if (hid_off < 0)
		hid_off = getenv("SLPID_NO_HID") != NULL;
	if (hid_off)
		return;
	if (sysctlbyname("kern.sweet_hid_motion", NULL, NULL, r, sizeof(*r)) != 0) {
		printf("hid: kern.sweet_hid_motion: %s; the HID bridge is off for this run\n", strerror(errno));
		hid_off = 1;
	}
}

/* gravity (iOS g, face up z = -1) to UIDeviceOrientation, keeping the last one inside a 15-degree dead band */
static int hid_orient_from(const float g[3])
{
	float x = g[0], y = g[1], z = g[2];
	float n = sqrtf(x * x + y * y + z * z);
	if (n < 0.5f || n > 1.5f)
		return hid_orient;		/* shaking or falling: keep it */
	x /= n; y /= n; z /= n;
	if (z < -0.88f) return 5;		/* face up */
	if (z > 0.88f) return 6;		/* face down */
	float ax = fabsf(x), ay = fabsf(y);
	if (hid_orient >= 1 && hid_orient <= 4 && fabsf(ax - ay) < 0.26f)
		return hid_orient;		/* near the diagonal: no flip-flop */
	if (ay >= ax) return y < 0 ? 1 : 2;	/* gravity toward the bottom edge: portrait */
	/* 2026-12-05: left/right were swapped on hotdogg (the UI turned 180 degrees from the phone once the rotated
	 * framebuffer was drawn): ground toward the right edge is landscape right here. */
	return x > 0 ? 4 : 3;
}

/*
 * 2026-12-24, device motion (fusion.h): CoreMotion's Level, Compass and game motion come from finished six- and nine-axis reports,
 * which the kernel (relish60) sends on as HID vendor events. kern.sweet_hid_motion_want is the shortest interval (us) an app
 * asked any motion service for, 0 for none: it sets how fast the DSP samples, 20 Hz when nobody asks.
 */
#include "fusion.h"
#include "raise.h"
#define MAG_FILE	"/var/local/sensors-mag.cal"
struct sweet_motion_report {
	uint32_t slot, len;
	uint64_t ts;
	uint8_t d[112];
};
static struct fusion fus;
static uint64_t fus_ts;
static int report_off;

static void mag_load(void)
{
	float b[3];
	FILE *f = fopen(MAG_FILE, "r");
	fus_init(&fus);
	if (!f)
		return;
	if (fscanf(f, "%f %f %f", &b[0], &b[1], &b[2]) == 3 && fus_len(b) < 2000) {
		fus_mag_offset(&fus, b, 1);
		printf("motion: compass offset of an earlier run: %.1f %.1f %.1f uT\n", b[0], b[1], b[2]);
	}
	fclose(f);
}

static void mag_save(void)
{
	FILE *f = fopen(MAG_FILE ".new", "w");
	printf("motion: compass calibrated: offset %.1f %.1f %.1f uT, field %.1f uT\n", fus.magb[0], fus.magb[1], fus.magb[2], fus.magr);
	if (!f)
		return;
	fprintf(f, "%f %f %f\n", fus.magb[0], fus.magb[1], fus.magb[2]);
	if (fclose(f) == 0)
		rename(MAG_FILE ".new", MAG_FILE);
}

static void report_send(uint32_t slot, unsigned len, struct sweet_motion_report *r, uint64_t ts)
{
	if (!len || report_off) {
		r->len = 0;
		return;
	}
	r->slot = slot;
	r->len = len;
	r->ts = ts;
	if (sysctlbyname("kern.sweet_hid_motion_report", NULL, NULL, r, sizeof(*r)) != 0 && errno != ENXIO) {
		printf("motion: kern.sweet_hid_motion_report: %s; no Level or Compass (needs relish60)\n", strerror(errno));
		report_off = 1;
	}
}

/* how dark it must be for the display to stay off, in tenths of a lux; 0: never mind (kern.sweet_wake_dark, relish141) */
static float lux = -1;
static bool too_dark(void)
{
	int tenths = 5;
	size_t n = sizeof(tenths);
	(void)sysctlbyname("kern.sweet_wake_dark", &tenths, &n, NULL, 0);
	return lux >= 0 && tenths > 0 && lux * 10 < (float)tenths;
}

/* raise to wake (raise.h), once per accelerometer sample; the kernel says when the display is off (relish62) */
static struct raise raise_st;
static void raise_put(void)
{
	static struct sweet_motion_report r;
	static uint64_t poll_at;
	static int have = 1;
	static unsigned wakes;
	const uint64_t ms = edge_ms();
	if (!have)
		return;
	if (ms - poll_at >= 100) {
		int off = 0;
		size_t n = sizeof(off);
		poll_at = ms;
		if (sysctlbyname("kern.sweet_display_off", &off, &n, NULL, 0) != 0) {
			printf("raise: no kern.sweet_display_off: no raise to wake (needs relish62)\n");
			have = 0;
			return;
		}
		if (off && !raise_st.off) {
			FILE *f = fopen("/var/local/raise.conf", "r");
			raise_st.turn = raise_st.hold = raise_st.still = 0;
			if (f) {
				if (fscanf(f, "%f %f %f", &raise_st.turn, &raise_st.hold, &raise_st.still) < 1)
					raise_st.turn = 0;
				fclose(f);
			}
		}
		raise_display(&raise_st, off != 0, ms);
		if (off)
			raise_st.dark = too_dark();
	}
	const bool woke = raise_step(&raise_st, fus.acc, fus_len(fus.w), ms);
	if (raise_st.miss_turn > 15) {
		static unsigned misses;
		if (misses++ < 200)
			printf("raise: not enough: turned %.0f degrees, still for %u ms, %.1f lux\n", raise_st.miss_turn, raise_st.miss_hold, lux);
	}
	raise_st.miss_turn = 0;
	if (!woke)
		return;
	const uint64_t now = mach_absolute_time();
	r.slot = 1;			/* FF0C/3, the wake gesture service */
	r.len = raise_report(r.d, now);
	r.ts = now;
	const int e = sysctlbyname("kern.sweet_hid_motion_report", NULL, NULL, &r, sizeof(r)) != 0 ? errno : 0;
	if (wakes++ < 200)
		printf("raise: raised, display off for %.1f s, %.1f lux, up %.2f %.2f %.2f: %s\n", (double)(ms - raise_st.off_ms) / 1000, lux, fus.acc[0], fus.acc[1],
		       fus.acc[2], e ? strerror(e) : "sent");
}

/* the display is off (want_hz): only raise to wake looks at the samples; iOS gets none (backboardd 5 % CPU) */
static int motion_quiet;

static void motion_put(struct sns_sensor *t)
{
	static struct sweet_motion_report r;
	if (t->nv < 3)
		return;
	if (!strcmp(t->type, "accel")) {
		fus_accel(&fus, t->v);
		raise_put();
	} else if (!strcmp(t->type, "mag")) {
		fus_mag(&fus, t->v);
		if (fus.new_fit) {
			fus.new_fit = false;
			mag_save();
		}
	} else if (!strcmp(t->type, "gyro")) {
		const float dt = fus_ts && t->ts > fus_ts ? (float)(t->ts - fus_ts) / 19200000.0f : 0;
		const uint64_t now = mach_absolute_time();
		fus_ts = t->ts;
		fus_gyro(&fus, t->v, dt);
		if (motion_quiet)
			return;
		report_send(3, fus_report6(&fus, r.d), &r, now);	/* FF0C/5 */
		if (r.len == 60)		/* the same report for FF0C/26: the lock screen's parallax ("6AxisAlwaysOnSPU") */
			report_send(6, 60, &r, now);
		report_send(2, fus_report9(&fus, r.d), &r, now);	/* FF0C/4 */
	}
}

static void sns_hid_put(struct sns_sensor *t)
{
	bool scalar = !strcmp(t->type, "ambient_light") || !strcmp(t->type, "proximity");
	if (hid_off == 1 || (!scalar && (t->nv < 3 || motion_quiet)))
		return;
	struct sweet_motion_sample r = { 0 };
	r.ts = mach_absolute_time();
	r.status = t->status;
	if (!strcmp(t->type, "accel")) {
		r.kind = 1;
		for (int i = 0; i < 3; i++) r.v[i] = -t->v[i] / 9.80665f;
		hid_send(&r);
		int o = hid_orient_from(r.v);
		static uint64_t one_s;
		if (!one_s) {
			mach_timebase_info_data_t tb;
			mach_timebase_info(&tb);
			one_s = tb.numer ? 1000000000ull * tb.denom / tb.numer : 24000000ull;
		}
		if (o && (o != hid_orient || r.ts - hid_orient_sent > one_s)) {
			hid_orient = o;
			hid_orient_sent = r.ts;
			struct sweet_motion_sample ro = { 4, (uint32_t)o, r.ts, { 0 }, t->status };
			hid_send(&ro);
		}
	} else if (!strcmp(t->type, "gyro")) {
		r.kind = 2;
		memcpy(r.v, t->v, sizeof(r.v));
		hid_send(&r);
	} else if (!strcmp(t->type, "mag")) {
		r.kind = 3;
		memcpy(r.v, t->v, sizeof(r.v));
		hid_send(&r);
	} else if (!strcmp(t->type, "ambient_light")) {
		r.kind = 5;
		r.v[0] = t->nv ? t->v[0] : 0.0f;
		lux = t->nv ? t->v[0] : -1;
		/* Standard SNS ALS data[1] is raw ADC, not CCT. */
		r.v[1] = t->nv > 2 ? t->v[2] : 0.0f;
		r.v[2] = t->nv > 1 ? t->v[1] : 0.0f;
		hid_send(&r);
	} else if (!strcmp(t->type, "proximity")) {
		r.kind = 6;
		r.v[0] = t->v[0] != 0.0f ? 1.0f : 0.0f;
		r.v[1] = t->nv > 1 ? t->v[1] : 0.0f;
		hid_send(&r);
	}
}

struct pb { uint8_t b[512]; size_t n; };
static void pb_byte(struct pb *p, uint8_t v) { if (p->n < sizeof(p->b)) p->b[p->n++] = v; }
static void pb_varint(struct pb *p, uint64_t v) { while (v >= 0x80) { pb_byte(p, (uint8_t)(v | 0x80)); v >>= 7; } pb_byte(p, (uint8_t)v); }
static void pb_key(struct pb *p, unsigned f, unsigned wt) { pb_varint(p, (uint64_t)f << 3 | wt); }
static void pb_fixed64(struct pb *p, unsigned f, uint64_t v) { pb_key(p, f, 1); for (int i = 0; i < 8; i++) pb_byte(p, (uint8_t)(v >> (8 * i))); }
static void pb_fixed32(struct pb *p, unsigned f, uint32_t v) { pb_key(p, f, 5); for (int i = 0; i < 4; i++) pb_byte(p, (uint8_t)(v >> (8 * i))); }
static void pb_bytes(struct pb *p, unsigned f, const void *d, size_t n) { pb_key(p, f, 2); pb_varint(p, n); for (size_t i = 0; i < n; i++) pb_byte(p, ((const uint8_t *)d)[i]); }
static void pb_uint(struct pb *p, unsigned f, uint64_t v) { pb_key(p, f, 0); pb_varint(p, v); }

/* one protobuf field: returns the size used, 0 at the end or on a malformed field */
static size_t pb_next(const uint8_t *d, size_t n, unsigned *f, unsigned *wt, uint64_t *v, const uint8_t **sub, size_t *subn)
{
	size_t i = 0;
	uint64_t k = 0;
	for (int sh = 0; i < n && sh < 64; sh += 7) { k |= (uint64_t)(d[i] & 0x7f) << sh; if (!(d[i++] & 0x80)) break; }
	*f = (unsigned)(k >> 3); *wt = (unsigned)(k & 7); *v = 0; *sub = NULL; *subn = 0;
	if (!i || i > n) return 0;
	if (*wt == 0) {
		for (int sh = 0; i < n && sh < 64; sh += 7) { *v |= (uint64_t)(d[i] & 0x7f) << sh; if (!(d[i++] & 0x80)) return i; }
		return 0;
	}
	if (*wt == 1) { if (i + 8 > n) return 0; for (int b = 0; b < 8; b++) *v |= (uint64_t)d[i + b] << (8 * b); return i + 8; }
	if (*wt == 5) { if (i + 4 > n) return 0; for (int b = 0; b < 4; b++) *v |= (uint64_t)d[i + b] << (8 * b); return i + 4; }
	if (*wt == 2) {
		uint64_t len = 0;
		for (int sh = 0; i < n && sh < 64; sh += 7) { len |= (uint64_t)(d[i] & 0x7f) << sh; if (!(d[i++] & 0x80)) break; }
		if (i + len > n) return 0;
		*sub = d + i; *subn = (size_t)len;
		return i + (size_t)len;
	}
	return 0;
}

static int sns_send(uint64_t lo, uint64_t hi, uint32_t msg_id, const struct pb *payload)
{
	struct pb suid = { .n = 0 }, susp = { .n = 0 }, req = { .n = 0 }, m = { .n = 0 };
	pb_fixed64(&suid, 1, lo);
	pb_fixed64(&suid, 2, hi);
	pb_uint(&susp, 1, 1);		/* SNS_STD_CLIENT_PROCESSOR_APSS */
	pb_uint(&susp, 2, 0);		/* SNS_CLIENT_DELIVERY_WAKEUP */
	if (payload && payload->n)
		pb_bytes(&req, 2, payload->b, payload->n);
	pb_bytes(&m, 1, suid.b, suid.n);
	pb_fixed32(&m, 2, msg_id);
	pb_bytes(&m, 3, susp.b, susp.n);
	pb_bytes(&m, 4, req.b, req.n);
	static struct qmi_buf q;
	uint8_t v[2 + sizeof(m.b)];
	v[0] = (uint8_t)m.n; v[1] = (uint8_t)(m.n >> 8);
	memcpy(v + 2, m.b, m.n);
	qmi_start(&q, QMI_REQUEST, sns_txn++, 0x20);
	qmi_tlv(&q, 0x01, v, (uint16_t)(2 + m.n));
	qmi_tlv_u8(&q, 0x10, 1);	/* use_jumbo_report */
	size_t n = qmi_finish(&q);
	if (msg_id != 512 || sns_ntab == 0)	/* the daemon asks for sensors once a second */
		printf("sns: > request msg %u to suid %016llx%016llx (%zu bytes)\n", msg_id, (unsigned long long)hi,
		       (unsigned long long)lo, m.n);
	return qrtr_tx(QRTR_TYPE_DATA, SNS_PORT, sns_node, sns_port, q.b, (uint32_t)n);
}

static int sns_lookup(const char *type)
{
	struct pb r = { .n = 0 };
	pb_bytes(&r, 1, type, strlen(type));
	pb_uint(&r, 2, 1);		/* register_updates */
	return sns_send(0xababababababababull, 0xababababababababull, 512, &r);
}

static void sns_enable(uint64_t lo, uint64_t hi, float hz)
{
	for (unsigned i = 0; i < sns_ntab; i++) {
		struct sns_sensor *t = &sns_tab[i];
		if (!t->found || t->lo != lo || t->hi != hi) continue;
		if (!strcmp(t->type, "ambient_light") || !strcmp(t->type, "proximity") || !strcmp(t->type, "mag_cal")) {
			/* SNS_STD_SENSOR_MSGID_SNS_STD_ON_CHANGE_CONFIG (514) has no payload. */
			struct pb empty = { .n = 0 };
			(void)sns_send(lo, hi, 514, &empty);
			return;
		}
		break;
	}
	struct pb c = { .n = 0 };
	uint32_t bits;
	memcpy(&bits, &hz, 4);
	pb_fixed32(&c, 1, bits);
	sns_send(lo, hi, 513, &c);
}

static void sns_event(const uint8_t *e, size_t en)
{
	unsigned f, wt;
	uint64_t v;
	const uint8_t *sub;
	size_t subn, k;
	uint32_t msg_id = 0;
	uint64_t ts = 0;
	const uint8_t *pl = NULL;
	size_t pln = 0;
	for (size_t i = 0; (k = pb_next(e + i, en - i, &f, &wt, &v, &sub, &subn)); i += k) {
		if (f == 1) msg_id = (uint32_t)v;
		else if (f == 2) ts = v;
		else if (f == 3) { pl = sub; pln = subn; }
	}
	sns_events++;
	if (msg_id == 768) {		/* sns_suid_event */
		char type[64] = "";
		for (size_t i = 0; pl && (k = pb_next(pl + i, pln - i, &f, &wt, &v, &sub, &subn)); i += k) {
			if (f == 1 && sub) snprintf(type, sizeof(type), "%.*s", (int)subn, (const char *)sub);
			else if (f == 2 && sub) {
				uint64_t lo = 0, hi = 0;
				unsigned f2, wt2;
				uint64_t v2;
				const uint8_t *s2;
				size_t s2n, k2;
				for (size_t j = 0; (k2 = pb_next(sub + j, subn - j, &f2, &wt2, &v2, &s2, &s2n)); j += k2)
					if (f2 == 1) lo = v2; else if (f2 == 2) hi = v2;
				printf("sns: < suid of \"%s\": %016llx%016llx\n", type, (unsigned long long)hi, (unsigned long long)lo);
				sns_types++;
				if (!sns_found && !strcmp(type, sns_want)) { sns_found = 1; sns_found_lo = lo; sns_found_hi = hi; }
				for (unsigned t2 = 0; t2 < sns_ntab; t2++)
					if (!sns_tab[t2].found && !strcmp(type, sns_tab[t2].type)) {
						sns_tab[t2].found = 1;
						sns_tab[t2].lo = lo;
						sns_tab[t2].hi = hi;
					}
			}
		}
		if (sns_ntab == 0)
			printf("sns: < suid event for \"%s\" (%zu bytes)\n", type, pln);
		return;
	}
	if (msg_id == 769 || msg_id == 1031) {		/* sns_proximity_event / recurrent */
		uint64_t prox_type = 0, raw = 0, status = 0;
		for (size_t i = 0; pl && (k = pb_next(pl + i, pln - i, &f, &wt, &v, &sub, &subn)); i += k) {
			if (f == 1) prox_type = v;
			else if (f == 2) raw = v;
			else if (f == 3) status = v;
		}
		for (unsigned i = 0; i < sns_ntab; i++) {
			struct sns_sensor *t = &sns_tab[i];
			if (!t->found || strcmp(t->type, "proximity") || t->lo != sns_cur_lo || t->hi != sns_cur_hi) continue;
			t->seq++;
			t->count_window++;
			t->ts = ts;
			t->v[0] = prox_type == 1 ? 1.0f : 0.0f;
			t->v[1] = (float)raw;
			raise_st.covered = prox_type == 1;
			t->status = (uint32_t)status;
			t->nv = 2;
			sns_file_put(i);
			sns_hid_put(t);
			break;
		}
		sns_samples++;
		return;
	}
	if (msg_id == 1022) {		/* sns_cal_event: bias 1, correction matrix 2, status 3 */
		float b[3];
		int nb = 0;
		uint64_t status = 0;
		for (size_t i = 0; pl && (k = pb_next(pl + i, pln - i, &f, &wt, &v, &sub, &subn)); i += k) {
			if (f == 1 && wt == 5 && nb < 3) { uint32_t b32 = (uint32_t)v; memcpy(&b[nb++], &b32, 4); }
			else if (f == 1 && wt == 2 && sub)
				for (size_t j = 0; j + 4 <= subn && nb < 3; j += 4) memcpy(&b[nb++], sub + j, 4);
			else if (f == 3) status = v;
		}
		for (unsigned i = 0; i < sns_ntab; i++) {
			struct sns_sensor *t = &sns_tab[i];
			/* the plain sensors send this too, with their factory values: not a reading of theirs */
			if (!t->found || t->lo != sns_cur_lo || t->hi != sns_cur_hi || nb < 3 || strcmp(t->type, "mag_cal"))
				continue;
			t->seq++;
			t->count_window++;
			t->status = (uint32_t)status;
			t->nv = 3;
			memcpy(t->v, b, sizeof(b));
			if (t->seq <= 3)
				printf("sns: %s calibration: %.3f %.3f %.3f status %u\n", t->type, b[0], b[1], b[2], t->status);
			/* the DSP's own hard-iron estimate, until ours or an earlier run's is there */
			if (status >= 1 && fus.level == 0 && fus_len(b) > 0.1f)
				fus_mag_offset(&fus, b, 1);
		}
		return;
	}
	if (msg_id == 1025) {		/* sns_std_sensor_event */
		float val[8];
		int nv = 0;
		uint64_t status = 0;
		for (size_t i = 0; pl && (k = pb_next(pl + i, pln - i, &f, &wt, &v, &sub, &subn)); i += k) {
			if (f == 1 && wt == 5 && nv < 8) { uint32_t b32 = (uint32_t)v; memcpy(&val[nv++], &b32, 4); }
			else if (f == 1 && wt == 2 && sub)	/* packed */
				for (size_t j = 0; j + 4 <= subn && nv < 8; j += 4) memcpy(&val[nv++], sub + j, 4);
			else if (f == 2) status = v;
		}
		for (unsigned t2 = 0; t2 < sns_ntab; t2++) {
			struct sns_sensor *t = &sns_tab[t2];
			if (!t->found || t->lo != sns_cur_lo || t->hi != sns_cur_hi)
				continue;
			t->seq++;
			t->count_window++;
			t->ts = ts;
			t->status = (uint32_t)status;
			t->nv = (uint32_t)(nv < 4 ? nv : 4);
			memcpy(t->v, val, sizeof(float) * t->nv);
			/* SNS standard ALS is lux plus raw ADC; only an optional third field is CCT. */
			sns_file_put(t2);
			sns_hid_put(t);
			motion_put(t);
		}
		if (sns_ntab) {		/* the daemon: a summary a minute instead (sns_summary) */
			sns_samples++;
			return;
		}
		if (sns_samples++ % 10 == 0) {
			printf("sns: < sample ts %llu status %llu:", (unsigned long long)ts, (unsigned long long)status);
			for (int i = 0; i < nv; i++) printf(" %.3f", val[i]);
			printf("\n");
		}
		return;
	}
	printf("sns: < event msg %u ts %llu, %zu payload bytes\n", msg_id, (unsigned long long)ts, pln);
}

static void sns_rx(const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	if (qmi_parse(d, n, &m))
		return;
	uint16_t l;
	const uint8_t *t;
	if (m.type == QMI_RESPONSE) {
		uint32_t res = 0;
		t = qmi_get(&m, 0x02, &l);
		(void)qmi_get_u32(&m, 0x11, &res);
		if (sns_ntab && res == 0 && t && l >= 4 && !(t[0] | t[1]))
			return;
		printf("sns: < response to msg %#x: qmi result %u error %u, sns result %u\n", m.id, t && l >= 4 ? t[0] | t[1] << 8 : 0xffff,
		       t && l >= 4 ? t[2] | t[3] << 8 : 0xffff, res);
		return;
	}
	t = qmi_get(&m, 0x02, &l);
	if (!t || l < 2) {
		printf("sns: < indication %#x without a payload\n", m.id);
		return;
	}
	size_t pn = (size_t)(t[0] | t[1] << 8);
	if (pn > (size_t)l - 2)
		pn = (size_t)l - 2;
	const uint8_t *pl = t + 2;
	unsigned f, wt;
	uint64_t v;
	const uint8_t *sub;
	size_t subn, k;
	sns_cur_lo = sns_cur_hi = 0;
	for (size_t i = 0; (k = pb_next(pl + i, pn - i, &f, &wt, &v, &sub, &subn)); i += k) {
		if (f == 1 && sub) {		/* the sensor this report is from */
			unsigned f2, wt2;
			uint64_t v2;
			const uint8_t *s2;
			size_t s2n, k2;
			for (size_t j = 0; (k2 = pb_next(sub + j, subn - j, &f2, &wt2, &v2, &s2, &s2n)); j += k2)
				if (f2 == 1) sns_cur_lo = v2; else if (f2 == 2) sns_cur_hi = v2;
		}
		if (f == 2 && sub)
			sns_event(sub, subn);
	}
}

static void sns_summary(void)
{
	for (unsigned i = 0; i < sns_ntab; i++) {
		struct sns_sensor *t = &sns_tab[i];
		const char *label = !strcmp(t->type, "ambient_light") ? "als" : !strcmp(t->type, "proximity") ? "prox" : t->type;
		printf("[%6llu] sensors: %-14s %s, %llu samples in the last minute, last (", (unsigned long long)edge_ms(),
		       label, !t->found ? "not found" : t->enabled ? "on" : "found", (unsigned long long)t->count_window);
		for (unsigned k2 = 0; k2 < t->nv; k2++)
			printf("%s%.3f", k2 ? " " : "", t->v[k2]);
		printf(") status %u\n", t->status);
		t->count_window = 0;
	}
}
#endif

#ifndef SLPI
/* the microphone's SLIMbus service (mic.h) */
#define SLIM_QMI_SERVICE	0x301
#define SLIM_QMI_PORT		0x4032
static uint32_t slim_node, slim_port;
static void slim_qmi_rx(const uint8_t *d, uint32_t n);
static void mic_read_done(uint32_t token, const uint32_t *w);
#endif

static void qrtr_rx(const uint8_t *d, uint32_t n)
{
	struct qrtr_hdr h;
	if (n < sizeof(h))
		return;
	memcpy(&h, d, sizeof(h));
	const uint8_t *p = d + sizeof(h);
	uint32_t len = n - sizeof(h) < h.size ? n - sizeof(h) : h.size;
	uint32_t w[5] = { 0 };
	memcpy(w, p, len < sizeof(w) ? len : sizeof(w));
	if (h.type == QRTR_TYPE_DATA) {
		if (h.confirm_rx) {
			uint32_t pkt[5] = { QRTR_TYPE_RESUME_TX, h.dst_node, h.dst_port, 0, 0 };
			qrtr_tx(QRTR_TYPE_RESUME_TX, h.dst_port, h.src_node, h.src_port, pkt, sizeof(pkt));
		}
		if (h.dst_port == PDMAPPER_PORT)
			pdmapper_handle(&h, p, len);
		else if (h.dst_port == SERVREG_CLIENT_PORT)
			servreg_handle(p, len);
#ifdef SLPI
		else if (h.dst_port == SNS_PORT)
			sns_rx(p, len);
#else
		else if (h.dst_port == SLIM_QMI_PORT)
			slim_qmi_rx(p, len);
#endif
		else
			printf("qrtr: < DATA %u:%x -> %u:%x, %u bytes\n", h.src_node, h.src_port, h.dst_node, h.dst_port, len);
		return;
	}
	printf("[%6llu] qrtr: < ctrl %u from %u:%x: %x %x %x %x\n", (unsigned long long)edge_ms(), w[0], h.src_node,
	       h.src_port, w[1], w[2], w[3], w[4]);
	if (w[0] == QRTR_TYPE_HELLO) {
		adsp_node = h.src_node;
		uint32_t hello[5] = { QRTR_TYPE_HELLO };
		qrtr_tx(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, h.src_node, QRTR_PORT_CTRL, hello, sizeof(hello));
		uint32_t srv[5] = { QRTR_TYPE_NEW_SERVER, PDMAPPER_SERVICE, 1 | (1u << 8), QRTR_NODE_APPS, PDMAPPER_PORT };
		qrtr_tx(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, h.src_node, QRTR_PORT_CTRL, srv, sizeof(srv));
		printf("qrtr: adsp is node %u; pd-mapper at %u:%x\n", adsp_node, QRTR_NODE_APPS, PDMAPPER_PORT);
	} else if (w[0] == QRTR_TYPE_NEW_SERVER) {
		printf("qrtr:   server service %#x version %u instance %#x at %u:%x\n", w[1], w[2] & 0xff, w[2] >> 8, w[3], w[4]);
#ifdef SLPI
		if (w[1] == SNS_SERVICE) {
			sns_node = w[3];
			sns_port = w[4];
		}
#endif
#ifndef SLPI
		if (w[1] == SLIM_QMI_SERVICE) {
			slim_node = w[3];
			slim_port = w[4];
		}
#endif
		if (w[1] == SERVREG_NOTIFIER_SERVICE) {
			servreg_node = w[3];
			servreg_port = w[4];
		}
	}
}

/* ---- APR (Linux include/soc/qcom/apr.h, sound/soc/qcom/qdsp6/q6core.c) ---- */

#define APR_DOMAIN_ADSP		4
#define APR_DOMAIN_APPS		5
#define APR_SVC_ADSP_CORE	3
/*
 * SEQ_CMD is 2 (Linux soc/qcom/apr.h: EVENT 0, CMD_RSP 1, SEQ_CMD 2, NSEQ_CMD 3). With 1 every command went out
 * as a response: handlers that send their own RSP (GET_STATE, GET_VERSIONS, AFE GET_PARAM) answered, but no
 * APR_BASIC_RSP_RESULT ever came, so AFE's clock set / port commands looked dead.
 */
#define APR_HDR_FIELD_CMD	((2u << 8) | (5u << 4))	/* SEQ_CMD, 20-byte header, version 0 */
#define APR_BASIC_RSP_RESULT	0x000110e8
#define AVCS_GET_VERSIONS	0x00012905
#define AVCS_GET_VERSIONS_RSP	0x00012906
#define AVCS_EVENT_GET_STATE	0x0001290c
#define AVCS_EVENT_GET_STATE_RSP 0x0001290d
#define AVCS_GET_FWK_VERSION	0x0001292c
#define AVCS_GET_FWK_VERSION_RSP 0x0001292d

struct apr_hdr {
	uint16_t hdr_field, pkt_size;
	uint8_t src_svc, src_domain;
	uint16_t src_port;
	uint8_t dest_svc, dest_domain;
	uint16_t dest_port;
	uint32_t token, opcode;
} __attribute__((packed));

static uint32_t apr_token = 1;

static int apr_send(uint8_t svc, uint32_t opcode, const void *payload, uint16_t len)
{
	uint8_t b[512];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_CMD, .pkt_size = (uint16_t)(sizeof(h) + len),
		.src_svc = svc, .src_domain = APR_DOMAIN_APPS, .src_port = 0,
		.dest_svc = svc, .dest_domain = APR_DOMAIN_ADSP, .dest_port = 0,
		.token = apr_token++, .opcode = opcode,
	};
	memcpy(b, &h, sizeof(h));
	if (len)
		memcpy(b + sizeof(h), payload, len);
	printf("[%6llu] apr: > svc %u opcode %#x token %u (%u bytes)\n", (unsigned long long)edge_ms(), svc, opcode,
	       h.token, len);
	return edge_send(CH_APR, b, sizeof(h) + len);
}

static int adsp_ready_state = -1;
static uint32_t rsp_opcode, rsp_status;

/* send and wait for APR_BASIC_RSP_RESULT for that opcode: its status, or -1 on timeout */
static int apr_cmd(uint8_t svc, uint32_t opcode, const void *payload, uint16_t len)
{
	rsp_opcode = 0;
	if (apr_send(svc, opcode, payload, len))
		return -1;
	for (int t = 0; t < 200; t++) {
		edge_poll(5);
		if (rsp_opcode == opcode)
			return (int)rsp_status;
	}
	printf("apr: no answer to %#x\n", opcode);
	return -1;
}

/* ASM / ADM answers with their own opcode (shared memory handle, COPP id): the last one, see apr_cmd_ex */
static uint32_t rsp2_opcode, rsp2_w[4];
static void asm_write_done(uint32_t token, const uint32_t *w);
static int smmu_adsp_identity(void);

static void apr_rx(const uint8_t *d, uint32_t n)
{
	struct apr_hdr h;
	if (n < sizeof(h)) {
		printf("apr: short packet %u\n", n);
		return;
	}
	memcpy(&h, d, sizeof(h));
	const uint8_t *p = d + ((h.hdr_field >> 4) & 0xf) * 4;
	uint32_t len = n - (uint32_t)(p - d);
	uint32_t w[8] = { 0 };
	memcpy(w, p, len < sizeof(w) ? len : sizeof(w));
	if (h.opcode == 0x00010d99) {	/* ASM_DATA_EVENT_WRITE_DONE_V2, one per period: not logged */
		asm_write_done(h.token, w);
		return;
	}
#ifndef SLPI
	if (h.opcode == 0x00010d9a) {	/* ASM_DATA_EVENT_READ_DONE_V2: the microphone's, one per buffer */
		mic_read_done(h.token, w);
		return;
	}
#endif
	if (h.opcode != APR_BASIC_RSP_RESULT) {
		rsp2_opcode = h.opcode;
		memcpy(rsp2_w, w, sizeof(rsp2_w));
	}
	printf("[%6llu] apr: < svc %u from %u:%u opcode %#x token %u, %u bytes:", (unsigned long long)edge_ms(), h.dest_svc,
	       h.src_domain, h.src_svc, h.opcode, h.token, len);
	for (uint32_t i = 0; i < len / 4 && i < 8; i++)
		printf(" %08x", w[i]);
	printf("\n");
	switch (h.opcode) {
	case APR_BASIC_RSP_RESULT:
		printf("apr:   result for opcode %#x: status %#x\n", w[0], w[1]);
		rsp_opcode = w[0];
		rsp_status = w[1];
		break;
	case AVCS_EVENT_GET_STATE_RSP:
		adsp_ready_state = (int)w[0];
		printf("apr:   ADSP state %u (%s)\n", w[0], w[0] == 1 ? "ready" : "not ready");
		break;
	case AVCS_GET_FWK_VERSION_RSP:
		printf("apr:   framework build %u.%u.%u.%u, %u services\n", w[0], w[1], w[2], w[3], w[4]);
		break;
	case AVCS_GET_VERSIONS_RSP: {
		printf("apr:   build id %#x, %u services\n", w[0], w[1]);
		for (uint32_t i = 0; i < w[1] && 8 + 8 * i + 8 <= len; i++) {
			uint32_t sv[2];
			memcpy(sv, p + 8 + 8 * i, 8);
			printf("apr:     service %#x version %#x\n", sv[0], sv[1]);
		}
		break;
	}
	}
}

/* ---- AFE (Linux sound/soc/qcom/qdsp6/q6afe.c) ---- */

#define APR_SVC_AFE			4
#define AFE_PORT_CMD_DEVICE_START	0x000100e5
#define AFE_PORT_CMD_DEVICE_STOP	0x000100e6
#define AFE_PORT_CMD_SET_PARAM_V2	0x000100ef
#define AFE_SVC_CMD_SET_PARAM		0x000100f3
#define AFE_MODULE_AUDIO_DEV_INTERFACE	0x0001020c
#define AFE_PARAM_ID_I2S_CONFIG		0x0001020d
#define AFE_MODULE_CLOCK_SET		0x0001028f
#define AFE_PARAM_ID_CLOCK_SET		0x00010290
#define AFE_PORT_QUAT_MI2S_RX		0x1006
#define CLK_ID_QUAD_MI2S_IBIT		0x106
#define TLMM_SOUTH			0x03d00000ull

/*
 * The speakers' bus (live DT): QUAT MI2S, SCK GPIO137, WS GPIO138, SD0 GPIO139 (feedback in), SD1 GPIO140
 * (to the amps: qcom,msm-mi2s-rx-lines = <2>), function qua_mi2s (mux 1). 48 kHz stereo in 32-bit slots
 * (the amps' container: 32-bit TDM slots), so the bit clock is 48000 * 2 * 32 = 3.072 MHz.
 */
#define MI2S_RATE	48000
#define MI2S_BITS	32

static void mi2s_pins(void)
{
	for (unsigned pin = 137; pin <= 140; pin++) {
		uint64_t cfg = TLMM_SOUTH + 0x1000ull * pin;
		wr32(cfg, (rd32(cfg) & ~0x3ffu) | (1u << 2) | (3u << 6));	/* mux 1, 8 mA, no pull */
	}
	printf("mi2s pins: %#x %#x %#x %#x\n", rd32(TLMM_SOUTH + 137 * 0x1000), rd32(TLMM_SOUTH + 138 * 0x1000),
	       rd32(TLMM_SOUTH + 139 * 0x1000), rd32(TLMM_SOUTH + 140 * 0x1000));
}

static int afe_clock(uint32_t id, uint32_t hz, int enable)
{
	struct __attribute__((packed)) {
		uint32_t payload_size, addr_lsw, addr_msw, mem_map_handle;
		uint32_t module_id, param_id;
		uint16_t param_size, reserved;
		uint32_t minor, clk_id, freq;
		uint16_t attri, root;
		uint32_t enable;
	} p = {
		.payload_size = 12 + 24, .module_id = AFE_MODULE_CLOCK_SET, .param_id = AFE_PARAM_ID_CLOCK_SET,
		.param_size = 24, .minor = 1, .clk_id = id, .freq = hz, .attri = 1 /* couple no */, .enable = enable ? 1 : 0,
	};
	int st = apr_cmd(APR_SVC_AFE, AFE_SVC_CMD_SET_PARAM, &p, sizeof(p));
	printf("afe: clock %#x %u Hz %s -> %d\n", id, hz, enable ? "on" : "off", st);
	return st;
}

static int afe_i2s_config(uint16_t port)
{
	struct __attribute__((packed)) {
		uint16_t port_id, payload_size;
		uint32_t addr_lsw, addr_msw, mem_map_handle;
		uint32_t module_id, param_id;
		uint16_t param_size, reserved;
		uint32_t minor;
		uint16_t bit_width, channel_mode, mono_stereo, ws_src;
		uint32_t sample_rate;
		uint16_t data_format, reserved2;
	} p = {
		.port_id = port, .payload_size = 12 + 20, .module_id = AFE_MODULE_AUDIO_DEV_INTERFACE,
		.param_id = AFE_PARAM_ID_I2S_CONFIG, .param_size = 20, .minor = 1, .bit_width = MI2S_BITS,
		.channel_mode = 2 /* SD1 */, .mono_stereo = 1 /* stereo */, .ws_src = 1 /* internal: we are master */,
		.sample_rate = MI2S_RATE,
	};
	int st = apr_cmd(APR_SVC_AFE, AFE_PORT_CMD_SET_PARAM_V2, &p, sizeof(p));
	printf("afe: port %#x I2S config SD1 stereo %u-bit %u Hz -> %d\n", port, MI2S_BITS, MI2S_RATE, st);
	return st;
}

static int afe_port(uint16_t port, int start)
{
	uint16_t p[2] = { port, 0 };
	int st = apr_cmd(APR_SVC_AFE, start ? AFE_PORT_CMD_DEVICE_START : AFE_PORT_CMD_DEVICE_STOP, p, sizeof(p));
	printf("afe: port %#x %s -> %d\n", port, start ? "start" : "stop", st);
	return st;
}

/*
 * Does AFE answer at all, before anything touches the hardware? The clock set was always the first AFE command
 * of a boot and nothing ever answered after it (DEVICE_STOP neither): it may hang the AFE thread. This sends
 * a read of the port's I2S config (AFE_PORT_CMD_GET_PARAM_V2, in-band) and a DEVICE_STOP of the idle port,
 * and logs whatever comes back (apr_rx prints every packet).
 */
#define AFE_PORT_CMD_GET_PARAM_V2	0x000100f0
#define AFE_PORT_CMDRSP_GET_PARAM_V2	0x00010106

static void afe_probe(void)
{
	struct __attribute__((packed)) {
		uint16_t port_id, payload_size;
		uint32_t addr_lsw, addr_msw, mem_map_handle;
		uint32_t module_id, param_id;
	} g = {
		.port_id = AFE_PORT_QUAT_MI2S_RX, .payload_size = 12 + 20, .module_id = AFE_MODULE_AUDIO_DEV_INTERFACE,
		.param_id = AFE_PARAM_ID_I2S_CONFIG,
	};
	apr_send(APR_SVC_AFE, AFE_PORT_CMD_GET_PARAM_V2, &g, sizeof(g));
	for (int t = 0; t < 200; t++)
		edge_poll(5);
	afe_port(AFE_PORT_QUAT_MI2S_RX, 0);
}

/*
 * ---- playback: ASM stream -> ADM COPP -> AFE port (Linux sound/soc/qcom/qdsp6/q6asm.c, q6adm.c) ----
 * Session 1, stream 1, 16-bit stereo PCM at 48 kHz from a ring of periods in memory below 4 GB that the
 * ADSP reads through stream 0x1b21 (q6asmdai's, identity in smmu_adsp_identity). ADM opens a COPP on the
 * speaker port with the null topology and the matrix routes the session to it. Each period goes out as
 * ASM_DATA_CMD_WRITE_V2 and is refilled on its WRITE_DONE. `tone` plays a quiet 440 Hz sine through it.
 */
#define APR_SVC_ASM				7
#define APR_SVC_ADM				8
#define ASM_CMD_SHARED_MEM_MAP_REGIONS		0x00010d92
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS	0x00010d93
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS	0x00010d94
#define PCM_HANDLE_FILE	"/var/local/adspd.pcm"	/* the ring's ASM memory handle, for the next adspd */
#define ASM_STREAM_CMD_OPEN_WRITE_V3		0x00010db3
#define ASM_STREAM_CMD_CLOSE			0x00010bcd
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2	0x00010d98
#define ASM_SESSION_CMD_RUN_V2			0x00010daa
#define ASM_DATA_CMD_WRITE_V2			0x00010dab
#define ASM_NULL_POPP_TOPOLOGY			0x00010c68
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2	0x00010da5
#define ADSP_MEMORY_MAP_SHMEM8_4K_POOL		3
#define ADM_CMD_DEVICE_OPEN_V5			0x00010326
#define ADM_CMDRSP_DEVICE_OPEN_V5		0x00010329
#define ADM_CMD_DEVICE_CLOSE_V5			0x00010327
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5		0x00010325
#define ADM_PATH_PLAYBACK			1
#define NULL_COPP_TOPOLOGY			0x00010312

#define PCM_PA		0xfe800000ull	/* after the FastRPC buffer; nothing below 4 GB is XNU's */
/*
 * The audio buffers' stream in bits 32+ of every address the ADSP is given, as msm_audio_ion.c does
 * (smmu_sid_bits = (iommus SID 0x1b21 & qcom,smmu-sid-mask 0xf) << 32 = 1 << 32). Without it the first
 * shared memory map sent the SoC to crashdump (stream 0x1b20), as FastRPC did without its context bank.
 */
#define PCM_SID_MSW	1u
#define PCM_PERIOD	4096u		/* bytes: 1024 frames of 16-bit stereo, 21.3 ms */
#define PCM_PERIODS	16u
#define PCM_INFLIGHT	5u		/* periods queued in the ADSP: 107 ms (was 4: 85 ms; 2026-11-17 cut-outs) */
#define PCM_SESSION	1
#define PCM_PORT	((PCM_SESSION << 8) | 1)	/* session << 8 | stream */

static uint32_t pcm_mem_handle;
static int pcm_open, pcm_copp = -1;
static unsigned pcm_inflight, pcm_written, pcm_done;
static uint64_t pcm_until;	/* edge_ms() when the tone ends */
static double pcm_phase;
static struct sweetpcm *pcm_ring;	/* SweetCodec's ring (`pcm on`), else the tone */
static unsigned pcm_underruns, pcm_skips;

/* the ring file SweetCodec maps: made here, mode 0666 (mediaserverd runs as mobile) */
static int pcm_ring_open(void)
{
	if (pcm_ring)
		return 0;
	int fd = open(SWEETPCM_PATH, O_RDWR | O_CREAT, 0666);
	if (fd < 0 || ftruncate(fd, SWEETPCM_SIZE) || fchmod(fd, 0666)) {
		perror(SWEETPCM_PATH);
		if (fd >= 0)
			close(fd);
		return -1;
	}
	void *m = mmap(NULL, SWEETPCM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED) {
		perror("mmap " SWEETPCM_PATH);
		return -1;
	}
	pcm_ring = m;
	if (pcm_ring->magic != SWEETPCM_MAGIC || pcm_ring->frames != SWEETPCM_FRAMES) {
		memset(pcm_ring, 0, sizeof(*pcm_ring) - sizeof(pcm_ring->data));
		pcm_ring->rate = SWEETPCM_RATE;
		pcm_ring->frames = SWEETPCM_FRAMES;
		pcm_ring->channels = 2;
		pcm_ring->magic = SWEETPCM_MAGIC;
	}
	pcm_ring->rpos = pcm_ring->wpos;
	printf("pcm: ring %s, %u frames, wpos %llu\n", SWEETPCM_PATH, SWEETPCM_FRAMES,
	       (unsigned long long)pcm_ring->wpos);
	return 0;
}

/*
 * One period from the ring: whole periods only (silence while short).
 * 2026-11-17 (audio cut out every so often): the latency was kept near two periods (43 ms) and anything over four
 * (85 ms) was thrown away, so both a late write from the HAL (an underrun: 21 ms of silence) and a burst of a few
 * periods at once (a skip: up to 64 ms of audio dropped) were audible, and this phone's stalls make both common. Now
 * playback (re)starts only once three periods are in the ring, and only more than twelve (256 ms) are trimmed, back
 * to four. Latency ~64-85 ms in the ring plus the ADSP's queue.
 */
static int pcm_primed;
static void pcm_fill_ring(int16_t *s)
{
	const uint32_t n = PCM_PERIOD / 4;
	uint64_t w = pcm_ring->wpos, r = pcm_ring->rpos;
	if (w < r) {
		r = w;          /* the writer started over */
		pcm_primed = 0;
	}
	if (w - r > 12 * n) {
		r = w - 4 * n;
		pcm_skips++;
	}
	if (!pcm_primed && w - r < 3 * n) {
		memset(s, 0, PCM_PERIOD);
		pcm_ring->rpos = r;
		return;
	}
	pcm_primed = 1;
	if (w - r < n) {
		memset(s, 0, PCM_PERIOD);
		pcm_underruns++;
		pcm_primed = 0;
		pcm_ring->rpos = r;
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t k = (uint32_t)((r + i) % SWEETPCM_FRAMES);
		s[2 * i] = pcm_ring->data[2 * k];
		s[2 * i + 1] = pcm_ring->data[2 * k + 1];
	}
	pcm_ring->rpos = r + n;
}

/* send with explicit ports and token; wait for the basic result of opcode or for rsp (0: none) */
static int apr_cmd_ports(uint8_t svc, uint32_t opcode, uint16_t sport, uint16_t dport, uint32_t token,
			 const void *payload, uint16_t len, uint32_t rsp)
{
	uint8_t b[512];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_CMD, .pkt_size = (uint16_t)(sizeof(h) + len),
		.src_svc = svc, .src_domain = APR_DOMAIN_APPS, .src_port = sport,
		.dest_svc = svc, .dest_domain = APR_DOMAIN_ADSP, .dest_port = dport,
		.token = token, .opcode = opcode,
	};
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), payload, len);
	rsp_opcode = 0;
	rsp2_opcode = 0;
	if (edge_send(CH_APR, b, sizeof(h) + len))
		return -1;
	for (int t = 0; t < 200; t++) {
		edge_poll(5);
		if (rsp_opcode == opcode)
			return (int)rsp_status;
		if (rsp && rsp2_opcode == rsp)
			return 0;
	}
	printf("apr: no answer to %#x\n", opcode);
	return -1;
}

static int apr_cmd_ex(uint8_t svc, uint32_t opcode, uint16_t port, uint32_t token, const void *payload, uint16_t len,
		      uint32_t rsp)
{
	return apr_cmd_ports(svc, opcode, port, port, token, payload, len, rsp);
}

/* one period of the tone: amplitude 1000 of 32767 (about -30 dBFS), both channels */
static void pcm_fill(unsigned idx)
{
	int16_t s[PCM_PERIOD / 2];
	if (pcm_ring) {
		pcm_fill_ring(s);
		pm_wr(PCM_PA + (uint64_t)idx * PCM_PERIOD, s, sizeof(s));
		return;
	}
	for (unsigned i = 0; i < PCM_PERIOD / 4; i++) {
		int16_t v = edge_ms() < pcm_until ? (int16_t)(1000.0 * sin(pcm_phase)) : 0;
		pcm_phase += 2.0 * 3.14159265358979 * 440.0 / 48000.0;
		s[2 * i] = s[2 * i + 1] = v;
	}
	pm_wr(PCM_PA + (uint64_t)idx * PCM_PERIOD, s, sizeof(s));
}

static int pcm_write(unsigned idx)
{
	uint32_t wr[8] = { (uint32_t)(PCM_PA + (uint64_t)idx * PCM_PERIOD), PCM_SID_MSW, pcm_mem_handle, PCM_PERIOD, idx,
			   0, 0, 0 };
	uint8_t b[sizeof(struct apr_hdr) + sizeof(wr)];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_CMD, .pkt_size = sizeof(b),
		.src_svc = APR_SVC_ASM, .src_domain = APR_DOMAIN_APPS, .src_port = PCM_PORT,
		.dest_svc = APR_SVC_ASM, .dest_domain = APR_DOMAIN_ADSP, .dest_port = PCM_PORT,
		.token = idx, .opcode = ASM_DATA_CMD_WRITE_V2,
	};
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), wr, sizeof(wr));
	if (edge_send(CH_APR, b, sizeof(b)))
		return -1;
	pcm_inflight++;
	pcm_written++;
	return 0;
}

static void asm_write_done(uint32_t token, const uint32_t *w)
{
	if (pcm_inflight)
		pcm_inflight--;
	pcm_done++;
	if (w[3])
		printf("asm: write done %u status %#x\n", token, w[3]);
	if (pcm_open && (pcm_ring || edge_ms() < pcm_until + 500)) {
		pcm_fill(token % PCM_PERIODS);
		pcm_write(token % PCM_PERIODS);
	}
}

static int pcm_start(void)
{
	if (pcm_open)
		return 0;
	if (smmu_adsp_identity())
		return -1;
	/* what an earlier adspd left open in this ADSP boot (q6asm close, q6adm_device_close: dest_port = copp) */
	int c1 = apr_cmd_ex(APR_SVC_ASM, ASM_STREAM_CMD_CLOSE, PCM_PORT, PCM_SESSION, NULL, 0, 0);
	int c2 = apr_cmd_ports(APR_SVC_ADM, ADM_CMD_DEVICE_CLOSE_V5, AFE_PORT_QUAT_MI2S_RX, 0,
			       (uint32_t)AFE_PORT_QUAT_MI2S_RX << 16, NULL, 0, 0);
	printf("pcm: leftovers closed: session %d, copp 0 %d\n", c1, c2);
	FILE *hf = fopen(PCM_HANDLE_FILE, "r");
	uint32_t old = 0;
	if (hf) {
		if (fscanf(hf, "%x", &old) == 1 && old) {
			int c3 = apr_cmd_ex(APR_SVC_ASM, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, 0, PCM_SESSION << 8, &old, sizeof(old), 0);
			printf("pcm: unmapped the earlier ring handle %#x: %d\n", old, c3);
		}
		fclose(hf);
		unlink(PCM_HANDLE_FILE);
	}
	/* shared memory for the ring */
	struct __attribute__((packed)) {
		uint16_t pool, nregions;
		uint32_t flags;
		uint32_t lsw, msw, size;
	} map = { ADSP_MEMORY_MAP_SHMEM8_4K_POOL, 1, 0, (uint32_t)PCM_PA, PCM_SID_MSW, PCM_PERIOD * PCM_PERIODS };
	int st = apr_cmd_ex(APR_SVC_ASM, ASM_CMD_SHARED_MEM_MAP_REGIONS, 0, PCM_SESSION << 8, &map, sizeof(map),
			    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS);
	pcm_mem_handle = rsp2_w[0];
	printf("asm: map %llx+%x -> %d, handle %#x\n", (unsigned long long)PCM_PA, PCM_PERIOD * PCM_PERIODS, st,
	       pcm_mem_handle);
	if (st || !pcm_mem_handle)
		return -1;
	if ((hf = fopen(PCM_HANDLE_FILE, "w"))) {
		fprintf(hf, "%x\n", pcm_mem_handle);
		fclose(hf);
	}
	/* the stream */
	struct __attribute__((packed)) {
		uint32_t mode_flags;
		uint16_t sink, bits;
		uint32_t postproc, fmt;
	} open = { 0, 0, 16, ASM_NULL_POPP_TOPOLOGY, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	st = apr_cmd_ex(APR_SVC_ASM, ASM_STREAM_CMD_OPEN_WRITE_V3, PCM_PORT, PCM_SESSION, &open, sizeof(open), 0);
	printf("asm: open write session %u -> %d\n", PCM_SESSION, st);
	if (st)
		return -1;
	/* the COPP on the speaker port */
	struct __attribute__((packed)) {
		uint16_t flags, mode, ep1, ep2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} adm = { 0, ADM_PATH_PLAYBACK, AFE_PORT_QUAT_MI2S_RX, 0xffff, NULL_COPP_TOPOLOGY, 2, 16, 48000, { 1, 2 } };
	st = apr_cmd_ex(APR_SVC_ADM, ADM_CMD_DEVICE_OPEN_V5, AFE_PORT_QUAT_MI2S_RX, (uint32_t)AFE_PORT_QUAT_MI2S_RX << 16,
			&adm, sizeof(adm), ADM_CMDRSP_DEVICE_OPEN_V5);
	if (!st && rsp2_opcode == ADM_CMDRSP_DEVICE_OPEN_V5)
		st = (int)rsp2_w[0];
	pcm_copp = st ? -1 : (int)(rsp2_w[1] & 0xffff);	/* { status, u16 copp_id, u16 reserved } */
	printf("adm: open port %#x -> %d, copp %d\n", AFE_PORT_QUAT_MI2S_RX, st, pcm_copp);
	if (st)
		return -1;
	/* route the session to it */
	struct __attribute__((packed)) {
		uint32_t matrix, nsessions;
		uint16_t session, ncopps;
		uint16_t copp, pad;
	} route = { 0, 1, PCM_SESSION, 1, (uint16_t)pcm_copp, 0 };
	st = apr_cmd_ex(APR_SVC_ADM, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, 0, 0, &route, sizeof(route), 0);
	printf("adm: route session %u -> copp %d: %d\n", PCM_SESSION, pcm_copp, st);
	if (st)
		return -1;
	/* format and run */
	struct __attribute__((packed)) {
		uint32_t blk_size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} fmt = { 20, 2, 16, 48000, 1, 0, { 1, 2 } };
	st = apr_cmd_ex(APR_SVC_ASM, ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, PCM_PORT, PCM_SESSION, &fmt, sizeof(fmt), 0);
	printf("asm: media format 48000 Hz 2 ch 16-bit -> %d\n", st);
	if (st)
		return -1;
	uint32_t run[3] = { 0, 0, 0 };
	st = apr_cmd_ex(APR_SVC_ASM, ASM_SESSION_CMD_RUN_V2, PCM_PORT, PCM_SESSION, run, sizeof(run), 0);
	printf("asm: run -> %d\n", st);
	if (st)
		return -1;
	pcm_open = 1;
	return 0;
}

/* `tone MS`: the sine for MS milliseconds, then silence */
static void pcm_tone(unsigned ms)
{
	if (pcm_start())
		return;
	pcm_until = edge_ms() + ms;
	pcm_written = pcm_done = 0;
	if (!pcm_inflight)
		for (unsigned i = 0; i < PCM_INFLIGHT; i++) {
			pcm_fill(i);
			pcm_write(i);
		}
	printf("tone: 440 Hz for %u ms\n", ms);
}

/* `pcm on`: the stream runs on and plays SweetCodec's ring; `pcm off`: back to silence and stop */
static void pcm_ring_play(int on)
{
	if (!on) {
		pcm_ring = NULL;	/* the periods in flight drain, then nothing is refilled */
		pcm_until = 0;
		printf("pcm: ring off\n");
		return;
	}
	if (pcm_ring_open() || pcm_start())
		return;
	pcm_underruns = pcm_skips = 0;
	if (!pcm_inflight)
		for (unsigned i = 0; i < PCM_INFLIGHT; i++) {
			pcm_fill(i);
			pcm_write(i);
		}
	printf("pcm: playing the ring\n");
}

static void apr_rx_apps2(const uint8_t *d, uint32_t n)
{
	printf("[%6llu] apr_apps2: %u bytes\n", (unsigned long long)edge_ms(), n);
	apr_rx(d, n);
}

/*
 * ---- apps SMMU for the ADSP's DMA (as userland/wland/radio.c does for WLAN) ----
 * The ADSP reaches host memory through the apps SMMU (adsp_tbu, streams 0x1800-0x1bff): FastRPC sessions
 * 0x1b23-0x1b25 ("adsprpc-smd" context banks of the live DT), audio ION buffers 0x1b21, USB audio 0x1b2f.
 * sCR0.USFCFG is set and nothing matches those streams after ABL: the first CREATE_STATIC (physical
 * addresses, no stream set up) put the SoC into crashdump. Each stream goes to a context bank with
 * translation off, so the ADSP's DMA uses physical addresses.
 */
#define SMMU_PA		0x15000000ull
#define SMMU_SIZE	0x00100000u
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
 * the streams, one SMR each: the hypervisor takes only the HLOS streams of the live DT (FastRPC 0x1b23-0x1b25,
 * audio ION 0x1b21, USB audio 0x1b2f); an SMR with a mask, or any other 0x1b2x, reads back 0
 */
#ifdef SLPI
static const uint16_t adsp_sids[] = { 0x5a1, 0x5a2, 0x5a3 };	/* the live DT's "sdsprpc-smd" context banks */
#else
static const uint16_t adsp_sids[] = { 0x1b21, 0x1b23, 0x1b24, 0x1b25, 0x1b2f };
#endif

static int smmu_adsp_identity_locked(void)
{
	uint64_t s = SMMU_PA;
	uint32_t id0 = rd32(s + 0x20), id1 = rd32(s + 0x24);
	uint32_t nsmr = id0 & 0xff, ncb = id1 & 0xff;
	uint32_t psize = (id1 >> 31) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
	uint64_t gr1 = s + psize;
	unsigned nsid = sizeof(adsp_sids) / sizeof(adsp_sids[0]), ok = 0;
	int cb = -1;
	/* a bank already ours (our CBAR and SCTLR, M off), else the lowest free one */
	for (uint32_t c = 0; c < ncb && c < 256 && cb < 0; c++) {
		uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
		if (rd32(gr1 + 4 * c) == CB_CBAR && rd32(cbp) == CB_SCTLR && c >= 5)
			cb = (int)c;
	}
	uint64_t used[4] = { 0 };
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		if ((smr >> 31) && ((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
	}
	for (uint32_t c = 0; c < ncb && c < 256 && cb < 0; c++) {
		uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
		if (!(used[c / 64] & (1ull << (c % 64))) && !(rd32(cbp) & 1) && rd32(gr1 + 4 * c) == 0)
			cb = (int)c;
	}
	if (cb < 0 || (uint64_t)(npage + cb + 1) * psize > SMMU_SIZE) {
		printf("smmu: no free bank\n");
		return -1;
	}
	uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)cb * psize;
	if (rd32(gr1 + 4 * cb) != CB_CBAR || rd32(cbp) != CB_SCTLR) {
		wr32(cbp + 0x58, 0xffffffff);
		wr32(cbp + 0x20, 0);
		wr32(cbp + 0x24, 0);
		wr32(cbp + 0x30, 0);
		wr32(cbp + 0x10, 0);
		wr32(cbp + 0x38, 0);
		wr32(cbp + 0x3c, 0);
		wr32(gr1 + 0x800 + 4 * cb, CB_CBA2R);
		wr32(gr1 + 4 * cb, CB_CBAR);
		wr32(cbp, CB_SCTLR);
	}
	for (unsigned k = 0; k < nsid; k++) {
		int slot = -1, have = -1;
		for (uint32_t i = 0; i < nsmr && i < 128; i++) {
			uint32_t smr = rd32(s + 0x800 + 4 * i);
			if ((smr >> 31) && sid_match(smr, adsp_sids[k], 0))
				have = (int)i;
			else if (!(smr >> 31) && slot < 0)
				slot = (int)i;
		}
		if (have >= 0) {
			uint32_t s2cr = rd32(s + 0xc00 + 4 * have);
			int good = ((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)cb;
			printf("smmu: %#x already in SMR%d (S2CR %08x)%s\n", adsp_sids[k], have, s2cr, good ? "" : " -> another bank");
			ok += good;
			continue;
		}
		if (slot < 0) {
			printf("smmu: no free SMR for %#x\n", adsp_sids[k]);
			continue;
		}
		wr32(s + 0xc00 + 4 * slot, (uint32_t)cb);
		wr32(s + 0x800 + 4 * slot, (1u << 31) | adsp_sids[k]);
		uint32_t smr = rd32(s + 0x800 + 4 * slot), s2cr = rd32(s + 0xc00 + 4 * slot);
		int good = (smr >> 31) && (smr & 0x7fff) == adsp_sids[k] && (s2cr & 0xff) == (uint32_t)cb;
		if (!good)
			wr32(s + 0xc00 + 4 * slot, 2u << 16);	/* leave nothing half-written: fault */
		printf("smmu: %#x -> CB%d via SMR%d: SMR %08x S2CR %08x -> %s\n", adsp_sids[k], cb, slot, smr, s2cr,
		       good ? "ok" : "NOT as written");
		ok += good;
	}
	wr32(s + 0x70, 0);
	for (int i = 0; i < 1000 && (rd32(s + 0x74) & 1); i++)
		usleep(1000);
	smmu_done = ok == nsid;
	printf("smmu: %u of %u ADSP streams through CB%d (SCTLR %08x CBAR %08x, translation off)\n", ok, nsid, cb, rd32(cbp),
	       rd32(gr1 + 4 * cb));
	return smmu_done ? 0 : -1;
}

static int smmu_adsp_identity(void)
{
	const int lock = smmu_lock();		/* not beside wland's or the other DSP's claim */
	const int rc = smmu_adsp_identity_locked();
	smmu_unlock(lock);
	return rc;
}

/* the IOVA a DSP is given for a physical address: identity, except the SLPI's buffer under translation (below) */
static uint64_t xl_pa_base, xl_size;
static int xl_cb = -1;
#define XL_IOVA		0x80000000ull	/* adsprpc.c's va_start for the compute sessions' IOMMU domains */
static uint64_t rpc_iova(uint64_t pa)
{
	if (xl_cb >= 0 && pa >= xl_pa_base && pa < xl_pa_base + xl_size)
		return XL_IOVA + (pa - xl_pa_base);
	return pa;
}

#ifndef SLPI
#include "mic.h"
#endif

#ifdef SLPI
/*
 * 2026-11-30: stage-1 translation for the SLPI's FastRPC streams (0x5a1-0x5a3), as Android has them: their own
 * context bank with a page table, the invoke buffer at IOVA 0x80000000 (adsprpc.c's IOMMU window starts there;
 * 0xfeb00000 is above its 0xf8000000 end). Through the identity bank the attach crashed the sensors PD on its
 * first read of the buffer (EX frpck), and an SMEM buffer (inside the window) was never answered. Translation also
 * turns a bad DSP access into an SMMU fault with its address (FSR/FAR, printed by smmu_faults at ERR-FATAL)
 * instead of an anonymous crash. SLPID_SMMU_IDENTITY=1 goes back to the identity bank.
 * Page tables: AArch64 4K granule, 36-bit IOVA (T0SZ 28): level 1 (64 entries), one level 2, one level 3 (512
 * pages = 2 MB), at 0xfec00000 (free System RAM below 4 GB beside the buffer; nothing else uses it). Walks and
 * mappings non-cacheable (the SMMU is not coherent with the CPU here, and pm_wr writes straight to memory).
 */
#define XL_PT_PA	0xfec00000ull
#define XL_SCTLR	0x00000067u	/* M | TRE | AFE | CFRE | CFIE: translate; a fault aborts and is recorded */
#define XL_TCR		0x0080201cu	/* T0SZ 28 (36-bit IOVA), IRGN/ORGN non-cacheable, SH outer, TG0 4K, EPD1 */
#define XL_TCR2		0x00038002u	/* PASize 40 bits, SEP upstream (Linux arm-smmu) */
#define XL_MAIR0	0x0004ff44u	/* attr0 normal non-cacheable, attr1 write-back, attr2 device */
#define XL_PAGE		0x0000000000000643ull	/* page | AttrIndx 0 | AP RW any EL | SH outer | AF */

static int smmu_cbp(uint64_t *gr1, uint64_t *cb0, uint32_t *nsmr, uint32_t *ncb)
{
	uint32_t id0 = rd32(SMMU_PA + 0x20), id1 = rd32(SMMU_PA + 0x24);
	uint32_t psize = (id1 >> 31) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
	*nsmr = id0 & 0xff;
	*ncb = id1 & 0xff;
	*gr1 = SMMU_PA + psize;
	*cb0 = SMMU_PA + (uint64_t)npage * psize;
	return (int)psize;
}

static int smmu_slpi_xlate_locked(uint64_t pa, uint64_t size)
{
	uint64_t s = SMMU_PA, gr1, cb0;
	uint32_t nsmr, ncb;
	uint32_t psize = (uint32_t)smmu_cbp(&gr1, &cb0, &nsmr, &ncb);
	unsigned nsid = sizeof(adsp_sids) / sizeof(adsp_sids[0]), ok = 0;
	if (size > 0x200000 || (pa & 0xfff))
		return -1;
	int cb = -1;
	/* our bank from earlier in this boot (TTBR0 at our table), else the lowest bank nothing uses */
	for (uint32_t c = 5; c < ncb && c < 256 && cb < 0; c++)
		if (rd32(cb0 + c * psize + 0x20) == (uint32_t)XL_PT_PA && rd32(gr1 + 4 * c) == CB_CBAR)
			cb = (int)c;
	uint64_t used[4] = { 0 };
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		if ((smr >> 31) && ((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
	}
	for (uint32_t c = 5; c < ncb && c < 256 && cb < 0; c++)
		if (!(used[c / 64] & (1ull << (c % 64))) && !(rd32(cb0 + c * psize) & 1) && rd32(gr1 + 4 * c) == 0)
			cb = (int)c;
	if (cb < 0 || cb0 + (uint64_t)(cb + 1) * psize > s + SMMU_SIZE) {
		printf("smmu: no free bank for translation\n");
		return -1;
	}
	uint64_t cbp = cb0 + (uint64_t)cb * psize;

	/* the tables */
	static uint64_t l1[512], l2[512], l3[512];
	memset(l1, 0, sizeof(l1));
	memset(l2, 0, sizeof(l2));
	memset(l3, 0, sizeof(l3));
	/* 2026-11-30: the SLPI puts the address it is given on the bus as is, the context-bank tag in bits 32+
	 * included (first translated attach: translation fault at FAR 0x1_80000000, stream 0x5a1). So the window is
	 * mapped at every tag's alias, cb << 32 | 0x80000000 for cb 0-15 (level 1 index cb * 4 + 2). Through the
	 * identity bank those addresses were 0x1_feb00000 and 0x1_86189000: XNU's RAM, not our buffer, which is what
	 * the sensors PD crashed on (EX frpck) or waited on (the SMEM buffer). */
	for (unsigned t = 0; t < 16; t++)
		l1[t * 4 + ((XL_IOVA >> 30) & 3)] = (XL_PT_PA + 0x1000) | 3;
	l2[(XL_IOVA >> 21) & 511] = (XL_PT_PA + 0x2000) | 3;
	for (uint64_t o = 0; o < size; o += 0x1000)
		l3[o >> 12] = (pa + o) | XL_PAGE;
	if (pm_wr(XL_PT_PA, l1, sizeof(l1)) || pm_wr(XL_PT_PA + 0x1000, l2, sizeof(l2)) ||
	    pm_wr(XL_PT_PA + 0x2000, l3, sizeof(l3))) {
		printf("smmu: page tables not written\n");
		return -1;
	}
	uint64_t chk = 0;
	pm_rd(XL_PT_PA + 0x2000, &chk, 8);
	if (chk != l3[0]) {
		printf("smmu: page table reads back %016llx, not %016llx\n", (unsigned long long)chk, (unsigned long long)l3[0]);
		return -1;
	}

	/* the bank: off while it changes, then the walk registers, the TLB emptied, translation on */
	wr32(cbp, 0);
	wr32(cbp + 0x58, 0xffffffff);			/* FSR */
	wr32(gr1 + 0x800 + 4 * cb, CB_CBA2R);		/* AArch64 */
	wr32(gr1 + 4 * cb, CB_CBAR);			/* S1 translation, S2 bypass */
	wr32(cbp + 0x10, XL_TCR2);
	wr64(cbp + 0x20, XL_PT_PA);			/* TTBR0, ASID 0 */
	wr64(cbp + 0x28, 0);				/* TTBR1 */
	wr32(cbp + 0x30, XL_TCR);
	wr32(cbp + 0x38, XL_MAIR0);
	wr32(cbp + 0x3c, 0);
	wr32(cbp + 0x618, 0);				/* TLBIALL */
	wr32(cbp + 0x7f0, 0);				/* TLBSYNC */
	for (int i = 0; i < 1000 && (rd32(cbp + 0x7f4) & 1); i++)
		usleep(1000);
	wr32(cbp, XL_SCTLR);
	uint32_t r_sctlr = rd32(cbp), r_tcr = rd32(cbp + 0x30), r_ttbr = rd32(cbp + 0x20), r_tcr2 = rd32(cbp + 0x10);
	uint32_t r_mair = rd32(cbp + 0x38), r_cbar = rd32(gr1 + 4 * cb);
	printf("smmu: CB%d SCTLR %08x TCR %08x TCR2 %08x TTBR0 %08x%08x MAIR0 %08x CBAR %08x\n", cb, r_sctlr, r_tcr, r_tcr2,
	       rd32(cbp + 0x24), r_ttbr, r_mair, r_cbar);
	if (r_sctlr != XL_SCTLR || r_tcr != XL_TCR || r_ttbr != (uint32_t)XL_PT_PA || r_mair != XL_MAIR0 || r_cbar != CB_CBAR) {
		printf("smmu: CB%d did not take the translation registers as written: not using it\n", cb);
		wr32(cbp, CB_SCTLR);				/* leave it as an identity bank, not half-translating */
		return -1;
	}

	/* the streams to it */
	for (unsigned k = 0; k < nsid; k++) {
		int slot = -1, have = -1;
		for (uint32_t i = 0; i < nsmr && i < 128; i++) {
			uint32_t smr = rd32(s + 0x800 + 4 * i);
			if ((smr >> 31) && sid_match(smr, adsp_sids[k], 0))
				have = (int)i;
			else if (!(smr >> 31) && slot < 0)
				slot = (int)i;
		}
		int i = have >= 0 ? have : slot;
		if (i < 0) {
			printf("smmu: no free SMR for %#x\n", adsp_sids[k]);
			continue;
		}
		wr32(s + 0xc00 + 4 * i, (uint32_t)cb);
		if (have < 0)
			wr32(s + 0x800 + 4 * i, (1u << 31) | adsp_sids[k]);
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		int good = (smr >> 31) && (smr & 0x7fff) == adsp_sids[k] && ((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)cb;
		if (!good && have < 0)
			wr32(s + 0xc00 + 4 * i, 2u << 16);
		printf("smmu: %#x -> CB%d via SMR%d: SMR %08x S2CR %08x -> %s\n", adsp_sids[k], cb, i, smr, s2cr,
		       good ? "ok" : "NOT as written");
		ok += good;
	}
	wr32(s + 0x70, 0);					/* sTLBGSYNC */
	for (int i = 0; i < 1000 && (rd32(s + 0x74) & 1); i++)
		usleep(1000);
	if (ok != nsid)
		return -1;
	xl_cb = cb;
	xl_pa_base = pa;
	xl_size = size;
	printf("smmu: %u of %u SLPI streams translated by CB%d: IOVA (tag << 32 |) %llx-%llx -> %llx (tables at %llx)\n", ok, nsid, cb,
	       (unsigned long long)XL_IOVA, (unsigned long long)(XL_IOVA + size - 1), (unsigned long long)pa,
	       (unsigned long long)XL_PT_PA);
	return 0;
}

static int smmu_slpi_xlate(uint64_t pa, uint64_t size)
{
	const int lock = smmu_lock();		/* not beside wland's or the other DSP's claim */
	const int rc = smmu_slpi_xlate_locked(pa, size);
	smmu_unlock(lock);
	return rc;
}

/* the global fault and each SLPI stream's bank: syndrome and address; cleared after printing */
static void smmu_faults(const char *when)
{
	uint64_t s = SMMU_PA, gr1, cb0;
	uint32_t nsmr, ncb;
	uint32_t psize = (uint32_t)smmu_cbp(&gr1, &cb0, &nsmr, &ncb);
	uint32_t gfsr = rd32(s + 0x48);
	printf("smmu fault (%s): sGFSR %08x sGFSYNR0 %08x sGFSYNR1 %08x sGFSYNR2 %08x sGFAR %08x%08x\n", when, gfsr,
	       rd32(s + 0x50), rd32(s + 0x54), rd32(s + 0x58), rd32(s + 0x44), rd32(s + 0x40));
	if (gfsr)
		wr32(s + 0x48, gfsr);
	uint64_t seen = 0;
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		int ours = 0;
		for (unsigned k = 0; k < sizeof(adsp_sids) / sizeof(adsp_sids[0]); k++)
			ours |= (smr >> 31) && sid_match(smr, adsp_sids[k], 0);
		uint32_t c = s2cr & 0xff;
		if (!ours || ((s2cr >> 16) & 3) || c >= ncb || c >= 64 || (seen & (1ull << c)))
			continue;
		seen |= 1ull << c;
		uint64_t cbp = cb0 + (uint64_t)c * psize;
		uint32_t fsr = rd32(cbp + 0x58);
		printf("smmu fault (%s): SMR%u %08x CB%u FSR %08x FSYNR0 %08x FSYNR1 %08x FAR %08x%08x CBFRSYNRA %08x\n", when, i,
		       smr, c, fsr, rd32(cbp + 0x68), rd32(cbp + 0x6c), rd32(cbp + 0x64), rd32(cbp + 0x60),
		       rd32(gr1 + 0x400 + 4 * c));
		if (fsr)
			wr32(cbp + 0x58, fsr);
	}
}
#endif

/*
 * ---- FastRPC (Linux drivers/misc/fastrpc.c; downstream drivers/char/adsprpc.c of this phone) ----
 * Android starts the audio PD with `adsprpcd audiopd`: INIT_CREATE_STATIC (method 8 on the init handle 1)
 * with { pgid, namelen, pageslen }, the name and one page: the PD's remote heap. Without it AFE, ASM and ADM
 * (all in the audio PD) never answer. The ADSP session has no SMMU (no ADSP compute context bank in the DT)
 * and no remote-heap VMID, so addresses are physical (through the identity context bank above) and the heap is plain memory: the ADSP's CMA region
 * adsp_region of Android (0xfd800000, 16 MB below 4 GB), which XNU does not use (its RAM starts at 4 GB).
 */
#define RPC_HEAP_PA	0xfd800000ull
#define RPC_HEAP_SIZE	0x00f00000ull
#ifdef SLPI
/* 2026-11-30: slpid's own invoke buffer. 0xfe700000 is adspd's (the audio daemon runs at the same time and the ADSP
 * holds a pending listener call in it); 0xfeb00000-0xfec00000 is free System RAM below 4 GB outside XNU and the
 * GPU pool (hotdogg: the pool is 0xc4000000-0xf0000000, adspd 0xfd800000-0xfe800000). */
#define RPC_BUF_PA	0xfeb00000ull
#else
#define RPC_BUF_PA	0xfe700000ull	/* the invoke buffer: metadata + copies of the arguments */
#endif
#define RPC_BUF_SIZE	0x00100000ull
#define RPC_ALIGN	128
#define RPC_INIT_HANDLE	1
/*
 * The session's context bank in bits 32+ of every address the ADSP is given for the invoke buffer (adsprpc.c
 * fastrpc_buf_alloc: buf->phys += smmu.cb << 32, cb = iommus SID & 0xf): the ADSP picks its stream from it.
 * The first ADSP session is 0x1b23, cb 3. Bare physical addresses meant cb 0 (stream 0x1b20, not set up):
 * most likely the crashdump of every earlier invoke. The audio PD's remote heap stays physical (CMA, no cb).
 */
#ifdef SLPI
/* the SLPI's first FastRPC session is 0x5a1 (cb13 "sdsprpc-smd"): adsprpc.c's cb = SID & 0xf = 1. 3 (0x5a3, the
 * ADSP's value) put the phone into crashdump at the first invoke (2026-11-30). */
#define RPC_CB		1ull
#else
#define RPC_CB		3ull
#endif
static uint64_t rpc_cb = RPC_CB;	/* slpid serve: "attachx" may change it */
#define RPC_DSP(pa)	((rpc_cb << 32) | rpc_iova(pa))
#define RPC_SCALARS(m, in, out)	((((m) & 0x1f) << 24) | (((in) & 0xff) << 16) | (((out) & 0xff) << 8))

#define LST_BUFCAP_RD	0x10000u	/* = LST_BUFCAP (the listener's buffers) */

struct rpc_msg {
	int32_t pid, tid;
	uint64_t ctx;
	uint32_t handle, sc;
	uint64_t addr, size;
} __attribute__((packed));

/*
 * Calls by slot, each with its own part of the invoke buffer: slot 0 for calls we wait for, slot 1 for the
 * listener's next2, which the ADSP holds until the audio PD calls the HLOS. Answers are matched by ctx.
 */
#define RPC_SLOTS	2
#define RPC_SLOT_SIZE	0x80000u
static uint64_t rpc_buf_pa = RPC_BUF_PA;	/* slpid serve: "smembuf" moves slot 0 into SMEM */

/* the DSP's FastRPC streams: the SLPI's translated (unless SLPID_SMMU_IDENTITY=1), the ADSP's identity */
static int smmu_streams(void)
{
#ifdef SLPI
	if (!getenv("SLPID_SMMU_IDENTITY")) {
		uint64_t base = rpc_buf_pa & ~0xfffull;
		if (xl_cb >= 0 && xl_pa_base == base)
			return 0;
		return smmu_slpi_xlate(base, base == RPC_BUF_PA ? RPC_BUF_SIZE : 0x3000);
	}
#endif
	return smmu_adsp_identity();
}
#define RPC_SLOT_PA(s)	(rpc_buf_pa + (uint64_t)(s) * RPC_SLOT_SIZE)
#ifdef SLPI
/* the sensors PD: 2 (mainline SENSORS_PD). On this SLPI pd 2 answers the attach (0x8000040e AEE_EBADPARM with
 * client id 0), pd 1 took the SLPI down (ERR-FATAL), 2026-11-30. */
#define RPC_USER_PD	2
#else
#define RPC_USER_PD	1	/* the audio PD */
#endif
#define RPC_PID		1234	/* the audio PD's process (CREATE_STATIC pgid): user calls carry it as pid */
#define RPC_MAXBUF	8

struct rpc_call {
	int busy, done;
	uint64_t ctx;
	int32_t ret;
	uint32_t outoff[RPC_MAXBUF], outlen[RPC_MAXBUF];
	unsigned nout;
};
static struct rpc_call rpc_calls[RPC_SLOTS];

static void fastrpc_rx(const uint8_t *d, uint32_t n)
{
	uint64_t ctx = 0;
	int32_t ret = 0;
	if (n >= 12) {
		memcpy(&ctx, d, 8);
		memcpy(&ret, d + 8, 4);
	}
	for (unsigned s = 0; s < RPC_SLOTS; s++)
		if (rpc_calls[s].busy && rpc_calls[s].ctx == ctx) {
			rpc_calls[s].ret = ret;
			rpc_calls[s].done = 1;
			if (s == 0 || ret)
				printf("[%6llu] fastrpc: < slot %u ctx %#llx retval %d (%#x)\n", (unsigned long long)edge_ms(), s,
				       (unsigned long long)ctx, ret, (uint32_t)ret);
			return;
		}
	printf("[%6llu] fastrpc: < %u bytes for no call: ctx %#llx retval %d\n", (unsigned long long)edge_ms(), n,
	       (unsigned long long)ctx, ret);
}

/*
 * Send an invoke (fastrpc_get_args layout): nin in-buffers copied into the slot, nout out-buffers of outcap
 * bytes reserved after them. Addresses as the ADSP sees them carry the context bank (RPC_DSP).
 */
static int rpc_send(unsigned slot, int32_t pid, uint32_t handle, uint32_t method, const void *const *in,
		    const uint32_t *inlen, unsigned nin, const uint32_t *outcap, unsigned nout, uint32_t pd)
{
	struct rpc_call *c = &rpc_calls[slot];
	unsigned n = nin + nout;
	uint32_t meta = n * (16 + 8 + 16) + 8 * 16 + 4 * 64;	/* remote_buf, invoke_buf, phy_page; fdlist, crclist */
	static uint8_t b[RPC_SLOT_SIZE];
	uint64_t base = RPC_SLOT_PA(slot);
	if (n > RPC_MAXBUF)
		return -1;
	memset(b, 0, meta);
	uint32_t off = meta;
	for (unsigned i = 0; i < n; i++) {
		off = (off + RPC_ALIGN - 1) & ~(uint32_t)(RPC_ALIGN - 1);
		uint64_t len = i < nin ? inlen[i] : outcap[i - nin];
		if (off + len > RPC_SLOT_SIZE)
			return -1;
		uint64_t pv = base + off;
		uint64_t pg = pv & ~0xfffull, pgs = (((pv + (len ? len : 1) - 1) & ~0xfffull) - pg) / 0x1000 + 1;
		pg = RPC_DSP(pg);
		memcpy(b + 16 * i, &pv, 8);
		memcpy(b + 16 * i + 8, &len, 8);
		uint32_t num = len ? 1 : 0, pgidx = i;
		memcpy(b + 16 * n + 8 * i, &num, 4);
		memcpy(b + 16 * n + 8 * i + 4, &pgidx, 4);
		uint64_t psz = pgs * 0x1000;
		memcpy(b + 24 * n + 16 * i, &pg, 8);
		memcpy(b + 24 * n + 16 * i + 8, &psz, 8);
		if (i < nin) {
			memcpy(b + off, in[i], inlen[i]);
		} else {
			memset(b + off, 0, len);
			c->outoff[i - nin] = off;
			c->outlen[i - nin] = (uint32_t)len;
		}
		off += (uint32_t)len;
	}
	uint32_t size = (off + 0xfff) & ~0xfffu;
	pm_wr(base, b, (off + 3) & ~3u);
	static uint32_t ctxseq = 1;
	struct rpc_msg m = {
		.pid = pid, .tid = 1234 + (int32_t)slot, .ctx = ((uint64_t)(ctxseq++) << 8) | pd, .handle = handle,
		.sc = RPC_SCALARS(method, nin, nout), .addr = RPC_DSP(base), .size = size,
	};
	c->busy = 1;
	c->done = 0;
	c->ctx = m.ctx;
	c->nout = nout;
	if (slot == 0)
		printf("[%6llu] fastrpc: > handle %u method %u, %u in / %u out, buffer %llx+%x, ctx %#llx\n",
		       (unsigned long long)edge_ms(), handle, method, nin, nout, (unsigned long long)m.addr, size,
		       (unsigned long long)m.ctx);
	if (edge_send(CH_RPC, &m, sizeof(m))) {
		c->busy = 0;
		return -1;
	}
	return 0;
}

/* the call in slot answered: its retval, or -1 after ms */
static int rpc_wait(unsigned slot, unsigned ms)
{
	struct rpc_call *c = &rpc_calls[slot];
	for (unsigned t = 0; t < ms / 10 && !c->done; t++) {
		edge_poll(10);
		smp2p_service();
	}
	if (!c->done) {
		printf("fastrpc: slot %u: no answer in %u ms\n", slot, ms);
		c->busy = 0;
		return -1;
	}
	c->busy = 0;
	return c->ret;
}

/* out-buffer i of the answered call in slot */
static int rpc_out(unsigned slot, unsigned i, void *dst, uint32_t len)
{
	struct rpc_call *c = &rpc_calls[slot];
	if (i >= c->nout || len > c->outlen[i])
		return -1;
	/* 2026-11-30: /dev/pmem reads whole 32-bit words: a 41-byte listener call failed (EINVAL) and the call was
	 * decoded from the last one's stale bytes. Read rounded up (inside the reserved out-buffer), copy len. */
	uint32_t whole = (len + 3) & ~3u;
	if (whole == len || whole > c->outlen[i])
		return pm_rd(RPC_SLOT_PA(slot) + c->outoff[i], dst, len);
	static uint8_t tmp[LST_BUFCAP_RD];
	if (whole > sizeof(tmp))
		return -1;
	if (pm_rd(RPC_SLOT_PA(slot) + c->outoff[i], tmp, whole))
		return -1;
	memcpy(dst, tmp, len);
	return 0;
}

/* a kernel call (pid 0) with in-buffers only, as the driver's init calls */
static int fastrpc_invoke(uint32_t handle, uint32_t method, const void *const *in, const uint32_t *inlen, unsigned nin,
			  uint32_t pd)
{
#ifdef SLPI
	/* the attach with client id 0 got AEE_EBADPARM: the sensors PD wants the client id in the message to be the
	 * one in its argument (RPC_PID) */
	if (rpc_send(0, RPC_PID, handle, method, in, inlen, nin, NULL, 0, pd))
#else
	if (rpc_send(0, 0, handle, method, in, inlen, nin, NULL, 0, pd))	/* kernel messages: client id 0 (Linux fastrpc) */
#endif
		return -1;
	return rpc_wait(0, 10000);
}

/* INIT_ATTACH (method 0 on the init handle, in: the pgid): joins the ADSP's guest OS process. No heap and no
 * new PD: only the transport and the argument buffer through the SMMU, to tell those from the audio PD. */
static int fastrpc_attach(void)
{
	if (!edge_ready(CH_RPC) || smmu_streams()) {
		printf("attach: channel or SMMU streams not ready\n");
		return -1;
	}
	int32_t pgid = 1234;
	const void *in[1] = { &pgid };
	const uint32_t len[1] = { sizeof(pgid) };
#ifdef SLPI
	int r = fastrpc_invoke(RPC_INIT_HANDLE, 0, in, len, 1, RPC_USER_PD);	/* attach to the sensors PD */
	smmu_faults("after attach");
#else
	int r = fastrpc_invoke(RPC_INIT_HANDLE, 0, in, len, 1, 0);
#endif
	printf("attach: -> %d\n", r);
	return r;
}

static int audiopd_create(void)
{
	if (!edge_ready(CH_RPC)) {
		printf("audiopd: %s not open (open it first)\n", CH_RPC->name);
		return -1;
	}
	if (smmu_adsp_identity()) {
		printf("audiopd: the ADSP's SMMU streams are not set up: not invoking (crashdump otherwise)\n");
		return -1;
	}
	static const char name[] = "audiopd";
	struct { int32_t pgid; uint32_t namelen, pageslen; } inbuf = { 1234, sizeof(name), 1 };
	struct { uint64_t addr, size; } page = { RPC_HEAP_PA, RPC_HEAP_SIZE };
	const void *in[3] = { &inbuf, name, &page };
	const uint32_t len[3] = { sizeof(inbuf), sizeof(name), sizeof(page) };
	printf("audiopd: CREATE_STATIC \"%s\", remote heap %llx+%llx\n", name, (unsigned long long)RPC_HEAP_PA,
	       (unsigned long long)RPC_HEAP_SIZE);
	int r = fastrpc_invoke(RPC_INIT_HANDLE, 8, in, len, 3, 1);
	printf("audiopd: -> %d\n", r);
	return r;
}

/*
 * ---- default listener (quic/fastrpc adsp_default_listener.c, listener_android.c; BSD-3-Clause) ----
 * Android's `adsprpcd audiopd` then opens "adsp_default_listener" through remotectl (handle 0), registers it
 * and serves the audio PD's calls to the HLOS in a loop of adsp_listener next2 (handle 3, method 4): each
 * answer carries the next call (ctx, handle, sc and its in-buffers packed as listener_buf.h: per buffer a
 * 32-bit length, 8-byte alignment, the bytes; then the out-buffer lengths). This first version only logs the
 * calls and answers AEE_EUNSUPPORTED, to see what the PD asks for.
 */
#define RPC_REMOTECTL_HANDLE	0
#define RPC_LISTENER_HANDLE	3
#define LST_BUFCAP		0x10000u
#define AEE_EUNSUPPORTED	20

static int lst_on;
static uint32_t lst_ctx;
static int32_t lst_result;
static uint8_t lst_out[LST_BUFCAP];
static uint32_t lst_outlen;
static unsigned lst_calls;

static int remotectl_open(const char *name, uint32_t *handle)
{
	uint32_t namelen = (uint32_t)strlen(name) + 1, prim[2] = { namelen, 128 };
	const void *in[2] = { prim, name };
	const uint32_t inlen[2] = { sizeof(prim), namelen }, outcap[2] = { 8, 128 };
	if (rpc_send(0, RPC_PID, RPC_REMOTECTL_HANDLE, 0, in, inlen, 2, outcap, 2, RPC_USER_PD))
		return -1;
	int r = rpc_wait(0, 10000);
	uint32_t rout[2] = { 0, 0 };
	char dlerr[128] = { 0 };
	if (r == 0) {
		rpc_out(0, 0, rout, sizeof(rout));
		rpc_out(0, 1, dlerr, sizeof(dlerr));
		dlerr[sizeof(dlerr) - 1] = 0;
	}
	printf("remotectl: open \"%s\" -> %d, handle %#x, nErr %d%s%s\n", name, r, rout[0], (int32_t)rout[1],
	       dlerr[0] ? ", dlerror: " : "", dlerr);
	*handle = rout[0];
	return r ? r : (int32_t)rout[1];
}

static int rpc_call0(uint32_t handle, uint32_t method, const char *what)
{
	if (rpc_send(0, RPC_PID, handle, method, NULL, NULL, 0, NULL, 0, RPC_USER_PD))
		return -1;
	int r = rpc_wait(0, 10000);
	printf("%s -> %d\n", what, r);
	return r;
}

/* next2: the answer to the previous call (lst_ctx, lst_result, lst_out) and room for the next one */
static int listener_next(void)
{
	uint32_t prim[4] = { lst_ctx, (uint32_t)lst_result, lst_outlen, LST_BUFCAP };
	const void *in[2] = { prim, lst_out };
	const uint32_t inlen[2] = { sizeof(prim), lst_outlen }, outcap[2] = { 16, LST_BUFCAP };
	return rpc_send(1, RPC_PID, RPC_LISTENER_HANDLE, 4, in, inlen, 2, outcap, 2, RPC_USER_PD);
}

static void dump_buf(const char *what, const uint8_t *p, uint32_t n)
{
	int text = n > 1;
	for (uint32_t i = 0; i < n; i++)
		if ((p[i] < 0x20 || p[i] > 0x7e) && !(p[i] == 0 && i == n - 1))
			text = 0;
	if (text) {
		printf("%s%u bytes \"%.*s\"\n", what, n, (int)n, (const char *)p);
		return;
	}
	printf("%s%u bytes:", what, n);
	for (uint32_t i = 0; i < n && i < 48; i++)
		printf(" %02x", p[i]);
	printf("%s\n", n > 48 ? " ..." : "");
}

/* one call from the audio PD: log it, answer AEE_EUNSUPPORTED */
#ifdef SLPI
/*
 * ---- the sensors PD's files (2026-11-30) ----
 * The PD opens "apps_std" through remotectl (handle 0) and reads its registry and configuration with it, as
 * postmarketOS hexagonrpcd -s serves it (hexagonrpcd/localctl.c, apps_std.c; read-only there too). Method numbers
 * are apps_std.idl's: 0 fopen, 2 fflush, 3 fclose, 4 fread, 5 fwrite, 8 ftell, 9 fseek, 10 flen, 16 getenv,
 * 19 fopen_with_env, 22 fileExists, 26 opendir, 27 closedir, 28 readdir, 29 mkdir, 31+ (the id in the first word
 * of the primary in-buffer): 31 stat. Answers are packed as hexagonrpcd's outbufs_encode: per out-buffer a 32-bit
 * length, then (if not empty) the data from the next 8-byte boundary.
 * Every DSP path is looked up under SNS_ROOT (default /var/local/sensors), e.g. /mnt/vendor/persist/sensors/registry
 * -> /var/local/sensors/mnt/vendor/persist/sensors/registry; ".." is refused. Writes are refused (AEE_EUNSUPPORTED),
 * as hexagonrpcd does. Every call is logged with its path and result.
 */
#define AEE_EFAILED	1
#define AEE_EBADPARM	14
#define LST_IFACE_APPS_STD	1
#define LST_MAXFD	32

static int lst_fd[LST_MAXFD];	/* the PD's file handles: index + 1 -> host fd + 1 (0 = free) */
static DIR *lst_dir[LST_MAXFD];

static const char *sns_root(void)
{
	const char *r = getenv("SNS_ROOT");
	return r && *r ? r : "/var/local/sensors";
}

static int sns_path(const char *dsp, char *out, size_t cap)
{
	if (!dsp || strstr(dsp, ".."))
		return -1;
	while (*dsp == '/')
		dsp++;
	int n = snprintf(out, cap, "%s/%s", sns_root(), dsp);
	return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* the in-buffers of a call: pointers into bufs and lengths, as listener_dispatch walked them */
struct lst_in { const uint8_t *p[RPC_MAXBUF * 2]; uint32_t len[RPC_MAXBUF * 2]; uint32_t outlen[RPC_MAXBUF * 2]; };

static const char *lst_str(const struct lst_in *a, unsigned i)
{
	if (!a->len[i] || a->p[i][a->len[i] - 1] != 0)
		return NULL;			/* not NUL-terminated */
	return (const char *)a->p[i];
}

/* the answer: out-buffers of the sizes the call asked for, filled from outs (NULL = zeros) */
static void lst_answer(int32_t result, unsigned nout, const struct lst_in *a, const void *const *outs, const uint32_t *olen)
{
	uint32_t off = 0;
	for (unsigned i = 0; i < nout; i++) {
		uint32_t len = a->outlen[i];
		if (off + 4 + 8 + len > LST_BUFCAP)
			break;
		memcpy(lst_out + off, &len, 4);
		off += 4;
		if (len) {
			off = (off + 7) & ~7u;
			memset(lst_out + off, 0, len);
			if (outs && outs[i])
				memcpy(lst_out + off, outs[i], olen[i] < len ? olen[i] : len);
			off += len;
		}
	}
	lst_result = result;
	lst_outlen = off;
}

static int lst_newfd(int host)
{
	for (int i = 0; i < LST_MAXFD; i++)
		if (!lst_fd[i]) {
			lst_fd[i] = host + 1;
			return i + 1;
		}
	close(host);
	return -1;
}

static int lst_host(uint32_t fd)
{
	return fd >= 1 && fd <= LST_MAXFD && lst_fd[fd - 1] ? lst_fd[fd - 1] - 1 : -1;
}

static void lst_serve(uint32_t handle, unsigned method, const uint8_t *bufs, uint32_t n, unsigned nin, unsigned nout)
{
	struct lst_in a;
	memset(&a, 0, sizeof(a));
	static const uint8_t none[8];
	uint32_t off = 0;
	for (unsigned i = 0; i < nin && i < RPC_MAXBUF * 2 && off + 4 <= n; i++) {
		memcpy(&a.len[i], bufs + off, 4);
		off += 4;
		a.p[i] = none;
		if (a.len[i]) {
			off = (off + 7) & ~7u;
			if (off + a.len[i] > n) {
				a.len[i] = 0;
				break;
			}
			a.p[i] = bufs + off;
			off += a.len[i];
		}
	}
	for (unsigned i = 0; i < nout && i < RPC_MAXBUF * 2 && off + 4 <= n; i++) {
		memcpy(&a.outlen[i], bufs + off, 4);
		off += 4;
	}
	/* primary in-buffer words; method 31 carries the real method in the first */
	uint32_t w[8] = { 0 };
	memcpy(w, a.p[0], a.len[0] < sizeof(w) ? a.len[0] : sizeof(w));
	unsigned wi = 0;
	if (method == 31 && a.len[0] >= 4)
		method = w[wi++];
	char path[1024];
	const void *outs[4] = { NULL };
	uint32_t olen[4] = { 0 };

	if (handle == 0) {				/* remotectl */
		if (method == 0) {			/* open(name) -> { handle, error }, dlerror */
			const char *name = lst_str(&a, 1);
			uint32_t r[2] = { 0, (uint32_t)-5 };
			if (name && !strcmp(name, "apps_std"))
				r[0] = LST_IFACE_APPS_STD, r[1] = 0;
			printf("files: remotectl open \"%s\" -> %s\n", name ? name : "?", r[1] ? "not served (-5)" : "apps_std");
			outs[0] = r;
			olen[0] = sizeof(r);
			lst_answer(r[1] ? -5 : 0, nout, &a, outs, olen);
		} else {				/* close */
			lst_answer(0, nout, &a, NULL, NULL);
		}
		return;
	}
	if (handle != LST_IFACE_APPS_STD) {
		printf("files: handle %#x method %u: no such interface\n", handle, method);
		lst_answer(AEE_EBADPARM, nout, &a, NULL, NULL);
		return;
	}
	switch (method) {
	case 0:						/* fopen(name, mode) -> fd */
	case 19: {					/* fopen_with_env(env, delim, name, mode) -> fd */
		const char *env = method == 19 ? lst_str(&a, 1) : NULL;
		const char *name = lst_str(&a, method == 19 ? 3 : 1), *mode = lst_str(&a, method == 19 ? 4 : 2);
		uint32_t fd = 0;
		int32_t r = AEE_EFAILED;
		if (!name || !mode) {
			r = AEE_EBADPARM;
		} else if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) {
			r = AEE_EUNSUPPORTED;
		} else {
			/* a relative name with an env search path: the DSP library and config directories of Android */
			static const char *const libdirs[] = { "", "vendor/lib/rfsa/adsp/", "vendor/dsp/sdsp/", "vendor/dsp/",
							       "vendor/etc/sensors/", NULL };
			for (unsigned d = 0; libdirs[d] && r; d++) {
				if (d && (name[0] == '/' || !env))
					break;
				char rel[600];
				snprintf(rel, sizeof(rel), "%s%s", libdirs[d], name);
				if (sns_path(rel, path, sizeof(path)))
					break;
				int h = open(path, O_RDONLY);
				if (h >= 0) {
					int v = lst_newfd(h);
					if (v > 0)
						fd = (uint32_t)v, r = 0;
				}
			}
		}
		static unsigned refused;	/* the registry tries its temp.json 2500 times a boot; one line is enough */
		if (r != AEE_EUNSUPPORTED || refused++ == 0)
			printf("files: fopen%s %s%s%s \"%s\" -> %d%s\n", method == 19 ? "_with_env" : "", env ? env : "",
		       env ? " " : "", name ? name : "?", mode ? mode : "?", r, r ? "" : " (found)");
		outs[0] = &fd;
		olen[0] = 4;
		lst_answer(r, nout, &a, outs, olen);
		return;
	}
	case 2:						/* fflush */
		lst_answer(0, nout, &a, NULL, NULL);
		return;
	case 3: {					/* fclose */
		int h = lst_host(w[wi]);
		if (h >= 0) {
			close(h);
			lst_fd[w[wi] - 1] = 0;
		}
		lst_answer(h >= 0 ? 0 : AEE_EFAILED, nout, &a, NULL, NULL);
		return;
	}
	case 4: {					/* fread({fd, size}) -> { written, eof }, data */
		int h = lst_host(w[wi]);
		uint32_t want = w[wi + 1], cap = a.outlen[1];
		static uint8_t data[LST_BUFCAP];
		if (want > cap)
			want = cap;
		if (want > sizeof(data) - 256)
			want = sizeof(data) - 256;	/* the answer (both out-buffers) must fit the listener's buffer */
		ssize_t got = h >= 0 ? read(h, data, want) : -1;
		uint32_t meta[2] = { got > 0 ? (uint32_t)got : 0, got >= 0 && (uint32_t)got < w[wi + 1] };
		outs[0] = meta;
		olen[0] = sizeof(meta);
		outs[1] = data;
		olen[1] = meta[0];
		lst_answer(got < 0 ? AEE_EFAILED : 0, nout, &a, outs, olen);
		return;
	}
	case 9: {					/* fseek({fd, pos, whence}) */
		int h = lst_host(w[wi]);
		static const int wh[3] = { SEEK_SET, SEEK_CUR, SEEK_END };
		off_t r = h >= 0 && w[wi + 2] < 3 ? lseek(h, (off_t)(int32_t)w[wi + 1], wh[w[wi + 2]]) : -1;
		lst_answer(r < 0 ? AEE_EFAILED : 0, nout, &a, NULL, NULL);
		return;
	}
	case 8:						/* ftell -> position */
	case 10: {					/* flen -> length */
		int h = lst_host(w[wi]);
		struct stat st;
		uint64_t v = 0;
		int ok = h >= 0;
		if (ok && method == 8)
			v = (uint64_t)lseek(h, 0, SEEK_CUR);
		else if (ok && fstat(h, &st) == 0)
			v = (uint64_t)st.st_size;
		else
			ok = 0;
		outs[0] = &v;
		olen[0] = 8;
		lst_answer(ok ? 0 : AEE_EFAILED, nout, &a, outs, olen);
		return;
	}
	case 22: {					/* fileExists(path) -> bool */
		const char *p = lst_str(&a, 1);
		uint32_t yes = p && sns_path(p, path, sizeof(path)) == 0 && access(path, F_OK) == 0;
		printf("files: exists \"%s\" -> %u\n", p ? p : "?", yes);
		outs[0] = &yes;
		olen[0] = 4;
		lst_answer(0, nout, &a, outs, olen);
		return;
	}
	case 26: {					/* opendir(path) -> handle */
		const char *p = lst_str(&a, 1);
		uint64_t dh = 0;
		int32_t r = AEE_EFAILED;
		DIR *d = p && sns_path(p, path, sizeof(path)) == 0 ? opendir(path) : NULL;
		for (int i = 0; d && i < LST_MAXFD; i++)
			if (!lst_dir[i]) {
				lst_dir[i] = d;
				dh = (uint64_t)i + 1;
				r = 0;
				d = NULL;
			}
		if (d)
			closedir(d);
		printf("files: opendir \"%s\" -> %d\n", p ? p : "?", r);
		outs[0] = &dh;
		olen[0] = 8;
		lst_answer(r, nout, &a, outs, olen);
		return;
	}
	case 27: {					/* closedir(handle) */
		uint64_t dh = 0;
		memcpy(&dh, a.p[0] + 4 * wi, a.len[0] >= 4 * wi + 8 ? 8 : 0);
		if (dh >= 1 && dh <= LST_MAXFD && lst_dir[dh - 1]) {
			closedir(lst_dir[dh - 1]);
			lst_dir[dh - 1] = NULL;
		}
		lst_answer(0, nout, &a, NULL, NULL);
		return;
	}
	case 28: {					/* readdir(handle) -> { inode, name[255], eof } */
		uint64_t dh = 0;
		memcpy(&dh, a.p[0] + 4 * wi, a.len[0] >= 4 * wi + 8 ? 8 : 0);
		static uint8_t ent[512];
		memset(ent, 0, sizeof(ent));
		uint32_t cap = a.outlen[0] < sizeof(ent) ? a.outlen[0] : (uint32_t)sizeof(ent);
		struct dirent *e = NULL;
		DIR *d = dh >= 1 && dh <= LST_MAXFD ? lst_dir[dh - 1] : NULL;
		while (d && (e = readdir(d)) && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")))
			;
		if (e && cap > 8)
			snprintf((char *)ent + 4, cap - 8 < 255 ? cap - 8 : 255, "%s", e->d_name);
		uint32_t eof = !e;
		if (cap >= 8)
			memcpy(ent + cap - 4, &eof, 4);
		outs[0] = ent;
		olen[0] = cap;
		lst_answer(d ? 0 : AEE_EFAILED, nout, &a, outs, olen);
		return;
	}
	case 31: {					/* stat(path) -> struct */
		const char *p = lst_str(&a, 1);
		struct stat st;
		int ok = p && sns_path(p, path, sizeof(path)) == 0 && stat(path, &st) == 0;
		uint8_t o[96];
		memset(o, 0, sizeof(o));
		if (ok) {
			uint64_t q[3] = { 0, (uint64_t)st.st_dev, (uint64_t)st.st_ino };
			uint32_t m2[2] = { (uint32_t)st.st_mode, (uint32_t)st.st_nlink };
			int64_t t[8] = { (int64_t)st.st_rdev, (int64_t)st.st_size, (int64_t)st.st_atime, 0, (int64_t)st.st_mtime, 0,
					 (int64_t)st.st_ctime, 0 };
			memcpy(o, q, 24);
			memcpy(o + 24, m2, 8);
			memcpy(o + 32, t, 64);
		}
		printf("files: stat \"%s\" -> %s\n", p ? p : "?", ok ? (S_ISDIR(st.st_mode) ? "dir" : "file") : "missing");
		outs[0] = o;
		olen[0] = sizeof(o);
		lst_answer(ok ? 0 : AEE_EFAILED, nout, &a, outs, olen);
		return;
	}
	default:
		printf("files: apps_std method %u (%u in / %u out) not served\n", method, nin, nout);
		lst_answer(AEE_EUNSUPPORTED, nout, &a, NULL, NULL);
		return;
	}
}
#endif

static void listener_dispatch(uint32_t handle, uint32_t sc, const uint8_t *bufs, uint32_t n)
{
	unsigned method = (sc >> 24) & 0x1f, nin = (sc >> 16) & 0xff, nout = (sc >> 8) & 0xff;
#ifdef SLPI
	/* the files: lines say what the PD read; the raw dump (5 lines a call, ~1800 calls) only with SLPID_RAW=1 */
	static int raw = -1;
	if (raw < 0)
		raw = getenv("SLPID_RAW") != NULL;
	if (!raw) {
		lst_calls++;
		lst_serve(handle, method, bufs, n, nin, nout);
		return;
	}
#endif
	printf("[%6llu] listener: call %u: handle %#x method %u, %u in / %u out (sc %#x)\n", (unsigned long long)edge_ms(),
	       ++lst_calls, handle, method, nin, nout, sc);
	uint32_t off = 0;
	for (unsigned i = 0; i < nin && off + 4 <= n; i++) {
		uint32_t len;
		memcpy(&len, bufs + off, 4);
		off += 4;
		if (len) {
			off = (off + 7) & ~7u;
			if (off + len > n) {
				printf("listener:   in %u: %u bytes past the end\n", i, len);
				break;
			}
			char what[32];
			snprintf(what, sizeof(what), "listener:   in %u: ", i);
			dump_buf(what, bufs + off, len);
			off += len;
		} else {
			printf("listener:   in %u: empty\n", i);
		}
	}
	for (unsigned i = 0; i < nout && off + 4 <= n; i++) {
		uint32_t len;
		memcpy(&len, bufs + off, 4);
		off += 4;
		printf("listener:   out %u: %u bytes\n", i, len);
	}
#ifdef SLPI
	lst_serve(handle, method, bufs, n, nin, nout);
#else
	lst_result = AEE_EUNSUPPORTED;
	lst_outlen = 0;
#endif
}

static int listener_start(void)
{
	uint32_t h = 0;
	if (remotectl_open("adsp_default_listener", &h))
		return -1;
	if (rpc_call0(h, 0, "listener: adsp_default_listener register") ||
	    rpc_call0(RPC_LISTENER_HANDLE, 3, "listener: adsp_listener init2"))
		return -1;
	lst_ctx = 0;
	lst_result = 0;
	lst_outlen = 0;
	lst_calls = 0;
	if (listener_next())
		return -1;
	lst_on = 1;
	printf("listener: waiting for the audio PD's calls\n");
	return 0;
}

/* from the serve loop: a call came in (the next2 answered) */
static void listener_service(void)
{
	struct rpc_call *c = &rpc_calls[1];
	if (!lst_on || !c->done)
		return;
	c->busy = 0;
	if (c->ret) {
		printf("listener: next2 -> %d (%#x), stopping\n", c->ret, (uint32_t)c->ret);
		lst_on = 0;
		return;
	}
	uint32_t rout[4];
	static uint8_t bufs[LST_BUFCAP];
	rpc_out(1, 0, rout, sizeof(rout));
	uint32_t n = rout[3] < LST_BUFCAP ? rout[3] : LST_BUFCAP;
	rpc_out(1, 1, bufs, n);
	lst_ctx = rout[0];
	listener_dispatch(rout[1], rout[2], bufs, n);
	if (listener_next()) {
		printf("listener: next2 send failed, stopping\n");
		lst_on = 0;
	}
}

/* ---- main ---- */

#ifdef SLPI
/* 2026-12-01: out of jetsam's idle band, again every 2 s (launchd puts daemons back there, as it did wland): a killed
 * slpid leaves the sensors PD without its file server, and the SLPI's watchdog then takes it down */
extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);
static void jetsam_keep(void)
{
	static time_t last;
	time_t now = time(NULL);
	if (now - last < 2)
		return;
	last = now;
	/* 2026-12-01: 190 (JETSAM_PRIORITY_CRITICAL on iOS 27; 19 was under the foreground app), under wland's 210 */
	struct { int32_t priority; uint64_t user_data; } pp = { 190, 0 };
	(void)memorystatus_control(2, getpid(), 0, &pp, sizeof(pp));
}
#endif

#ifdef SLPI
static unsigned idle_nap;	/* slpid daemon, once streaming: ms to sleep between looks (relish52: 1 ms looks took 20% of a core) */
#endif
static void idle(unsigned ms)
{
	uint64_t end = edge_ms() + ms;
	while (edge_ms() < end) {
#ifdef SLPI
		jetsam_keep();
		/* 2026-11-30: edge_poll always runs its whole time, so each listener call (one round trip per file read,
		 * ~1800 for the registry) cost 50 ms: 90 s for the registry. 1 ms turns.
		 * 2026-12-24: idle_nap 0 (while the DSP still reads its registry): 1 ms turns made that 28 s, so no wait at all
		 * until nothing has come for 20 ms, then short ones. */
		if (idle_nap) {
			/* relish82: the samples wait in the pipe meanwhile; with the display off only raise to wake reads them */
			edge_poll(0);
			delay_ms(pm_display_off() && idle_nap >= 18 ? 80 : idle_nap);
		} else {
			static uint64_t last;
			if (edge_poll(0))
				last = edge_ms();
			else if (edge_ms() - last > 20)
				usleep(500);
		}
		smp2p_service();
		listener_service();
#else
		edge_poll(50);
		smp2p_service();
#endif
	}
}

/*
 * The GLINK and QRTR state of a running ADSP lives in the process that booted it; `quit` saves it here so a
 * new adspd (an update) adopts the edge instead of restarting the ADSP (a silent ADSP restart crashed the
 * modem: it is not told through glink_ssr, and Wi-Fi died with it).
 */
#define STATE_FILE "/var/local/" DSP_NAME "d.state"
#define QRTR_STATE_FILE "/var/local/" DSP_NAME "d.qrtr"
static int adopted;

static int save_qrtr_state(void)
{
	FILE *f = fopen(QRTR_STATE_FILE, "w");
	if (!f)
		return -1;
#ifdef SLPI
	fprintf(f, "%u %u %u\n", adsp_node, servreg_node, servreg_port);
#else
	fprintf(f, "%u %u %u %u %u\n", adsp_node, servreg_node, servreg_port, slim_node, slim_port);
#endif
	fclose(f);
	return 0;
}

static int load_qrtr_state(void)
{
	FILE *f = fopen(QRTR_STATE_FILE, "r");
	if (!f)
		return -1;
	int ok = fscanf(f, "%u %u %u", &adsp_node, &servreg_node, &servreg_port) == 3;
#ifndef SLPI
	if (ok && fscanf(f, "%u %u", &slim_node, &slim_port) != 2)
		slim_node = slim_port = 0;	/* an older adspd's: mic.h looks in the log */
#endif
	fclose(f);
	return ok ? 0 : -1;
}

/* ADSP up (booted once per phone boot), APR q6core ready */
static int bring_up(int fresh)
{
	smem_init();
	if (smp2p_create())
		return 1;
	if (fresh && adsp_running()) {
		shutdown_adsp();
		usleep(200000);
	}
	if (!adsp_running()) {
		unlink(STATE_FILE);
		if (boot_adsp())
			return 1;
	} else if (edge_adopt(STATE_FILE, HOST_ADSP, IPC_GLINK, chans, NCHAN) == 0 && load_qrtr_state() == 0) {
		adopted = 1;
	} else {
		printf("adsp already running, and no saved edge state: GLINK cannot be resumed (reboot the phone)\n");
		return 1;
	}
	chans[0].rx = qrtr_rx;
	chans[1].rx = apr_rx;
	chans[2].rx = apr_rx_apps2;
	chans[3].rx = fastrpc_rx;
	if (adopted) {
		adsp_ready_state = 1;
		return 0;
	}
	if (edge_init(HOST_ADSP, IPC_GLINK, chans, NCHAN))
		return 1;
	uint64_t end = edge_ms() + 15000;
#ifdef SLPI
	while (edge_ms() < end && !edge_ready(CH_QRTR)) {
		edge_poll(10);
		smp2p_service();
	}
	printf("glink: IPCRTR %s\n", edge_ready(CH_QRTR) ? "open" : "NOT open");
	return edge_ready(CH_QRTR) ? 0 : 1;
#endif
	while (edge_ms() < end && !edge_ready(CH_APR)) {
		edge_poll(10);
		smp2p_service();
	}
	printf("glink: IPCRTR %s, apr_audio_svc %s\n", edge_ready(CH_QRTR) ? "open" : "NOT open",
	       edge_ready(CH_APR) ? "open" : "NOT open");
	if (!edge_ready(CH_APR))
		return 1;
	for (int t = 0; t < 50 && adsp_ready_state != 1; t++) {
		if (t % 10 == 0)
			apr_send(APR_SVC_ADSP_CORE, AVCS_EVENT_GET_STATE, NULL, 0);
		edge_poll(100);
		smp2p_service();
	}
	return adsp_ready_state == 1 ? 0 : 1;
}

/*
 * serve: boot the ADSP once and keep GLINK/APR in this process (each new process would have to restart the
 * ADSP, see shutdown_adsp); commands, one per line, through the FIFO /var/local/adspd.cmd:
 *   mic test [SECS] | mic on | mic off | mic stats (the microphone, mic.h) | afe on | afe off | status | pd PATH (PDR state, e.g. msm/adsp/audio_pd) | open NAME RCID (our end of a
 *   channel the ADSP opened) | aprch audio|apps2 (the channel for APR commands) | apr SVC OPCODE [WORDS] (raw
 *   APR command) | smmu (the ADSP's streams untranslated) | attach (FastRPC INIT_ATTACH) | audiopd (FastRPC CREATE_STATIC of the
 *   audio PD) | stop (graceful ADSP shutdown,
 *   then exit) | quit (exit, ADSP keeps running)
 */
#define CMD_FIFO "/var/local/" DSP_NAME "d.cmd"
static int afe_running;

static void command(char *line)
{
	char *nl = strchr(line, '\n');
	if (nl)
		*nl = 0;
	printf("[%6llu] cmd: \"%s\"\n", (unsigned long long)edge_ms(), line);
#ifdef SLPI
	/*
	 * slpid serve (2026-11-30): one SLPI boot, many tries.
	 *   attachx PID TGID PD CB   INIT_ATTACH with the message's client id PID, argument TGID, domain PD, stream tag CB
	 *   listen                   adsp_default_listener (remotectl open, register, init2), then log the PD's calls
	 *   lookup TYPE | enable HZ  sensor client: SUID lookup / turn the found sensor on
	 */
	unsigned a1, a2, a3, a4;
	/* smembuf: the invoke buffer (slot 0 only) in an SMEM item shared with the SLPI, which every subsystem may read:
	 * an attach that still faults there is not about memory permissions */
	if (!strcmp(line, "smembuf")) {
		uint64_t pa = 0;
		if (smem_alloc(HOST_ADSP, 500, 0x3000, &pa) == 0 && pa) {
			rpc_buf_pa = (pa + 0xfff) & ~0xfffull;
			printf("smembuf: SMEM item 500 at %llx, invoke buffer %llx\n", (unsigned long long)pa, (unsigned long long)rpc_buf_pa);
		} else {
			printf("smembuf: no SMEM item\n");
		}
		return;
	}
	if (sscanf(line, "attachx %u %u %u %u", &a1, &a2, &a3, &a4) == 4) {
		for (int t = 0; t < 50 && !edge_ready(CH_RPC); t++)
			idle(100);
		rpc_cb = a4;
		int32_t tgid = (int32_t)a2;
		const void *in[1] = { &tgid };
		const uint32_t len[1] = { sizeof(tgid) };
		if (smmu_streams() == 0 && rpc_send(0, (int32_t)a1, RPC_INIT_HANDLE, 0, in, len, 1, NULL, 0, a3) == 0) {
			int r = rpc_wait(0, 10000);
			smmu_faults("after attachx");
			printf("attachx pid %u tgid %u pd %u cb %u -> %d (%#x)\n", a1, a2, a3, a4, r, (uint32_t)r);
		}
		return;
	}
	if (!strcmp(line, "listen")) {
		listener_start();
		return;
	}
	if (!strncmp(line, "lookup ", 7)) {
		sns_lookup(line + 7);
		return;
	}
	if (sscanf(line, "enable %u", &a1) == 1) {
		if (sns_found)
			sns_enable(sns_found_lo, sns_found_hi, (float)a1);
		else
			printf("enable: no sensor found yet (lookup first)\n");
		return;
	}
#endif
	if (!strcmp(line, "afe on") && !afe_running) {
		mi2s_pins();
		int st = afe_clock(CLK_ID_QUAD_MI2S_IBIT, MI2S_RATE * 2 * MI2S_BITS, 1);
		if (!st)
			st = afe_i2s_config(AFE_PORT_QUAT_MI2S_RX);
		if (!st)
			st = afe_port(AFE_PORT_QUAT_MI2S_RX, 1);
		afe_running = !st;
		if (st)
			afe_clock(CLK_ID_QUAD_MI2S_IBIT, 0, 0);
	} else if (!strncmp(line, "tone", 4)) {
		pcm_tone(line[4] ? (unsigned)atoi(line + 5) : 1000);
	} else if (!strcmp(line, "pcm on") || !strcmp(line, "pcm off")) {
		pcm_ring_play(!strcmp(line, "pcm on"));
	} else if (!strcmp(line, "pcm stats")) {
		printf("pcm: open %d copp %d, %u written, %u done, %u in flight, %u underruns, %u skips, ring %s wpos %llu rpos %llu\n",
		       pcm_open, pcm_copp, pcm_written, pcm_done, pcm_inflight, pcm_underruns, pcm_skips, pcm_ring ? "on" : "off",
		       pcm_ring ? (unsigned long long)pcm_ring->wpos : 0ull, pcm_ring ? (unsigned long long)pcm_ring->rpos : 0ull);
#ifndef SLPI
	} else if (!strncmp(line, "mic ", 4)) {
		mic_command(line + 4);
#endif
	} else if (!strcmp(line, "afe probe")) {
		afe_probe();
	} else if (!strcmp(line, "afe off") && afe_running) {
		afe_port(AFE_PORT_QUAT_MI2S_RX, 0);
		afe_clock(CLK_ID_QUAD_MI2S_IBIT, 0, 0);
		afe_running = 0;
	} else if (!strncmp(line, "open ", 5)) {
		char name[64];
		unsigned rcid;
		if (sscanf(line + 5, "%63s %u", name, &rcid) == 2) {
			for (unsigned i = 0; i < NCHAN; i++)
				if (!strcmp(chans[i].name, name)) {
					edge_open_late(&chans[i], rcid);
					printf("open: %s (rcid %u, lcid %u) opened on our side\n", name, rcid, chans[i].lcid);
				}
		}
	} else if (!strncmp(line, "aprch ", 6)) {
		CH_APR = !strcmp(line + 6, "apps2") ? &chans[2] : &chans[1];
		printf("aprch: APR commands go to %s (%s)\n", CH_APR->name, edge_ready(CH_APR) ? "open" : "NOT open");
	} else if (!strncmp(line, "apr ", 4)) {
		/* apr SVC OPCODE [32-bit payload words...]: a raw APR command, for experiments */
		uint32_t w[32];
		unsigned n = 0, svc;
		char *t = strtok(line + 4, " ");
		svc = t ? (unsigned)strtoul(t, NULL, 0) : 0;
		uint32_t opcode = (t = strtok(NULL, " ")) ? (uint32_t)strtoul(t, NULL, 0) : 0;
		while ((t = strtok(NULL, " ")) && n < 32)
			w[n++] = (uint32_t)strtoul(t, NULL, 0);
		int st = apr_cmd((uint8_t)svc, opcode, w, (uint16_t)(4 * n));
		printf("apr: svc %u opcode %#x -> %d\n", svc, opcode, st);
	} else if (!strncmp(line, "verbose ", 8)) {
		edge_verbose = atoi(line + 8);
	} else if (!strcmp(line, "smmu")) {
		smmu_adsp_identity();
	} else if (!strcmp(line, "attach")) {
		fastrpc_attach();
	} else if (!strcmp(line, "audiopd")) {
		audiopd_create();
	} else if (!strcmp(line, "listener")) {
		listener_start();
	} else if (!strncmp(line, "pd ", 3)) {
		servreg_query(line + 3);
	} else if (!strcmp(line, "status")) {
		apr_send(APR_SVC_ADSP_CORE, AVCS_EVENT_GET_STATE, NULL, 0);
	}
}

/*
 * The boot script (/var/local/adspd.boot, from the com.sweet.adspd job): serve's commands, one per line, run
 * once the ADSP is up, plus `sleep SECS` (the ADSP keeps being serviced) and `exec PROGRAM ARGS...` (waited
 * for, e.g. tfa init once AFE has the I2S clock running). '#' starts a comment.
 */
#define BOOT_SCRIPT "/var/local/adspd.boot"
extern char **environ;

static void command(char *line);

static void run_exec(char *args)
{
	char *argv[16];
	int n = 0;
	for (char *t = strtok(args, " "); t && n < 15; t = strtok(NULL, " "))
		argv[n++] = t;
	argv[n] = NULL;
	if (!n)
		return;
	pid_t pid;
	int st = 0;
	if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ)) {
		printf("boot: cannot run %s\n", argv[0]);
		return;
	}
	while (waitpid(pid, &st, WNOHANG) == 0)
		idle(50);
	printf("boot: %s -> %d\n", argv[0], WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static void run_boot_script(void)
{
	FILE *f = fopen(BOOT_SCRIPT, "r");
	if (!f)
		return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "#\r\n")] = 0;
		size_t n = strlen(line);
		while (n && line[n - 1] == ' ')
			line[--n] = 0;
		if (!n)
			continue;
#ifndef SLPI
		if (adopted && (!strcmp(line, "afe on") || !strncmp(line, "exec ", 5))) {
			afe_running = 1;	/* the port and the amps never stopped */
			continue;
		}
#endif
		printf("[%6llu] boot: %s\n", (unsigned long long)edge_ms(), line);
		if (!strncmp(line, "sleep ", 6))
			idle(1000u * (unsigned)atoi(line + 6));
		else if (!strncmp(line, "exec ", 5))
			run_exec(line + 5);
		else
			command(line);
	}
	fclose(f);
	printf("boot: %s done\n", BOOT_SCRIPT);
}

/*
 * relish83: boot_adsp votes the main supplies to the top for the DSP's start, as Linux does, but Linux takes that back once it runs.
 * Down to nominal (what flash storage at full speed needs) when every processor is up: 90 s after the phone's start. wland does the same;
 * whoever is last leaves it there. 28 mA with the display off.
 */
static void rails_nominal(void)
{
	static int done;
	struct timespec up;
	if (done || edge_ms() < 20000 || clock_gettime(CLOCK_MONOTONIC, &up) || up.tv_sec < 90)
		return;
	done = 1;
	(void)vote_at_least("cx.lvl", 256);
	(void)vote_at_least("mx.lvl", 256);
}

#ifndef SLPI
/*
 * relish83: with the display off and nothing written to the ring for 5 s, the stream, both amps and the speaker's clock stop (26 mA, and
 * 94 interrupts and 150 wake-ups a second). All on again with the display, or as soon as something is written, from its first sample.
 */
static struct sweetpcm *rest_ring;		/* set while it rests */
static uint64_t rest_wpos, rest_since;

static void sound_back(void)
{
	if (!rest_ring)
		return;
	uint64_t t = edge_ms();
	command((char[]){ "afe on" });
	run_exec((char[]){ "/var/local/bin/tfa init" });
	pcm_ring = rest_ring;
	rest_ring = NULL;
	rest_since = 0;
	pcm_ring->rpos = rest_wpos;
	pcm_ring_play(1);
	printf("sound: back in %llu ms\n", (unsigned long long)(edge_ms() - t));
}

static void sound_rest(void)
{
	static uint64_t looked;
	const uint64_t now = edge_ms();
	if (rest_ring) {
		if (rest_ring->wpos != rest_wpos || mic_on || !pm_display_off())
			sound_back();
		return;
	}
	if (now - looked < 500)
		return;
	looked = now;
	if (!pcm_ring || !afe_running || mic_on || now < pcm_until || pcm_ring->wpos != rest_wpos || !pm_display_off() || !rest_since) {
		rest_wpos = pcm_ring ? pcm_ring->wpos : 0;
		rest_since = now;
		return;
	}
	if (now - rest_since < 5000)
		return;
	struct sweetpcm *ring = pcm_ring;
	pcm_ring_play(0);
	for (int i = 0; i < 25 && pcm_inflight; i++)
		idle(20);				/* the silence in flight */
	run_exec((char[]){ "/var/local/bin/tfa off" });
	command((char[]){ "afe off" });
	rest_ring = ring;
	printf("sound: resting (%u periods left)\n", pcm_inflight);
}
#endif

/* a command in the pipe: end edge_poll's wait */
static void *fifo_watch(void *arg)
{
	const int fd = *(int *)arg;
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		if (poll(&p, 1, -1) > 0)
			pm_poke(PM_SOFT_ADSPD + HOST_ADSP);
		usleep(20000);			/* until it has been read */
	}
	return NULL;
}

/* the log started over: the line mic.h's slim_from_log looks for, again */
static void log_again(void)
{
#ifndef SLPI
	if (slim_node || slim_port)
		printf("qrtr:   server service 0x301 (again: the log was full) at %u:%x\n", slim_node, slim_port);
#endif
}

static int serve(void)
{
	signal(SIGPIPE, SIG_IGN);
	log_cap_after = log_again;
	log_cap();
	/*
	 * ADSPD_BOOT=SECS (the com.sweet.adspd job): the ADSP is not running yet in this boot, so the state an
	 * adspd of the last boot saved is stale; wait SECS first (Wi-Fi comes up meanwhile: an ADSP started
	 * beside wland's bring-up is untried), then boot it fresh.
	 */
	const char *boot = getenv("ADSPD_BOOT");
#ifndef SLPI
	/* 2026-12-26: `quit` in this phone boot left the running ADSP's state for us (an update; launchd starts the new one with
	 * ADSPD_BOOT too): take it over at once instead of throwing the state away and finding an ADSP nobody can talk to */
	struct stat st;
	struct timeval bt;
	size_t btn = sizeof(bt);
	if (boot && stat(STATE_FILE, &st) == 0 && sysctlbyname("kern.boottime", &bt, &btn, NULL, 0) == 0 && st.st_mtime > bt.tv_sec) {
		printf("serve: taking over the running ADSP\n");
		boot = NULL;
	}
#endif
	if (boot) {
		unlink(STATE_FILE);
		unlink(QRTR_STATE_FILE);
		unlink(PCM_HANDLE_FILE);
		printf("serve: boot start in %s s\n", boot);
		sleep((unsigned)atoi(boot));
	}
	(void)dsp_lock("serve", 30);	/* after 30 s go on as before the lock was there */
	const int up_rc = bring_up(0);
	dsp_unlock();
	if (up_rc)
		return 1;
	unlink(STATE_FILE);		/* used, or of no use: `quit` writes a new one */
	pm_direct_on("adspd: ADSP up");
	unlink(CMD_FIFO);
	if (mkfifo(CMD_FIFO, 0600)) {
		perror(CMD_FIFO);
		return 1;
	}
	int fd = open(CMD_FIFO, O_RDWR | O_NONBLOCK);	/* RDWR: never EOF when writers come and go */
	printf("serve: commands through %s\n", CMD_FIFO);
#ifndef SLPI
	(void)mic_ring_open();		/* the plug-in maps it when an app listens */
	run_boot_script();
#endif
	char buf[256];
	size_t have = 0;
	pthread_t watch;
	if (pthread_create(&watch, NULL, fifo_watch, &fd) == 0)
		pthread_detach(watch);
	for (;;) {
#ifndef SLPI
		/* relish82: the DSP and a command end it early; the rest (an app at the microphone) has time with the display off */
		edge_poll(rest_ring ? 120 : !pcm_open && !mic_on && pm_display_off() ? 200 : 20);
#else
		edge_poll(20);
#endif
		smp2p_service();
		listener_service();
		rails_nominal();
#ifndef SLPI
		mic_service();
		sound_rest();
#endif
		ssize_t n = read(fd, buf + have, sizeof(buf) - 1 - have);
		if (n > 0)
			have += (size_t)n;
		char *nl;
		while ((nl = memchr(buf, '\n', have))) {
			*nl = 0;
#ifndef SLPI
			if (mic_on && (!strcmp(buf, "quit") || !strcmp(buf, "stop")))
				mic_stop();
			sound_back();			/* a command, or the next adspd, finds it running */
#endif
			if (!strcmp(buf, "quit")) {
				int e = edge_save(STATE_FILE) | save_qrtr_state();
				printf("quit: edge state %s\n", e ? "NOT saved" : "saved for the next adspd");
				return e ? 1 : 0;
			}
			if (!strcmp(buf, "stop")) {
				if (afe_running)
					command((char[]){ "afe off" });
				return shutdown_adsp() ? 1 : 0;
			}
			command(buf);
			size_t used = (size_t)(nl - buf) + 1;
			memmove(buf, nl + 1, have - used);
			have -= used;
		}
		if (have == sizeof(buf) - 1)
			have = 0;
	}
}

/*
 * launchd gives daemons a 6 MB jetsam limit (JetsamMemoryLimit in our job is not applied), and the ADSP
 * firmware alone is 13 MB: the com.sweet.adspd job was killed (JETSAM_REASON_MEMORY_PERPROCESSLIMIT) in the
 * middle of the PAS boot. Raise our own limit as launchd would (xnu bsd/sys/kern_memorystatus.h).
 */
#define MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES	7
struct memorystatus_memlimit_properties {
	int32_t memlimit_active;	/* MB */
	uint32_t memlimit_active_attr;
	int32_t memlimit_inactive;
	uint32_t memlimit_inactive_attr;
};
extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);

static void raise_memlimit(void)
{
	struct memorystatus_memlimit_properties m = { 256, 0, 256, 0 };
	if (memorystatus_control(MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES, getpid(), 0, &m, sizeof(m)))
		perror("memorystatus_control");
}

#ifdef SLPI
static double since_boot(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * 2026-12-24: when to start the sensor DSP: once wland has the radio up (en0), so Wi-Fi never waits for it and the two never touch
 * the same hardware at once. relish60 to 63 started it before or beside wland: a crashdump, then a boot without Wi-Fi. If there
 * is no en0 after 3 min, start all the same: wland is long past its DSP then, and the sensors need no Wi-Fi.
 */
#include <sys/resource.h>
extern int proc_listallpids(void *buffer, int size);
extern int proc_name(int pid, void *buffer, uint32_t size);
extern int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);
/* seconds since process WHO started, -1 when it does not run */
static double age_of(const char *who)
{
	static int pids[4096];
	const int n = proc_listallpids(pids, sizeof(pids));
	for (int i = 0; i < n && i < 4096; i++) {
		char name[64] = "";
		struct rusage_info_v0 ru;
		if (pids[i] <= 0 || proc_name(pids[i], name, sizeof(name)) <= 0 || strcmp(name, who) != 0)
			continue;
		if (proc_pid_rusage(pids[i], RUSAGE_INFO_V0, (rusage_info_t *)&ru) != 0)
			return 1000;			/* it runs, how long is not known: too late */
		mach_timebase_info_data_t tb;
		mach_timebase_info(&tb);
		const uint64_t now = mach_absolute_time();
		return now > ru.ri_proc_start_abstime ? (double)(now - ru.ri_proc_start_abstime) * tb.numer / tb.denom / 1e9 : 0;
	}
	return -1;
}

static void daemon_gate(void)
{
	printf("daemon: +%.1f s since boot (this process %.1f s old), wland %.1f s old, en0 %s\n", since_boot(), age_of("slpid"), age_of("wland"),
	       if_nametoindex("en0") ? "there" : "not there");
	const double t0 = since_boot();
	while (!if_nametoindex("en0") && since_boot() - t0 < 180)
		usleep(100000);
	usleep(500000);
	(void)dsp_lock("daemon", 30);
	boot_prio("daemon", 1);		/* until the listener is up */
	printf("daemon: +%.1f s since boot: %s, starting the sensor DSP\n", since_boot(), if_nametoindex("en0") ? "Wi-Fi radio up" : "no Wi-Fi in 3 min");
}

/* the DSP's rate for what apps asked for */
static float want_hz(void)
{
	uint32_t us = 0;
	size_t n = sizeof(us);
	const float base = getenv("SLPID_HZ") ? (float)atof(getenv("SLPID_HZ")) : 20.0f;
	/* iOS itself asks for 50 to 100 Hz with the phone locked (sleep test, 2026-12-27): with the display off nobody is asked */
	motion_quiet = pm_display_off();
	if (motion_quiet || sysctlbyname("kern.sweet_hid_motion_want", &us, &n, NULL, 0) != 0 || us == 0)
		return base;
	const float hz = us <= 20000 ? 100 : us <= 40000 ? 50 : 20;
	return hz > base ? hz : base;
}

/*
 * Every sensor is turned on as soon as the DSP names it (the first within seconds of its registry being read; one that never
 * comes used to hold back all the others for 4 minutes), then the stream runs for good.
 */
static void daemon_run(void)
{
	const uint64_t t0 = edge_ms();
	uint64_t asked = 0, summary = t0, rate_at = 0;
	float hz = want_hz();
	unsigned on = 0, first = 0;
	int quiet = 0;
	for (;;) {
		const uint64_t now = edge_ms(), up = now - t0;
		if (on < sns_ntab && up < 240000 && (!asked || now - asked >= (up < 60000 ? 1000 : 15000))) {
			asked = now;
			for (unsigned i = 0; i < sns_ntab; i++)
				if (!sns_tab[i].found) {
					sns_lookup(sns_tab[i].type);
					idle(5);
				}
		}
		for (unsigned i = 0; i < sns_ntab; i++) {
			struct sns_sensor *t = &sns_tab[i];
			if (!t->found || t->enabled)
				continue;
			sns_enable(t->lo, t->hi, hz);
			t->enabled = 1;
			on++;
			printf("daemon: +%.1f s since boot: %s on (%u of %u)\n", since_boot(), t->type, on, sns_ntab);
		}
		if (!first && sns_samples) {
			first = 1;
			printf("daemon: +%.1f s since boot: first sample\n", since_boot());
		}
		if (on && now - rate_at >= 200) {
			rate_at = now;
			const float w = want_hz();
			const int q = motion_quiet && up > 60000;
			if (w != hz || q != quiet) {
				static unsigned said;
				if (w != hz || said++ < 20)
					printf("daemon: %.0f Hz%s\n", w, q ? ", gyro 10, compass 5 (display off)" : "");
				hz = w;
				quiet = q;
				for (unsigned i = 0; i < sns_ntab; i++) {
					struct sns_sensor *t = &sns_tab[i];
					if (t->enabled && (!strcmp(t->type, "accel") || !strcmp(t->type, "gyro") || !strcmp(t->type, "mag")))
						sns_enable(t->lo, t->hi, !strcmp(t->type, "mag") ? (quiet ? 5 : hz > 50 ? 50 : hz) :
						    !strcmp(t->type, "gyro") && quiet ? 10 : hz);
				}
			}
		}
		/* full speed while the DSP still reads its registry through us, then as slow as the rate allows */
		idle_nap = on < sns_ntab && up < 60000 ? 0 : hz > 50 ? 6 : hz > 20 ? 10 : 18;
		idle(50);
		if (now - summary >= 60000) {
			summary = now;
			sns_summary();
			if (fus.have_q)
				printf("motion: gyro bias %.4f %.4f %.4f rad/s, compass level %d (%u directions seen, offset %.0f %.0f %.0f, "
				       "field %.0f uT), heading %.0f\n", fus.bias[0], fus.bias[1], fus.bias[2], fus.level, fus.npts,
				       fus.magb[0], fus.magb[1], fus.magb[2], fus.magr, fus.have_q9 ? fus_heading(&fus) : -1);
		}
	}
}
#endif

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	raise_memlimit();
	if (argc < 2) {
		fprintf(stderr, "usage: adspd boot | up [SECS] | afe [SECS] | serve | shutdown | smp2p\n");
		return 2;
	}
	pm_init();
	if (!strcmp(argv[1], "smp2p")) {
		smem_init();
		smp2p_show();
		return 0;
	}
	if (!strcmp(argv[1], "shutdown")) {
		smem_init();
		return shutdown_adsp() ? 1 : 0;
	}
	if (!strcmp(argv[1], "boot")) {
		smem_init();
		if (smp2p_create())
			return 1;
		return boot_adsp() ? 1 : 0;
	}
	unsigned secs = argc > 2 ? (unsigned)atoi(argv[2]) : 5;
	if (!strcmp(argv[1], "up")) {
		if (bring_up(0))
			return 1;
#ifdef SLPI
		idle(1000 * secs);	/* QRTR: every server the SLPI announces is printed (qrtr_rx) */
		return 0;
#else
		apr_send(APR_SVC_ADSP_CORE, AVCS_GET_FWK_VERSION, NULL, 0);
		edge_poll(500);
		apr_send(APR_SVC_ADSP_CORE, AVCS_GET_VERSIONS, NULL, 0);
		idle(500 + 1000 * secs);
		return 0;
#endif
	}
#ifdef SLPI
	/*
	 * 2026-12-01: slpid daemon (com.sweet.slpid at every boot): SLPI boot, FastRPC attach and the file server (the
	 * sensors PD's registry, from /var/local/sensors), then the sensors of SLPID_SENSORS (default accel,gyro,mag)
		 * looked up and streamed at SLPID_HZ (default 20; faster by itself while an app asks for it) into /var/run/sweet-sensors.bin,
	 * a summary a minute in the log. It never exits on its own: the listener has to keep answering the PD. When it starts
	 * the DSP: daemon_gate(). /var/local/slpid.disable: do nothing (a sensor DSP crash can stall the modem).
	 */
	if (!strcmp(argv[1], "daemon")) {
		if (access("/var/local/slpid.disable", F_OK) == 0) {
			printf("daemon: /var/local/slpid.disable is there: not starting the sensor DSP\n");
			return 0;
		}
		log_cap();
		daemon_gate();
		mag_load();
		char list[128];
		snprintf(list, sizeof(list), "%s,mag_cal", getenv("SLPID_SENSORS") ? getenv("SLPID_SENSORS") : "accel,gyro,mag,ambient_light,proximity");
		for (char *tok = strtok(list, ","); tok && sns_ntab < SNS_MAX; tok = strtok(NULL, ","))
			snprintf(sns_tab[sns_ntab++].type, sizeof(sns_tab[0].type), "%s", tok);
		if (bring_up(0))
			return 1;
		printf("daemon: +%.1f s since boot: sensor DSP up\n", since_boot());
		for (int t = 0; t < 50 && !sns_port; t++)
			idle(100);
		for (int t = 0; t < 50 && !edge_ready(CH_RPC); t++)
			idle(100);
		if (!sns_port || fastrpc_attach() || listener_start()) {
			printf("daemon: no sensor client service, or no FastRPC attach/listener: the PD cannot read its registry\n");
			dsp_unlock();
			boot_prio("daemon", 0);
			idle_nap = 18;
			for (;;)
				idle(60000);		/* keep answering what can be answered; never boot the SLPI twice */
		}
		dsp_unlock();		/* DSP, streams and listener are up; its registry reading (8 s) shares nothing with the others */
		boot_prio("daemon", 0);
		printf("daemon: +%.1f s since boot: listener up\n", since_boot());
		sns_file_open();
		daemon_run();
	}
	/* slpid sns [TYPE] [SECS]: look up a sensor type (default accel) and stream its first sensor at 10 Hz */
	if (!strcmp(argv[1], "sns")) {
		if (argc > 2)
			sns_want = argv[2];
		secs = argc > 3 ? (unsigned)atoi(argv[3]) : 10;
		if (bring_up(0))
			return 1;
		for (int t = 0; t < 50 && !sns_port; t++)
			idle(100);
		if (!sns_port) {
			printf("sns: the SLPI announced no sensor client service (0x190)\n");
			return 1;
		}
		/* the sensors PD reads its registry and configuration from the HLOS through FastRPC (Android sscrpcd,
		 * postmarketOS hexagonrpcd -s): attach to it and run the default listener; its calls are logged */
		for (int t = 0; t < 50 && !edge_ready(CH_RPC); t++)
			idle(100);
		if (!getenv("SLPID_NO_RPC") && fastrpc_attach() == 0)
			listener_start();
		/* every type at once (a second slpid cannot take over a running SLPI's GLINK: one boot, one run). The
		 * SLPI's drivers come up after its registry is read, so the answers can take a while: up to 30 s. */
		static const char *types[] = { "registry", "accel", "gyro", "mag", "proximity", "ambient_light", "pressure",
			"sensor_temperature", "device_orient", "amd", "sig_motion", "rotv", "gravity" };
		sns_lookup(sns_want);
		for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++)
			if (strcmp(types[i], sns_want)) {
				idle(50);
				sns_lookup(types[i]);
			}
		/* 2026-11-30: the PD reads ~350 registry files before its drivers start, and lookups sent before that are
		 * answered with no sensors: ask again every 15 s, for up to SNS_WAIT s (default 240), serving its files */
		unsigned wait = getenv("SNS_WAIT") ? (unsigned)atoi(getenv("SNS_WAIT")) : 240;
		for (unsigned t = 0; t < wait * 10 && !sns_found; t++) {
			idle(100);
			if (t % 150 == 149) {
				printf("[%6llu] sns: asking again (%u listener calls so far)\n", (unsigned long long)edge_ms(), lst_calls);
				for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
					sns_lookup(types[i]);
					idle(20);
				}
			}
		}
		if (!sns_found) {
			printf("sns: no \"%s\" sensor in %u s (%d events, %d sensors of any type)\n", sns_want, wait, sns_events, sns_types);
			idle(1000);
			return 1;
		}
		sns_enable(sns_found_lo, sns_found_hi, 10.0f);
		idle(1000 * secs);
		printf("sns: %d samples in %u s\n", sns_samples, secs);
		return 0;
	}
#endif
	if (!strcmp(argv[1], "afe")) {
		/* the QUAT MI2S RX port with its clocks for SECS seconds (the amps should see a stable clock) */
		smem_init();
		if (adsp_running()) {
			printf("afe: the ADSP is running (GLINK state lives in its process): use serve, or shutdown first\n");
			return 1;
		}
		if (bring_up(0))
			return 1;
		mi2s_pins();
		int st = afe_clock(CLK_ID_QUAD_MI2S_IBIT, MI2S_RATE * 2 * MI2S_BITS, 1);
		if (!st)
			st = afe_i2s_config(AFE_PORT_QUAT_MI2S_RX);
		if (!st)
			st = afe_port(AFE_PORT_QUAT_MI2S_RX, 1);
		if (!st) {
			printf("afe: QUAT MI2S RX running for %u s\n", secs);
			idle(1000 * secs);
			afe_port(AFE_PORT_QUAT_MI2S_RX, 0);
		}
		afe_clock(CLK_ID_QUAD_MI2S_IBIT, 0, 0);
		return st ? 1 : 0;
	}
	if (!strcmp(argv[1], "serve"))
		return serve();
	fprintf(stderr, "unknown command %s\n", argv[1]);
	return 2;
}
