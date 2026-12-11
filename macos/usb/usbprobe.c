/*
 * usbprobe: hotdogg (SM8150+, PM8150B) USB-C / USB host bring-up, step 1: READ-ONLY state dump.
 * 2026-12-08. Over /dev/pmem (boot-arg sweetpmem=1), like userland/wland.
 *
 *   PM8150B (SPMI SID 2): TYPEC 0x1500, DCDC/OTG 0x1100, USBIN 0x1300, PD PHY 0x1700   (live DT qcom,qpnp-smb5)
 *   ccdetect GPIO: TLMM 91 (qcom,ccdetect-gpio; OnePlus gates Type-C detection on it)
 *   GCC (0x00100000): USB30_PRIM GDSC 0xf004 and the USB clocks (Linux gcc-sm8150.c offsets)
 *   DWC3 0x0a600000 (+ xHCI capability registers at 0), QSCRATCH 0x0a6f8800: read ONLY when the GDSC is on and the
 *   master and NoC clocks run (a gated block hangs the bus)
 *
 * Writes nothing. Build: userland/build-macos.sh (out/macos/usbprobe).
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pmem.h"

#define SPMI_CORE	0x0c440000ull
#define SPMI_OBSRVR	0x0e600000ull
#define SPMI_CNFG	0x0c40a000ull
#define PMB_SID		2

#define GCC		0x00100000ull
#define DWC3		0x0a600000ull
#define QSCRATCH	(DWC3 + 0xf8800ull)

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

/* any owner: reads go through the observer channel */
static int apid_of(unsigned sid, unsigned periph, unsigned *owner)
{
	uint32_t n = rd32(SPMI_CORE + 0x4) & 0x7ff;
	for (uint32_t i = 0; i < n && i < 512; i++) {
		uint32_t map = rd32(SPMI_CORE + 0x900 + 4 * i);
		if (map && ((map >> 8) & 0xfff) == ((sid << 8) | periph)) {
			*owner = rd32(SPMI_CNFG + 0x700 + 4 * i) & 7;
			return (int)i;
		}
	}
	return -1;
}

static int spmi_rd(int apid, unsigned reg, uint8_t *v)
{
	uint64_t obs = SPMI_OBSRVR + 0x80ull * (unsigned)apid;
	for (int tries = 0; tries < 5; tries++) {
		wr32(obs + 0x00, (1u << 27) | (reg << 4));	/* EXT_READL, 1 byte (observer command, not a PMIC write) */
		if (!spmi_wait(obs)) {
			*v = (uint8_t)rd32(obs + 0x18);
			return 0;
		}
		usleep(1000);
	}
	return -1;
}

static void dump_periph(const char *name, unsigned periph, const unsigned *regs, unsigned nregs)
{
	unsigned owner = 0;
	int apid = apid_of(PMB_SID, periph, &owner);
	if (apid < 0) {
		printf("%-7s SID %u periph 0x%02x: no SPMI channel\n", name, PMB_SID, periph);
		return;
	}
	printf("%-7s SID %u periph 0x%02x (channel %d, owner EE %u):", name, PMB_SID, periph, apid, owner);
	for (unsigned i = 0; i < nregs; i++) {
		uint8_t v;
		if (spmi_rd(apid, regs[i], &v))
			printf(" %02x=??", regs[i]);
		else
			printf(" %02x=%02x", regs[i], v);
	}
	printf("\n");
}

static void decode_typec(void)
{
	unsigned owner;
	int apid = apid_of(PMB_SID, 0x15, &owner);
	if (apid < 0)
		return;
	uint8_t snk = 0, src = 0, sm = 0, misc = 0, mode = 0, uusb = 0;
	spmi_rd(apid, 0x06, &snk);
	spmi_rd(apid, 0x08, &src);
	spmi_rd(apid, 0x09, &sm);
	spmi_rd(apid, 0x0b, &misc);
	spmi_rd(apid, 0x44, &mode);
	spmi_rd(apid, 0x0f, &uusb);
	printf("TYPEC   attached %d (state machine 0x%02x), CC orientation %s, role %s, sink status 0x%02x, source status 0x%02x\n",
	    (sm >> 5) & 1, sm, (misc & 2) ? "CC2" : "CC1", (misc & 0x40) ? "SOURCE (we power the device)" : "sink",
	    snk, src);
	printf("TYPEC   MODE_CFG 0x%02x: %s%s%s%s; micro-USB status 0x%02x\n", mode,
	    (mode & 4) ? "TYPE-C DISABLED " : "", (mode & 2) ? "source-only " : "", (mode & 1) ? "sink-only " : "",
	    (mode & 0x18) == 0 ? "dual-role (no try)" : (mode & 0x10) ? "try-sink" : "try-source", uusb);
}

static uint64_t tlmm_tile[] = { 0x03100000ull, 0x03500000ull, 0x03900000ull, 0x03d00000ull };
static const char *tlmm_name[] = { "west", "east", "north", "south" };

