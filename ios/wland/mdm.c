/*
 * mdm: power up hotdogg's external SDX55 and take it through BHI/Sahara firmware loading. The kernel supplies the
 * PCIe/MHI transport; this file serves the read-only images from the staged firmware directory.
 *
 * The sequence is Linux's esoc for this part (drivers/esoc/esoc-mdm-pon.c sdx55m_toggle_soft_reset and
 * mdm4x_do_first_power_on), pins from hotdogg's live DT (qcom,mdm3):
 *   ap2mdm-soft-reset  PM8150L (SPMI SID 4) GPIO9 at 0xc800, "normal" function, power-source 1; not inverted:
 *                      driven low = reset asserted, 80-180 ms, then high
 *   ap2mdm-status      TLMM GPIO135 (SOUTH tile), output, 16 mA, no pull: high 150 ms after the reset pulse
 *   ap2mdm-errfatal    TLMM GPIO141, output low, 16 mA
 *   mdm2ap-status      TLMM GPIO142, input, 8 mA, no pull (goes high once the SDX55's software runs)
 *   mdm2ap-errfatal    TLMM GPIO53, input, 8 mA, no pull
 * The PMIC GPIO is reached as rebootbl reaches the PON register: the arbiter v5's channel for SID 4 / peripheral
 * 0xc8 owned by EE 0, reads on its observer channel, writes on its own channel.
 * MIT, as userland/.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <time.h>
#include <unistd.h>
#include "pmem.h"
#include "mdm.h"
#include "radio.h"

#define SPMI_CORE	0x0c440000ull
#define SPMI_CHNLS	0x0c600000ull
#define SPMI_OBSRVR	0x0e600000ull
#define SPMI_CNFG	0x0c40a000ull
#define RESET_SID	4
#define RESET_PERIPH	0xc8		/* PM8150L GPIO9 */
#define PG_MODE_CTL	0x40
#define PG_DIG_VIN	0x41
#define PG_DIG_PULL	0x42
#define PG_OUT_SRC	0x44		/* bit 7 invert; source 0 = constant low */
#define PG_OUT_CTL	0x45		/* [1:0] strength, [5:4] output type */
#define PG_EN_CTL	0x46

#define TLMM_SOUTH	0x03d00000ull
#define AP2MDM_STATUS	135
#define AP2MDM_ERRFATAL	141
#define MDM2AP_STATUS	142
#define MDM2AP_ERRFATAL	53

static int spmi_wait(uint64_t ch)
{
	for (int i = 0; i < 2000; i++) {
		uint32_t st = rd32(ch + 0x08);
		if (st & 1)
			return (st & 0x0e) ? -1 : 0;
		usleep(5);
	}
	return -2;
}

static int find_apid(unsigned sid, unsigned periph)
{
	uint32_t ver = rd32(SPMI_CORE + 0x0), n = rd32(SPMI_CORE + 0x4) & 0x7ff;
	if (ver < 0x50000000u || ver >= 0x70000000u || n > 512) {
		printf("mdm: SPMI arbiter version %08x, %u channels: not the v5 arbiter expected\n", ver, n);
		return -1;
	}
	int found = -1;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t map = rd32(SPMI_CORE + 0x900 + 4 * i);
		if (!map || ((map >> 8) & 0xfff) != ((sid << 8) | periph))
			continue;
		uint32_t owner = rd32(SPMI_CNFG + 0x700 + 4 * i) & 7;
		printf("mdm: SID %u periph %#x is channel %u, owner EE %u\n", sid, periph, i, owner);
		if (owner == 0)
			found = (int)i;
	}
	return found;
}

static int spmi_rd(int apid, unsigned reg, uint8_t *v)
{
	uint64_t obs = SPMI_OBSRVR + 0x80ull * (unsigned)apid;
	for (int tries = 0; tries < 5; tries++) {	/* the kernel's key reader shares the arbiter: retry */
		wr32(obs + 0x00, (1u << 27) | (reg << 4));	/* EXT_READL, 1 byte */
		if (!spmi_wait(obs)) {
			*v = (uint8_t)rd32(obs + 0x18);
			return 0;
		}
		usleep(1000);
	}
	return -1;
}

static int spmi_wr(int apid, unsigned reg, uint8_t v)
{
	uint64_t chn = SPMI_CHNLS + 0x10000ull * (unsigned)apid;
	wr32(chn + 0x10, v);
	wr32(chn + 0x00, (0u << 27) | (reg << 4));	/* EXT_WRITEL, 1 byte */
	return spmi_wait(chn);
}

static uint64_t tlmm(unsigned gpio)
{
	return TLMM_SOUTH + 0x1000ull * gpio;
}

static void tlmm_out(unsigned gpio, int level, unsigned ma)
{
	wr32(tlmm(gpio) + 4, level ? 2 : 0);			/* the level first, then the output enable */
	wr32(tlmm(gpio), (1u << 9) | ((ma / 2 - 1) << 6));	/* OE, drive, function 0 (gpio), no pull */
}

static void tlmm_in(unsigned gpio, unsigned ma)
{
	wr32(tlmm(gpio), (ma / 2 - 1) << 6);
}

static int tlmm_level(unsigned gpio)
{
	return (int)(rd32(tlmm(gpio) + 4) & 1);
}

static void show_pmic(int apid, const char *when)
{
	uint8_t r[7] = { 0 };
	for (unsigned i = 0; i < 7; i++)
		if (spmi_rd(apid, PG_MODE_CTL + i, &r[i]))
			r[i] = 0xee;
	printf("mdm: PM8150L GPIO9 %s: mode %02x vin %02x pull %02x src %02x out %02x en %02x\n", when, r[0], r[1], r[2],
	       r[4], r[5], r[6]);
}

int mdm_power_on(void)
{
	/* The kernel (sweet_pcie1.c) powers the SDX55 before PCIe link training and leaves ap2mdm-status an output
	 * driven high: pulsing the reset again here would drop that link. */
	if (!getenv("WLAND_RESET") && (rd32(tlmm(AP2MDM_STATUS)) & (1u << 9)) && (rd32(tlmm(AP2MDM_STATUS) + 4) & 2)) {
		printf("mdm: ap2mdm status already high (the kernel powered the SDX55): mdm2ap status %d errfatal %d\n",
		       tlmm_level(MDM2AP_STATUS), tlmm_level(MDM2AP_ERRFATAL));
		return 0;
	}
	int apid = find_apid(RESET_SID, RESET_PERIPH);
	if (apid < 0) {
		printf("mdm: no SPMI channel for PM8150L GPIO9 owned by EE 0: not touching the SDX55\n");
		return -1;
	}
	show_pmic(apid, "before");
	printf("mdm: before: mdm2ap status %d errfatal %d\n", tlmm_level(MDM2AP_STATUS), tlmm_level(MDM2AP_ERRFATAL));
	tlmm_in(MDM2AP_STATUS, 8);
	tlmm_in(MDM2AP_ERRFATAL, 8);
	tlmm_out(AP2MDM_ERRFATAL, 0, 16);
	tlmm_out(AP2MDM_STATUS, 0, 16);

	uint8_t out = 0;
	int e = spmi_rd(apid, PG_OUT_CTL, &out);
	e |= spmi_wr(apid, PG_OUT_SRC, 0x00);		/* constant low: reset asserted */
	e |= spmi_wr(apid, PG_DIG_VIN, 0x01);		/* power-source 1 */
	e |= spmi_wr(apid, PG_DIG_PULL, 0x05);		/* no pull */
	if (!(out & 3))
		e |= spmi_wr(apid, PG_OUT_CTL, (out & ~3u) | 1);	/* some drive strength, CMOS */
	e |= spmi_wr(apid, PG_MODE_CTL, 0x01);		/* digital output */
	e |= spmi_wr(apid, PG_EN_CTL, 0x80);
	if (e) {
		printf("mdm: PMIC GPIO9 setup failed\n");
		return -1;
	}
	delay_ms(600);					/* cold reset: hold GPIO9 asserted for 600 ms */
	if (spmi_wr(apid, PG_OUT_SRC, 0x80)) {		/* inverted constant low = high: reset released */
		printf("mdm: PMIC GPIO9 release failed\n");
		return -1;
	}
	show_pmic(apid, "after the pulse");
	delay_ms(150);					/* "allow the PON sequence to complete" */
	tlmm_out(AP2MDM_STATUS, 1, 16);
	printf("mdm: reset pulsed, ap2mdm status high\n");
	int st = -1, ef = -1;
	for (int t = 0; t <= 3000; t += 100) {
		int s = tlmm_level(MDM2AP_STATUS), f = tlmm_level(MDM2AP_ERRFATAL);
		if (s != st || f != ef)
			printf("mdm: +%d ms: mdm2ap status %d errfatal %d\n", t, s, f);
		st = s;
		ef = f;
		delay_ms(100);
	}
	return 0;
}

/*
 * 2026-12-27: the SDX55 back into reset, and left there (Linux mdm4x_power_down: status low, then the reset line). It only ever
 * reaches its loader here, which knows no idle; what it uses all day is measured by scripts/ios/sleep-test.sh.
 */
int mdm_power_off(void)
{
	int apid = find_apid(RESET_SID, RESET_PERIPH);
	if (apid < 0) {
		printf("mdm: no SPMI channel for PM8150L GPIO9: the SDX55 stays on\n");
		return -1;
	}
	printf("mdm: before: mdm2ap status %d errfatal %d\n", tlmm_level(MDM2AP_STATUS), tlmm_level(MDM2AP_ERRFATAL));
	tlmm_out(AP2MDM_STATUS, 0, 16);
	delay_ms(100);
	int e = spmi_wr(apid, PG_OUT_SRC, 0x00);		/* constant low: reset asserted */
	delay_ms(500);
	show_pmic(apid, "held in reset");
	return e ? -1 : 0;
}

/*
 * 2026-12-27: our end of the link to the SDX55 off, the SDX55 itself left as it is (no PERST, no reset): once it runs its SBL nothing
 * goes over PCIe1 any more. The reverse of sweet_pcie1.c's power_domain/power_clocks/apply_phy; ldoc3 and ldoa5 stay (UFS and USB
 * have them too). The kernel's PCIe1 driver must not be used after this (it only is by `mdm-sbl`, so by a Wi-Fi reset).
 */