int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	pm_init();
	uint32_t ver = rd32(SPMI_CORE);
	printf("SPMI arbiter version %08x\n", ver);
	if (ver < 0x50000000u || ver >= 0x70000000u) {
		printf("not the v5 arbiter expected: stopping\n");
		return 1;
	}
	static const unsigned id[] = { 0x04, 0x05 };
	static const unsigned typec[] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	    0x10, 0x42, 0x43, 0x44, 0x46, 0x48, 0x4a, 0x4c, 0x50, 0x58, 0x5a, 0x5b };
	static const unsigned dcdc[] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	    0x10, 0x40, 0x52, 0x53, 0x56, 0x59, 0x60, 0x70 };
	static const unsigned usbin[] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	    0x10, 0x40, 0x41, 0x42, 0x58, 0x60, 0x62, 0x6c, 0x70 };
	static const unsigned pdphy[] = { 0x04, 0x05, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
	    0x4a, 0x4b, 0x4c, 0x50, 0x51 };
	(void)id;
	printf("---- PM8150B (raw registers, hex offset=value)\n");
	dump_periph("TYPEC", 0x15, typec, sizeof(typec) / 4);
	dump_periph("DCDC", 0x11, dcdc, sizeof(dcdc) / 4);
	dump_periph("USBIN", 0x13, usbin, sizeof(usbin) / 4);
	dump_periph("PDPHY", 0x17, pdphy, sizeof(pdphy) / 4);
	decode_typec();

	printf("---- ccdetect GPIO 91 (CFG / IN_OUT per TLMM tile; only one tile owns it)\n");
	for (unsigned t = 0; t < 4; t++) {
		uint64_t a = tlmm_tile[t] + 0x1000ull * 91;
		printf("  %-5s cfg 0x%08x io 0x%08x\n", tlmm_name[t], rd32(a), rd32(a + 4));
	}

	printf("---- GCC USB (bit 31 of a CBCR = clock OFF; GDSC bit 31 = power ON)\n");
	static const struct { const char *n; uint32_t o; } gcc[] = {
		{ "usb30_prim_gdsc", 0xf004 }, { "usb30_prim_master", 0xf00c }, { "usb30_prim_sleep", 0xf010 },
		{ "usb30_prim_mock_utmi", 0xf014 }, { "usb3_prim_phy_aux", 0xf04c }, { "usb3_prim_phy_com_aux", 0xf050 },
		{ "usb3_prim_phy_pipe", 0xf054 }, { "cfg_noc_usb3_prim_axi", 0xf078 }, { "aggre_usb3_prim_axi", 0xf07c },
	};
	uint32_t v[9];
	for (unsigned i = 0; i < 9; i++) {
		v[i] = rd32(GCC + gcc[i].o);
		printf("  %-24s 0x%05x = 0x%08x\n", gcc[i].n, gcc[i].o, v[i]);
	}
	int powered = (v[0] >> 31) & 1;
	int master = !((v[1] >> 31) & 1), noc = !((v[7] >> 31) & 1), aggre = !((v[8] >> 31) & 1);
	printf("  GDSC %s, master clock %s, NoC axi %s, aggre axi %s\n", powered ? "ON" : "off", master ? "on" : "OFF",
	    noc ? "on" : "OFF", aggre ? "on" : "OFF");
	if (!(powered && master && noc)) {
		printf("---- DWC3 not read (controller unpowered or unclocked)\n");
		return 0;
	}
	printf("---- DWC3 / xHCI\n");
	uint32_t gctl = rd32(DWC3 + 0xc110), id3 = rd32(DWC3 + 0xc120);
	static const char *dir[] = { "?", "HOST", "DEVICE", "OTG" };
	printf("  GSNPSID 0x%08x GCTL 0x%08x (port capability %s) GSTS 0x%08x GUSB2PHYCFG 0x%08x GUSB3PIPECTL 0x%08x\n",
	    id3, gctl, dir[(gctl >> 12) & 3], rd32(DWC3 + 0xc118), rd32(DWC3 + 0xc200), rd32(DWC3 + 0xc2c0));
	printf("  GHWPARAMS0..3 0x%08x 0x%08x 0x%08x 0x%08x\n", rd32(DWC3 + 0xc140), rd32(DWC3 + 0xc144),
	    rd32(DWC3 + 0xc148), rd32(DWC3 + 0xc14c));
	uint32_t cap = rd32(DWC3), hcs1 = rd32(DWC3 + 4);
	unsigned caplen = cap & 0xff;
	printf("  xHCI CAPLENGTH %u HCIVERSION 0x%04x HCSPARAMS1 0x%08x (%u slots, %u ports) HCCPARAMS1 0x%08x\n",
	    caplen, cap >> 16, hcs1, hcs1 & 0xff, hcs1 >> 24, rd32(DWC3 + 0x10));
	if (caplen >= 0x20 && caplen < 0x100) {
		uint64_t op = DWC3 + caplen;
		printf("  USBCMD 0x%08x USBSTS 0x%08x\n", rd32(op), rd32(op + 4));
		for (unsigned p = 0; p < (hcs1 >> 24) && p < 4; p++)
			printf("  PORTSC%u 0x%08x\n", p + 1, rd32(op + 0x400 + 0x10 * p));
	}
	printf("  QSCRATCH HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x PWR_EVNT_IRQ_STAT 0x%08x\n", rd32(QSCRATCH + 0x10),
	    rd32(QSCRATCH + 0x30), rd32(QSCRATCH + 0x58));
	return 0;
}