int mdm_link_off(void)
{
	enum { GCC = 0x100000, PARF = 0x1c08000, PHY = 0x1c0e000 };
	const uint32_t clocks = 0x3fu << 25;
	uint32_t gdsc = rd32(GCC + 0x8d004), en = rd32(GCC + 0x52004);
	if (!(gdsc & 0x80000000u) || (en & clocks) != clocks) {
		printf("pcie1: not on (gdsc %#x, clocks %#x): left alone\n", gdsc, en);
		return -1;
	}
	printf("pcie1: link status %#x before\n", rd32(PARF + 0x1b0));
	/* on its own firmware it wants to be told (relish88): MHI M3, the link to L2/L3, PERST */
	int ee = -1, one = 1;
	size_t n = sizeof(ee);
	if (sysctlbyname("kern.sweet_pcie1_mhi_ee", &ee, &n, NULL, 0) == 0 && ee == 2) {
		if (sysctlbyname("kern.sweet_pcie1_rest", NULL, NULL, &one, sizeof(one)) == 0)
			printf("pcie1: the modem is at rest (M3)\n");
		else if (errno != ENOENT && errno != ENXIO) {
			printf("pcie1: the modem did not go to rest (%s): the link stays on\n", strerror(errno));
			return -1;
		}
	}
	wr32(PARF + 0x1b0, rd32(PARF + 0x1b0) & ~(1u << 8));	/* no link training */
	delay_ms(1);
	wr32(PHY + 0xa44, 0);					/* PHY: stop, power down */
	wr32(PHY + 0xa40, 0);
	wr32(PARF + 0x40, rd32(PARF + 0x40) | 1);
	delay_ms(1);
	wr32(GCC + 0x6f030, rd32(GCC + 0x6f030) & ~1u);		/* refgen, PHY aux, reference clock */
	wr32(GCC + 0x6f004, rd32(GCC + 0x6f004) & ~1u);
	wr32(GCC + 0x8c02c, rd32(GCC + 0x8c02c) & ~1u);
	wr32(GCC + 0x52004, rd32(GCC + 0x52004) & ~clocks);
	delay_ms(1);
	wr32(GCC + 0x8d004, rd32(GCC + 0x8d004) | 1);		/* the power domain */
	delay_ms(5);
	gdsc = rd32(GCC + 0x8d004);
	printf("pcie1: off: gdsc %#x, clocks %#x\n", gdsc, rd32(GCC + 0x52004));
	return gdsc & 0x80000000u ? -1 : 0;
}

/*
 * Stage 2a (2026-11-28): the SDX55 PBL -> SBL. The kernel (sweet_pcie1.c) has the link up, BAR0 assigned and
 * /dev/sweetmhi for a BHI transfer (DMA only with sweetpcie1dma=1). The SDX55 DMA-reads the image through apps-SMMU
 * streams 0x1e00..0x1e0f (RC1's iommu-map), which fault while unmatched (sCR0.USFCFG): give them a translation-off
 * bank first, as the WLAN stream. Same as userland/wland/mdmload.c, but from the boot job so it lands in the log.
 */
#define SBL_IMAGE	"/private/var/local/fw/sdx55m/sbl1.mbn"
#define SAHARA_DEVICE "/dev/sweetmhi_sahara"
#define SDX55_FW_DIR "/private/var/local/fw/sdx55m"
#define PCIE1_SID	0x1e00
#define PCIE1_SID_MASK	0x1

#define SAHARA_HELLO 1u
#define SAHARA_HELLO_RESP 2u
#define SAHARA_READ_DATA 3u
#define SAHARA_END_IMAGE 4u
#define SAHARA_DONE 5u
#define SAHARA_DONE_RESP 6u
#define SAHARA_READ_DATA64 0x12u
#define SAHARA_MAX_PACKET 0x8000u		/* relish86: an MHI descriptor holds less than 64 KB */
#define SAHARA_IOCTL_STATUS _IOR('M', 1, uint32_t)

struct sahara_image {
	uint32_t id;
	const char *name;
	const char *path;
	const char *part1;
	const char *part2;
	uint64_t size;
	bool requested;
};

static struct sahara_image sahara_images[] = {
	{ .id = 6, .name = "apps.mbn", .path = SDX55_FW_DIR "/apps.mbn" },
	{ .id = 8, .name = "qdsp6sw.mbn", .path = SDX55_FW_DIR "/qdsp6sw.mbn", .part1 = SDX55_FW_DIR "/qdsp6sw.mbn.0", .part2 = SDX55_FW_DIR "/qdsp6sw.mbn.1" },
	{ .id = 16, .name = "efs1.img", .path = SDX55_FW_DIR "/efs1.img" },
	{ .id = 17, .name = "efs2.img", .path = SDX55_FW_DIR "/efs2.img" },
	{ .id = 20, .name = "efs3.img", .path = SDX55_FW_DIR "/efs3.img" },
	{ .id = 21, .name = "sbl1.mbn", .path = SDX55_FW_DIR "/sbl1.mbn" },
	{ .id = 23, .name = "aop.mbn", .path = SDX55_FW_DIR "/aop.mbn" },
	{ .id = 25, .name = "tz.mbn", .path = SDX55_FW_DIR "/tz.mbn" },
	{ .id = 29, .name = "acdb.mbn", .path = SDX55_FW_DIR "/acdb.mbn" },
	{ .id = 33, .name = "hyp.mbn", .path = SDX55_FW_DIR "/hyp.mbn" },
	{ .id = 34, .name = "mdmddr.img", .path = SDX55_FW_DIR "/mdmddr.img" },
	{ .id = 36, .name = "multi_image_qti.mbn", .path = SDX55_FW_DIR "/multi_image_qti.mbn" },
	{ .id = 37, .name = "multi_image.mbn", .path = SDX55_FW_DIR "/multi_image.mbn" },
	{ .id = 38, .name = "xbl_config.elf", .path = SDX55_FW_DIR "/xbl_config.elf" },
	{ .id = 40, .name = "apdp.mbn", .path = SDX55_FW_DIR "/apdp.mbn" },
	{ .id = 41, .name = "devcfg.mbn", .path = SDX55_FW_DIR "/devcfg.mbn" },
	{ .id = 42, .name = "sec.elf", .path = SDX55_FW_DIR "/sec.elf" },
	/* OnePlus's own (its SBL calls it "OEM NVBK", after EFS2): the partition mdm1oemnvbktmp */
	{ .id = 99, .name = "oemnvbk.img", .path = SDX55_FW_DIR "/oemnvbk.img" },
};

static int sahara_stat_path(const char *path, uint64_t *size)
{
	struct stat st;
	if (!path || stat(path, &st) || st.st_size < 0)
		return -1;
	*size = (uint64_t)st.st_size;
	return 0;
}

static int sahara_prepare_images(void)
{
	for (size_t i = 0; i < sizeof(sahara_images) / sizeof(sahara_images[0]); ++i) {
		struct sahara_image *im = &sahara_images[i];
		if (!sahara_stat_path(im->path, &im->size))
			continue;
		if (im->id == 8 && !sahara_stat_path(im->part1, &im->size)) {
			uint64_t second = 0;
			if (sahara_stat_path(im->part2, &second)) {
				printf("mdm: Sahara image 8 has .0 but no .1 part\n");
				return -1;
			}
			im->size += second;
			continue;
		}
		printf("mdm: Sahara image %u (%s) missing at %s\n", im->id, im->name, im->path);
		if (im->id != 99)		/* not in roots built before 2026-12-27 */
			return -1;
	}
	return 0;
}

static int sahara_read_file(const char *path, uint64_t off, uint8_t *dst, size_t len)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	size_t done = 0;
	while (done < len) {
		ssize_t n = pread(fd, dst + done, len - done, (off_t)(off + done));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			close(fd);
			return -1;
		}
		done += (size_t)n;
	}
	close(fd);
	return 0;
}

static int sahara_image_read(struct sahara_image *im, uint64_t off, uint8_t *dst, size_t len)
{
	if (off > im->size || len > im->size - off)
		return -1;
	if (im->id != 8 || access(im->path, F_OK) == 0)
		return sahara_read_file(im->path, off, dst, len);
	uint64_t first = 0;
	if (sahara_stat_path(im->part1, &first))
		return -1;
	size_t done = 0;
	if (off < first) {
		size_t n = (size_t)((first - off) < len ? (first - off) : len);
		if (sahara_read_file(im->part1, off, dst, n)) return -1;
		done += n;
		off += n;
	}
	if (done < len)
		return sahara_read_file(im->part2, off - first, dst + done, len - done);
	return 0;
}

static struct sahara_image *sahara_image_by_id(uint64_t id)
{
	for (size_t i = 0; i < sizeof(sahara_images) / sizeof(sahara_images[0]); ++i)
		if (sahara_images[i].id == id)
			return &sahara_images[i];
	return NULL;
}

static int sahara_reply(int fd, const void *packet, size_t len)
{
	ssize_t n;
	do { n = write(fd, packet, len); } while (n < 0 && errno == EINTR);
	return n == (ssize_t)len ? 0 : -1;
}

/* One answer to READ_DATA, in packets straight from the file: it asks for all of qdsp6sw.mbn's 84 MB at once. */
static int sahara_send(int fd, struct sahara_image *im, uint64_t off, uint64_t len)
{
	static uint8_t buf[SAHARA_MAX_PACKET];
	if (!len || off > im->size || len > im->size - off) {
		errno = ERANGE;
		return -1;
	}
	if (len > (16u << 20)) {
		printf("mdm: Sahara: sending %llu MB\n", (unsigned long long)(len >> 20));
		fflush(stdout);
	}
	for (uint64_t at = 0; at < len; at += sizeof(buf)) {
		size_t n = len - at < sizeof(buf) ? (size_t)(len - at) : sizeof(buf);
		if (sahara_image_read(im, off + at, buf, n) || sahara_reply(fd, buf, n)) {
			int e = errno;
			printf("mdm: Sahara: image %u (%s) stopped at byte %llu\n", im->id, im->name, (unsigned long long)(off + at));
			errno = e;
			return -1;
		}
	}
	return 0;
}

/* Little-endian Sahara packet accessors: the SDX55 protocol uses LE 32/64-bit fields. */
static uint32_t sahara_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t sahara_u64(const uint8_t *p)
{
	return (uint64_t)sahara_u32(p) | ((uint64_t)sahara_u32(p + 4) << 32);
}
static void sahara_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/*
 * Its loader's "memory debug" after a crash (Sahara mode 2): a table of its memory's parts, then whatever we ask of them. Into DUMP_DIR
 * (it holds what the modem knew, so only on this phone), and what looks like a source file with a line number is printed.
 */
#define DUMP_DIR "/private/var/local/modem-dump"
static bool sahara_dump_only;

static int sahara_get(int fd, bool wide, uint64_t addr, uint8_t *dst, size_t len)
{
	uint8_t q[24] = { 0 };
	const unsigned size = wide ? 24 : 16;
	sahara_put32(q, wide ? 0x11 : 0xa);		/* MEMORY_READ */
	sahara_put32(q + 4, size);
	sahara_put32(q + 8, (uint32_t)addr);
	if (wide) {
		sahara_put32(q + 12, (uint32_t)(addr >> 32));
		sahara_put32(q + 16, (uint32_t)len);
	} else
		sahara_put32(q + 12, (uint32_t)len);
	if (sahara_reply(fd, q, size))
		return -1;
	static uint8_t in[SAHARA_MAX_PACKET];
	for (size_t done = 0; done < len; ) {
		ssize_t n;
		do { n = read(fd, in, sizeof(in)); } while (n < 0 && errno == EINTR);
		if (n <= 0 || (size_t)n > len - done)
			return -1;
		memcpy(dst + done, in, (size_t)n);
		done += (size_t)n;
	}
	return 0;
}

/* "something.c:123" */
static void dump_words(const char *name, const uint8_t *b, size_t n)
{
	static unsigned said;
	for (size_t i = 2; i + 4 < n && said < 60; i++) {
		if (b[i] != '.' || b[i + 1] != 'c' || b[i + 2] != ':' || b[i + 3] < '0' || b[i + 3] > '9')
			continue;
		size_t from = i, to = i;
		while (from > 0 && i - from < 100 && b[from - 1] >= ' ' && b[from - 1] < 127)
			from--;
		while (to < n && to - i < 200 && b[to] >= ' ' && b[to] < 127)
			to++;
		printf("mdm: %s: %.*s\n", name, (int)(to - from), (const char *)b + from);
		said++;
		i = to;
	}
}

static int mdm_memory_dump(int fd)
{
	uint8_t pkt[SAHARA_MAX_PACKET], *b = NULL;
	ssize_t n;
	do { n = read(fd, pkt, sizeof(pkt)); } while (n < 0 && errno == EINTR);
	const uint32_t cmd = n >= 16 ? sahara_u32(pkt) : 0;
	const bool wide = cmd == 0x10 && n >= 24;		/* MEMORY_DEBUG64; 9: MEMORY_DEBUG */
	if (!wide && cmd != 9) {
		printf("mdm: no memory table (command %u, %zd bytes)\n", cmd, n);
		return -1;
	}
	const uint64_t table = wide ? sahara_u64(pkt + 8) : sahara_u32(pkt + 8);
	const uint64_t tlen = wide ? sahara_u64(pkt + 16) : sahara_u32(pkt + 12);
	const size_t entry = wide ? 64 : 52, piece = 256u << 10;
	static uint8_t t[64 * 128];
	if (!tlen || tlen > sizeof(t) || tlen % entry || sahara_get(fd, wide, table, t, (size_t)tlen) || !(b = malloc(piece))) {
		printf("mdm: its memory table (%llu bytes) did not come\n", (unsigned long long)tlen);
		return -1;
	}
	(void)mkdir(DUMP_DIR, 0700);
	struct statfs fs;
	uint64_t room = statfs(DUMP_DIR, &fs) == 0 ? (uint64_t)fs.f_bavail * (uint64_t)fs.f_bsize : 0;
	int bad = 0;
	for (size_t o = 0; o + entry <= tlen; o += entry) {
		const uint8_t *e = t + o;
		const uint64_t base = wide ? sahara_u64(e + 8) : sahara_u32(e + 4), len = wide ? sahara_u64(e + 16) : sahara_u32(e + 8);
		char name[21] = "", path[96];
		memcpy(name, e + (wide ? 44 : 32), 20);
		for (char *c = name; *c; c++)
			if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || *c == '_' || *c == '.'))
				*c = '_';
		printf("mdm: memory %-20s at %#llx, %llu bytes", name, (unsigned long long)base, (unsigned long long)len);
		if (!name[0] || name[0] == '.' || !len || len > (1ull << 30) || len + (2ull << 30) > room) {
			printf(": left out\n");
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", DUMP_DIR, name);
		int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		uint64_t at = 0;
		printf("\n");
		fflush(stdout);
		while (f >= 0 && at < len) {
			size_t want = len - at < piece ? (size_t)(len - at) : piece;
			if (sahara_get(fd, wide, base + at, b, want) || write(f, b, want) != (ssize_t)want)
				break;
			dump_words(name, b, want);
			at += want;
		}
		if (f >= 0)
			close(f);
		room -= at < room ? at : room;
		if (at < len) {
			printf("mdm: %s stopped at %llu (%s)\n", name, (unsigned long long)at, strerror(errno));
			if (++bad > 2)
				break;
		}
	}
	free(b);
	printf("mdm: its memory is in %s\n", DUMP_DIR);
	return 0;
}

static int mdm_sahara_transfer(int *status_fd)
{
	static uint8_t pkt[SAHARA_MAX_PACKET];
	int fd;
	if (status_fd) *status_fd = -1;
	if (sahara_prepare_images())
		return -1;
	fd = open(SAHARA_DEVICE, O_RDWR);
	if (fd < 0) {
		printf("mdm: open %s failed: %s\n", SAHARA_DEVICE, strerror(errno));
		return -1;
	}
	printf("mdm: Sahara server started on %s (images read-only)\n", SAHARA_DEVICE);
	/*
	 * 2026-12-27 (relish86, its first answers): for each image the SDX55 says HELLO, asks for pieces (READ_DATA) and ends with
	 * END_OF_IMAGE; we answer that with DONE, and its DONE_RESP says whether more images follow (0) or that was all (1).
	 * No RESET from us: the SDX55 starts over altogether then and is off the bus until the phone's next start.
	 * SAHARA_RESUME=IMAGE:OFFSET:LENGTH answers a request that an earlier run could not, and goes on from there.
	 */
	int images = 0;
	unsigned resume[3] = { 0 };
	if (getenv("SAHARA_RESUME") && sscanf(getenv("SAHARA_RESUME"), "%u:%u:%u", &resume[0], &resume[1], &resume[2]) == 3) {
		struct sahara_image *im = sahara_image_by_id(resume[0]);
		if (!im || sahara_send(fd, im, resume[1], resume[2])) {
			printf("mdm: Sahara: could not answer image %u offset %u length %u\n", resume[0], resume[1], resume[2]);
			close(fd);
			return -1;
		}
		im->requested = true;
		printf("mdm: Sahara: going on with image %u (%s) from offset %u\n", im->id, im->name, resume[1]);
	}
	uint64_t bytes = 0;
	for (unsigned command_count = 0; command_count < 1000000; ++command_count) {
		ssize_t n;
		do { n = read(fd, pkt, sizeof(pkt)); } while (n < 0 && errno == EINTR);
		if (n < 8) {
			printf("mdm: Sahara channel read failed (%zd, %s) after %d images, %llu bytes\n", n,
			       n < 0 ? strerror(errno) : "short packet", images, (unsigned long long)bytes);
			close(fd);
			return -1;
		}
		uint32_t cmd = sahara_u32(pkt), plen = sahara_u32(pkt + 4);
		if (plen != (uint32_t)n || plen < 8 || plen > sizeof(pkt)) {
			printf("mdm: Sahara malformed packet cmd=%u header=%u received=%zd\n", cmd, plen, n);
			close(fd);
			return -1;
		}
		if (cmd == SAHARA_HELLO && plen == 0x30) {
			uint8_t resp[0x30] = {0};
			sahara_put32(resp, SAHARA_HELLO_RESP); sahara_put32(resp + 4, sizeof(resp));
			uint32_t mode = sahara_u32(pkt + 20);
			sahara_put32(resp + 8, 2); sahara_put32(resp + 12, 1);
			/* status 0 (it was 0x400 here, which it took for an error and sent back), then the mode it asked for */
			sahara_put32(resp + 16, 0); sahara_put32(resp + 20, mode);
			if (!images || mode)
				printf("mdm: Sahara HELLO version=%u mode=%u%s\n", sahara_u32(pkt + 8), mode,
				       mode == 2 ? " (it crashed and offers its memory)" : "");
			if (sahara_dump_only && mode != 2) {
				printf("mdm: its loader does not hand out its memory (mode %u)\n", mode);
				close(fd);
				return -1;
			}
			if (sahara_reply(fd, resp, sizeof(resp))) goto transfer_error;
			if (mode == 2) {
				(void)mdm_memory_dump(fd);
				close(fd);
				return -1;
			}
		} else if ((cmd == SAHARA_READ_DATA && plen == 0x14) || (cmd == SAHARA_READ_DATA64 && plen == 0x20)) {
			uint64_t id, off, len;
			if (cmd == SAHARA_READ_DATA) {
				id = sahara_u32(pkt + 8); off = sahara_u32(pkt + 12); len = sahara_u32(pkt + 16);
			} else {
				id = sahara_u64(pkt + 8); off = sahara_u64(pkt + 16); len = sahara_u64(pkt + 24);
			}
			struct sahara_image *im = sahara_image_by_id(id);
			if (!im || !len || off > im->size || len > im->size - off) {
				printf("mdm: Sahara READ_DATA%u invalid/unknown image=%llu offset=%llu length=%llu\n",
				    cmd == SAHARA_READ_DATA64 ? 64u : 32u, id, off, len);
				close(fd);
				return -1;
			}
			if (!im->requested) {
				im->requested = true;
				printf("mdm: Sahara first request image=%u (%s) size=%llu\n", im->id, im->name, im->size);
				fflush(stdout);
			}
			if (sahara_send(fd, im, off, len)) goto transfer_error;
			bytes += len;
		} else if (cmd == SAHARA_END_IMAGE && plen == 0x10) {
			uint32_t id = sahara_u32(pkt + 8), result = sahara_u32(pkt + 12);
			struct sahara_image *im = sahara_image_by_id(id);
			printf("mdm: Sahara END_OF_IMAGE image=%u (%s) status=%u\n", id, im ? im->name : "unknown", result);
			fflush(stdout);
			if (result != 0) {
				close(fd);
				return -1;
			}
			static const uint8_t done[8] = { SAHARA_DONE, 0, 0, 0, 8, 0, 0, 0 };
			if (sahara_reply(fd, done, sizeof(done))) goto transfer_error;
			images++;
		} else if (cmd == SAHARA_DONE_RESP && plen == 0xc) {
			if (sahara_u32(pkt + 8) == 0)
				continue;		/* more images: HELLO comes again */
			printf("mdm: Sahara: all of it is over: %d images, %llu bytes\n", images, (unsigned long long)bytes);
			if (status_fd) *status_fd = fd;
			else close(fd);
			return 0;
		} else {
			printf("mdm: Sahara unexpected command=%u length=%u; stopping without a guessed reply\n", cmd, plen);
			close(fd);
			return -1;
		}
	}
	printf("mdm: Sahara command limit reached\n");
	close(fd);
	return -1;
transfer_error:
	printf("mdm: Sahara response write failed: %s\n", strerror(errno));
	close(fd);
	return -1;
}

/*
 * relish89: its first seconds, looked at every 5 ms (each look also lets the kernel take its MHI events). 0: it still runs; 1: it crashed;
 * -1: it never started.
 */
static int mdm_watch_start(int fd, unsigned ms)
{
	int ee = -1, state = -1, st = -1, ef = -1, ran = 0, down = 0;
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (unsigned t = 0; t < ms; ) {
		int e = -1, m = -1, s = tlmm_level(MDM2AP_STATUS), f = tlmm_level(MDM2AP_ERRFATAL);
		uint32_t packed = 0;
		if (fd >= 0 && ioctl(fd, SAHARA_IOCTL_STATUS, &packed) == 0) {
			m = (int)(packed & 0xffu);
			e = (int)((packed >> 8) & 0xffu);
		}
		if (e != ee || m != state || s != st || f != ef) {
			printf("mdm: +%u ms: runs %d (1 loader, 2 its firmware, 3 crash mode), MHI state %d, status %d, errfatal %d\n", t, e,
			       m, s, f);
			fflush(stdout);
		}
		ee = e, state = m, st = s, ef = f;
		ran |= e == 2 && s == 1;
		if (ran && (f || !s) && !down)
			down = (int)t + 1;
		if (down && t > (unsigned)down + 3000)
			return 1;
		delay_ms(5);
		clock_gettime(CLOCK_MONOTONIC, &b);
		t = (unsigned)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
	}
	return down ? 1 : ran ? 0 : -1;
}

static int mdm_send_sbl(void);

/* why it crashed: in its own words, what our SMMU refused it, and its memory, if its loader hands that out */
static void mdm_crash(void)
{
	char why[512] = "";
	size_t n = sizeof(why) - 1;
	int one = 1, ee = -1;
	if (sysctlbyname("kern.sweet_pcie1_sfr", why, &n, NULL, 0))
		why[0] = 0;
	printf("mdm: THE MODEM CRASHED: \"%s\"\n", why[0] ? why : "(it wrote no reason)");
	smmu_fault_dump("after its crash", PCIE1_SID, 16);
	if (sysctlbyname("kern.sweet_pcie1_keep", NULL, NULL, &one, sizeof(one))) {
		printf("mdm: its link does not come back (%s): no memory\n", strerror(errno));
		return;
	}
	n = sizeof(ee);
	(void)sysctlbyname("kern.sweet_pcie1_mhi_ee", &ee, &n, NULL, 0);
	printf("mdm: it is back, running %d (0 its ROM, 1 its loader, 3 crash mode)\n", ee);
	if (ee == 0 && mdm_send_sbl())
		return;
	if (ee == 0 || ee == 1) {
		sahara_dump_only = true;
		(void)mdm_sahara_transfer(NULL);
		sahara_dump_only = false;
	}
}

int mdm_firmware(int quick)
{
	int fd = -1;
	if (mdm_sahara_transfer(&fd)) {
		printf("mdm: the firmware did not go over\n");
		return -1;
	}
	int e = mdm_watch_start(fd, quick ? 3000 : 20000);
	if (fd >= 0)
		close(fd);
	if (e == 0)
		printf("mdm: THE MODEM RUNS, %d s after its start\n", quick ? 3 : 20);
	else if (e < 0)
		printf("mdm: it did not start its firmware\n");
	else if (!quick)
		mdm_crash();
	else
		printf("mdm: it crashed (modem-test.sh finds out more)\n");
	return e ? -1 : 0;
}

/*
 * 2026-12-27: at every start, once Wi-Fi is up (wland.c rest_after_start; a process of its own, so that Wi-Fi goes on meanwhile): its own
 * firmware, which can sleep (its loader cannot), then its link to rest and our end off, until something wants it. If that fails: the
 * link off, as before. /var/local/modem.off: only the link off.
 */
int mdm_rest(void)
{
	int e = access("/var/local/modem.off", F_OK) == 0 ? -1 : mdm_firmware(1);
	int off = mdm_link_off();
	delay_ms(2000);
	printf("mdm: after the start: %s, link %s, status %d errfatal %d\n", e ? "left in its loader" : "on its own firmware",
	       off ? "still ON" : "off", tlmm_level(MDM2AP_STATUS), tlmm_level(MDM2AP_ERRFATAL));
	return e || off ? -1 : 0;
}

static int mdm_send_sbl(void)
{
	struct stat st;
	if (stat("/dev/sweetmhi", &st)) {
		printf("mdm: no /dev/sweetmhi (kernel without stage 2a, or the link is down): SBL not sent\n");
		return -1;
	}
	/*
	 * 0x1e00/0xf did not stick on hotdogg (SMR read back 0 while the WLAN 0x640/0x1 SMR does): the same shape as
	 * WLAN first, 0x1e00/0x1 (the endpoint is 0x1e00 with RC1's BDF-to-SID table empty, 0x1e01 by its iommu-map),
	 * then one exact SMR each, as the DT lists them.
	 */
	/*
	 * 2026-11-29: all 16 SIDs of RC1's iommu-map (0x1e00..0x1e0f), one exact SMR each (masked SMRs don't stick on
	 * this SMMU). Which one the SDX55 uses depends on RC1's BDF-to-SID table, which only Linux programs.
	 */
	int sids_ok = 0;
	for (unsigned k = 0; k < 16; k++) {
		char nm[24];
		snprintf(nm, sizeof(nm), "PCIe1 %#x", PCIE1_SID + k);
		if (!smmu_identity(nm, PCIE1_SID + k, 0))
			sids_ok++;
	}
	printf("mdm: PCIe1 SMMU: %d of 16 SIDs in translation-off banks\n", sids_ok);
	if (!sids_ok) {
		printf("mdm: PCIe1 SMMU streams not in place: SBL not sent\n");
		return -1;
	}
	smmu_fault_dump("before BHI", PCIE1_SID, 16);
	int in = open(SBL_IMAGE, O_RDONLY);
	if (in < 0 || fstat(in, &st) || st.st_size <= 0 || st.st_size > (2 << 20)) {
		printf("mdm: %s: %s\n", SBL_IMAGE, in < 0 ? strerror(errno) : "bad size");
		if (in >= 0)
			close(in);
		return -1;
	}
	unsigned char *buf = malloc((size_t)st.st_size);
	size_t done = 0;
	while (buf && done < (size_t)st.st_size) {
		ssize_t n = read(in, buf + done, (size_t)st.st_size - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		done += (size_t)n;
	}
	close(in);
	if (!buf || done != (size_t)st.st_size) {
		printf("mdm: reading %s failed\n", SBL_IMAGE);
		free(buf);
		return -1;
	}
	/*
	 * The whole image over BHI: hotdogg's sbl1.mbn keeps its hash/signature segment at 0x84000, past 512 KiB, so a
	 * 512 KiB cut (Linux's fbc sbl_size) fails with 0xef0e0002 (tested 2026-11-29). SBL_BHI_BYTES=N cuts it.
	 */
	size_t sbl_bhi = 0;
	if (getenv("SBL_BHI_BYTES"))
		sbl_bhi = (size_t)strtoul(getenv("SBL_BHI_BYTES"), NULL, 0);
	if (sbl_bhi && sbl_bhi < done) {
		printf("mdm: BHI gets the first %zu of %zu bytes (PBL limit; the rest is for BHIe in SBL)\n", sbl_bhi, done);
		done = sbl_bhi;
	}
	int out = open("/dev/sweetmhi", O_WRONLY);
	ssize_t n = out < 0 ? -1 : write(out, buf, done);
	int e = errno;
	if (out >= 0)
		close(out);
	free(buf);
	smmu_fault_dump("after BHI", PCIE1_SID, 16);
	if (n != (ssize_t)done) {
		printf("mdm: BHI write of %zu bytes -> %zd (%s): see the SWEET PCIE1 lines\n", done, n, n < 0 ? strerror(e) : "short");
		return -1;
	}
	printf("mdm: sent the %zu-byte SBL through BHI; mdm2ap status %d errfatal %d\n", done, tlmm_level(MDM2AP_STATUS),
	       tlmm_level(MDM2AP_ERRFATAL));
	return 0;
}

int mdm_load_sbl(void)
{
	if (mdm_send_sbl())
		return -1;
	/*
	 * 2026-11-29: Wi-Fi only needs the SDX55 in SBL (EE=1), which BHI just gave. The Sahara stage cannot work yet
	 * (the PCIe link drops right after SBL, so /dev/sweetmhi_sahara only times out) and cost Wi-Fi ~8 s per boot:
	 * up to 3 s polling mdm2ap here plus the kernel's M0/SBL wait. Skipped unless WLAND_SAHARA=1 (stage 2b work).
	 */
	if (!getenv("WLAND_SAHARA")) {
		printf("mdm: SBL loaded; Sahara stage skipped (WLAND_SAHARA=1 runs it)\n");
		return 0;
	}
	for (int t = 100; t <= 3000; t += 100) {
		delay_ms(100);
		if (tlmm_level(MDM2AP_STATUS)) {
			printf("mdm: mdm2ap status high %d ms after the SBL\n", t);
			break;
		}
	}
	int sahara_fd = -1;
	if (mdm_sahara_transfer(&sahara_fd)) {
		printf("mdm: Sahara stage failed; continuing WLAN bring-up without SDX55 mission mode\n");
		return -1;
	}
	(void)mdm_watch_start(sahara_fd, 20000);
	if (sahara_fd >= 0) close(sahara_fd);
	return 0;
}

/*
 * Read-only (2026-11-28): the PMIC side of the WCN3990's supplies and RF clock after wland's RPMh votes, to tell
 * "vote accepted" from "output on". CAP error 119 is icnss's "RF card not present" (the WCN3990). Per block:
 * TYPE/SUBTYPE (0x04/0x05; an LDO reads type 0x04, so a wrong address shows), STATUS (0x08; bit 7 = ready/ok),
 * 0x40/0x41 (voltage set point on an LDO), 0x45 (mode), 0x46 (EN_CTL, bit 7). Addresses: LDOn at 0x4000 +
 * (n-1) * 0x100 on PM8150 SID 1 / PM8150L SID 5; RF_CLK1/2 at 0x5400/0x5500 on PM8150 SID 0 (unverified: the TYPE
 * line says).
 */
static int find_apid_any(unsigned sid, unsigned periph)
{
	uint32_t n = rd32(SPMI_CORE + 0x4) & 0x7ff;
	for (uint32_t i = 0; i < n && i < 512; i++) {
		uint32_t map = rd32(SPMI_CORE + 0x900 + 4 * i);
		if (map && ((map >> 8) & 0xfff) == ((sid << 8) | periph))
			return (int)i;
	}
	return -1;
}

void mdm_vregs(void)
{
	static const struct { const char *name; unsigned sid, periph; } b[] = {
		{ "pm8150 L1 (vdd-cx-mx)", 1, 0x40 },
		{ "pm8150 L7 (vdd-1.8-xo)", 1, 0x46 },
		{ "pm8150l L2 (vdd-1.3-rfa)", 5, 0x41 },
		{ "pm8150l L11 (vdd-3.3-ch0)", 5, 0x4a },
		{ "pm8150 RF_CLK1", 0, 0x54 },
		{ "pm8150 RF_CLK2", 0, 0x55 },
	};
	static const unsigned regs[] = { 0x04, 0x05, 0x08, 0x40, 0x41, 0x45, 0x46 };
	for (unsigned k = 0; k < sizeof(b) / sizeof(b[0]); k++) {
		int apid = find_apid_any(b[k].sid, b[k].periph);
		if (apid < 0) {
			printf("vregs: %s: SID %u periph %#x has no SPMI channel\n", b[k].name, b[k].sid, b[k].periph);
			continue;
		}
		uint8_t v[7];
		for (unsigned i = 0; i < 7; i++)
			if (spmi_rd(apid, regs[i], &v[i]))
				v[i] = 0xee;
		printf("vregs: %s SID %u %#x00: type %02x sub %02x status %02x v %02x%02x mode %02x en %02x\n", b[k].name,
		       b[k].sid, b[k].periph, v[0], v[1], v[2], v[4], v[3], v[5], v[6]);
	}
}

/* 2026-11-30: the SDX55's two status lines, for wland's watchdog thread (reads only) */
void mdm_lines(int *status, int *errfatal)
{
	*status = tlmm_level(MDM2AP_STATUS);
	*errfatal = tlmm_level(MDM2AP_ERRFATAL);
}
