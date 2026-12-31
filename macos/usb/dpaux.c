/*
 * dpaux: hotdogg (SM8150, macOS 27) DisplayPort step 2/3 bring-up over /dev/pmem, 2026-12-09: the SBU mux, the
 * USB3/DP combo PHY's AUX side and the DP controller's AUX channel, then DPCD and the monitor's EDID.
 * Needs DP alt mode configured and HPD high (kernel sweet_pd.c: sysctl kern.sweet_pd).
 *
 *   dpaux probe     read only: clocks, pins, mux state (no PHY or DP controller registers)
 *   dpaux run       everything: supplies, FSA4480, PHY, AUX, DPCD, EDID (default)
 *   dpaux link      run, then the main link: PHY PLL, link/pixel clocks, link training, 1080p60 test pattern
 *                   options: 1|2 (plug side) rate=auto|hbr|hbr2|rbr|hbr3 lanes=N tpg=0x100 tps=2|3|4 tu= vb= delay=
 *                   stop=phy|clocks|mainlink|train (stop before that stage)
 *   dpaux desktop   link, then the panel's display path moved to DP reading the kernel's 1920x1080 desktop
 *                   (boot-arg sweetfb_dp=1); stop=mdp stops before any display controller write
 *
 * Every step is written to /var/local/dpaux.log and fsync'd BEFORE it runs: if a register access hangs the phone,
 * the log's last line is the step that hung.
 *
 * Sources (no guessed addresses):
 *   the phone's DT (backup/hotdogg-live.dtb): qcom,dp_display@0 regs dp_ahb 0xae90000, dp_aux 0xae90200, dp_link
 *   0xae90400, dp_phy 0x88eaa00, dp_pll (serdes) 0x88ea040, usb3_dp_com 0x88e8000, dp_mmss_cc 0xaf02000;
 *   aux-cfg0..9 = 00 13 24 00 0a 26 0a 03 b7 03; supplies vdda-1p2 = pm8150l L3 (ldoc3) 1.2 V, vdda-0p9 = pm8150 L5
 *   (ldoa5) 0.88 V; qcom,dp-aux-switch = fsa4480 @ 0x42 on qupv3 SE4 (0x890000, gpio51/52 function qup4), its
 *   enable gpio100 (fsa_usbc_ana_en, active low)
 *   Linux: dispcc-sm8250.c (SM8150: dp_aux_clk_src 0x21dc, dp_aux_clk 0x2054), gcc-sm8150.c (qupv3 wrap0 s4 0x17604
 *   / rcg 0x17608, vote 0x5200c bits 6 7 8 9 14; usb3 prim phy aux 0xf050 / rcg 0xf060, com aux 0xf054, pipe
 *   0xf058, clkref 0x8c008), pinctrl-sm8150.c (gpio51/52/100 SOUTH tile, 0x1000 per pin), phy-qcom-qmp-combo.c
 *   (qmp_combo_com_init, qmp_v4_dp_aux_init), phy-qcom-qmp-dp-phy(-v4).h, phy-qcom-qmp-dp-com-v3.h,
 *   drivers/gpu/drm/msm/dp (dp_aux.c, dp_catalog.c, dp_reg.h), fsa4480 (Qualcomm msm-4.14 fsa4480-i2c.c).
 * MIT, as userland/.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "pmem.h"

/* ---- addresses ---- */
#define GCC             0x00100000ull
#define GCC_VOTE        (GCC + 0x5200c)
#define QUP0_VOTE_BITS  ((1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 14))
#define QUP0_M_AHB      (GCC + 0x17004)
#define QUP0_S_AHB      (GCC + 0x17008)
#define QUP0_S4         (GCC + 0x17604)
#define QUP0_S4_RCG     (GCC + 0x17608)
#define USB3_PHY_AUX    (GCC + 0xf050)
#define USB3_PHY_COMAUX (GCC + 0xf054)
#define USB3_PHY_PIPE   (GCC + 0xf058)
#define USB3_PHY_AUXRCG (GCC + 0xf060)
#define USB3_CLKREF     (GCC + 0x8c008)
#define USB30_MASTER    (GCC + 0xf010)
#define TLMM_SOUTH      0x03d00000ull
#define GPIO_CFG(n)     (TLMM_SOUTH + 0x1000ull * (n))
#define GPIO_IO(n)      (TLMM_SOUTH + 0x1000ull * (n) + 4)
#define SE4             0x00890000ull
#define DISPCC          0x0af00000ull
#define DP_AUX_RCG      (DISPCC + 0x21dc)
#define DP_AUX_CBCR     (DISPCC + 0x2054)
#define MDSS_GDSC       (DISPCC + 0x3000)
#define DP_AHB          0x0ae90000ull
#define DP_AUX          0x0ae90200ull
#define DP_PHY          0x088eaa00ull
#define DP_SERDES       0x088ea000ull
#define DP_COM          0x088e8000ull
#define FSA_ADDR        0x42u

/* GENI SE (as bsd/dev/sweet_gauge.c) */
#define SE_STATUS       0x040u
#define SE_MCLK         0x048u
#define SE_FW           0x068u
#define SE_CLK_SEL      0x07cu
#define SE_DMA          0x258u
#define SE_TX_LEN       0x26cu
#define SE_RX_LEN       0x270u
#define SE_SCL          0x278u
#define SE_CMD          0x600u
#define SE_CTRL         0x604u
#define SE_IRQ          0x610u
#define SE_IRQ_EN       0x614u
#define SE_IRQ_CLR      0x618u
#define SE_TX           0x700u
#define SE_RX           0x780u
#define SE_TX_COUNT     0x800u
#define SE_RX_COUNT     0x804u
#define SE_HW_TX        0xe24u
#define SE_HW_RX        0xe28u
#define SE_TX_WM        0x80cu
#define SE_RX_WM_IRQ    (1u << 26)
#define SE_RX_LAST      (1u << 27)
#define SE_TX_WM_IRQ    (1u << 30)
#define SE_DONE         (1u << 0)
#define SE_NACK         (1u << 10)
#define SE_ERRORS       (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (3u << 24) | (3u << 28))
#define SE_EVENTS       (SE_DONE | SE_ERRORS | SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ)
#define SE_PACK0        0x0007f8feu
#define SE_PACK1        0x000ffefeu

/* DP controller (drm/msm/dp/dp_reg.h) */
#define DP_HW_VERSION   (DP_AHB + 0x00)
#define DP_INTR_STATUS  (DP_AHB + 0x20)
#define DP_AUX_CTRL     (DP_AUX + 0x30)
#define DP_AUX_DATA     (DP_AUX + 0x34)
#define DP_AUX_TRANS    (DP_AUX + 0x38)
#define DP_TIMEOUT_CNT  (DP_AUX + 0x3c)
#define DP_AUX_LIMITS   (DP_AUX + 0x40)
#define DP_AUX_STATUS   (DP_AUX + 0x44)
#define INTR_AUX_DONE   (1u << 3)
#define INTR_AUX_ERRORS ((1u << 6) | (1u << 9) | (1u << 12) | (1u << 15) | (1u << 18) | (1u << 21))

static FILE *logf;
static unsigned step_no;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	printf("%s\n", line);
	fflush(stdout);
	if (logf) {
		fprintf(logf, "%s\n", line);
		fflush(logf);
		fsync(fileno(logf));
#ifdef F_FULLFSYNC
		(void)fcntl(fileno(logf), F_FULLFSYNC);         /* plain fsync does not reach flash on macOS: a crashdump lost it */
#endif
	}
}

/* announce a step that touches hardware which might hang: logged and synced first */
static void step(const char *what)
{
	say("[step %u] %s ...", ++step_no, what);
	usleep(150000);                                         /* let ssh carry the line out before the step runs */
}

static const char *o_stop = "";                         /* stop=phy|clocks|mainlink|train: stop before that stage */
static bool stop_before(const char *stage)
{
	if (strcmp(o_stop, stage))
		return false;
	say("  stop=%s: stopping here as asked", stage);
	return true;
}

static uint32_t rd(uint64_t pa)
{
	return rd32(pa);
}

static void wr(uint64_t pa, uint32_t v)
{
	wr32(pa, v);
}

static bool wait_clear(uint64_t pa, uint32_t mask, unsigned us)
{
	for (unsigned i = 0; i < us; i += 10) {
		if (!(rd(pa) & mask))
			return true;
		usleep(10);
	}
	return false;
}

static bool branch_on(uint64_t cbcr, const char *name)
{
	uint32_t was = rd(cbcr);
	wr(cbcr, was | 1u);
	bool ok = wait_clear(cbcr, 1u << 31, 20000);
	say("  %s: CBCR %08x -> %08x%s", name, was, rd(cbcr), ok ? "" : " (still CLK_OFF)");
	return ok;
}

/* an RCG to XO / 1 (source 0, divider bypass) and latch it */
static bool rcg_xo(uint64_t rcg, const char *name)
{
	uint32_t cmd = rd(rcg), cfg = rd(rcg + 4);
	wr(rcg + 4, cfg & ~(0x371fu | (1u << 20)));
	wr(rcg, rd(rcg) | 2u);                                  /* ROOT_EN while switching: latches with the branches off */
	wr(rcg, rd(rcg) | 1u);
	bool ok = wait_clear(rcg, 1u, 20000);
	wr(rcg, rd(rcg) & ~2u);
	say("  %s: RCG cmd %08x cfg %08x -> cmd %08x cfg %08x%s", name, cmd, cfg, rd(rcg), rd(rcg + 4),
	    ok ? "" : " (update did not latch)");
	return ok;
}

/* ---- read-only state ---- */
static void probe(void)
{
	say("== probe (read only)");
	say("  GCC vote 0x5200c %08x (wrap0 needs bits 6 7 8 9 14: %s)", rd(GCC_VOTE),
	    (rd(GCC_VOTE) & QUP0_VOTE_BITS) == QUP0_VOTE_BITS ? "all set" : "not all set");
	say("  GCC qup0 m_ahb %08x s_ahb %08x s4 %08x s4 rcg %08x/%08x", rd(QUP0_M_AHB), rd(QUP0_S_AHB), rd(QUP0_S4),
	    rd(QUP0_S4_RCG), rd(QUP0_S4_RCG + 4));
	say("  GCC usb3 prim: phy aux %08x (rcg %08x/%08x) com aux %08x pipe %08x clkref %08x master %08x", rd(USB3_PHY_AUX),
	    rd(USB3_PHY_AUXRCG), rd(USB3_PHY_AUXRCG + 4), rd(USB3_PHY_COMAUX), rd(USB3_PHY_PIPE), rd(USB3_CLKREF),
	    rd(USB30_MASTER));
	say("  GCC BCRs: usb3 phy prim %08x usb3 dp phy prim %08x usb30 prim %08x", rd(GCC + 0x50000), rd(GCC + 0x50008),
	    rd(GCC + 0xf000));
	say("  GCC disp ahb %08x hf axi %08x", rd(GCC + 0xb00c), rd(GCC + 0xb038));
	say("  DISPCC mdss gdsc %08x; dp aux rcg %08x/%08x cbcr %08x; link %08x link intf %08x pixel %08x", rd(MDSS_GDSC),
	    rd(DP_AUX_RCG), rd(DP_AUX_RCG + 4), rd(DP_AUX_CBCR), rd(DISPCC + 0x2040), rd(DISPCC + 0x2044), rd(DISPCC + 0x204c));
	for (unsigned g = 51; g <= 52; g++)
		say("  gpio%u cfg %08x io %08x", g, rd(GPIO_CFG(g)), rd(GPIO_IO(g)));
	say("  gpio100 (fsa4480 enable, active low) cfg %08x io %08x", rd(GPIO_CFG(100)), rd(GPIO_IO(100)));
}

/* ---- supplies ---- */
static void supplies(void)
{
	say("== PHY supplies (RPMh votes, as Linux's DP driver: vdda-1p2 pm8150l L3, vdda-0p9 pm8150 L5)");
	const uint32_t off[3] = { 0, 8, 4 };
	const uint32_t v12[3] = { 1200, 7, 1 }, v09[3] = { 880, 7, 1 };
	step("RPMh: ldoc3 1200 mV on");
	int e = pm_rpmh("ldoc3", 3, off, v12);
	say("  ldoc3: %s", e ? strerror(e) : "ok");
	step("RPMh: ldoa5 880 mV on");
	e = pm_rpmh("ldoa5", 3, off, v09);
	say("  ldoa5: %s", e ? strerror(e) : "ok");
	usleep(2000);
}

/* ---- FSA4480 over QUP SE4 I2C ---- */
static unsigned se_clk_sel;
static bool se_dead;

static bool se_abort(void)
{
	wr(SE4 + SE_CTRL, 2);
	for (unsigned i = 0; i < 500 && !(rd(SE4 + SE_IRQ) & (1u << 5)); i++)
		usleep(10);
	for (unsigned i = 0; i < 64 && (rd(SE4 + SE_RX_COUNT) & 0x1ffffffu); i++)
		(void)rd(SE4 + SE_RX);
	wr(SE4 + SE_IRQ_CLR, 0xffffffffu);
	return wait_clear(SE4 + SE_STATUS, 1u, 5000);
}

static int i2c_msg(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, bool stretch)
{
	if (se_dead || nt > 3 || nr > 64 || (nt && nr) || (!nt && !nr))
		return EIO;
	unsigned sent = 0, got = 0;
	if (!wait_clear(SE4 + SE_STATUS, 1u, 5000))
		return EBUSY;
	wr(SE4 + SE_IRQ_CLR, 0xffffffffu);
	wr(SE4 + SE_TX_WM, nt ? 1u : 0u);
	wr(SE4 + (nr ? SE_RX_LEN : SE_TX_LEN), nr ? nr : nt);
	wr(SE4 + SE_CMD, ((nr ? 2u : 1u) << 27) | (FSA_ADDR << 9) | (stretch ? 4u : 0u));
	for (unsigned i = 0; i < 20000; i++) {
		uint32_t irq = rd(SE4 + SE_IRQ);
		if (irq & SE_ERRORS) {
			int err = (irq & SE_NACK) ? ENXIO : EIO;
			for (unsigned j = 0; j < 500 && !(irq & SE_DONE); j++) {
				usleep(10);
				irq = rd(SE4 + SE_IRQ);
			}
			wr(SE4 + SE_IRQ_CLR, irq);
			if (!(irq & SE_DONE))
				se_abort();
			return err;
		}
		if (nt && !sent && (irq & SE_TX_WM_IRQ)) {
			uint32_t word = 0;
			for (unsigned j = 0; j < nt; j++)
				word |= (uint32_t)tx[j] << (8u * j);
			wr(SE4 + SE_TX, word);
			sent = nt;
			wr(SE4 + SE_TX_WM, 0);
		}
		uint32_t count = rd(SE4 + SE_RX_COUNT) & 0x1ffffffu;
		while (count-- && count < 32) {
			uint32_t word = rd(SE4 + SE_RX);
			for (unsigned j = 0; j < 4 && got < nr; j++)
				rx[got++] = (uint8_t)(word >> (8u * j));
		}
		if (irq & SE_DONE) {
			wr(SE4 + SE_IRQ_CLR, irq);
			return (got == nr && sent == nt) ? 0 : EIO;
		}
		wr(SE4 + SE_IRQ_CLR, irq & (SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ));
		usleep(5);
	}
	se_abort();
	return ETIMEDOUT;
}

static int fsa_read(uint8_t reg, uint8_t *v)
{
	int e = i2c_msg(&reg, 1, NULL, 0, true);
	return e ? e : i2c_msg(NULL, 0, v, 1, false);
}

static int fsa_write(uint8_t reg, uint8_t v)
{
	const uint8_t b[2] = { reg, v };
	return i2c_msg(b, 2, NULL, 0, false);
}

static bool fsa4480(int cc2)
{
	say("== FSA4480 (USB-C SBU1/SBU2 <-> DP AUX mux)");
	step("gpio100 low (FSA4480 enabled; DT fsa_usbc_ana_en output-low)");
	uint32_t c = rd(GPIO_CFG(100));
	wr(GPIO_IO(100), 0);                                    /* output value 0 */
	wr(GPIO_CFG(100), (c & ~0x3ffu) | (1u << 9));           /* function gpio, no pull, 2 mA, output enable */
	say("  gpio100 cfg %08x -> %08x io %08x", c, rd(GPIO_CFG(100)), rd(GPIO_IO(100)));
	step("gpio51/52 -> qup4 (SE4 I2C SDA/SCL)");
	for (unsigned g = 51; g <= 52; g++) {
		c = rd(GPIO_CFG(g));
		wr(GPIO_CFG(g), (c & ~0x3ffu) | (1u << 2));         /* function 1 = qup4, no pull, 2 mA, input */
		say("  gpio%u cfg %08x -> %08x", g, c, rd(GPIO_CFG(g)));
	}
	step("GCC: QUP wrap0 core / AHB / SE4 clocks");
	wr(GCC_VOTE, rd(GCC_VOTE) | QUP0_VOTE_BITS);
	say("  vote %08x", rd(GCC_VOTE));
	uint32_t dfs = rd(QUP0_S4_RCG + 0x14);
	se_clk_sel = 0;
	if (dfs & 1u) {
		int level = -1;
		for (unsigned l = 0; l < 8; l++) {
			uint32_t lc = rd(QUP0_S4_RCG + 0x1c + 4 * l);
			if (level < 0 && (lc & 0x371fu) == 1u)
				level = (int)l;
		}
		say("  SE4 RCG in DFS mode, XO level %d", level);
		if (level < 0)
			return false;
		se_clk_sel = (unsigned)level;
	} else if (!rcg_xo(QUP0_S4_RCG, "SE4")) {
		return false;
	}
	const uint64_t br[3] = { QUP0_M_AHB, QUP0_S_AHB, QUP0_S4 };
	for (unsigned i = 0; i < 3; i++) {
		if (!wait_clear(br[i], 1u << 31, 20000) && !(i < 2 && (rd(br[i]) & 2u))) {
			say("  GCC branch %#llx still off (%08x): stopping", (unsigned long long)br[i], rd(br[i]));
			return false;
		}
	}
	step("SE4: firmware check and I2C setup (100 kHz)");
	uint32_t fw = rd(SE4 + SE_FW), tx = rd(SE4 + SE_HW_TX), rx = rd(SE4 + SE_HW_RX);
	say("  SE4 fw %08x (protocol %u) status %08x hw tx %08x rx %08x", fw, (fw >> 8) & 0xff, rd(SE4 + SE_STATUS), tx, rx);
	if (((fw >> 8) & 0xff) != 3) {
		say("  SE4 has no I2C firmware loaded: stopping");
		return false;
	}
	if (rd(SE4 + SE_STATUS) & 0x1001u)
		se_abort();
	wr(SE4 + 0xe18, 0);
	wr(SE4 + 0xe1c, 0);
	wr(SE4 + 0x644, 0);
	wr(SE4 + SE_IRQ_CLR, 0xffffffffu);
	wr(SE4 + 0x648, 0xffffffffu);
	wr(SE4 + SE_DMA, 0);
	wr(SE4 + 0x28, rd(SE4 + 0x28) | 0x7fu);
	wr(SE4 + 0xe30, rd(SE4 + 0xe30) | 0x0fu);
	wr(SE4 + 0x24, 0x7f);
	wr(SE4 + 0x20, 1);
	wr(SE4 + SE_CLK_SEL, se_clk_sel);
	wr(SE4 + SE_MCLK, (7u << 4) | 1u);
	wr(SE4 + SE_SCL, (10u << 20) | (11u << 10) | 26u);
	wr(SE4 + 0x254, 0);
	wr(SE4 + 0x260, SE_PACK0);
	wr(SE4 + 0x264, SE_PACK1);
	wr(SE4 + 0x284, SE_PACK0);
	wr(SE4 + 0x288, SE_PACK1);
	wr(SE4 + SE_TX_WM, 0);
	wr(SE4 + 0x810, 0);
	wr(SE4 + 0x814, ((rx >> 16) & 0x3fu) - 1u);
	wr(SE4 + SE_IRQ_EN, SE_EVENTS);
	step("FSA4480: read its registers");
	uint8_t id = 0, s4 = 0, s5 = 0;
	int e1 = fsa_read(0x00, &id), e2 = fsa_read(0x04, &s4), e3 = fsa_read(0x05, &s5);
	say("  FSA4480 device id %02x (%s) switch settings %02x (%s) switch control %02x (%s)", id, e1 ? strerror(e1) : "ok",
	    s4, e2 ? strerror(e2) : "ok", s5, e3 ? strerror(e3) : "ok");
	if (e1) {
		say("  no answer from the FSA4480 at 0x42: stopping");
		return false;
	}
	/* fsa4480-i2c.c fsa4480_usbc_update_settings: 0x04 = 0x80, 0x05 = control, 50 us, 0x04 = enable */
	uint8_t ctl = cc2 ? 0x78 : 0x18;
	step(cc2 ? "FSA4480: DP AUX on SBU, plug flipped (CC2): control 0x78, enable 0xf8" :
	    "FSA4480: DP AUX on SBU, plug normal (CC1): control 0x18, enable 0xf8");
	int e = fsa_write(0x04, 0x80);
	e = e ? e : fsa_write(0x05, ctl);
	usleep(60);
	e = e ? e : fsa_write(0x04, 0xf8);
	(void)fsa_read(0x04, &s4);
	(void)fsa_read(0x05, &s5);
	say("  FSA4480 now: switch settings %02x switch control %02x (%s)", s4, s5, e ? strerror(e) : "written");
	return e == 0;
}

/* ---- PHY ---- */
static bool phy(int cc2)
{
	say("== USB3/DP combo PHY: clocks, common block in DP mode, DP PHY AUX");
	step("GCC: usb3 prim clkref, phy aux (XO), com aux, pipe");
	branch_on(USB3_CLKREF, "usb3 prim clkref");
	rcg_xo(USB3_PHY_AUXRCG, "usb3 phy aux");
	branch_on(USB3_PHY_AUX, "usb3 phy aux");
	branch_on(USB3_PHY_COMAUX, "usb3 phy com aux");
	uint32_t p = rd(USB3_PHY_PIPE);
	wr(USB3_PHY_PIPE, p | 1u);
	say("  usb3 phy pipe: CBCR %08x -> %08x (no halt check: its clock comes from the PHY)", p, rd(USB3_PHY_PIPE));
	step("first read of the combo PHY's common block (0x88e8000)");
	say("  DP_COM mode %02x sw reset %02x power down %02x swi %02x typec %02x typec pwrdn %02x reset ovrd %02x",
	    rd(DP_COM + 0x00), rd(DP_COM + 0x04), rd(DP_COM + 0x08), rd(DP_COM + 0x0c), rd(DP_COM + 0x10), rd(DP_COM + 0x14),
	    rd(DP_COM + 0x1c));
	step("first read of the DP PHY (0x88eaa00)");
	say("  DP PHY revision %02x %02x %02x %02x, PD_CTL %02x, AUX_CFG0-2 %02x %02x %02x, status %02x", rd(DP_PHY + 0x0),
	    rd(DP_PHY + 0x4), rd(DP_PHY + 0x8), rd(DP_PHY + 0xc), rd(DP_PHY + 0x18), rd(DP_PHY + 0x20), rd(DP_PHY + 0x24),
	    rd(DP_PHY + 0x28), rd(DP_PHY + 0xdc));
	step("combo PHY common init (qmp_combo_com_init): DP mode, port select by orientation");
	wr(DP_COM + 0x1c, rd(DP_COM + 0x1c) | 0x0fu);           /* SW resets of both PHYs, software control */
	wr(DP_COM + 0x08, rd(DP_COM + 0x08) | 1u);              /* POWER_DOWN_CTRL: SW_PWRDN = powered */
	wr(DP_COM + 0x10, 0x02u | (cc2 ? 0x01u : 0));           /* TYPEC_CTRL: SW_PORTSELECT_MUX | VAL if flipped */
	wr(DP_COM + 0x00, 0x03u);                               /* PHY_MODE_CTRL: USB3_MODE | DP_MODE */
	wr(DP_COM + 0x1c, rd(DP_COM + 0x1c) & ~0x0fu);          /* out of reset */
	wr(DP_COM + 0x0c, rd(DP_COM + 0x0c) & ~0x03u);
	wr(DP_COM + 0x04, rd(DP_COM + 0x04) & ~0x01u);
	say("  DP_COM now: mode %02x sw reset %02x power down %02x swi %02x typec %02x reset ovrd %02x", rd(DP_COM + 0x00),
	    rd(DP_COM + 0x04), rd(DP_COM + 0x08), rd(DP_COM + 0x0c), rd(DP_COM + 0x10), rd(DP_COM + 0x1c));
	step("DP PHY AUX init (qmp_v4_dp_aux_init, the phone's DT aux-cfg values)");
	wr(DP_PHY + 0x18, 0x3f);                                /* PD_CTL: PWRDN PSR AUX LANE01 LANE23 PLL (on) */
	wr(DP_SERDES + 0x44, 0x17);                             /* BIAS_EN_CLKBUFLR_EN: bias for PHY/PLL */
	static const uint8_t cfg[10] = { 0x00, 0x13, 0x24, 0x00, 0x0a, 0x26, 0x0a, 0x03, 0xb7, 0x03 };
	for (unsigned i = 0; i < 10; i++)
		wr(DP_PHY + 0x20 + 4 * i, cfg[i]);
	wr(DP_PHY + 0x54, 0x1f);                                /* AUX_INTERRUPT_MASK: all PHY AUX errors */
	say("  DP PHY now: PD_CTL %02x bias %02x AUX_CFG %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x status %02x",
	    rd(DP_PHY + 0x18), rd(DP_SERDES + 0x44), rd(DP_PHY + 0x20), rd(DP_PHY + 0x24), rd(DP_PHY + 0x28),
	    rd(DP_PHY + 0x2c), rd(DP_PHY + 0x30), rd(DP_PHY + 0x34), rd(DP_PHY + 0x38), rd(DP_PHY + 0x3c), rd(DP_PHY + 0x40),
	    rd(DP_PHY + 0x44), rd(DP_PHY + 0xdc));
	return true;
}

/* ---- DP controller AUX ---- */
static bool g_aux_up;

static bool aux_init(void)
{
	say("== DP controller AUX channel");
	step("DISPCC: DP AUX clock (XO 19.2 MHz)");
	say("  MDSS GDSC %08x (bit 31 = powered)", rd(MDSS_GDSC));
	if (!(rd(MDSS_GDSC) & (1u << 31))) {
		say("  the MDSS power domain is off: stopping before any DP controller access");
		return false;
	}
	rcg_xo(DP_AUX_RCG, "dp aux");
	if (!branch_on(DP_AUX_CBCR, "dp aux")) {
		say("  DP AUX clock did not start: stopping before any DP controller access");
		return false;
	}
	step("first read of the DP controller (0xae90000)");
	say("  DP HW version %08x, INTR_STATUS %08x, AUX_CTRL %08x, AUX_STATUS %08x", rd(DP_HW_VERSION), rd(DP_INTR_STATUS),
	    rd(DP_AUX_CTRL), rd(DP_AUX_STATUS));
	step("AUX reset and enable (dp_catalog_aux_reset / _enable)");
	uint32_t c = rd(DP_AUX_CTRL);
	wr(DP_AUX_CTRL, c | 2u);                                /* RESET */
	usleep(1000);
	wr(DP_AUX_CTRL, c & ~2u);
	wr(DP_TIMEOUT_CNT, 0xffff);
	wr(DP_AUX_LIMITS, 0xffff);
	wr(DP_AUX_CTRL, (c & ~2u) | 1u);                        /* ENABLE */
	say("  AUX_CTRL %08x TIMEOUT %08x LIMITS %08x", rd(DP_AUX_CTRL), rd(DP_TIMEOUT_CNT), rd(DP_AUX_LIMITS));
	g_aux_up = true;
	return true;
}

/* one AUX transaction; cmd: 0x9 native read, 0x8 native write, I2C: 0x4 write+MOT, 0x5 read+MOT, 0x1 read */
static int aux_xfer(unsigned cmd, unsigned addr, uint8_t *buf, unsigned len, bool i2c, bool read)
{
	uint8_t h[4 + 16];
	unsigned n = 0;
	h[n++] = (uint8_t)((cmd << 4) | ((addr >> 16) & 0xf));
	h[n++] = (uint8_t)(addr >> 8);
	h[n++] = (uint8_t)addr;
	if (len)
		h[n++] = (uint8_t)(len - 1);
	if (!read)
		for (unsigned i = 0; i < len && n < sizeof(h); i++)
			h[n++] = buf[i];
	/* clear: PHY AUX interrupts, the controller's AUX status bits, the transaction */
	wr(DP_PHY + 0x58, 0x1f);
	wr(DP_PHY + 0x58, 0x9f);
	wr(DP_PHY + 0x58, 0);
	wr(DP_INTR_STATUS, (INTR_AUX_DONE | INTR_AUX_ERRORS) << 1);
	wr(DP_AUX_TRANS, 0);
	for (unsigned i = 0; i < n; i++)
		wr(DP_AUX_DATA, ((uint32_t)h[i] << 8) | (i == 0 ? (1u << 31) : 0));
	wr(DP_AUX_TRANS, (i2c ? (1u << 8) : 0) | (1u << 9));    /* GO */
	uint32_t st = 0;
	unsigned t;
	for (t = 0; t < 2000; t++) {                            /* up to ~20 ms */
		st = rd(DP_INTR_STATUS);
		if (st & (INTR_AUX_DONE | INTR_AUX_ERRORS))
			break;
		usleep(10);
	}
	uint32_t aux_status = rd(DP_AUX_STATUS), phy_status = rd(DP_PHY + 0xd8);
	wr(DP_INTR_STATUS, (INTR_AUX_DONE | INTR_AUX_ERRORS) << 1);
	if (!(st & INTR_AUX_DONE) || (st & INTR_AUX_ERRORS)) {
		say("  AUX %s %#x len %u: %s (INTR_STATUS %08x AUX_STATUS %08x PHY AUX status %02x TRANS %08x)",
		    i2c ? "I2C" : "native", addr, len, t >= 2000 ? "no completion" : "error", st, aux_status, phy_status,
		    rd(DP_AUX_TRANS));
		/* dp_aux.c: NACK/DEFER come from INTR_STATUS (NACK_DEFER bit 12, I2C_DEFER bit 21), not from a reply byte */
		return (st & ((1u << 12) | (1u << 21))) ? EAGAIN : EIO;
	}
	if (read) {
		wr(DP_AUX_DATA, (1u << 31) | 1u);                   /* index 0, read */
		uint32_t first = rd(DP_AUX_DATA);                   /* the reply command byte */
		unsigned reply = (first >> 8) & 0xff;
		for (unsigned i = 0; i < len; i++)
			buf[i] = (uint8_t)(rd(DP_AUX_DATA) >> 8);
		if (i2c && ((reply >> 4) & 3)) {                    /* native: the first byte is stale (2026-12-09 run), ignore it */
			say("  AUX reply %02x (%s) for %#x", reply, ((reply >> 4) & 3) == 1 ? "NACK" : "DEFER", addr);
			return (((reply >> 4) & 3) == 2) ? EAGAIN : EIO;
		}
	}
	return 0;
}

static uint8_t g_dpcd[16], g_ext[16], g_edid[512];
static unsigned g_edid_blocks;                          /* 128 bytes each, up to 4 */
static bool g_dpcd_ok, g_ext_ok, g_edid_ok;

static int dpcd_r(unsigned addr, uint8_t *b, unsigned n)
{
	int e = EIO;
	for (unsigned t = 0; t < 5; t++) {
		e = aux_xfer(0x9, addr, b, n, false, true);
		if (e != EAGAIN)
			break;
		usleep(1000);
	}
	return e;
}

static int dpcd_w(unsigned addr, const uint8_t *b, unsigned n)
{
	uint8_t c[16];
	memcpy(c, b, n);
	int e = EIO;
	for (unsigned t = 0; t < 5; t++) {
		e = aux_xfer(0x8, addr, c, n, false, false);
		if (e != EAGAIN)
			break;
		usleep(1000);
	}
	return e;
}

static int dpcd_w1(unsigned addr, uint8_t v)
{
	return dpcd_w(addr, &v, 1);
}

static void hex16(const char *what, const uint8_t *d, unsigned n)
{
	char s[16 * 3 + 1] = "";
	for (unsigned i = 0; i < n && i < 16; i++)
		snprintf(s + 3 * i, 4, "%02x ", d[i]);
	say("  %s: %s", what, s);
}

static void edid_decode(const uint8_t *e)
{
	static const uint8_t hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	if (memcmp(e, hdr, 8)) {
		say("  EDID header wrong: not an EDID");
		return;
	}
	unsigned m = (unsigned)e[8] << 8 | e[9];
	char name[14] = "";
	for (unsigned d = 54; d <= 108; d += 18) {
		if (e[d] == 0 && e[d + 1] == 0 && e[d + 3] == 0xfc) {
			memcpy(name, e + d + 5, 13);
			for (unsigned i = 0; i < 13; i++)
				if (name[i] == '\n')
					name[i] = 0;
		}
	}
	const uint8_t *t = e + 54;
	unsigned pclk = (unsigned)(t[0] | t[1] << 8) * 10;
	unsigned ha = t[2] | (t[4] & 0xf0) << 4, va = t[5] | (t[7] & 0xf0) << 4;
	unsigned hb = t[3] | (t[4] & 0x0f) << 8, vb = t[6] | (t[7] & 0x0f) << 8;
	unsigned sum = 0;
	for (unsigned i = 0; i < 128; i++)
		sum += e[i];
	say("  EDID: maker %c%c%c product %04x, name \"%s\", EDID %u.%u, checksum %s", '@' + ((m >> 10) & 31), '@' + ((m >> 5) & 31),
	    '@' + (m & 31), e[10] | e[11] << 8, name, e[18], e[19], (sum & 0xff) ? "BAD" : "ok");
	if (pclk && ha && va)
		say("  preferred mode: %ux%u, pixel clock %u kHz, ~%u Hz", ha, va, pclk,
		    (unsigned)((uint64_t)pclk * 1000 / ((ha + hb) * (va + vb))));
	say("  extension blocks: %u", e[126]);
}

static void dpcd_edid(void)
{
	say("== DPCD and EDID over AUX");
	step("AUX native read: DPCD 0x000, 16 bytes");
	uint8_t d[16];
	memset(d, 0, sizeof(d));
	int e = aux_xfer(0x9, 0x000, d, 16, false, true);
	if (!e) {
		say("  DPCD: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", d[0], d[1], d[2],
		    d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
		say("  sink: DPCD rev %u.%u, max link rate %s, %u lanes%s", d[0] >> 4, d[0] & 0xf,
		    d[1] == 0x06 ? "1.62 Gb/s" : d[1] == 0x0a ? "2.7 Gb/s" : d[1] == 0x14 ? "5.4 Gb/s" : d[1] == 0x1e ? "8.1 Gb/s" : "?",
		    d[2] & 0x1f, (d[2] & 0x80) ? ", enhanced framing" : "");
		memcpy(g_dpcd, d, 16);
		g_dpcd_ok = true;
		say("  TPS3 %s, TPS4 %s, downspread %s, TRAINING_AUX_RD_INTERVAL %02x", (d[2] & 0x40) ? "yes" : "no",
		    (d[3] & 0x80) ? "yes" : "no", (d[3] & 1) ? "yes" : "no", d[14]);
		uint8_t x[16];
		if (d[14] & 0x80) {
			step("AUX native read: extended receiver caps DPCD 0x2200, 16 bytes");
			memset(x, 0, sizeof(x));
			if (!dpcd_r(0x2200, x, 16)) {
				hex16("DPCD 0x2200", x, 16);
				memcpy(g_ext, x, 16);
				g_ext_ok = true;
				say("  extended caps: DPCD rev %u.%u, max link rate %02x, %u lanes", x[0] >> 4, x[0] & 0xf, x[1], x[2] & 0x1f);
			}
		}
		step("AUX native read: DSC caps 0x060, downstream port caps 0x080, branch id 0x500, sink count 0x200");
		static const unsigned more[4] = { 0x060, 0x080, 0x500, 0x200 };
		for (unsigned i = 0; i < 4; i++) {
			memset(x, 0, sizeof(x));
			char w[24];
			snprintf(w, sizeof(w), "DPCD %#05x", more[i]);
			if (!dpcd_r(more[i], x, 16))
				hex16(w, x, 16);
			if (more[i] == 0x500)
				say("  branch OUI %02x%02x%02x, device id \"%.6s\", hw rev %02x, fw %02x.%02x", x[0], x[1], x[2],
				    (const char *)x + 3, x[9], x[10], x[11]);
		}
	} else {
		say("  DPCD read failed (%s)", strerror(e));
	}
	step("AUX I2C: EDID (0x50), offset 0, 128 bytes in 16-byte reads");
	uint8_t off = 0, edid[128];
	memset(edid, 0, sizeof(edid));
	e = aux_xfer(0x4, 0x50, &off, 1, true, false);
	for (unsigned i = 0; !e && i < 128; i += 16) {
		int tries = 0;
		do {
			e = aux_xfer(0x5, 0x50, edid + i, 16, true, true);
		} while (e == EAGAIN && ++tries < 5 && (usleep(1000), 1));
	}
	(void)aux_xfer(0x1, 0x50, NULL, 0, true, true);        /* I2C stop */
	if (e) {
		say("  EDID read failed (%s)", strerror(e));
		return;
	}
	for (unsigned i = 0; i < 128; i += 16)
		say("  edid %02x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", i, edid[i],
		    edid[i + 1], edid[i + 2], edid[i + 3], edid[i + 4], edid[i + 5], edid[i + 6], edid[i + 7], edid[i + 8],
		    edid[i + 9], edid[i + 10], edid[i + 11], edid[i + 12], edid[i + 13], edid[i + 14], edid[i + 15]);
	edid_decode(edid);
	memcpy(g_edid, edid, 128);
	g_edid_ok = true;
	g_edid_blocks = 1;
	if (!edid[126])
		return;
	step("AUX I2C: EDID extension block 1 (offset 128)");
	off = 128;
	e = aux_xfer(0x4, 0x50, &off, 1, true, false);
	for (unsigned i = 0; !e && i < 128; i += 16) {
		int tries = 0;
		do {
			e = aux_xfer(0x5, 0x50, g_edid + 128 + i, 16, true, true);
		} while (e == EAGAIN && ++tries < 5 && (usleep(1000), 1));
	}
	(void)aux_xfer(0x1, 0x50, NULL, 0, true, true);
	if (e) {
		say("  EDID extension read failed (%s)", strerror(e));
		return;
	}
	g_edid_blocks = 2;
	/* 2026-12-28: gaming monitors keep their fast modes in a DisplayID block behind the CTA one. Blocks 2 and 3 are segment 1 (E-DDC: the
	 * segment number to 0x30, then offset and reads at 0x50 without a stop between) */
	for (unsigned bl = 2; bl < 4 && bl <= edid[126]; bl++) {
		uint8_t seg = 1, sum = 0;
		off = bl == 2 ? 0 : 128;
		step("AUX I2C: EDID extension block 2 or 3 (segment 1)");
		int e3 = aux_xfer(0x4, 0x30, &seg, 1, true, false);
		if (!e3)
			e3 = aux_xfer(0x4, 0x50, &off, 1, true, false);
		for (unsigned i = 0; !e3 && i < 128; i += 16) {
			int tries = 0;
			do {
				e3 = aux_xfer(0x5, 0x50, g_edid + 128 * bl + i, 16, true, true);
			} while (e3 == EAGAIN && ++tries < 5 && (usleep(1000), 1));
		}
		(void)aux_xfer(0x1, 0x50, NULL, 0, true, true);
		for (unsigned i = 0; i < 128; i++)
			sum = (uint8_t)(sum + g_edid[128 * bl + i]);
		if (e3 || sum) {
			say("  block %u: %s", bl, e3 ? strerror(e3) : "wrong checksum");
			break;
		}
		g_edid_blocks = bl + 1;
		say("  block %u: tag %02x", bl, g_edid[128 * bl]);
	}
	const uint8_t *x = g_edid + 128;
	for (unsigned i = 0; i < 128; i += 16)
		say("  edid %02x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", 128 + i, x[i],
		    x[i + 1], x[i + 2], x[i + 3], x[i + 4], x[i + 5], x[i + 6], x[i + 7], x[i + 8], x[i + 9], x[i + 10], x[i + 11],
		    x[i + 12], x[i + 13], x[i + 14], x[i + 15]);
	if (x[0] == 0x02) {
		say("  CEA-861 extension rev %u, DTDs from byte %u, flags %02x", x[1], x[2], x[3]);
		for (unsigned p = 4; p < x[2] && p < 127;) {
			unsigned tag = x[p] >> 5, len = x[p] & 31;
			if (tag == 2) {
				char v[128] = "";
				for (unsigned j = 1; j <= len && j < 40; j++)
					snprintf(v + strlen(v), sizeof(v) - strlen(v), "%u%s ", x[p + j] & 0x7f, (x[p + j] & 0x80) ? "*" : "");
				say("  CEA video modes (VIC, * native): %s", v);
			} else if (tag == 3 && len >= 3) {
				say("  vendor block OUI %02x%02x%02x len %u%s", x[p + 3], x[p + 2], x[p + 1], len,
				    (x[p + 1] == 0x03 && x[p + 2] == 0x0c && x[p + 3] == 0x00) ? " (HDMI 1.x)" :
				    (x[p + 1] == 0xd8 && x[p + 2] == 0x5d && x[p + 3] == 0xc4) ? " (HDMI Forum)" : "");
			}
			p += len + 1;
		}
	}
}

/* ==== the monitor's modes (2026-12-11, Relish) ====
 * Every mode the EDID offers (detailed timings in the base block and the CEA extension, standard and established
 * timings, CEA short video descriptors), each with what it needs from the link and what this port can do today:
 *   now       the one path that is wired: 1920x1080 at ~60 Hz, pixel clock <= 150 MHz (pick_mode)
 *   link ok   fits the DP link (lanes from the PD pin assignment: C = 4, D = 2; rate from DPCD), not wired yet
 *   wide      wider than 2560 and larger than the kernel's DP buffer (18 MB): not possible yet
 *   too fast  more than the link carries at 24 bits per pixel
 * Written to /var/local/dp/modes.txt (and the EDID to /var/local/dp/edid.bin) on every run that reads the EDID; the
 * dock daemon and, later, the kernel's mode list read them. */
struct emode { unsigned w, h, hz, pclk; const char *src; };

static unsigned dp_lanes_now(void)
{
	size_t len = 0;
	char *buf = NULL;
	unsigned lanes = 2;                                     /* pin assignment D, the common dock case */
	if (sysctlbyname("kern.sweet_pd", NULL, &len, NULL, 0) == 0 && len && (buf = calloc(1, len + 4096)) != NULL &&
	    (len += 4095, sysctlbyname("kern.sweet_pd", buf, &len, NULL, 0) == 0)) {
		const char *pa = strstr(buf, "pin assignment ");
		if (pa && (pa[15] == 'C' || pa[15] == 'E'))
			lanes = 4;
	}
	free(buf);
	unsigned sink = g_dpcd_ok ? (g_dpcd[2] & 0x1f) : 4;
	return sink && sink < lanes ? sink : lanes;
}

static void modes_add(struct emode *m, unsigned *n, unsigned w, unsigned h, unsigned hz, unsigned pclk, const char *src)
{
	if (!w || !h || !hz || *n >= 64)
		return;
	for (unsigned i = 0; i < *n; i++)
		if (m[i].w == w && m[i].h == h && (m[i].hz + 1 >= hz && m[i].hz <= hz + 1)) {
			if (!m[i].pclk && pclk)
				m[i].pclk = pclk;
			return;
		}
	m[(*n)++] = (struct emode){ w, h, hz, pclk, src };
}

static void modes_dtd(struct emode *m, unsigned *n, const uint8_t *t, const char *src)
{
	unsigned pclk = (unsigned)(t[0] | t[1] << 8) * 10;
	if (!pclk)
		return;                                          /* a display descriptor, not a timing */
	unsigned ha = t[2] | (t[4] & 0xf0) << 4, hb = t[3] | (t[4] & 0x0f) << 8;
	unsigned va = t[5] | (t[7] & 0xf0) << 4, vb = t[6] | (t[7] & 0x0f) << 8;
	if (!(ha + hb) || !(va + vb))
		return;
	unsigned hz = (unsigned)(((uint64_t)pclk * 1000 + (ha + hb) * (va + vb) / 2) / ((ha + hb) * (va + vb)));
	modes_add(m, n, ha, va, hz, pclk, src);
}

/* CEA-861 VICs worth knowing on a desk monitor or TV: w, h, Hz, pixel clock kHz */
static const unsigned cea_vic[][5] = {
	{ 1, 640, 480, 60, 25175 }, { 4, 1280, 720, 60, 74250 }, { 16, 1920, 1080, 60, 148500 },
	{ 19, 1280, 720, 50, 74250 }, { 31, 1920, 1080, 50, 148500 }, { 32, 1920, 1080, 24, 74250 },
	{ 33, 1920, 1080, 25, 74250 }, { 34, 1920, 1080, 30, 74250 }, { 47, 1280, 720, 120, 148500 },
	{ 63, 1920, 1080, 120, 297000 }, { 64, 1920, 1080, 100, 297000 }, { 93, 3840, 2160, 24, 297000 },
	{ 94, 3840, 2160, 25, 297000 }, { 95, 3840, 2160, 30, 297000 }, { 96, 3840, 2160, 50, 594000 },
	{ 97, 3840, 2160, 60, 594000 }, { 118, 1920, 1080, 120, 297000 },
};

static void modes_write(void)
{
	if (!g_edid_ok)
		return;
	struct emode m[64];
	unsigned n = 0;
	const uint8_t *e = g_edid;
	for (unsigned d = 54; d <= 108; d += 18)
		modes_dtd(m, &n, e + d, d == 54 ? "preferred" : "detailed");
	for (unsigned i = 38; i < 54; i += 2) {                   /* standard timings */
		if (e[i] == 0x01 && e[i + 1] == 0x01)
			continue;
		unsigned w = (e[i] + 31) * 8, a = e[i + 1] >> 6, hz = (e[i + 1] & 0x3f) + 60;
		unsigned h = a == 0 ? w * 10 / 16 : a == 1 ? w * 3 / 4 : a == 2 ? w * 4 / 5 : w * 9 / 16;
		modes_add(m, &n, w, h, hz, 0, "standard");
	}
	static const unsigned est[][4] = { { 35, 0x20, 640, 480 }, { 35, 0x01, 800, 600 }, { 36, 0x08, 1024, 768 },
		{ 36, 0x01, 1280, 1024 } };                                 /* established timings @ 60 / 75 Hz */
	for (unsigned i = 0; i < sizeof(est) / sizeof(est[0]); i++)
		if (e[est[i][0]] & est[i][1])
			modes_add(m, &n, est[i][2], est[i][3], est[i][3] == 1024 ? 75 : 60, 0, "established");
	const uint8_t *x = g_edid + 128;
	if (e[126] && x[0] == 0x02) {
		for (unsigned p = 4; p < x[2] && p < 127;) {
			unsigned tag = x[p] >> 5, len = x[p] & 31;
			if (tag == 2)
				for (unsigned j = 1; j <= len; j++) {
					unsigned b = x[p + j];               /* 129-192: VIC 1-64 marked native; else the VIC itself */
					unsigned vic = (b >= 129 && b <= 192) ? (b & 0x7f) : b;
					for (unsigned k = 0; k < sizeof(cea_vic) / sizeof(cea_vic[0]); k++)
						if (cea_vic[k][0] == vic)
							modes_add(m, &n, cea_vic[k][1], cea_vic[k][2], cea_vic[k][3], cea_vic[k][4], "CEA");
				}
			p += len + 1;
		}
		for (unsigned d = x[2]; d >= 4 && d + 18 <= 127; d += 18)
			modes_dtd(m, &n, x + d, "CEA detailed");
	}
	unsigned lanes = dp_lanes_now(), rc = g_dpcd_ok ? g_dpcd[1] : 0x14;
	unsigned rate = rc >= 0x1e ? 810000 : rc >= 0x14 ? 540000 : rc >= 0x0a ? 270000 : 162000;   /* kHz per lane */
	uint64_t cap_kbps = (uint64_t)rate * 8 * lanes;           /* 8b/10b: 8 data bits per symbol clock and lane */
	if (mkdir("/var/local/dp", 0755) && errno != EEXIST)
		return;
	FILE *f = fopen("/var/local/dp/modes.txt.new", "w");
	if (!f)
		return;
	fprintf(f, "# monitor modes from its EDID (dpaux %s); link: %u lanes at %u.%02u Gb/s, %llu Mb/s for pixels\n",
	    __DATE__, lanes, rate / 100000, rate / 1000 % 100, (unsigned long long)(cap_kbps / 1000));
	fprintf(f, "# status   width height hz pixel-kHz needs-Mb/s source\n");
	for (unsigned i = 0; i < n; i++) {
		unsigned pclk = m[i].pclk ? m[i].pclk : (unsigned)((uint64_t)m[i].w * m[i].h * m[i].hz * 115 / 100 / 1000);
		uint64_t need = (uint64_t)pclk * 24;
		const char *st = (m[i].w == 1920 && m[i].h == 1080 && m[i].hz >= 59 && m[i].hz <= 61 && pclk <= 150000) ? "now" :
		    need > cap_kbps ? "too-fast" : m[i].w > 2560 && ((uint64_t)m[i].w * m[i].h * 4 > 17956864u || m[i].w > 4096) ? "wide" : "link-ok";
		fprintf(f, "%-9s %5u %5u %3u %7u %6llu %s%s\n", st, m[i].w, m[i].h, m[i].hz, pclk,
		    (unsigned long long)(need / 1000), m[i].src, m[i].pclk ? "" : " (pixel clock estimated)");
	}
	fclose(f);
	rename("/var/local/dp/modes.txt.new", "/var/local/dp/modes.txt");
	int fd = open("/var/local/dp/edid.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, g_edid, 128 * g_edid_blocks);
		close(fd);
	}
	say("  %u modes written to /var/local/dp/modes.txt (%u lanes, %u kHz link)", n, lanes, rate);
}

/* ==== step 4: main link (link training + the DP controller's own test pattern), 2026-12-09 ====
 * Sources: phy-qcom-qmp-combo.c (qmp_v4_dp_serdes_tbl, rate tables, qmp_v4_dp_tx_tbl, qmp_combo_dp_power_on,
 * qmp_v456_configure_dp_phy, qmp_v4_configure_dp_phy, qmp_v4_configure_dp_tx, qmp_combo_configure_dp_swing,
 * qmp_combo_configure_dp_mode, qmp_v3_configure_dp_clocks, qmp_dp_v3_* swing/pre-emphasis tables),
 * phy-qcom-qmp-qserdes-com-v4.h / -txrx-v4.h / -dp-phy(-v4).h, dispcc-sm8250.c (also SM8150: link rcg 0x2178
 * clk_byte2, pixel rcg 0x21ac clk_dp_ops mnd 16, parents 1 = PHY link clk, 2 = PHY vco-div clk), clk-rcg2.c,
 * drm/msm/dp dp_ctrl.c (config_ctrl_link, mainlink enable, link_train_1/2, config_msa, setup_tr_unit, tu calc
 * simple path), dp_panel.c (timing_cfg, tpg_enable), dp_reg.h. */
#define DP_LINK         0x0ae90400ull
#define DP_P0           0x0ae90a00ull
#define DP_INTR_STATUS2 (DP_AHB + 0x24)
#define DP_TX0          0x088ea200ull
#define DP_TX1          0x088ea600ull
#define LINK_RCG        (DISPCC + 0x2178)
#define LINK_CBCR       (DISPCC + 0x2040)
#define LINK_INTF_CBCR  (DISPCC + 0x2044)
#define PIXEL_RCG       (DISPCC + 0x21ac)
#define PIXEL_CBCR      (DISPCC + 0x204c)
/* link registers (DP_LINK + ) */
#define L_MAINLINK      0x00
#define L_STATE         0x04
#define L_CONFIG        0x08
#define L_MVID          0x10
#define L_NVID          0x18
#define L_TOTAL         0x1c
#define L_START         0x20
#define L_SYNC          0x24
#define L_ACTIVE        0x28
#define L_MISC          0x2c
#define L_VB            0x30
#define L_VB2           0x34
#define L_LANEMAP       0x38
#define L_READY         0x40
#define L_TU            0x4c
/* QSERDES v4 COM (DP_SERDES + ) */
#define COM_RESETSM     0x09c
#define COM_CMN_STATUS  0x140
#define COM_C_READY     0x178
/* QSERDES v4 TX */
#define TX_EMP_POST1    0x00c
#define TX_DRV_LVL      0x014
#define TX_BIAS_EN      0x054
#define TX_HIGHZ_DRVR   0x058
#define TX_POL_INV      0x05c
/* DP PHY (DP_PHY + ) */
#define PHY_CFG         0x10
#define PHY_CFG_1       0x14
#define PHY_PD_CTL      0x18
#define PHY_MODE        0x1c
#define PHY_VCO_DIV     0x70
#define PHY_LANE01      0x78
#define PHY_LANE23      0x9c
#define PHY_STATUS      0xdc

/* options (dpaux link key=value ...) */
static const char *o_rate = "auto";
static unsigned o_lanes, o_tpg = 0x100, o_tps;		/* lanes 0: as many as the pins the kernel agreed on and the dock's receiver have (dp_lanes_now) */
static bool o_notpg, o_border, o_nodatahctl, o_intf1, o_wbtest, o_intf3;
static int o_tu = -1, o_vb = -1, o_delay = -1;

static const unsigned rate_khz[4] = { 162000, 270000, 540000, 810000 };
static const uint8_t rate_bw[4] = { 0x06, 0x0a, 0x14, 0x1e };
static const char *const rate_name[4] = { "RBR 1.62", "HBR 2.7", "HBR2 5.4", "HBR3 8.1" };

static bool poll_set(uint64_t pa, uint32_t mask, unsigned us)
{
	for (unsigned i = 0; i <= us; i += 50) {
		if ((rd(pa) & mask) == mask)
			return true;
		usleep(50);
	}
	return false;
}

static void phy_dump(const char *when)
{
	say("  [%s] PHY: CFG %02x CFG_1 %02x PD_CTL %02x MODE %02x VCO_DIV %02x LANE_CTL %02x/%02x STATUS %02x | COM C_READY %02x"
	    " CMN_STATUS %02x RESETSM %02x HSCLK %02x | TX0 bias %02x drvr %02x drv %02x emp %02x | TX1 bias %02x drvr %02x"
	    " drv %02x emp %02x | DP_COM mode %02x typec %02x", when, rd(DP_PHY + PHY_CFG), rd(DP_PHY + PHY_CFG_1),
	    rd(DP_PHY + PHY_PD_CTL), rd(DP_PHY + PHY_MODE), rd(DP_PHY + PHY_VCO_DIV), rd(DP_PHY + PHY_LANE01),
	    rd(DP_PHY + PHY_LANE23), rd(DP_PHY + PHY_STATUS), rd(DP_SERDES + COM_C_READY), rd(DP_SERDES + COM_CMN_STATUS),
	    rd(DP_SERDES + COM_RESETSM), rd(DP_SERDES + 0x158), rd(DP_TX0 + TX_BIAS_EN), rd(DP_TX0 + TX_HIGHZ_DRVR),
	    rd(DP_TX0 + TX_DRV_LVL), rd(DP_TX0 + TX_EMP_POST1), rd(DP_TX1 + TX_BIAS_EN), rd(DP_TX1 + TX_HIGHZ_DRVR),
	    rd(DP_TX1 + TX_DRV_LVL), rd(DP_TX1 + TX_EMP_POST1), rd(DP_COM + 0x00), rd(DP_COM + 0x10));
}

static void clk_dump(const char *when)
{
	say("  [%s] DISPCC link rcg %08x/%08x cbcr %08x intf %08x div %08x | pixel rcg %08x/%08x m %04x n %04x d %04x cbcr %08x",
	    when, rd(LINK_RCG), rd(LINK_RCG + 4), rd(LINK_CBCR), rd(LINK_INTF_CBCR), rd(DISPCC + 0x2190), rd(PIXEL_RCG),
	    rd(PIXEL_RCG + 4), rd(PIXEL_RCG + 8) & 0xffff, rd(PIXEL_RCG + 12) & 0xffff, rd(PIXEL_RCG + 16) & 0xffff,
	    rd(PIXEL_CBCR));
}

static bool g_link_clk;                                 /* link/P0 registers are only touched with the link + pixel clocks on */

static void link_dump(const char *when)
{
	if (!g_link_clk) {
		say("  [%s] DP link registers not read (link/pixel clocks not confirmed on); INTR %08x INTR2 %08x", when,
		    rd(DP_INTR_STATUS), rd(DP_INTR_STATUS2));
		return;
	}
	say("  [%s] DP link: MAINLINK %08x STATE %08x CONFIG %08x READY %08x MVID %08x NVID %08x TU %08x VB %08x VB2 %08x"
	    " MISC %08x | INTR %08x INTR2 %08x", when, rd(DP_LINK + L_MAINLINK), rd(DP_LINK + L_STATE), rd(DP_LINK + L_CONFIG),
	    rd(DP_LINK + L_READY), rd(DP_LINK + L_MVID), rd(DP_LINK + L_NVID), rd(DP_LINK + L_TU), rd(DP_LINK + L_VB),
	    rd(DP_LINK + L_VB2), rd(DP_LINK + L_MISC), rd(DP_INTR_STATUS), rd(DP_INTR_STATUS2));
}

/* link_off (2026-12-09: every second run failed training until a reboot): the next run's PHY init resets the PLL that
 * the link and pixel RCGs run from, so their switch to XO could not latch ("update did not latch") and the clocks were
 * left dead. Take the link down the way msm_dp_ctrl_off does, and park both RCGs on XO while the PHY still runs:
 * stream + test pattern off, mainlink off, sink to D3, link/pixel branches off, RCGs to XO, DP PHY powered down.
 * Called by undock (a real unplug does the same) and at the start of every run if a link is still up. */
/* dp_catalog_ctrl_reset. dp_ctrl.c before link training: "As part of previous calls, DP controller state might have
 * transitioned to PUSH_IDLE. In order to start transmitting a link training pattern, we have to first do a DP software
 * reset." That was the second-run training failure (sink saw no TPS1 at all). */
static void dp_sw_reset(const char *why)
{
	uint32_t r = rd(DP_AHB + 0x10);
	wr(DP_AHB + 0x10, r | 1u);
	usleep(1000);
	wr(DP_AHB + 0x10, r & ~1u);
	say("  DP controller SW reset (%s)", why);
}

static void link_off(const char *why)
{
	bool up = (rd(LINK_CBCR) & 1u) || (rd(PIXEL_CBCR) & 1u) || ((rd(LINK_RCG + 4) >> 8) & 7u) || ((rd(PIXEL_RCG + 4) >> 8) & 7u);
	say("== DP link off (%s): link/pixel clocks %s", why, up ? "on, taking the link down" : "already off");
	if (!up)
		return;
	step("DP link down: stream and test pattern off, mainlink off, sink D3, link/pixel clocks off and parked on XO, PHY off");
	if ((rd(LINK_CBCR) & 1u) && (rd(PIXEL_CBCR) & 1u)) {
		wr(DP_LINK + L_STATE, 0);
		wr(DP_P0 + 0x10, 0);
		wr(DP_P0 + 0x00, 0);
		wr(DP_P0 + 0x60, 0);
		wr(DP_LINK + L_MAINLINK, rd(DP_LINK + L_MAINLINK) & ~1u);
	}
	if (g_aux_up) {
		int e = dpcd_w1(0x600, 2);
		say("  sink power D3: %s", e ? strerror(e) : "ok");
	}
	wr(PIXEL_CBCR, rd(PIXEL_CBCR) & ~1u);
	wr(LINK_INTF_CBCR, rd(LINK_INTF_CBCR) & ~1u);
	wr(LINK_CBCR, rd(LINK_CBCR) & ~1u);
	usleep(1000);
	say("  branches: pixel %08x link intf %08x link %08x (bit 31 = off)", rd(PIXEL_CBCR), rd(LINK_INTF_CBCR), rd(LINK_CBCR));
	bool a = rcg_xo(LINK_RCG, "link to XO");
	bool b = rcg_xo(PIXEL_RCG, "pixel to XO");
	wr(DP_PHY + PHY_PD_CTL, 0x02);                          /* qmp_combo_dp_power_off: PSR_PWRDN only */
	/* dp_catalog_ctrl_reset + dp_catalog_ctrl_phy_reset (phone kernel dp_catalog.c): DP_SW_RESET (AHB 0x10) bit 0 and
	 * DP_PHY_CTRL (AHB 0x14) = 5 (SW_RESET | SW_RESET_PLL), so the next run starts from the controller's reset state */
	dp_sw_reset("link off");
	wr(DP_AHB + 0x14, 0x5);
	usleep(1000);
	wr(DP_AHB + 0x14, 0x0);
	g_aux_up = false;
	g_link_clk = false;
	say("  DP PHY PD_CTL %02x; RCGs %s", rd(DP_PHY + PHY_PD_CTL), a && b ? "parked on XO (next run starts clean)" :
	    "did NOT latch (next run may fail training)");
}

/* --- PHY: PLL + TX for one link rate (qmp_combo_dp_power_on) --- */
static const uint16_t dp_serdes_tbl[][2] = {
	{ 0x184, 0x05 }, { 0x094, 0x3b }, { 0x04c, 0x02 }, { 0x048, 0x0c }, { 0x050, 0x06 }, { 0x154, 0x30 },
	{ 0x058, 0x0f }, { 0x084, 0x36 }, { 0x07c, 0x16 }, { 0x074, 0x06 }, { 0x17c, 0x02 }, { 0x0ec, 0x3f },
	{ 0x0f0, 0x00 }, { 0x10c, 0x00 }, { 0x0cc, 0x00 }, { 0x00c, 0x0a }, { 0x168, 0x0a }, { 0x108, 0x00 },
	{ 0x044, 0x17 }, { 0x174, 0x1f },
};
/* HSCLK_SEL, DEC_START_MODE0, DIV_FRAC_START2, DIV_FRAC_START3, LOCK_CMP1, LOCK_CMP2, LOCK_CMP_EN */
static const uint16_t dp_rate_regs[7] = { 0x158, 0x0bc, 0x0d0, 0x0d4, 0x0ac, 0x0b0, 0x0a4 };
static const uint8_t dp_rate_vals[4][7] = {
	{ 0x05, 0x69, 0x80, 0x07, 0x6f, 0x08, 0x04 },
	{ 0x03, 0x69, 0x80, 0x07, 0x0f, 0x0e, 0x08 },
	{ 0x01, 0x8c, 0x00, 0x0a, 0x1f, 0x1c, 0x08 },
	{ 0x00, 0x69, 0x80, 0x07, 0x2f, 0x2a, 0x08 },
};
static const uint16_t dp_tx_tbl[][2] = {
	{ 0x0e8, 0x40 }, { 0x020, 0x30 }, { 0x02c, 0x3b }, { 0x008, 0x0f }, { 0x01c, 0x03 }, { 0x0b8, 0x0f },
	{ 0x060, 0x00 }, { 0x0bc, 0x00 }, { 0x03c, 0x11 }, { 0x040, 0x11 }, { 0x024, 0x04 }, { 0x05c, 0x0a },
	{ 0x014, 0x2a }, { 0x00c, 0x20 },
};
static const uint8_t swing_lo[4][4] = { { 0x08, 0x0f, 0x16, 0x1f }, { 0x11, 0x1e, 0x1f, 0xff }, { 0x19, 0x1f, 0xff, 0xff },
	{ 0x1f, 0xff, 0xff, 0xff } };
static const uint8_t pre_lo[4][4] = { { 0x00, 0x0c, 0x14, 0x19 }, { 0x00, 0x0b, 0x12, 0xff }, { 0x00, 0x0b, 0xff, 0xff },
	{ 0x04, 0xff, 0xff, 0xff } };
static const uint8_t swing_hi[4][4] = { { 0x02, 0x12, 0x16, 0x1a }, { 0x09, 0x19, 0x1f, 0xff }, { 0x10, 0x1f, 0xff, 0xff },
	{ 0x1f, 0xff, 0xff, 0xff } };
static const uint8_t pre_hi[4][4] = { { 0x00, 0x0c, 0x15, 0x1a }, { 0x02, 0x0e, 0x16, 0xff }, { 0x02, 0x11, 0xff, 0xff },
	{ 0x04, 0xff, 0xff, 0xff } };

static bool phy_swing(int ri, unsigned vs, unsigned pe)
{
	uint8_t s = (ri >= 2 ? swing_hi : swing_lo)[vs][pe], p = (ri >= 2 ? pre_hi : pre_lo)[vs][pe];
	if (s == 0xff || p == 0xff)
		return false;
	wr(DP_TX0 + TX_DRV_LVL, s | 0x20u);
	wr(DP_TX1 + TX_DRV_LVL, s | 0x20u);
	wr(DP_TX0 + TX_EMP_POST1, p | 0x20u);
	wr(DP_TX1 + TX_EMP_POST1, p | 0x20u);
	return true;
}

static bool phy_link(int ri, unsigned lanes, int reverse)
{
	char w[96];
	snprintf(w, sizeof(w), "PHY: DP PLL + TX for %s Gb/s x%u lanes (%s)", rate_name[ri], lanes, reverse ? "reverse/CC2" : "normal/CC1");
	step(w);
	phy_dump("before");
	/* all four pairs for DisplayPort: the PHY's USB 3 half lets go of its two (phy-qcom-qmp-combo.c, DP only); with one or two lanes nothing changes */
	const uint32_t com = rd(DP_COM + 0x00) & 3u, com_want = lanes == 4 ? 2u : 3u;
	if (com != com_want) {
		wr(DP_COM + 0x00, com_want);
		say("  PHY mode %u -> %u (%s)", com, rd(DP_COM + 0x00) & 3u, lanes == 4 ? "DP on all four pairs" : "USB 3 and DP");
	}
	/* qmp_combo_dp_serdes_init */
	for (unsigned i = 0; i < sizeof(dp_serdes_tbl) / sizeof(dp_serdes_tbl[0]); i++)
		wr(DP_SERDES + dp_serdes_tbl[i][0], dp_serdes_tbl[i][1]);
	for (unsigned i = 0; i < 7; i++)
		wr(DP_SERDES + dp_rate_regs[i], dp_rate_vals[ri][i]);
	/* dp_tx_tbl on both TX blocks */
	for (unsigned i = 0; i < sizeof(dp_tx_tbl) / sizeof(dp_tx_tbl[0]); i++) {
		wr(DP_TX0 + dp_tx_tbl[i][0], dp_tx_tbl[i][1]);
		wr(DP_TX1 + dp_tx_tbl[i][0], dp_tx_tbl[i][1]);
	}
	/* qmp_v4_configure_dp_tx */
	wr(DP_TX0 + TX_DRV_LVL, 0x27);
	wr(DP_TX1 + TX_DRV_LVL, 0x27);
	wr(DP_TX0 + TX_EMP_POST1, 0x20);
	wr(DP_TX1 + TX_EMP_POST1, 0x20);
	phy_swing(ri, 0, 0);
	/* qmp_v456_configure_dp_phy */
	wr(DP_PHY + PHY_CFG_1, 0x0f);
	uint32_t pd = 0x01 | 0x04 | 0x20 | 0x40;                /* PWRDN AUX_PWRDN PLL_PWRDN DP_CLAMP_EN (all = "on") */
	if (lanes == 4 || reverse)
		pd |= 0x08;                                         /* LANE_0_1 */
	if (lanes == 4 || !reverse)
		pd |= 0x10;                                         /* LANE_2_3 */
	wr(DP_PHY + PHY_PD_CTL, pd);
	wr(DP_PHY + PHY_MODE, reverse ? 0x4c : 0x5c);
	/* AUX_CFG1/2: upstream writes 13/a4 here; AUX already works with the phone DT's 13/24, so they are left alone */
	wr(DP_PHY + PHY_LANE01, 0x05);
	wr(DP_PHY + PHY_LANE23, 0x05);
	static const uint8_t vco_div[4] = { 0x1, 0x1, 0x2, 0x0 };  /* qmp_v3_configure_dp_clocks */
	wr(DP_PHY + PHY_VCO_DIV, vco_div[ri]);
	wr(DP_PHY + PHY_CFG, 0x01);
	wr(DP_PHY + PHY_CFG, 0x05);
	wr(DP_PHY + PHY_CFG, 0x01);
	wr(DP_PHY + PHY_CFG, 0x09);
	wr(DP_SERDES + COM_RESETSM, 0x20);
	bool ok = poll_set(DP_SERDES + COM_C_READY, 1, 10000);
	say("  PLL C_READY %s (%02x)", ok ? "set" : "TIMEOUT", rd(DP_SERDES + COM_C_READY));
	bool ok2 = poll_set(DP_SERDES + COM_CMN_STATUS, 1, 10000) && poll_set(DP_SERDES + COM_CMN_STATUS, 2, 10000);
	say("  CMN_STATUS bits 0,1 %s (%02x)", ok2 ? "set" : "TIMEOUT", rd(DP_SERDES + COM_CMN_STATUS));
	wr(DP_PHY + PHY_CFG, 0x19);
	bool ok3 = poll_set(DP_PHY + PHY_STATUS, 1, 10000) && poll_set(DP_PHY + PHY_STATUS, 2, 10000);
	say("  DP_PHY_STATUS bits 0,1 %s (%02x)", ok3 ? "set" : "TIMEOUT", rd(DP_PHY + PHY_STATUS));
	/* qmp_v4_configure_dp_phy: lane bias/driver by lane count and orientation */
	uint8_t bias0, bias1, drvr0, drvr1;
	if (lanes == 1) {
		bias0 = reverse ? 0x3e : 0x15; bias1 = reverse ? 0x15 : 0x3e;
		drvr0 = reverse ? 0x13 : 0x10; drvr1 = reverse ? 0x10 : 0x13;
	} else if (lanes == 2) {
		bias0 = reverse ? 0x3f : 0x15; bias1 = reverse ? 0x15 : 0x3f;
		drvr0 = drvr1 = 0x10;
	} else {
		bias0 = bias1 = 0x3f;
		drvr0 = drvr1 = 0x10;
	}
	wr(DP_TX0 + TX_HIGHZ_DRVR, drvr0);
	wr(DP_TX0 + TX_BIAS_EN, bias0);
	wr(DP_TX1 + TX_HIGHZ_DRVR, drvr1);
	wr(DP_TX1 + TX_BIAS_EN, bias1);
	wr(DP_PHY + PHY_CFG, 0x18);
	usleep(2000);
	wr(DP_PHY + PHY_CFG, 0x19);
	bool ok4 = poll_set(DP_PHY + PHY_STATUS, 2, 10000);
	say("  lanes on (bias %02x/%02x drvr %02x/%02x), DP_PHY_STATUS bit 1 %s (%02x)", bias0, bias1, drvr0, drvr1,
	    ok4 ? "set" : "TIMEOUT", rd(DP_PHY + PHY_STATUS));
	wr(DP_TX0 + TX_POL_INV, 0x0a);
	wr(DP_TX1 + TX_POL_INV, 0x0a);
	wr(DP_TX0 + TX_DRV_LVL, 0x27);
	wr(DP_TX1 + TX_DRV_LVL, 0x27);
	wr(DP_TX0 + TX_EMP_POST1, 0x20);
	wr(DP_TX1 + TX_EMP_POST1, 0x20);
	phy_dump("after");
	return ok && ok2 && ok3 && ok4;
}

/* --- DISPCC link + pixel clocks from the PHY --- */
static void rational(unsigned long gn, unsigned long gd, unsigned long maxn, unsigned long maxd, unsigned long *bn,
    unsigned long *bd)
{
	/* lib/math/rational.c rational_best_approximation */
	unsigned long n = gn, d = gd, n0 = 0, d1 = 0, n1 = 1, d0 = 1;
	for (;;) {
		if (d == 0)
			break;
		unsigned long dp = d, a = n / d;
		d = n % d;
		n = dp;
		unsigned long n2 = n0 + a * n1, d2 = d0 + a * d1;
		if (n2 > maxn || d2 > maxd) {
			unsigned long t = ~0ul;
			if (d1)
				t = (maxd - d0) / d1;
			if (n1 && (maxn - n0) / n1 < t)
				t = (maxn - n0) / n1;
			if (!d1 || 2u * t > a || (2u * t == a && d0 * dp > d1 * d)) {
				n1 = n0 + t * n1;
				d1 = d0 + t * d1;
			}
			break;
		}
		n0 = n1;
		n1 = n2;
		d0 = d1;
		d1 = d2;
	}
	*bn = n1;
	*bd = d1;
}

static bool rcg_update(uint64_t rcg, const char *name)
{
	wr(rcg, rd(rcg) | 2u);                                      /* ROOT_EN: force the root on for the switch */
	wr(rcg, rd(rcg) | 1u);                                      /* UPDATE */
	bool ok = wait_clear(rcg, 1u, 20000);
	wr(rcg, rd(rcg) & ~2u);
	say("  %s RCG: cmd %08x cfg %08x%s", name, rd(rcg), rd(rcg + 4), ok ? "" : " (UPDATE did not latch: is the PHY clock running?)");
	return ok;
}

static bool link_clocks(int ri, unsigned pclk_khz, uint32_t *mvid, uint32_t *nvid)
{
	step("DISPCC: DP link clock (PHY link clk / 1) and link intf clock");
	clk_dump("before");
	uint32_t c = rd(LINK_RCG + 4);
	wr(LINK_RCG + 4, (c & ~(0x371fu | (1u << 20))) | (1u << 8) | 1u);   /* src 1 = DP_PHY_PLL_LINK_CLK, div 1 */
	bool ok = rcg_update(LINK_RCG, "link");
	ok = branch_on(LINK_CBCR, "dp link") && ok;
	ok = branch_on(LINK_INTF_CBCR, "dp link intf") && ok;
	/* pixel: parent = PHY vco-div clock = link rate * 10 / {2,2,4,6}; MND = rational(parent / pixel) (clk_dp_ops) */
	static const unsigned pdiv[4] = { 2, 2, 4, 6 };
	unsigned long parent = (unsigned long)rate_khz[ri] * 10 / pdiv[ri], den = 0, num = 0;
	rational(parent, pclk_khz, 0xffff, 0xffff, &den, &num);
	char w[128];
	snprintf(w, sizeof(w), "DISPCC: DP pixel clock %u kHz from %lu kHz: M/N %lu/%lu", pclk_khz, parent, num, den);
	step(w);
	if (!num || !den || num > den) {
		say("  no usable M/N: stopping");
		return false;
	}
	uint32_t m = num, n = 0, d = 0;
	if (num != den) {
		n = ~(uint32_t)(den - num) & 0xffffu;
		uint32_t dv = (uint32_t)den, lo = (uint32_t)num, hi = (uint32_t)(den - num) * 2;
		dv = dv < lo ? lo : dv > hi ? hi : dv;
		d = ~dv & 0xffffu;
	} else {
		m = 0;
	}
	wr(PIXEL_RCG + 8, (rd(PIXEL_RCG + 8) & ~0xffffu) | m);
	wr(PIXEL_RCG + 12, (rd(PIXEL_RCG + 12) & ~0xffffu) | n);
	wr(PIXEL_RCG + 16, (rd(PIXEL_RCG + 16) & ~0xffffu) | d);
	c = rd(PIXEL_RCG + 4);
	wr(PIXEL_RCG + 4, (c & ~(0x371fu | (1u << 20))) | (2u << 8) | 1u | (num != den ? (2u << 12) : 0));
	ok = rcg_update(PIXEL_RCG, "pixel") && ok;
	ok = branch_on(PIXEL_CBCR, "dp pixel") && ok;
	clk_dump("after");
	g_link_clk = ok;
	/* msm_dp_ctrl_config_msa */
	uint32_t pm = (uint32_t)num, pn = ~(uint32_t)(den - num) & 0xffffu;
	uint32_t mv = (pm & 0xffffu) * 5, nv = (~pn & 0xffffu) + (pm & 0xffffu);
	if (nv < 32768) {
		uint32_t k = 32768 / nv;
		mv *= k;
		nv *= k;
	}
	if (ri == 2)
		nv *= 2;
	if (ri == 3)
		nv *= 3;
	*mvid = mv;
	*nvid = nv;
	say("  MSA: MVID %u NVID %u (ratio %.6f, expected pixel/link-symbol %.6f)", mv, nv, (double)mv / nv,
	    (double)pclk_khz / ((double)rate_khz[ri]));
	return ok;
}

/* --- link training (dp_ctrl.c link_train_1/2 with the DP spec's DPCD layout) --- */
static void lane_status(const uint8_t *st, unsigned lanes, char *out, size_t n)
{
	snprintf(out, n, "202-207 %02x %02x %02x %02x %02x %02x:", st[0], st[1], st[2], st[3], st[4], st[5]);
	for (unsigned i = 0; i < lanes; i++) {
		unsigned s = (st[i / 2] >> (4 * (i & 1))) & 0xf, a = (st[4 + i / 2] >> (4 * (i & 1))) & 0xf;
		snprintf(out + strlen(out), n - strlen(out), " L%u %s%s%s req vs%u pe%u;", i, (s & 1) ? "CR" : "--",
		    (s & 2) ? "EQ" : "--", (s & 4) ? "SYM" : "---", a & 3, (a >> 2) & 3);
	}
	snprintf(out + strlen(out), n - strlen(out), " align %s", (st[2] & 1) ? "yes" : "no");
}

static bool set_levels(int ri, unsigned lanes, unsigned vs, unsigned pe)
{
	if (!phy_swing(ri, vs, pe))
		say("  (PHY has no setting for vs%u pe%u)", vs, pe);
	uint8_t b[4];
	for (unsigned i = 0; i < lanes; i++)
		b[i] = (uint8_t)(vs | (pe << 3) | (vs == 3 ? 0x04 : 0) | (pe == 3 ? 0x20 : 0));
	int e = dpcd_w(0x103, b, lanes);
	if (e)
		say("  DPCD 0x103 (lane set) write failed: %s", strerror(e));
	return !e;
}

static bool pattern(unsigned tps, uint8_t dpcd_val)
{
	/* REG_DP_STATE_CTRL = BIT(tps - 1); REG_DP_MAINLINK_READY bit (tps - 1) + 3 says the pattern is going out */
	wr(DP_LINK + L_STATE, 1u << (tps - 1));
	bool rdy = poll_set(DP_LINK + L_READY, 1u << (tps - 1 + 3), 10000);
	int e = dpcd_w1(0x102, dpcd_val);
	say("  TPS%u: STATE_CTRL %08x, MAINLINK_READY %08x (%s), DPCD 0x102 = %02x (%s)", tps, rd(DP_LINK + L_STATE),
	    rd(DP_LINK + L_READY), rdy ? "pattern on" : "pattern NOT on", dpcd_val, e ? strerror(e) : "ok");
	return !e;
}

static bool train(int ri, unsigned lanes)
{
	char line[400];
	uint8_t st[6];
	unsigned eq_us = (g_dpcd[14] & 0x7f) ? 4000u * (g_dpcd[14] & 0x7f) : 400u;
	unsigned cr_us = (g_dpcd[0] >= 0x14 || !(g_dpcd[14] & 0x7f)) ? 400u : eq_us;   /* DPCD 1.4+: CR read at 100 us; 400 */
	snprintf(line, sizeof(line), "training: clock recovery (TPS1), %s Gb/s x%u, CR wait %u us, EQ wait %u us", rate_name[ri],
	    lanes, cr_us, eq_us);
	step(line);
	uint8_t cfg[2] = { rate_bw[ri], (uint8_t)(lanes | ((g_dpcd[2] & 0x80) ? 0x80 : 0)) };
	int e = dpcd_w(0x100, cfg, 2);
	uint8_t ds[2] = { (uint8_t)((g_dpcd[3] & 1) ? 0x10 : 0), 0x01 };
	e = e ? e : dpcd_w(0x107, ds, 2);
	say("  DPCD 0x100/0x101 = %02x %02x, 0x107/0x108 = %02x %02x: %s", cfg[0], cfg[1], ds[0], ds[1], e ? strerror(e) : "ok");
	if (e)
		return false;
	unsigned vs = 0, pe = 0, same = 0;
	pattern(1, 0x21);                                       /* TPS1, scrambling off */
	set_levels(ri, lanes, vs, pe);
	bool cr = false;
	for (unsigned it = 0; it < 12; it++) {
		usleep(cr_us);
		memset(st, 0, sizeof(st));
		e = dpcd_r(0x202, st, 6);
		lane_status(st, lanes, line, sizeof(line));
		say("  CR %u: vs%u pe%u -> %s%s", it, vs, pe, line, e ? " (read failed)" : "");
		cr = !e;
		for (unsigned i = 0; i < lanes; i++)
			cr = cr && ((st[i / 2] >> (4 * (i & 1))) & 1);
		if (cr)
			break;
		unsigned nvs = 0, npe = 0;
		for (unsigned i = 0; i < lanes; i++) {
			unsigned a = (st[4 + i / 2] >> (4 * (i & 1))) & 0xf;
			nvs = (a & 3) > nvs ? (a & 3) : nvs;
			npe = ((a >> 2) & 3) > npe ? ((a >> 2) & 3) : npe;
		}
		if (nvs + npe > 3)
			npe = 3 - nvs;
		if (nvs == vs) {
			if (++same >= 5) {
				say("  same voltage swing 5 times: clock recovery failed");
				break;
			}
		} else {
			same = 0;
		}
		if (vs == 3 && nvs == 3) {
			say("  at maximum swing: clock recovery failed");
			break;
		}
		vs = nvs;
		pe = npe;
		set_levels(ri, lanes, vs, pe);
	}
	if (!cr) {
		wr(DP_LINK + L_STATE, 0);
		dpcd_w1(0x102, 0);
		return false;
	}
	unsigned tps = o_tps ? o_tps : (g_dpcd[3] & 0x80) ? 4 : (g_dpcd[2] & 0x40) ? 3 : 2;
	snprintf(line, sizeof(line), "training: channel equalization (TPS%u)", tps);
	step(line);
	pattern(tps, tps == 4 ? 0x07 : (uint8_t)(tps | 0x20));
	bool eq = false;
	for (unsigned it = 0; it < 6; it++) {
		usleep(eq_us);
		memset(st, 0, sizeof(st));
		e = dpcd_r(0x202, st, 6);
		lane_status(st, lanes, line, sizeof(line));
		say("  EQ %u: vs%u pe%u -> %s%s", it, vs, pe, line, e ? " (read failed)" : "");
		bool crk = !e;
		eq = !e && (st[2] & 1);
		for (unsigned i = 0; i < lanes; i++) {
			unsigned s = (st[i / 2] >> (4 * (i & 1))) & 0xf;
			crk = crk && (s & 1);
			eq = eq && (s & 7) == 7;
		}
		if (eq)
			break;
		if (!crk) {
			say("  clock recovery lost during EQ");
			break;
		}
		unsigned nvs = 0, npe = 0;
		for (unsigned i = 0; i < lanes; i++) {
			unsigned a = (st[4 + i / 2] >> (4 * (i & 1))) & 0xf;
			nvs = (a & 3) > nvs ? (a & 3) : nvs;
			npe = ((a >> 2) & 3) > npe ? ((a >> 2) & 3) : npe;
		}
		if (nvs + npe > 3)
			npe = 3 - nvs;
		vs = nvs;
		pe = npe;
		set_levels(ri, lanes, vs, pe);
	}
	/* msm_dp_ctrl_clear_training_pattern, then STATE_CTRL 0 */
	dpcd_w1(0x102, 0);
	usleep(eq_us);
	wr(DP_LINK + L_STATE, 0);
	say("  training %s at vs%u pe%u", eq ? "DONE" : "FAILED (channel equalization)", vs, pe);
	return eq;
}

/* --- mode, timing, TU, test pattern --- */
struct vmode {
	unsigned pclk, ha, hfp, hsw, hbp, va, vfp, vsw, vbp;
	bool hpos, vpos;
};

/*
 * 2026-12-14: any mode the monitor offers that this path can drive, not only 1920x1080@60. Candidates are the EDID's
 * detailed timings (base block and CTA extension) and the CTA VICs below (full CTA-861 timings); kept when the pixel
 * clock is at most maxpclk= (default 300000 kHz), the link can carry it (24 bpp, the sink's top rate and our lanes),
 * and a frame fits the kernel's DP buffer (18 MB: up to about 2560x1600). Chosen: mode=WxH@Hz if given; on a retime
 * the mode WindowServer asked for (kern.sweet_fb_dp_want); then the one chosen in Displays (kern.sweet_fb_desk, relish119); otherwise the EDID's preferred resolution at the highest
 * refresh it can be driven at (else the largest, then fastest). The list goes to the kernel (kern.sweet_fb_dp_modes,
 * the default marked preferred), which offers it to macOS (System Settings > Displays).
 */
struct dmode {
	struct vmode m;
	unsigned mhz;
	bool pref;
	const char *src;
};
static const struct { unsigned vic, pclk, ha, hfp, hsw, hbp, va, vfp, vsw, vbp; } cea_full[] = {
	{ 16, 148500, 1920, 88, 44, 148, 1080, 4, 5, 36 }, { 31, 148500, 1920, 528, 44, 148, 1080, 4, 5, 36 },
	{ 63, 297000, 1920, 88, 44, 148, 1080, 4, 5, 36 }, { 64, 297000, 1920, 528, 44, 148, 1080, 4, 5, 36 },
	{ 118, 297000, 1920, 88, 44, 148, 1080, 4, 5, 36 },
	{ 4, 74250, 1280, 110, 40, 220, 720, 5, 5, 20 }, { 19, 74250, 1280, 440, 40, 220, 720, 5, 5, 20 },
	{ 47, 148500, 1280, 110, 40, 220, 720, 5, 5, 20 },
};
/*
 * 2026-12-28: faster modes. One pipe and one mixer draw a pixel a clock: up to 300 MHz of pixels at the controller's usual 345 MHz, up to 430 at 460
 * (kern.sweet_mdp_hold, relish105), and above that two halves, DMA0/LM2/PP2 and DMA1/LM3/PP3, joined by MERGE_3D_1 (2560x1440 at 120 Hz: 498 MHz).
 * Wider than 2560 always takes the halves: up to 4096, and as many pixels as the kernel's 18 MB buffer (3840x1080 fits, 3440x1440 and 5120x1440 do not).
 * Older kernel: 300 as before. The mode a monitor starts with stays below 300; the faster ones are chosen in Displays, and one that does not
 * come up goes back to the first.
 */
#define PCLK_EASY	300000u
#define PCLK_ONE	430000u
#define PCLK_MOST	675000u
#define LINK_MOST	997u			/* of 1000: how full the link may be. Above 980 only for a mode that fits no other way (3840x1080 at 120 Hz:
						 * 996.5 of HBR3 x2); the pixel clock is made from the link's, so the two do not drift apart */
#define MIXER_W		2560u			/* wider (3840x1080): two halves as well, whatever the clock */
static unsigned o_maxpclk;				/* 0: by the kernel */
static unsigned g_mode_w, g_mode_h;
static bool g_dual;					/* the chosen mode takes two mixers */
static const char *o_mode;                               /* mode=WxH@Hz */
static bool o_retime;
static unsigned g_mode_mhz = 60000;                      /* refresh of the chosen mode, mHz */
#define DP_BUF_BYTES    17956864u                        /* the kernel's DP buffer (SweetFramebuffer fbdp_layout) */

static unsigned vmode_mhz(const struct vmode *m)
{
	uint64_t t = (uint64_t)(m->ha + m->hfp + m->hsw + m->hbp) * (m->va + m->vfp + m->vsw + m->vbp);
	return t ? (unsigned)(((uint64_t)m->pclk * 1000000 + t / 2) / t) : 0;
}

/* drawn as it always was: one mixer at the usual clock. The others are chosen by hand in Displays, never what a monitor starts with */
static bool easy(const struct vmode *m)
{
	return m->pclk <= PCLK_EASY && m->ha <= MIXER_W;
}

static bool dual(const struct vmode *m)
{
	return m->pclk > PCLK_ONE || m->ha > MIXER_W;
}

/* a timing for a mode the monitor does not list (mode=WxH@Hz by hand only): VESA CVT reduced blanking, version 2 */
static struct vmode cvt_rb2(unsigned w, unsigned h, unsigned hz)
{
	const double line = (1e6 / hz - 460) / h;
	unsigned vb = line > 0 ? (unsigned)(460 / line) + 1 : 0;
	if (vb < 15)
		vb = 15;
	return (struct vmode){ (unsigned)((uint64_t)(w + 80) * (h + vb) * hz / 1000), w, 8, 32, 40, h, vb - 14, 8, 6, true, false };
}

static bool dtd_vmode(const uint8_t *t, struct vmode *m)
{
	unsigned pclk = (unsigned)(t[0] | t[1] << 8) * 10;
	unsigned ha = t[2] | (t[4] & 0xf0) << 4, hb = t[3] | (t[4] & 0x0f) << 8;
	unsigned va = t[5] | (t[7] & 0xf0) << 4, vb = t[6] | (t[7] & 0x0f) << 8;
	unsigned hfp = t[8] | ((t[11] >> 6) & 3) << 8, hsw = t[9] | ((t[11] >> 4) & 3) << 8;
	unsigned vfp = (t[10] >> 4) | ((t[11] >> 2) & 3) << 4, vsw = (t[10] & 0xf) | (t[11] & 3) << 4;
	if (!pclk || !ha || !va || (t[17] & 0x80) || hb <= hfp + hsw || vb <= vfp + vsw)
		return false;
	*m = (struct vmode){ pclk, ha, hfp, hsw, hb - hfp - hsw, va, vfp, vsw, vb - vfp - vsw, true, true };
	if (((t[17] >> 3) & 3) == 3) {
		m->vpos = (t[17] & 4) != 0;
		m->hpos = (t[17] & 2) != 0;
	}
	return true;
}

static uint64_t dp_cap_kbps(void)
{
	unsigned rc = g_dpcd_ok ? g_dpcd[1] : 0x14;
	if (g_ext_ok && g_ext[1] > rc)
		rc = g_ext[1];
	unsigned rate = rc >= 0x1e ? 810000 : rc >= 0x14 ? 540000 : rc >= 0x0a ? 270000 : 162000;
	const unsigned lanes = dp_lanes_now();
	return (uint64_t)rate * 8 * (o_lanes && o_lanes < lanes ? o_lanes : lanes) / 1000 * LINK_MOST;	/* as main_link reckons */
}

/* fast modes that failed are not offered again until the phone restarts, or WindowServer would pick the same one for ever. By hand (mode=) they are tried
 * anyway. relish119: the first line is the boot they failed in; before, one failure was for good */
#define SKIP_FILE "/var/local/dp/skipped-modes"
static const char *boot_id(void)
{
	static char id[64];
	size_t l = sizeof(id) - 1;
	if (!id[0] && sysctlbyname("kern.bootsessionuuid", id, &l, NULL, 0))
		snprintf(id, sizeof(id), "unknown");
	return id;
}

static FILE *skip_open(void)			/* at the first mode; NULL: none in this boot */
{
	char l[64] = { 0 };
	FILE *f = fopen(SKIP_FILE, "r");
	if (f && (fscanf(f, "%63s", l) != 1 || strcmp(l, boot_id()))) {
		fclose(f);
		f = NULL;
	}
	return f;
}

static void skip_add(unsigned w, unsigned h, unsigned mhz)
{
	FILE *f = skip_open();
	const bool more = f != NULL;
	if (f)
		fclose(f);
	f = fopen(SKIP_FILE, more ? "a" : "w");
	if (!f)
		return;
	if (!more)
		fprintf(f, "%s\n", boot_id());
	fprintf(f, "%u %u %u\n", w, h, mhz);
	fclose(f);
}

static bool skipped(unsigned w, unsigned h, unsigned mhz)
{
	unsigned a, b, c;
	bool found = false;
	FILE *f = o_mode ? NULL : skip_open();
	while (f && !found && fscanf(f, "%u %u %u", &a, &b, &c) == 3)
		found = a == w && b == h && (c + 500) / 1000 == (mhz + 500) / 1000;
	if (f)
		fclose(f);
	return found;
}

/*
 * relish119: the EDID's timing with fewer blank lines, so that the link can carry it: lines and rate as the monitor asked for them. CVT-RB2 leaves only 80
 * blank pixels a line, less than HDMI has to have (138), and the usual dock makes HDMI of it. false: under 32 blank lines.
 */
static bool fewer_lines(const struct vmode *m, unsigned hz, uint64_t cap, struct vmode *out)
{
	const unsigned ht = m->ha + m->hfp + m->hsw + m->hbp;
	const unsigned vt = (unsigned)(cap / 24 * 1000 / ((uint64_t)ht * hz));
	*out = *m;
	if (ht < m->ha + 138 || vt < m->va + 32 || vt >= m->va + m->vfp + m->vsw + m->vbp)
		return false;
	out->vfp = 3;
	out->vsw = m->vsw < 8 ? m->vsw : 8;
	out->vbp = vt - m->va - out->vfp - out->vsw;
	out->pclk = (unsigned)((uint64_t)ht * vt * hz / 1000);
	return true;
}

static void dmode_add(struct dmode *d, unsigned *n, unsigned max, const struct vmode *m, bool pref, const char *src,
    uint64_t cap)
{
	unsigned mhz = vmode_mhz(m);
	const char *why = NULL;
	struct vmode tight;
	if ((uint64_t)m->pclk * 24 > cap && m->pclk <= PCLK_MOST && o_maxpclk > PCLK_EASY) {	/* the same picture and rate with the shortest blanking */
		const bool lines = fewer_lines(m, (mhz + 500) / 1000, cap, &tight);
		if (!lines)
			tight = cvt_rb2(m->ha, m->va, (mhz + 500) / 1000);
		if ((uint64_t)tight.pclk * 24 <= cap) {
			say("    %ux%u @%u.%03u Hz (%s, %u kHz): too fast for the link as listed, %u kHz with %s", m->ha, m->va, mhz / 1000,
			    mhz % 1000, src, m->pclk, tight.pclk, lines ? "fewer blank lines" : "CVT-RB2 timing");
			m = &tight;
			mhz = vmode_mhz(m);
		}
	}
	if (m->pclk > o_maxpclk)
		why = "pixel clock above maxpclk";
	else if ((uint64_t)m->pclk * 24 > cap)
		why = "too fast for the link";
	else if (m->ha > MIXER_W && o_maxpclk <= PCLK_EASY)
		why = "wider than a mixer";
	else if (dual(m) && m->ha % 4)
		why = "not to be halved";
	else if ((uint64_t)m->ha * m->va * 4 > DP_BUF_BYTES || m->ha > 4096 || m->va > 4096)
		why = "larger than the DP buffer";
	else if (mhz < 24000 || mhz > 240000)
		why = "refresh out of range";
	else if (m->ha < 320 || m->va < 200 || !m->hsw || !m->vsw || m->hfp + m->hsw + m->hbp > 8192 || m->vfp + m->vsw + m->vbp > 8192)
		why = "a timing that cannot be driven";
	else if (!easy(m) && skipped(m->ha, m->va, mhz))
		why = "did not come up before (" SKIP_FILE ")";
	if (why) {
		say("    %ux%u @%u.%03u Hz (%s, %u kHz): not usable, %s", m->ha, m->va, mhz / 1000, mhz % 1000, src, m->pclk, why);
		return;
	}
	for (unsigned i = 0; i < *n; i++)
		if (d[i].m.ha == m->ha && d[i].m.va == m->va && (d[i].mhz > mhz ? d[i].mhz - mhz : mhz - d[i].mhz) < 500) {
			d[i].pref |= pref;
			return;
		}
	if (*n < max)
		d[(*n)++] = (struct dmode){ *m, mhz, pref, src };
}

/* a DisplayID extension block's detailed timings: type I (tag 0x03, clock in 10 kHz) and type VII (0x22, in 1 kHz), 20 bytes each */
static void displayid_modes(const uint8_t *x, struct dmode *d, unsigned *n, unsigned max, uint64_t cap)
{
	if (x[0] != 0x70)
		return;
	const unsigned end = 5u + x[2] > 126 ? 126 : 5u + x[2];
	for (unsigned p = 5; p + 3 <= end;) {
		const unsigned tag = x[p], len = x[p + 2];
		if (!tag && !len)
			break;
		for (unsigned q = p + 3; (tag == 0x03 || tag == 0x22) && q + 20 <= p + 3 + len && q + 20 <= end; q += 20) {
			const uint8_t *t = x + q;
			#define W16(i) ((unsigned)(t[i] | t[(i) + 1] << 8))
			const unsigned clk = (unsigned)(t[0] | t[1] << 8 | t[2] << 16) + 1;
			struct vmode m = { tag == 0x03 ? clk * 10 : clk, W16(4) + 1, (W16(8) & 0x7fff) + 1, W16(10) + 1, 0, W16(12) + 1,
			    (W16(16) & 0x7fff) + 1, W16(18) + 1, 0, (W16(8) & 0x8000) != 0, (W16(16) & 0x8000) != 0 };
			const unsigned hb = W16(6) + 1, vb = W16(14) + 1;
			#undef W16
			if ((t[3] & 0x10) || hb <= m.hfp + m.hsw || vb <= m.vfp + m.vsw)	/* interlaced, or nonsense */
				continue;
			m.hbp = hb - m.hfp - m.hsw;
			m.vbp = vb - m.vfp - m.vsw;
			dmode_add(d, n, max, &m, false, "DisplayID", cap);
		}
		p += 3 + len;
	}
}

static unsigned dmodes_collect(struct dmode *d, unsigned max)
{
	unsigned n = 0;
	uint64_t cap = dp_cap_kbps();
	if (!g_edid_ok)
		return 0;
	if (!o_maxpclk) {
		int hold;
		size_t hl = sizeof(hold);
		o_maxpclk = sysctlbyname("kern.sweet_mdp_hold", &hold, &hl, NULL, 0) == 0 ? PCLK_MOST : PCLK_EASY;
	}
	say("  usable modes (link %llu Mb/s for pixels, maxpclk %u kHz):", (unsigned long long)(cap / 1000), o_maxpclk);
	struct vmode m;
	for (unsigned dd = 54; dd <= 108; dd += 18)
		if (dtd_vmode(g_edid + dd, &m))
			dmode_add(d, &n, max, &m, dd == 54, dd == 54 ? "EDID preferred" : "EDID detailed", cap);
	for (unsigned b = 1; b < g_edid_blocks; b++) {
	const uint8_t *x = g_edid + 128 * b;
	displayid_modes(x, d, &n, max, cap);
	if (x[0] == 0x02) {
		for (unsigned p = 4; p < x[2] && p < 127;) {
			unsigned tag = x[p] >> 5, len = x[p] & 31;
			if (tag == 2)
				for (unsigned j = 1; j <= len && p + j < 127; j++) {
					unsigned b = x[p + j], vic = (b >= 129 && b <= 192) ? (b & 0x7f) : b;
					for (unsigned k = 0; k < sizeof(cea_full) / sizeof(cea_full[0]); k++)
						if (cea_full[k].vic == vic) {
							m = (struct vmode){ cea_full[k].pclk, cea_full[k].ha, cea_full[k].hfp, cea_full[k].hsw,
							    cea_full[k].hbp, cea_full[k].va, cea_full[k].vfp, cea_full[k].vsw, cea_full[k].vbp,
							    true, true };
							dmode_add(d, &n, max, &m, false, "CTA VIC", cap);
						}
				}
			p += len + 1;
		}
		for (unsigned dd = x[2]; dd >= 4 && dd + 18 <= 127; dd += 18)
			if (dtd_vmode(x + dd, &m))
				dmode_add(d, &n, max, &m, false, "CTA detailed", cap);
	}
	}
	/* relish119: a fast monitor's own resolution at 60 Hz too: its timing, a slower clock (the G9 lists 3840x1080 at 120 Hz only, which fills the dock's
	 * two lanes to the brim). The last one, so that a 60 Hz the monitor lists itself comes first; to be chosen in Displays, never the start */
	if (o_maxpclk > PCLK_EASY && dtd_vmode(g_edid + 54, &m) && vmode_mhz(&m) > 75000) {
		struct vmode slow = m;
		slow.pclk = (unsigned)((uint64_t)m.pclk * 60000 / vmode_mhz(&m));
		dmode_add(d, &n, max, &slow, false, "the preferred timing, slower", cap);
	}
	for (unsigned i = 0; i < n; i++)
		say("    %ux%u @%u.%03u Hz, %u kHz (%s)%s", d[i].m.ha, d[i].m.va, d[i].mhz / 1000, d[i].mhz % 1000, d[i].m.pclk,
		    d[i].src, d[i].pref ? ", the EDID's preferred" : "");
	return n;
}

/* relish119: who the monitor is, for its display in macOS (kern.sweet_fb_dp_monitor). The UUID is put together as Apple's displays have it: maker, product,
 * serial, week and year, version, size.
 * relish122: macOS takes a large monitor for a television, by its size (SkyLight, is_display_tv_or_projector), and a television is not
 * part of the desktop: it stays empty until somebody says in a prompt what to show on it, and that prompt is on the phone's dark screen. The G9 (119 x 34 cm)
 * was one. So a large monitor says it is 31 inches across; macOS uses the size for nothing but that and the text's default size */
static void monitor_push(void)
{
	const uint8_t *e = g_edid;
	const unsigned ven = e[8] << 8 | e[9], prod = e[10] | e[11] << 8, serial = e[12] | e[13] << 8 | e[14] << 16 | (unsigned)e[15] << 24;
	char name[14] = { 0 }, text[200];
	for (unsigned dd = 54; dd <= 108; dd += 18)
		if (!e[dd] && !e[dd + 1] && e[dd + 3] == 0xfc)
			for (unsigned i = 0; i < 13 && e[dd + 5 + i] >= ' ' && e[dd + 5 + i] < 127; i++)
				name[i] = e[dd + 5 + i] == '|' ? ' ' : (char)e[dd + 5 + i];
	for (size_t l = strlen(name); l && name[l - 1] == ' '; l--)
		name[l - 1] = 0;
	unsigned wcm = e[21], hcm = e[22];
	if (wcm && hcm && wcm * wcm + hcm * hcm > 80 * 80) {
		const unsigned big = wcm * wcm + hcm * hcm;
		unsigned k = 100;			/* per cent */
		while (k > 10 && big * k / 100 * k / 100 > 79 * 79)
			k--;
		say("  %u x %u cm: told to macOS as %u x %u, or it is a television to it", wcm, hcm, wcm * k / 100, hcm * k / 100);
		wcm = wcm * k / 100;
		hcm = hcm * k / 100;
	}
	snprintf(text, sizeof(text), "%u %u %u %u %u %u %u|%c%c%c|%04X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X|%s", ven, prod, serial, e[16],
	    1990u + e[17], wcm, hcm, '@' + ((ven >> 10) & 31), '@' + ((ven >> 5) & 31), '@' + (ven & 31), ven, e[10], e[11], e[12], e[13], e[14], e[15],
	    e[16], e[17], e[18], e[19], e[20], wcm & 255, hcm & 255, e[23], name[0] ? name : "Monitor");
	if (sysctlbyname("kern.sweet_fb_dp_monitor", NULL, NULL, text, strlen(text) + 1))
		say("  kern.sweet_fb_dp_monitor: %s", strerror(errno));
}

static void let_go(void);
static bool o_first;					/* the monitor's first mode, whatever was chosen */
static struct vmode pick_mode(bool push)
{
	struct vmode m = { 148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true };  /* CEA-861 VIC 16, 1080p60 */
	g_mode_mhz = vmode_mhz(&m);
	struct dmode d[32];
	unsigned n = dmodes_collect(d, 32);
	unsigned cw = 0, ch = 0, chz = 0;
	if (o_mode && n < 32 && sscanf(o_mode, "%ux%u@%u", &cw, &ch, &chz) == 3 && cw >= 640 && ch >= 400 && cw <= 4096 && ch <= 4096 && cw % 8 == 0 &&
	    chz >= 24 && chz <= 240) {
		bool listed = false;
		for (unsigned i = 0; i < n; i++)
			listed |= d[i].m.ha == cw && d[i].m.va == ch && (d[i].mhz + 500) / 1000 == chz;
		if (!listed) {
			const struct vmode c = cvt_rb2(cw, ch, chz);
			dmode_add(d, &n, 32, &c, false, "not in the EDID: CVT-RB2", dp_cap_kbps());
		}
	}
	if (!n) {
		say("  mode: no usable EDID mode, CEA 1920x1080@60");
		return m;
	}
	/* what every monitor can start with: the preferred resolution at its highest easy refresh, else the largest, then fastest */
	int def = -1;
	for (unsigned i = 0; i < n; i++)
		if (d[i].pref)
			for (unsigned j = 0; j < n; j++)
				if (easy(&d[j].m) && d[j].m.ha == d[i].m.ha && d[j].m.va == d[i].m.va && (def < 0 || d[j].mhz > d[def].mhz))
					def = (int)j;
	if (def < 0)
		for (unsigned j = 0; j < n; j++) {
			uint64_t a = (uint64_t)d[j].m.ha * d[j].m.va, b = def < 0 ? 0 : (uint64_t)d[def].m.ha * d[def].m.va;
			const bool ej = easy(&d[j].m), ed = def >= 0 && easy(&d[def].m);
			if (def < 0 || (ej && !ed) || (ej == ed && (a > b || (a == b && d[j].mhz > d[def].mhz))))
				def = (int)j;
		}
	const int sure = def;
	/* relish122: and what it does start with: the mode it prefers itself, if the link carries it, so that the picture fills it (3840x1080 at 120 Hz on the
	 * G9, seen working on 2026-12-30). If that does not come up, the third try takes the one above */
	for (unsigned i = 0; i < n; i++)
		if (d[i].pref && !o_first)
			def = (int)i;
	int pick = o_first ? sure : def;
	unsigned ww = 0, wh = 0, wmhz = 0;
	static char want[64];			/* kept: writing kern.sweet_fb_dp_modes below clears it in the kernel, and two lanes follow four */
	size_t wl = sizeof(want) - 1;
	if (o_mode && sscanf(o_mode, "%ux%u@%u", &ww, &wh, &wmhz) >= 2) {
		wmhz = wmhz ? wmhz * 1000 : 0;
		say("  mode= asks for %ux%u @%u Hz", ww, wh, wmhz / 1000);
	} else if (o_retime && (want[0] || !sysctlbyname("kern.sweet_fb_dp_want", want, &wl, NULL, 0))) {
		unsigned id;
		if (sscanf(want, "%u %u %u %u", &id, &ww, &wh, &wmhz) != 4 || !id)
			ww = wh = wmhz = 0;
		else
			say("  retime: WindowServer asked for mode %u, %ux%u @%u.%03u Hz", id, ww, wh, wmhz / 1000, wmhz % 1000);
	} else if (push && !o_first) {		/* relish119: the size and rate chosen in Displays, without a detour over another mode */
		char desk[48] = { 0 };
		size_t l = sizeof(desk) - 1;
		bool has = false;
		if (!sysctlbyname("kern.sweet_fb_desk", desk, &l, NULL, 0) && sscanf(desk, "%u %u %u", &ww, &wh, &wmhz) == 3)
			for (unsigned j = 0; j < n; j++)
				has |= wmhz && d[j].m.ha == ww && d[j].m.va == wh;
		if (has)
			say("  chosen in Displays: %ux%u @%u Hz", ww, wh, wmhz / 1000);
		else
			ww = wh = wmhz = 0;
	}
	if (ww && wh) {
		int best = -1;
		for (unsigned j = 0; j < n; j++) {
			if (d[j].m.ha != ww || d[j].m.va != wh)
				continue;
			unsigned dj = wmhz ? (d[j].mhz > wmhz ? d[j].mhz - wmhz : wmhz - d[j].mhz) : 0;
			unsigned db = best < 0 ? ~0u : wmhz ? (d[best].mhz > wmhz ? d[best].mhz - wmhz : wmhz - d[best].mhz) : 0;
			if (best < 0 || dj < db || (!wmhz && d[j].mhz > d[best].mhz))
				best = (int)j;
		}
		if (best >= 0)
			pick = best;
		else {
			say("  that mode is not usable here: the default instead");
			if (o_retime)
				let_go();		/* not what WindowServer chose: it has to hear of it */
		}
	}
	if (push) {
		char list[32 * 24] = { 0 };
		int at = 0;
		for (unsigned j = 0; j < n && at < (int)sizeof(list) - 24; j++)
			at += snprintf(list + at, sizeof(list) - (size_t)at, "%s%ux%u@%u%s", j ? " " : "", d[j].m.ha, d[j].m.va,
			    d[j].mhz, (int)j == def ? "*" : "");
		monitor_push();
		if (sysctlbyname("kern.sweet_fb_dp_modes", NULL, NULL, list, strlen(list) + 1))
			say("  kern.sweet_fb_dp_modes: %s (an older kernel: macOS sees one mode)", strerror(errno));
		else
			say("  kernel: %u modes offered to macOS (%s)", n, list);
	}
	m = d[pick].m;
	g_mode_mhz = d[pick].mhz;
	g_mode_w = m.ha;
	g_mode_h = m.va;
	say("  mode: %ux%u @%u.%03u Hz, %u kHz (%s)%s", m.ha, m.va, g_mode_mhz / 1000, g_mode_mhz % 1000, m.pclk, d[pick].src,
	    pick == def ? ", the default" : "");
	return m;
}

static void tu_calc(int ri, unsigned lanes, const struct vmode *m, unsigned *tu, unsigned *vb, unsigned *delay)
{
	/* dp_ctrl.c simple path: ratio = pixel bytes / link bytes (x1.001); tu in 32..64 minimising ceil(r*tu) - r*tu;
	 * valid_boundary = ceil(r*tu); delay_start = extra pclk cycles in lclk + filler + ceil(4*lclk/pclk) */
	double lclk = (double)rate_khz[ri];                 /* link symbol clock, kHz (270000 for HBR) */
	double r = (m->pclk * 3.0) / (lclk * lanes) * 1.001;
	unsigned best = 64;
	double bd = 2;
	for (unsigned t = 32; t <= 64; t++) {
		double x = r * t, dd = __builtin_ceil(x) - x;
		if (dd < bd) {
			bd = dd;
			best = t;
		}
	}
	unsigned v = (unsigned)__builtin_ceil(r * best);
	unsigned margin = (unsigned)__builtin_ceil(4.0 * lclk / m->pclk);
	*tu = o_tu > 0 ? (unsigned)o_tu : best;
	*vb = o_vb > 0 ? (unsigned)o_vb : v;
	*delay = o_delay > 0 ? (unsigned)o_delay : 2 * margin + (*tu - *vb);
	say("  TU: ratio %.4f, tu %u valid %u (%.4f) delay_start %u%s", r, *tu, *vb, (double)*vb / *tu, *delay,
	    (o_tu > 0 || o_vb > 0 || o_delay > 0) ? " (overridden)" : "");
}

static bool video(int ri, unsigned lanes, const struct vmode *m, uint32_t mvid, uint32_t nvid)
{
	step("DP controller: MSA, timing, TU, test pattern generator, SEND_VIDEO");
	unsigned htotal = m->ha + m->hfp + m->hsw + m->hbp, vtotal = m->va + m->vfp + m->vsw + m->vbp;
	unsigned hss = m->ha + m->hfp, vss = m->va + m->vfp;
	say("  %ux%u total %ux%u, %.2f Hz", m->ha, m->va, htotal, vtotal, m->pclk * 1000.0 / ((double)htotal * vtotal));
	/* msm_dp_ctrl_config_misc: 8 bpc (test bits depth 1) << 5, legacy RGB, synchronous clock */
	wr(DP_LINK + L_MISC, (1u << 5) | 1u);
	wr(DP_LINK + L_MVID, mvid);
	wr(DP_LINK + L_NVID, nvid);
	/* msm_dp_panel_timing_cfg */
	wr(DP_LINK + L_TOTAL, vtotal << 16 | htotal);
	wr(DP_LINK + L_START, (vtotal - vss) << 16 | (htotal - hss));
	wr(DP_LINK + L_SYNC, m->vsw << 16 | (m->vpos ? 0 : 1u << 31) | m->hsw | (m->hpos ? 0 : 1u << 15));
	wr(DP_LINK + L_ACTIVE, m->va << 16 | m->ha);
	wr(DP_P0 + 0x14, rd(DP_P0 + 0x14) & ~0x10u);           /* INTF_CONFIG: no wide bus */
	if (o_notpg) {
		/* dp_catalog_panel_config_ctrl and dp_panel_hw_cfg(stream 0, uncompressed).
		 * DTO bit 1 is asserted on stream-off and cleared on stream-on. */
		uint32_t fifo = rd(DP_P0 + 0x88), dto = rd(DP_P0 + 0x7c);
		uint32_t comp = rd(DP_LINK + 0x180);
		wr(DP_P0 + 0x88, (rd(DP_LINK + L_MAINLINK) >> 8) & 1);
		wr(DP_P0 + 0x84, 0);
		wr(DP_LINK + 0x180, 0);
		wr(DP_P0 + 0x7c, dto & ~3u);
		say("  stream0 FIFO %08x -> %08x DTO %08x -> %08x compression %08x -> %08x",
		    fifo, rd(DP_P0 + 0x88), dto, rd(DP_P0 + 0x7c), comp, rd(DP_LINK + 0x180));
	}
	unsigned tu, vb, delay;
	tu_calc(ri, lanes, m, &tu, &vb, &delay);
	wr(DP_LINK + L_TU, tu - 1);
	wr(DP_LINK + L_VB, vb | delay << 16);
	/* a nearly full link: every unit full would run the pixels dry before the line's end, so some units carry one symbol less
	 * (dp_ctrl.c: bit 0 on, lower boundary << 1, units at the upper << 16 and at the lower << 20) */
	const double fill = m->pclk * 3.0 / ((double)rate_khz[ri] * lanes);
	uint32_t vb2 = 0;
	if (fill > 0.98 && o_tu <= 0 && o_vb <= 0) {
		unsigned up = 15, lo = 1;
		double err = 2;
		for (unsigned u = 1; u <= 15; u++)
			for (unsigned l = 1; l <= 15; l++) {
				const double e = (64.0 * u + 63.0 * l) / (u + l) - fill * 64;
				if (e >= 0 && e < err) {
					err = e;
					up = u;
					lo = l;
				}
			}
		tu = vb = 64;
		vb2 = 1u | 63u << 1 | up << 16 | lo << 20;
		wr(DP_LINK + L_TU, tu - 1);
		wr(DP_LINK + L_VB, vb | delay << 16);
		say("  link %.2f %% full: units of 64, %u full to %u with 63 (needs %.3f)", fill * 100, up, lo, fill * 64);
	}
	wr(DP_LINK + L_VB2, vb2);
	/* msm_dp_panel_tpg_enable, P0 */
	wr(DP_P0 + 0x10, 0);
	wr(DP_P0 + 0x00, 0);
	wr(DP_P0 + 0x18, htotal << 16 | m->hsw);
	wr(DP_P0 + 0x1c, vtotal * htotal);
	wr(DP_P0 + 0x24, m->vsw * htotal);
	wr(DP_P0 + 0x20, 0);
	wr(DP_P0 + 0x28, 0);
	wr(DP_P0 + 0x4c, (htotal - m->hfp - 1) << 16 | (htotal - hss));
	wr(DP_P0 + 0x50, 0);
	wr(DP_P0 + 0x2c, (vtotal - vss) * htotal + (htotal - hss));
	wr(DP_P0 + 0x34, (vtotal - m->vfp) * htotal - 1 - m->hfp);
	wr(DP_P0 + 0x30, 0);
	wr(DP_P0 + 0x38, 0);
	for (unsigned o = 0x3c; o <= 0x48; o += 4)
		wr(DP_P0 + o, 0);
	wr(DP_P0 + 0x58, 0);
	wr(DP_P0 + 0x64, 0x5);                                  /* 8 bpc, RGB */
	if (o_notpg) {
		/* 2026-12-09: INTF0 never applied its own update and no CTL/LM pair (not even the panel's) ever ran for
		 * it while the DP controller ran its BIST timing engine: Android never uses the test pattern; the controller
		 * takes INTF0's stream from the start */
		wr(DP_P0 + 0x60, 0);
		wr(DP_P0 + 0x00, 0);
		wr(DP_P0 + 0x10, 0);
	} else {
		wr(DP_P0 + 0x60, o_tpg);
		wr(DP_P0 + 0x00, 1);                            /* BIST */
		wr(DP_P0 + 0x10, 1);                            /* timing engine */
	}
	say("  P0: hsync_ctl %08x vsync_period %08x display hctl %08x v start %08x v end %08x tpg %08x/%08x bist %08x te %08x",
	    rd(DP_P0 + 0x18), rd(DP_P0 + 0x1c), rd(DP_P0 + 0x4c), rd(DP_P0 + 0x2c), rd(DP_P0 + 0x34), rd(DP_P0 + 0x60),
	    rd(DP_P0 + 0x64), rd(DP_P0 + 0x00), rd(DP_P0 + 0x10));
	wr(DP_INTR_STATUS2, 1u << 1);                           /* ack READY_FOR_VIDEO */
	wr(DP_LINK + L_STATE, 0x80);                            /* SEND_VIDEO */
	bool ready = false;
	for (unsigned i = 0; i < 100 && !ready; i++) {
		ready = (rd(DP_INTR_STATUS2) & 1u) != 0;
		if (!ready)
			usleep(5000);
	}
	say("  READY_FOR_VIDEO: %s; MAINLINK_READY %08x", ready ? "yes" : "NO (500 ms)", rd(DP_LINK + L_READY));
	link_dump("video");
	return ready;
}

static void sink_check(const char *when, unsigned lanes)
{
	uint8_t st[8], c[2];
	char line[400];
	memset(st, 0, sizeof(st));
	memset(c, 0, sizeof(c));
	(void)dpcd_r(0x200, c, 2);
	if (!dpcd_r(0x202, st, 6)) {
		lane_status(st, lanes, line, sizeof(line));
		say("  [%s] sink count %02x irq %02x, %s", when, c[0], c[1], line);
	}
	uint8_t er[8];
	memset(er, 0, sizeof(er));
	if (!dpcd_r(0x210, er, 2 * lanes))
		say("  [%s] symbol error counts: L0 %u L1 %u%s", when, (er[0] | (er[1] & 0x7f) << 8), (er[2] | (er[3] & 0x7f) << 8),
		    (er[1] & 0x80) ? " (valid)" : "");
}

/* ==== step 5: the desktop (dpaux desktop), 2026-12-09 ====
 * The panel's display path (CTL0: VIG0 -> LM0 and VIG1 -> LM1 -> DSI0 on INTF1, command mode with autorefresh;
 * dispprobe/scanprobe 2026-11) is moved to DP: CTL0 in video mode with INTF0 (DP) only, LM0 alone at 1920x1080,
 * VIG0 reading the kernel's DP buffer 0 (kern.sweet_fb_dp, boot-arg sweetfb_dp=1), PINGPONG0 without DSC into INTF0,
 * INTF0's timing engine at the EDID mode; then kern.sweet_fb_dp_on=1 (the kernel flips VIG0 per frame).
 * Sources: drm/msm/disp/dpu1 dpu_hw_ctl.c (active CTL registers, flush bits), dpu_hw_intf.c (setup_timing_engine with
 * its DP branch, bind_pingpong_blk, INTF_* offsets), dpu_hw_lm.c, dpu_hw_pingpong.c (PP_DSC_MODE), dpu_hw_sspp.c,
 * dpu_encoder_phys_vid.c (timing params, prog fetch, order: program, flush, then timing engine on),
 * catalog/dpu_5_0_sm8150.h (offsets from the MDP base 0x0ae01000). */
#define MDPB            0x0ae01000ull
#define M_CTL0          (MDPB + 0x1000)
#define M_VIG0          (MDPB + 0x4000)
#define M_LM0           (MDPB + 0x44000)
#define M_PP0           (MDPB + 0x70000)
#define M_PP1           (MDPB + 0x70800)
#define M_INTF0         (MDPB + 0x6a000)
#define M_INTF1         (MDPB + 0x6a800)
static bool o_desktop;

static void mdp_dump(const char *when)
{
	say("  [%s] MDP top %08x | CTL0 layer %08x %08x top %08x flush %08x merge3d %08x dsc %08x intf %08x fetch %08x"
	    " intf_master %08x", when, rd(MDPB), rd(M_CTL0 + 0x000), rd(M_CTL0 + 0x004), rd(M_CTL0 + 0x014),
	    rd(M_CTL0 + 0x018), rd(M_CTL0 + 0x0e4), rd(M_CTL0 + 0x0e8), rd(M_CTL0 + 0x0f4), rd(M_CTL0 + 0x0fc),
	    rd(M_CTL0 + 0x134));
	say("  [%s] LM0 op %08x out %08x | VIG0 size %08x xy %08x out %08x oxy %08x src0 %08x stride %08x fmt %08x unpack %08x"
	    " op %08x req %08x %08x %08x qseed op %08x", when, rd(M_LM0 + 0), rd(M_LM0 + 4), rd(M_VIG0 + 0x00),
	    rd(M_VIG0 + 0x08), rd(M_VIG0 + 0x0c), rd(M_VIG0 + 0x10), rd(M_VIG0 + 0x14), rd(M_VIG0 + 0x24), rd(M_VIG0 + 0x30),
	    rd(M_VIG0 + 0x34), rd(M_VIG0 + 0x38), rd(M_VIG0 + 0x108), rd(M_VIG0 + 0x118), rd(M_VIG0 + 0x128),
	    rd(M_VIG0 + 0xa04));
	say("  [%s] PP0 dsc %08x out swap %08x | PP1 dsc %08x | INTF1 en %08x cfg %08x mux %08x status %08x autorefresh %08x"
	    " line %u", when, rd(M_PP0 + 0x0a0), rd(M_PP0 + 0x0c8), rd(M_PP1 + 0x0a0), rd(M_INTF1 + 0x000), rd(M_INTF1 + 0x004),
	    rd(M_INTF1 + 0x25c), rd(M_INTF1 + 0x26c), rd(M_INTF1 + 0x2b4), rd(M_INTF1 + 0x2b0) & 0xffff);
	say("  [%s] INTF0 en %08x cfg %08x cfg2 %08x hsync %08x vperiod %08x dhctl %08x vstart %08x vend %08x fmt %08x mux %08x"
	    " status %08x frame %u line %u", when, rd(M_INTF0 + 0x000), rd(M_INTF0 + 0x004), rd(M_INTF0 + 0x060),
	    rd(M_INTF0 + 0x008), rd(M_INTF0 + 0x00c), rd(M_INTF0 + 0x03c), rd(M_INTF0 + 0x01c), rd(M_INTF0 + 0x024),
	    rd(M_INTF0 + 0x090), rd(M_INTF0 + 0x25c), rd(M_INTF0 + 0x26c), rd(M_INTF0 + 0x0ac), rd(M_INTF0 + 0x0b0));
}

static bool mdp_desktop(const struct vmode *m, unsigned lanes)
{
	say("== desktop: the display path from the panel to DP");
	char kb[512] = "";
	size_t kl = sizeof(kb) - 1;
	unsigned mode = 0, w = 0, h = 0, pitch = 0;
	unsigned long long pa0 = 0, pa1 = 0;
	if (sysctlbyname("kern.sweet_fb_dp", kb, &kl, NULL, 0) != 0) {
		say("  kern.sweet_fb_dp missing: this kernel has no DP desktop (needs the sweetfb_dp kernel): stopping");
		return false;
	}
	say("  kernel: %s", kb);
	if (sscanf(kb, "mode %u w %u h %u pitch %u pa0 %llx pa1 %llx", &mode, &w, &h, &pitch, &pa0, &pa1) != 6 || mode != 1 ||
	    w != m->ha || h != m->va || !pa0 || !pa1 || pa0 >> 32 || pa1 >> 32 || pitch < w * 4) {
		say("  the kernel's DP buffers do not fit %ux%u (boot-arg sweetfb_dp=1 missing?): stopping", m->ha, m->va);
		return false;
	}
	step("MDP: read the panel path as it is (read only)");
	mdp_dump("panel");
	uint32_t ver = rd(MDPB), intf_active = rd(M_CTL0 + 0x0f4), l0 = rd(M_CTL0 + 0x000);
	if ((ver >> 28) != 5 || (intf_active != 2 && intf_active != 1) || (l0 & 0x00ffffffu) == 0) {
		say("  not the CTL0 layout dispprobe saw (MDP %08x, INTF_ACTIVE %08x, LAYER0 %08x): stopping", ver, intf_active, l0);
		return false;
	}
	if (stop_before("mdp"))
		return false;
	step("DP controller: test pattern off (the stream now comes from the MDP's INTF0)");
	wr(DP_P0 + 0x10, 0);
	wr(DP_P0 + 0x00, 0);
	wr(DP_P0 + 0x60, 0);
	step("INTF1 (panel): autorefresh off, then one frame's wait");
	uint32_t dsc = rd(M_CTL0 + 0x0e8);
	wr(M_INTF1 + 0x2b4, 0);
	usleep(50000);
	step("CTL0: video mode, INTF0 only, no DSC / merge, LM1 unstaged");
	wr(M_CTL0 + 0x014, 0);                                  /* TOP: video mode */
	wr(M_CTL0 + 0x0e8, 0);                                  /* DSC_ACTIVE */
	wr(M_CTL0 + 0x0e4, 0);                                  /* MERGE_3D_ACTIVE */
	wr(M_CTL0 + 0x0f4, 1);                                  /* INTF_ACTIVE: INTF0 */
	wr(M_CTL0 + 0x134, 1);                                  /* INTF_MASTER: INTF0 */
	wr(M_CTL0 + 0x004, 0);                                  /* LAYER(LM1): nothing */
	uint32_t fetch = rd(M_CTL0 + 0x0fc);
	if (fetch & 2u)
		wr(M_CTL0 + 0x0fc, fetch & ~2u);                    /* FETCH_PIPE_ACTIVE: VIG1 off */
	step("LM0 1920x1080 (not a right mixer), VIG0 1:1 from the kernel's DP buffer 0");
	uint32_t sz = (uint32_t)m->va << 16 | m->ha;
	wr(M_LM0 + 4, sz);
	wr(M_LM0 + 0, rd(M_LM0 + 0) & ~(1u << 31));
	wr(M_VIG0 + 0x00, sz);
	wr(M_VIG0 + 0x08, 0);
	wr(M_VIG0 + 0x0c, sz);
	wr(M_VIG0 + 0x10, 0);
	wr(M_VIG0 + 0x14, (uint32_t)pa0);
	wr(M_VIG0 + 0x24, pitch);
	for (unsigned c = 0; c < 3; c++) {                      /* pixel extension: none, C0 / C1C2 / C3 */
		wr(M_VIG0 + 0x100 + 0x10 * c, 0);
		wr(M_VIG0 + 0x104 + 0x10 * c, 0);
		wr(M_VIG0 + 0x108 + 0x10 * c, sz);
	}
	step("PINGPONG0: DSC off; INTF0 fed from PINGPONG0");
	wr(M_PP0 + 0x0a0, 0);
	wr(M_INTF0 + 0x000, 0);                                 /* timing engine off while it is set up */
	wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | 0u);
	step("INTF0: timing engine for the mode (dpu_hw_intf_setup_timing_engine, DP branch)");
	unsigned hsw = m->hsw, hbp = m->hbp, hfp = m->hfp, vsw = m->vsw, vbp = m->vbp, vfp = m->vfp;
	unsigned hp = hsw + hbp + m->ha + hfp, vp = vsw + vbp + m->va + vfp;
	uint32_t dvs = (vsw + vbp) * hp, dve = (vp - vfp) * hp - 1;
	uint32_t hsx = hbp + hsw, hex = hp - hfp - 1;
	(void)hex;
	dvs += hsw + hbp;                                       /* DP */
	dve -= hfp;
	uint32_t ahctl = (hsx + m->ha - 1) << 16 | hsx;
	uint32_t avs = dvs, ave = dvs + m->va * hp - 1;
	wr(M_INTF0 + 0x008, hp << 16 | hsw);
	wr(M_INTF0 + 0x00c, vp * hp);
	wr(M_INTF0 + 0x014, vsw * hp);
	wr(M_INTF0 + 0x03c, ahctl);                             /* DP: display_hctl = active_hctl */
	wr(M_INTF0 + 0x01c, dvs);
	wr(M_INTF0 + 0x024, dve);
	wr(M_INTF0 + 0x040, ahctl);
	wr(M_INTF0 + 0x02c, avs);
	wr(M_INTF0 + 0x034, ave);
	wr(M_INTF0 + 0x044, 0);                                 /* border */
	wr(M_INTF0 + 0x048, 0xff);                              /* underflow colour */
	wr(M_INTF0 + 0x04c, 0);                                 /* hsync skew */
	wr(M_INTF0 + 0x050, (m->vpos ? 0 : 2u) | (m->hpos ? 0 : 1u));
	wr(M_INTF0 + 0x0a8, 3);                                 /* frame/line count on */
	wr(M_INTF0 + 0x004, (1u << 29) | (1u << 30));           /* active H/V on, no programmable fetch */
	wr(M_INTF0 + 0x090, 0x3fu | (0x21u << 8));              /* 8 bpc RGB */
	wr(M_INTF0 + 0x060, 1u << 4);                           /* CONFIG2: DATA_HCTL_EN */
	wr(M_INTF0 + 0x064, (hsx + m->ha - 1) << 16 | hsx);
	wr(M_INTF0 + 0x068, 0);
	say("  hsync %u x vsync %u, display v %u..%u, active h %u..%u v %u..%u", hp, vp, dvs, dve, hsx, hsx + m->ha - 1, avs, ave);
	mdp_dump("programmed");
	step("CTL0 flush (INTF0+INTF1, DSC, VIG0/VIG1, LM0/LM1, CTL), then INTF0 timing engine on");
	wr(M_CTL0 + 0x110, 3);                                  /* INTF_FLUSH */
	if (dsc)
		wr(M_CTL0 + 0x104, dsc);                            /* DSC_FLUSH: the ones being dropped */
	wr(M_CTL0 + 0x018, (1u << 31) | (dsc ? (1u << 22) : 0) | (1u << 17) | (1u << 7) | (1u << 6) | 3u);
	usleep(1000);
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	mdp_dump("+100 ms");
	uint32_t f1 = rd(M_INTF0 + 0x0ac);
	usleep(500000);
	uint32_t f2 = rd(M_INTF0 + 0x0ac);
	say("  INTF0 frames in 500 ms: %u (%u -> %u); CTL0 FLUSH now %08x", f2 - f1, f1, f2, rd(M_CTL0 + 0x018));
	link_dump("desktop");
	sink_check("desktop", lanes);
	step("kernel: frames to the DP buffers (kern.sweet_fb_dp_on=1)");
	int one = 1;
	if (sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &one, sizeof(one)) != 0) {
		say("  kern.sweet_fb_dp_on: %s", strerror(errno));
		return false;
	}
	sleep(2);
	kl = sizeof(kb) - 1;
	memset(kb, 0, sizeof(kb));
	if (sysctlbyname("kern.sweet_fb_dp", kb, &kl, NULL, 0) == 0)
		say("  kernel after 2 s: %s", kb);
	mdp_dump("+2 s");
	say("  the desktop should be on the TV now");
	return true;
}

/* dpaux vig ADDR [STRIDE]: the kernel's flips off, VIG0 pointed at ADDR (does the display IOMMU map it?), 2026-12-09 */
static int vig_test(const char *addr, const char *stride)
{
	unsigned long long pa = strtoull(addr, NULL, 0);
	unsigned st = stride ? (unsigned)strtoul(stride, NULL, 0) : 7680;
	if (!pa || pa >> 32 || (pa & 0xfff) || st < 1920 * 4) {
		say("usage: dpaux vig ADDR [STRIDE] (ADDR page aligned, below 4 GB; STRIDE >= 7680)");
		return 1;
	}
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first): CTL0 intf %08x VIG0 size %08x", rd(M_CTL0 + 0x0f4),
		    rd(M_VIG0 + 0x00));
		return 1;
	}
	int zero = 0;
	if (sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &zero, sizeof(zero)) != 0)
		say("  kern.sweet_fb_dp_on=0: %s", strerror(errno));
	usleep(50000);
	char w[96];
	snprintf(w, sizeof(w), "VIG0 -> %#llx stride %u, CTL0 flush VIG0", pa, st);
	step(w);
	wr(M_VIG0 + 0x14, (uint32_t)pa);
	wr(M_VIG0 + 0x24, st);
	wr(M_CTL0 + 0x018, 1);
	usleep(100000);
	mdp_dump("vig");
	say("  look at the TV: an image (even a skewed one) = the display reads %#llx; blue = it gets nothing there", pa);
	say("  kernel flips are off now; dpaux vig 0x9d200000 then sysctl kern.sweet_fb_dp_on=1 puts the desktop path back");
	return 0;
}

/* dpaux mdpfix: blue (INTF0 underflow) even from 0x9c000000; one change at a time with pauses to watch the TV */
static void pause_watch(const char *what, unsigned secs)
{
	say("  >>> NOW: %s -- watch the TV for %u s", what, secs);
	sleep(secs);
}

static int mdp_fix(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: MDP top selects, PP0/PP1 tear check + swaps, DSC0/1, INTF0/1 mux and test pattern state");
	for (unsigned o = 0; o < 0x40; o += 0x10)
		say("  MDP top +%03x: %08x %08x %08x %08x", o, rd(MDPB + o), rd(MDPB + o + 4), rd(MDPB + o + 8), rd(MDPB + o + 12));
	say("  MDP top +2f4 split %08x +2f8 %08x +3f0 %08x", rd(MDPB + 0x2f4), rd(MDPB + 0x2f8), rd(MDPB + 0x3f0));
	say("  PP0 te %08x cfg %08x height %08x autoref %08x fbc %08x dsc %08x in swap %08x out swap %08x", rd(M_PP0 + 0x00),
	    rd(M_PP0 + 0x04), rd(M_PP0 + 0x08), rd(M_PP0 + 0x30), rd(M_PP0 + 0x34), rd(M_PP0 + 0xa0), rd(M_PP0 + 0xac),
	    rd(M_PP0 + 0xc8));
	say("  PP1 te %08x dsc %08x out swap %08x", rd(M_PP1 + 0x00), rd(M_PP1 + 0xa0), rd(M_PP1 + 0xc8));
	say("  DSC0 +000 %08x +004 %08x | DSC1 +000 %08x +004 %08x", rd(MDPB + 0x80000), rd(MDPB + 0x80004), rd(MDPB + 0x80400),
	    rd(MDPB + 0x80404));
	say("  INTF0 mux %08x tpg %08x/%08x misr %08x | INTF1 mux %08x en %08x", rd(M_INTF0 + 0x25c), rd(M_INTF0 + 0x100),
	    rd(M_INTF0 + 0x104), rd(M_INTF0 + 0x184), rd(M_INTF1 + 0x25c), rd(M_INTF1 + 0x000));
	int zero = 0;
	(void)sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &zero, sizeof(zero));
	step("1: INTF1 unbound from PINGPONG0 (mux 0xf), VIG0 on the panel buffer 0x9c000000 stride 7680, CTL0 flush");
	wr(M_INTF1 + 0x25c, (rd(M_INTF1 + 0x25c) & ~0xfu) | 0xfu);
	wr(M_VIG0 + 0x14, 0x9c000000u);
	wr(M_VIG0 + 0x24, 7680);
	wr(M_CTL0 + 0x110, 3);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 17) | (1u << 6) | 1u);
	usleep(100000);
	mdp_dump("fix 1");
	pause_watch("1 (INTF1 unbound): an image = this was it", 8);
	step("2: PINGPONG0 DSC output byte swap (bit 18) off, tear check off, CTL0 flush");
	wr(M_PP0 + 0xc8, rd(M_PP0 + 0xc8) & ~(1u << 18));
	wr(M_PP0 + 0x00, 0);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 17) | (1u << 6) | 1u);
	usleep(100000);
	say("  PP0 te %08x out swap %08x", rd(M_PP0 + 0x00), rd(M_PP0 + 0xc8));
	pause_watch("2 (PP0 swap/te off)", 8);
	step("3: INTF0's own test pattern on (TPG main 0x100, video config 5, enable 1) for 8 s, then off");
	wr(M_INTF0 + 0x104, 0x100);
	wr(M_INTF0 + 0x108, 0x5);
	wr(M_INTF0 + 0x100, 1);
	usleep(100000);
	say("  INTF0 tpg %08x/%08x/%08x", rd(M_INTF0 + 0x100), rd(M_INTF0 + 0x104), rd(M_INTF0 + 0x108));
	pause_watch("3 (INTF0 test pattern): a pattern = INTF0 -> DP works and the fault is before INTF0", 8);
	wr(M_INTF0 + 0x100, 0);
	usleep(100000);
	mdp_dump("fix end");
	say("  done. If an image showed after 1 or 2: sudo sysctl kern.sweet_fb_dp_on=1 needs VIG0 back on the DP buffers:");
	say("  /tmp/dpaux vig 0x9d200000 then sysctl kern.sweet_fb_dp_on=1");
	return 0;
}

/* dpaux mdpfix2: MDP INTR_STATUS 0x03000100 = INTF0 underrun (bit 24) + INTF0 vsync + PP0 done; DSC0/1 still in
 * split+multiplex (COMMON_MODE 3, dpu_hw_dsc.c): turn them off (dpu_hw_dsc_disable: DSC_COMMON_MODE = 0) */
static uint32_t intr_sample(const char *when)
{
	wr(MDPB + 0x018, 0xffffffffu);                          /* INTR_CLEAR */
	usleep(50000);
	uint32_t st = rd(MDPB + 0x014);
	say("  [%s] MDP INTR_STATUS after 50 ms: %08x (INTF0 underrun %s, INTF0 vsync %s)", when, st,
	    (st & (1u << 24)) ? "YES" : "no", (st & (1u << 25)) ? "yes" : "no");
	return st;
}

static int mdp_fix2(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: MDP top DCE_SEL (+0x450), DSC0/1 COMMON_MODE, interrupt status");
	say("  MDP top +450 DCE_SEL %08x | DSC0 %08x %08x %08x | DSC1 %08x %08x %08x", rd(MDPB + 0x450), rd(MDPB + 0x80000),
	    rd(MDPB + 0x80004), rd(MDPB + 0x80008), rd(MDPB + 0x80400), rd(MDPB + 0x80404), rd(MDPB + 0x80408));
	intr_sample("start");
	step("1: INTF0 underflow colour green (0xff00) for 6 s");
	uint32_t uc = rd(M_INTF0 + 0x048);
	wr(M_INTF0 + 0x048, 0xff00);
	say("  INTF0 underflow colour %08x -> %08x", uc, rd(M_INTF0 + 0x048));
	pause_watch("1 (underflow colour green): TV green = the blue was INTF0's underflow", 6);
	step("2: DSC0 and DSC1 off (COMMON_MODE 0), CTL0 DSC flush + VIG0/LM0/CTL flush");
	wr(MDPB + 0x80000, 0);
	wr(MDPB + 0x80400, 0);
	wr(M_CTL0 + 0x104, 3);
	wr(M_CTL0 + 0x018, (1u << 22) | (1u << 17) | (1u << 6) | 1u);
	usleep(100000);
	say("  DSC0 %08x DSC1 %08x CTL0 FLUSH %08x", rd(MDPB + 0x80000), rd(MDPB + 0x80400), rd(M_CTL0 + 0x018));
	intr_sample("DSC off");
	pause_watch("2 (DSC off): the skewed panel image = DSC merge was it", 8);
	mdp_dump("fix2 end");
	intr_sample("end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux mdpfix3: still underrun with DSC off; CTL0 may still be in its command-mode state (it moved frames on START,
 * which INTF1's autorefresh gave): a START kick, then a CTL0 SW reset and fresh video-mode programming (dpu: ctl reset
 * on modeset, then intf_cfg / blend stages / flush, then the timing engine) */
static void ctl_dump(const char *when)
{
	say("  [%s] CTL0 layer %08x %08x ext %08x %08x ext2 %08x %08x ext3 %08x %08x top %08x flush %08x start %08x reset %08x"
	    " intf_flush %08x intf %08x master %08x", when, rd(M_CTL0 + 0x000), rd(M_CTL0 + 0x004), rd(M_CTL0 + 0x040),
	    rd(M_CTL0 + 0x044), rd(M_CTL0 + 0x070), rd(M_CTL0 + 0x074), rd(M_CTL0 + 0x0a0), rd(M_CTL0 + 0x0a4),
	    rd(M_CTL0 + 0x014), rd(M_CTL0 + 0x018), rd(M_CTL0 + 0x01c), rd(M_CTL0 + 0x030), rd(M_CTL0 + 0x110),
	    rd(M_CTL0 + 0x0f4), rd(M_CTL0 + 0x134));
}

static int mdp_fix3(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: CTL0 staging (layer / ext / ext2 / ext3), MERGE_3D_0, INTF0 config");
	ctl_dump("start");
	say("  MERGE_3D_0 %08x %08x | INTF0 cfg %08x cfg2 %08x", rd(MDPB + 0x83000), rd(MDPB + 0x83004), rd(M_INTF0 + 0x004),
	    rd(M_INTF0 + 0x060));
	intr_sample("start");
	step("0: INTF0 CONFIG with its reset bit 23 kept (0x00800000 | active H/V 0x60000000)");
	wr(M_INTF0 + 0x004, 0x60800000u);
	say("  INTF0 cfg now %08x", rd(M_INTF0 + 0x004));
	step("1: one CTL0 START kick");
	wr(M_CTL0 + 0x01c, 1);
	usleep(50000);
	ctl_dump("start kick");
	intr_sample("start kick");
	pause_watch("1 (CTL0 START): an image = CTL0 was waiting for a start", 6);
	step("2: INTF0 timing off, CTL0 SW reset, fresh video-mode CTL0, flush, INTF0 timing on");
	uint32_t l0 = rd(M_CTL0 + 0x000), e0 = rd(M_CTL0 + 0x040), e20 = rd(M_CTL0 + 0x070), e30 = rd(M_CTL0 + 0x0a0);
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	wr(M_CTL0 + 0x030, 1);
	bool rst = wait_clear(M_CTL0 + 0x030, 1u, 20000);
	say("  CTL0 SW reset %s (%08x)", rst ? "done" : "did not clear in 20 ms", rd(M_CTL0 + 0x030));
	ctl_dump("after reset");
	for (unsigned lm = 0; lm < 6; lm++) {                   /* dpu clear_all_blendstages */
		uint32_t o = lm == 5 ? 0x024 : 4 * lm;
		wr(M_CTL0 + o, 0);
		wr(M_CTL0 + 0x040 + 4 * lm, 0);
		wr(M_CTL0 + 0x070 + 4 * lm, 0);
		wr(M_CTL0 + 0x0a0 + 4 * lm, 0);
	}
	wr(M_CTL0 + 0x000, l0 ? l0 : 0x01000005u);              /* VIG0 as the panel staged it on LM0 */
	wr(M_CTL0 + 0x040, e0);
	wr(M_CTL0 + 0x070, e20);
	wr(M_CTL0 + 0x0a0, e30);
	wr(M_CTL0 + 0x014, 0);                                  /* TOP: video */
	wr(M_CTL0 + 0x0e4, 0);
	wr(M_CTL0 + 0x0e8, 0);
	wr(M_CTL0 + 0x0f4, 1);                                  /* INTF0 */
	wr(M_CTL0 + 0x134, 1);
	wr(M_CTL0 + 0x110, 1);                                  /* INTF_FLUSH: INTF0 */
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 17) | (1u << 6) | 1u);
	usleep(1000);
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	ctl_dump("reprogrammed");
	intr_sample("reprogrammed");
	pause_watch("2 (CTL0 reset + video mode): an image = this was it", 8);
	mdp_dump("fix3 end");
	intr_sample("end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux mdpfix4: where do the pixels stop? VIG0 fetch status, VBIF xin halt (VIG0 = xin 0), LM0 MISR, PP0 line
 * counters, INTF0 MISR, sampled over several frames (dpu_hw_util.c MISR: CTRL = frames | BIT(8) enable, BIT(10) clear,
 * BIT(9) status; dpu_hw_vbif.c XIN_HALT_CTRL0 0x200 / CTRL1 0x204; VBIF_RT 0x0aeb0000) */
#define M_VBIF          0x0aeb0000ull

static int mdp_fix4(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("VBIF (memory interface): version, clock force, xin halt (VIG0 is xin 0)");
	uint32_t halt0 = rd(M_VBIF + 0x200), halt1 = rd(M_VBIF + 0x204);
	say("  VBIF version %08x clk force %08x %08x | XIN_HALT_CTRL0 %08x CTRL1 %08x", rd(M_VBIF + 0x000), rd(M_VBIF + 0x008),
	    rd(M_VBIF + 0x00c), halt0, halt1);
	if (halt0 & 1u) {
		step("VIG0's xin 0 is halted: releasing it");
		wr(M_VBIF + 0x200, halt0 & ~1u);
		usleep(20000);
		say("  XIN_HALT_CTRL0 %08x CTRL1 %08x", rd(M_VBIF + 0x200), rd(M_VBIF + 0x204));
	}
	step("MISR on: LM0 (+0x310) and INTF0 (+0x180), 1 frame each, free run");
	wr(M_LM0 + 0x310, 1u << 10);
	wr(M_INTF0 + 0x180, 1u << 10);
	wr(M_LM0 + 0x310, (1u << 31) | (1u << 8) | 1u);
	wr(M_INTF0 + 0x180, (1u << 31) | (1u << 8) | 1u);
	step("samples, 20 ms apart: VIG0 status, PP0 line counts, LM0 / INTF0 MISR, INTF0 line, MDP interrupts");
	for (unsigned i = 0; i < 8; i++) {
		wr(MDPB + 0x018, 0xffffffffu);
		usleep(20000);
		say("  [%u] VIG0 sw_st %08x +d4 %08x +d8 %08x +dc %08x | PP0 out line %08x line %08x | LM0 misr %08x/%08x | INTF0 misr"
		    " %08x/%08x line %u | INTR %08x", i, rd(M_VIG0 + 0x0d0), rd(M_VIG0 + 0x0d4), rd(M_VIG0 + 0x0d8),
		    rd(M_VIG0 + 0x0dc), rd(M_PP0 + 0x028), rd(M_PP0 + 0x02c), rd(M_LM0 + 0x310), rd(M_LM0 + 0x314),
		    rd(M_INTF0 + 0x180), rd(M_INTF0 + 0x184), rd(M_INTF0 + 0x0b0), rd(MDPB + 0x014));
	}
	step("VIG0 registers 0x000-0x0fc and 0x200-0x23c (full, for comparison with the panel's)");
	for (unsigned o = 0; o < 0x100; o += 0x20)
		say("  VIG0 +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", o, rd(M_VIG0 + o), rd(M_VIG0 + o + 4), rd(M_VIG0 + o + 8),
		    rd(M_VIG0 + o + 12), rd(M_VIG0 + o + 16), rd(M_VIG0 + o + 20), rd(M_VIG0 + o + 24), rd(M_VIG0 + o + 28));
	for (unsigned o = 0x200; o < 0x240; o += 0x20)
		say("  VIG0 +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", o, rd(M_VIG0 + o), rd(M_VIG0 + o + 4), rd(M_VIG0 + o + 8),
		    rd(M_VIG0 + o + 12), rd(M_VIG0 + o + 16), rd(M_VIG0 + o + 20), rd(M_VIG0 + o + 24), rd(M_VIG0 + o + 28));
	say("  MDP top clk ctrl +2ac %08x +2b4 %08x +2bc %08x +2c4 %08x", rd(MDPB + 0x2ac), rd(MDPB + 0x2b4), rd(MDPB + 0x2bc),
	    rd(MDPB + 0x2c4));
	pause_watch("(if the VBIF halt was released above, check for an image)", 5);
	return 0;
}

/* dpaux mdpfix5, from Qualcomm's own SDE driver in the phone's kernel (oneplus-oos12 drivers/gpu/drm/msm/sde):
 * sde_hw_top.c sde_hw_intf_dp_select: MDP top DP_PHY_INTF_SEL (+0x460) = 0x41; sde_hw_intf.c: DP with no compression
 * keeps INTF_CONFIG2 / DATA_HCTL at 0; INTF_MUX unbind is 0xf000f (a second field at bits 16-19); sde_hw_ctl.c
 * intf_cfg_v1: INTF_MASTER only with 2+ interfaces */
static void flush_intf0(void)
{
	wr(M_CTL0 + 0x110, 1);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 17) | (1u << 6) | 1u);
	usleep(60000);
}

static void stage_check(const char *when)
{
	wr(M_LM0 + 0x310, 1u << 10);
	wr(M_LM0 + 0x310, (1u << 31) | (1u << 8) | 1u);
	uint32_t st = intr_sample(when);
	usleep(40000);
	say("  [%s] LM0 misr %08x/%08x (bit 9 = a frame went through) | INTF0 mux %08x cfg2 %08x | top +460 %08x | CTL0 flush"
	    " %08x%s", when, rd(M_LM0 + 0x310), rd(M_LM0 + 0x314), rd(M_INTF0 + 0x25c), rd(M_INTF0 + 0x060), rd(MDPB + 0x460),
	    rd(M_CTL0 + 0x018), (st & (1u << 24)) ? "" : "  <<< NO UNDERRUN");
}

static int mdp_fix5(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: MDP top DP_PHY_INTF_SEL (+0x460), INTF0/INTF1 mux");
	say("  top +460 %08x | INTF0 mux %08x | INTF1 mux %08x", rd(MDPB + 0x460), rd(M_INTF0 + 0x25c), rd(M_INTF1 + 0x25c));
	stage_check("start");
	step("1: DP_PHY_INTF_SEL = 0x41 (sde_hw_intf_dp_select), INTF_MASTER 0 (single interface)");
	wr(MDPB + 0x460, 0x41);
	wr(M_CTL0 + 0x134, 0);
	flush_intf0();
	stage_check("1");
	pause_watch("1 (DP_PHY_INTF_SEL 0x41)", 6);
	step("2: INTF0 CONFIG2 0 and DISPLAY/ACTIVE_DATA_HCTL 0 (Qualcomm: DP without compression)");
	wr(M_INTF0 + 0x060, 0);
	wr(M_INTF0 + 0x064, 0);
	wr(M_INTF0 + 0x068, 0);
	flush_intf0();
	stage_check("2");
	pause_watch("2 (CONFIG2 0)", 6);
	step("3: INTF0 mux upper field 0xf (PINGPONG0, no DSC path): 0x000f0000");
	wr(M_INTF0 + 0x25c, 0x000f0000u);
	flush_intf0();
	stage_check("3");
	pause_watch("3 (mux 0x000f0000)", 6);
	step("4: INTF0 off, PINGPONG0 bound again as Qualcomm binds (low nibble only on the 0xf000f unbound value), on");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	wr(M_INTF0 + 0x25c, 0x000f0000u);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("4");
	pause_watch("4 (timing engine restarted)", 6);
	mdp_dump("fix5 end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux mdpfix6: the SM8150's destination scaler between LM and PINGPONG (sm8150-sde.dtsi qcom,sde-has-dest-scaler,
 * top 0x61000, DS0 +0x800, DS1 +0x1000; sde_hw_ds.c DEST_SCALER_OP_MODE +0x00: bit 0 DS0, bit 1 DS1, bit 16 dual;
 * sde_crtc.c: it takes the LM's flush bit) */
#define M_DSTOP         0x0ae61000ull

static int mdp_fix6(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: destination scaler top (0xae61000) op mode / version");
	uint32_t op = rd(M_DSTOP + 0x00);
	say("  DS top op mode %08x version %08x", op, rd(M_DSTOP + 0x10));
	if (op & 3u) {
		step("read only: DS0 / DS1 scaler blocks (in use per the op mode)");
		for (unsigned d = 0; d < 2; d++) {
			if (!(op & (1u << d)))
				continue;
			uint64_t b = M_DSTOP + 0x800 + 0x800 * d;
			say("  DS%u +000 %08x %08x %08x %08x | +040 %08x %08x %08x %08x", d, rd(b), rd(b + 4), rd(b + 8), rd(b + 12),
			    rd(b + 0x40), rd(b + 0x44), rd(b + 0x48), rd(b + 0x4c));
		}
	}
	stage_check("start");
	step("1: destination scaler off (op mode 0), LM0 flush (the scaler takes the LM's bit)");
	wr(M_DSTOP + 0x00, 0);
	wr(M_CTL0 + 0x018, (1u << 17) | (1u << 6) | 1u);
	usleep(60000);
	say("  DS top op mode now %08x", rd(M_DSTOP + 0x00));
	stage_check("1");
	pause_watch("1 (destination scaler off): an image = this was it", 8);
	if (!(rd(MDPB + 0x014) & (1u << 24)))
		say("  no underrun now");
	step("2: same with the INTF0 timing engine restarted");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("2");
	pause_watch("2 (timing restarted)", 6);
	mdp_dump("fix6 end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux mdpfix7: the panel's DSC encoders stay bound to PINGPONG0/1 (sde_hw_dsc.c DSC_CTL(m) = DSC base + 0x1800 -
 * 0x3fc * (m - 1): DSC0 0xae82800, DSC1 0xae82804; bind = PP index, unbind = 0xf; _sde_encoder_dsc_pipe_cfg disable:
 * PP dsc off, DSC_COMMON_MODE 0, then unbind) */
static int mdp_fix7(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: DSC0 / DSC1 PINGPONG binding (DSC_CTL)");
	say("  DSC0 ctl (0xae82800) %08x | DSC1 ctl (0xae82804) %08x | DSC0 mode %08x DSC1 mode %08x", rd(MDPB + 0x81800),
	    rd(MDPB + 0x81804), rd(MDPB + 0x80000), rd(MDPB + 0x80400));
	stage_check("start");
	step("1: DSC0 and DSC1 unbound from the PINGPONGs (0xf), PP0/PP1 DSC mode off, flush DSC + LM0 + VIG0 + INTF0");
	wr(M_PP0 + 0x0a0, 0);
	wr(M_PP1 + 0x0a0, 0);
	wr(MDPB + 0x80000, 0);
	wr(MDPB + 0x80400, 0);
	wr(MDPB + 0x81800, 0xf);
	wr(MDPB + 0x81804, 0xf);
	wr(M_CTL0 + 0x104, 3);
	wr(M_CTL0 + 0x110, 1);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 22) | (1u << 17) | (1u << 6) | 1u);
	usleep(60000);
	say("  DSC0 ctl %08x DSC1 ctl %08x", rd(MDPB + 0x81800), rd(MDPB + 0x81804));
	stage_check("1");
	pause_watch("1 (DSC unbound): an image = this was it", 8);
	step("2: same with the INTF0 timing engine restarted");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("2");
	pause_watch("2 (timing restarted)", 6);
	mdp_dump("fix7 end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux mdpfix8: split the path. LM0 with no pipe staged (CTL LAYER = BORDER_OUT only) still sends its border colour
 * every frame without reading memory (dpu_hw_lm.c LM_BORDER_COLOR_0/1, 12-bit components) */
static int mdp_fix8(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	uint32_t layer = rd(M_CTL0 + 0x000), b0 = rd(M_LM0 + 0x08), b1 = rd(M_LM0 + 0x10);
	say("  CTL0 LAYER(LM0) %08x, LM0 border %08x %08x", layer, b0, b1);
	stage_check("start");
	step("1: LM0 with nothing staged (border only), border colour bright (all components 0xfff / 0x000 mix)");
	wr(M_LM0 + 0x08, 0x00000fffu);                          /* colour 0 / colour 1 */
	wr(M_LM0 + 0x10, 0x00000fffu);                          /* colour 2 / colour 3 */
	wr(M_CTL0 + 0x000, 0x01000000u);                        /* BORDER_OUT, no pipe */
	wr(M_CTL0 + 0x018, (1u << 17) | (1u << 6) | 1u);
	usleep(60000);
	stage_check("1");
	pause_watch("1 (border only): a colour that is not the underflow blue = LM0 -> PP0 -> INTF0 works, VIG0's fetch is the"
	    " fault; still blue = the mixer path itself never starts", 10);
	step("2: INTF0 timing engine restarted, border only");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("2");
	pause_watch("2 (border only, timing restarted)", 6);
	step("3: VIG0 staged again as it was");
	wr(M_LM0 + 0x08, b0);
	wr(M_LM0 + 0x10, b1);
	wr(M_CTL0 + 0x000, layer);
	wr(M_CTL0 + 0x018, (1u << 17) | (1u << 6) | 1u);
	usleep(60000);
	mdp_dump("fix8 end");
	return 0;
}

/* dpaux mdpfix9: border-only LM0 gave a white line for a moment then underrun = the MDP core is too slow for video
 * mode? dispcc-sm8250.c (SM8150 too): mdss_mdp_clk_src rcg 0x20c8 (parents 0 XO, 1 PLL0 main, 4 PLL1 main), branch 0x200c;
 * PLL0 (0xaf00000) L 0x47 a 0xe000 = 1380 MHz, PLL1 (0xaf01000) L 0x1f a 0x4000 = 600 MHz */
#define MDP_RCG         (DISPCC + 0x20c8)

static unsigned mdp_clk_mhz(void)
{
	uint32_t cfg = rd(MDP_RCG + 4), src = (cfg >> 8) & 7, hid = cfg & 0x1f;
	uint32_t l0 = rd(DISPCC + 0x0004) & 0xffff, l1 = rd(DISPCC + 0x1004) & 0xffff;
	double p0 = l0 * 19.2 + (rd(DISPCC + 0x0008) & 0xffff) / 65536.0 * 19.2;
	double p1 = l1 * 19.2 + (rd(DISPCC + 0x1008) & 0xffff) / 65536.0 * 19.2;
	double in = src == 0 ? 19.2 : src == 1 ? p0 : src == 4 ? p1 : 0;
	double div = hid ? (hid + 1) / 2.0 : 1;
	say("  MDP clk RCG cmd %08x cfg %08x (src %u div %.1f) branch %08x | PLL0 mode %08x L %u (%.0f MHz) | PLL1 mode %08x L %u"
	    " (%.0f MHz) -> MDP core %.1f MHz", rd(MDP_RCG), cfg, src, div, rd(DISPCC + 0x200c), rd(DISPCC + 0x0000), l0, p0,
	    rd(DISPCC + 0x1000), l1, p1, in / div);
	return (unsigned)(in / div);
}

static int mdp_fix9(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: MDP core clock and display PLLs");
	unsigned mhz = mdp_clk_mhz();
	if (mhz < 200) {
		bool pll1 = (rd(DISPCC + 0x1000) & (1u << 31)) != 0, pll0 = (rd(DISPCC + 0x0000) & (1u << 31)) != 0;
		if (pll1) {
			step("MDP core clock -> 200 MHz (PLL1 600 / 3: src 4, div 5)");
			wr(MDP_RCG + 4, (rd(MDP_RCG + 4) & ~0x71fu) | (4u << 8) | 5u);
		} else if (pll0) {
			step("MDP core clock -> 345 MHz (PLL1 not locked; PLL0 1380 / 4: src 1, div 7)");
			wr(MDP_RCG + 4, (rd(MDP_RCG + 4) & ~0x71fu) | (1u << 8) | 7u);
		} else {
			say("  neither display PLL is locked: leaving the clock");
		}
		if (pll0 || pll1) {
			wr(MDP_RCG, rd(MDP_RCG) | 1u);
			bool ok = wait_clear(MDP_RCG, 1u, 20000);
			say("  update %s", ok ? "latched" : "did NOT latch");
			mdp_clk_mhz();
		}
	} else {
		say("  the MDP core already runs at %u MHz", mhz);
	}
	uint32_t layer = rd(M_CTL0 + 0x000), b0 = rd(M_LM0 + 0x08), b1 = rd(M_LM0 + 0x10);
	step("1: border only (white), INTF0 timing restarted");
	wr(M_LM0 + 0x08, 0x00000fffu);
	wr(M_LM0 + 0x10, 0x00000fffu);
	wr(M_CTL0 + 0x000, 0x01000000u);
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("1");
	pause_watch("1 (border only, white): a steady white screen = the clock was it", 8);
	step("2: VIG0 (the panel buffer) staged again, INTF0 timing restarted");
	wr(M_LM0 + 0x08, b0);
	wr(M_LM0 + 0x10, b1);
	wr(M_CTL0 + 0x000, layer);
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("2");
	pause_watch("2 (VIG0 on the panel buffer): a skewed panel image = the fetch works too", 8);
	mdp_dump("fix9 end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux mdpfix10: a few lines then nothing, with the MDP at 341 MHz = flow control. The panel's tear check lives in
 * INTF1 on the SM8150 (sde_hw_intf.c INTF_TEAR_MDP_VSYNC_SEL 0x280, INTF_TEAR_TEAR_CHECK_EN 0x284, ... AUTOREFRESH 0x2b4)
 * and still holds PINGPONG0's output for a panel read pointer that no longer moves */
static int mdp_fix10(void)
{
	if (rd(M_CTL0 + 0x0f4) != 1 || rd(M_VIG0 + 0x00) != 0x04380780u) {
		say("  the display path is not on DP (run dpaux desktop first)");
		return 1;
	}
	step("read only: INTF1 tear check block (+0x280..+0x2b8), PP0 / PP1 tear check");
	for (unsigned o = 0x280; o < 0x2c0; o += 0x10)
		say("  INTF1 +%03x: %08x %08x %08x %08x", o, rd(M_INTF1 + o), rd(M_INTF1 + o + 4), rd(M_INTF1 + o + 8),
		    rd(M_INTF1 + o + 12));
	say("  PP0 te %08x vsync %08x | PP1 te %08x vsync %08x", rd(M_PP0 + 0x00), rd(M_PP0 + 0x04), rd(M_PP1 + 0x00),
	    rd(M_PP1 + 0x04));
	step("INTF1 tear check off (TEAR_CHECK_EN 0, MDP_VSYNC_SEL 0, external TE disconnected), PP0/PP1 tear check off");
	wr(M_INTF1 + 0x2b4, 0);
	wr(M_INTF1 + 0x288, rd(M_INTF1 + 0x288) & ~(1u << 20));
	wr(M_INTF1 + 0x284, 0);
	wr(M_INTF1 + 0x280, 0);
	wr(M_PP0 + 0x00, 0);
	wr(M_PP1 + 0x00, 0);
	say("  INTF1 +280 %08x +284 %08x +288 %08x", rd(M_INTF1 + 0x280), rd(M_INTF1 + 0x284), rd(M_INTF1 + 0x288));
	uint32_t layer = rd(M_CTL0 + 0x000), b0 = rd(M_LM0 + 0x08), b1 = rd(M_LM0 + 0x10);
	step("1: border only (white), INTF0 timing restarted");
	wr(M_LM0 + 0x08, 0x00000fffu);
	wr(M_LM0 + 0x10, 0x00000fffu);
	wr(M_CTL0 + 0x000, 0x01000000u);
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("1");
	pause_watch("1 (border only, white): a steady white screen = the tear check was it", 8);
	step("2: VIG0 (the panel buffer) staged again, INTF0 timing restarted");
	wr(M_LM0 + 0x08, b0);
	wr(M_LM0 + 0x10, b1);
	wr(M_CTL0 + 0x000, layer);
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	flush_intf0();
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	stage_check("2");
	pause_watch("2 (VIG0 on the panel buffer): a skewed panel image = the fetch works too", 8);
	mdp_dump("fix10 end");
	say("  if an image showed: /tmp/dpaux vig 0x9d200000 then sudo sysctl kern.sweet_fb_dp_on=1 for the live desktop");
	return 0;
}

/* dpaux newpath (2026-12-09): the panel's CTL0/LM0/PP0/VIG0 keep holding pixels after a few lines whatever is changed;
 * a second pipeline from blocks the bootloader never used, as Linux builds an external display: CTL1 (0x1200), LM2
 * (0x46000, its PINGPONG2 0x71000), DMA0 (0x24000, xin 1, no scaler) -> INTF0 (mux = PP index 2).
 * CTL_LAYER(LM2) = CTL+0x008; DMA0's field at bit 18 (dpu_hw_ctl.c), value 1 = base stage; flush bits: DMA0 11, LM2 8,
 * CTL 17, INTF 31 + INTF_FLUSH */
#define M_CTL1          (MDPB + 0x1200)
#define M_LM2           (MDPB + 0x46000)
#define M_PP2           (MDPB + 0x71000)
#define M_DMA0          (MDPB + 0x24000)
#define M_LM3           (MDPB + 0x47000)
#define M_PP3           (MDPB + 0x71800)
#define M_DMA1          (MDPB + 0x26000)
#define M_M3D1          (MDPB + 0x83100)

static void np_check(const char *when)
{
	wr(M_LM2 + 0x310, 1u << 10);
	wr(M_LM2 + 0x310, (1u << 31) | (1u << 8) | 1u);
	uint32_t st = intr_sample(when);
	usleep(40000);
	say("  [%s] LM2 misr %08x/%08x | CTL1 layer2 %08x top %08x flush %08x intf %08x | INTF0 mux %08x en %08x frame %u%s", when,
	    rd(M_LM2 + 0x310), rd(M_LM2 + 0x314), rd(M_CTL1 + 0x008), rd(M_CTL1 + 0x014), rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x0f4),
	    rd(M_INTF0 + 0x25c), rd(M_INTF0 + 0x000), rd(M_INTF0 + 0x0ac), (st & (1u << 24)) ? "" : "  <<< NO UNDERRUN");
}

static int new_path(void)
{
	if (rd(M_INTF0 + 0x008) != 0x0898002cu) {
		say("  INTF0 is not set up for 1080p (run dpaux desktop first)");
		return 1;
	}
	step("read only: CTL1, LM2, PP2, DMA0 as they are (never used by the bootloader?)");
	say("  CTL1 layer %08x %08x %08x top %08x flush %08x intf %08x dsc %08x", rd(M_CTL1 + 0x000), rd(M_CTL1 + 0x004),
	    rd(M_CTL1 + 0x008), rd(M_CTL1 + 0x014), rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x0f4), rd(M_CTL1 + 0x0e8));
	say("  LM2 op %08x out %08x border %08x %08x blend0 %08x %08x", rd(M_LM2 + 0x00), rd(M_LM2 + 0x04), rd(M_LM2 + 0x08),
	    rd(M_LM2 + 0x10), rd(M_LM2 + 0x20), rd(M_LM2 + 0x24));
	say("  PP2 te %08x dsc %08x out swap %08x", rd(M_PP2 + 0x00), rd(M_PP2 + 0xa0), rd(M_PP2 + 0xc8));
	say("  DMA0 size %08x src0 %08x stride %08x fmt %08x unpack %08x op %08x fetch %08x %08x", rd(M_DMA0 + 0x00),
	    rd(M_DMA0 + 0x14), rd(M_DMA0 + 0x24), rd(M_DMA0 + 0x30), rd(M_DMA0 + 0x34), rd(M_DMA0 + 0x38), rd(M_DMA0 + 0x48),
	    rd(M_DMA0 + 0x4c));
	int zero = 0;
	(void)sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &zero, sizeof(zero));
	step("INTF0 timing off; INTF0 detached from CTL0 (INTF_ACTIVE 0, INTF flush)");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	wr(M_CTL0 + 0x0f4, 0);
	wr(M_CTL0 + 0x110, 1);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 17));
	usleep(20000);
	say("  CTL0 intf %08x flush %08x", rd(M_CTL0 + 0x0f4), rd(M_CTL0 + 0x018));
	step("LM2 1920x1080, border white; PP2 no DSC / no tear check; INTF0 fed from PINGPONG2");
	wr(M_LM2 + 0x04, 0x04380780u);
	wr(M_LM2 + 0x00, 0);
	wr(M_LM2 + 0x08, 0x00000fffu);
	wr(M_LM2 + 0x10, 0x00000fffu);
	wr(M_PP2 + 0x00, 0);
	wr(M_PP2 + 0xa0, 0);
	wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | 2u);
	step("CTL1: video mode, INTF0, LM2 border only; flush; INTF0 timing on");
	wr(M_CTL1 + 0x030, 1);
	(void)wait_clear(M_CTL1 + 0x030, 1u, 20000);
	for (unsigned lm = 0; lm < 6; lm++) {
		wr(M_CTL1 + (lm == 5 ? 0x024 : 4 * lm), 0);
		wr(M_CTL1 + 0x040 + 4 * lm, 0);
		wr(M_CTL1 + 0x070 + 4 * lm, 0);
		wr(M_CTL1 + 0x0a0 + 4 * lm, 0);
	}
	wr(M_CTL1 + 0x008, 0x01000000u);                        /* LM2: border out, no pipe */
	wr(M_CTL1 + 0x014, 0);
	wr(M_CTL1 + 0x0e4, 0);
	wr(M_CTL1 + 0x0e8, 0);
	wr(M_CTL1 + 0x0f4, 1);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
	usleep(1000);
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	np_check("1 border");
	pause_watch("1 (new path, LM2 border white): steady white = the new path flows", 8);
	step("DMA0 1920x1080 from the panel buffer 0x9c000000 stride 7680 (format/QoS as VIG0), staged on LM2 at the base");
	static const unsigned cp[] = { 0x30, 0x34, 0x48, 0x4c, 0x60, 0x64, 0x6c, 0x74, 0x78 };
	for (unsigned i = 0; i < sizeof(cp) / sizeof(cp[0]); i++)
		wr(M_DMA0 + cp[i], rd(M_VIG0 + cp[i]));
	wr(M_DMA0 + 0x38, 0);
	wr(M_DMA0 + 0x00, 0x04380780u);
	wr(M_DMA0 + 0x08, 0);
	wr(M_DMA0 + 0x0c, 0x04380780u);
	wr(M_DMA0 + 0x10, 0);
	wr(M_DMA0 + 0x14, 0x9c000000u);
	wr(M_DMA0 + 0x24, 7680);
	for (unsigned c = 0; c < 3; c++) {
		wr(M_DMA0 + 0x100 + 0x10 * c, 0);
		wr(M_DMA0 + 0x104 + 0x10 * c, 0);
		wr(M_DMA0 + 0x108 + 0x10 * c, 0x04380780u);
	}
	wr(M_CTL1 + 0x008, 0x01000000u | (1u << 18));           /* DMA0 at the base stage */
	wr(M_CTL1 + 0x018, (1u << 17) | (1u << 11) | (1u << 8));
	usleep(60000);
	say("  DMA0 size %08x src0 %08x stride %08x fmt %08x unpack %08x", rd(M_DMA0 + 0x00), rd(M_DMA0 + 0x14),
	    rd(M_DMA0 + 0x24), rd(M_DMA0 + 0x30), rd(M_DMA0 + 0x34));
	np_check("2 dma0");
	pause_watch("2 (DMA0 on the panel buffer): a skewed panel image = fetch works on the new path", 10);
	say("  if 2 showed an image, the kernel's flips must move to DMA0 / CTL1: tell Claude (no sysctl yet)");
	return 0;
}

/* dpaux mdpfix11 (on the new path, CTL1/LM2/PP2/DMA0): Qualcomm's DP timing for INTF0 (sde_encoder_phys_vid.c
 * drm_mode_to_intf_timing_params: DP front porches moved into the back porches; sde_hw_intf.c setup_timing_engine DP
 * branch: active_v = display_v_start before the +hsw+hbp shift, display_v_end not cut, CONFIG bits 29/30 not set,
 * CONFIG2 0) and dp_catalog.c mainlink_levels (safe-to-exit 8 for 2 lanes in DP_MAINLINK_LEVELS 0x44) */
static int mdp_fix11(void)
{
	if (rd(M_CTL1 + 0x0f4) != 1 || rd(M_INTF0 + 0x008) != 0x0898002cu) {
		say("  not on the new path (run dpaux newpath first)");
		return 1;
	}
	struct vmode m = { 148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true };
	unsigned hbp = m.hbp + m.hfp, vbp = m.vbp + m.vfp, hsw = m.hsw, vsw = m.vsw;
	unsigned hp = hsw + hbp + m.ha, vp = vsw + vbp + m.va;
	uint32_t dvs = (vsw + vbp) * hp, dve = vp * hp - 1;
	uint32_t hsx = hbp + hsw, hex = hp - 1;
	uint32_t avs = dvs, ave = avs + m.va * hp - 1;
	dvs += hsw + hbp;
	uint32_t ahctl = (hsx + m.ha - 1) << 16 | hsx;
	(void)hex;
	step("DP_MAINLINK_LEVELS safe-to-exit 8 (2 lanes)");
	uint32_t lv = rd(DP_LINK + 0x44);
	wr(DP_LINK + 0x44, (lv & 0xfe0u) | 8u);
	say("  MAINLINK_LEVELS %08x -> %08x; P0 INTF_CONFIG %08x ASYNC_FIFO %08x", lv, rd(DP_LINK + 0x44), rd(DP_P0 + 0x14),
	    rd(DP_P0 + 0x88));
	step("INTF0 off, Qualcomm DP timing (front porches 0), on");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	wr(M_INTF0 + 0x008, hp << 16 | hsw);
	wr(M_INTF0 + 0x00c, vp * hp);
	wr(M_INTF0 + 0x014, vsw * hp);
	wr(M_INTF0 + 0x03c, ahctl);
	wr(M_INTF0 + 0x01c, dvs);
	wr(M_INTF0 + 0x024, dve);
	wr(M_INTF0 + 0x040, ahctl);
	wr(M_INTF0 + 0x02c, avs);
	wr(M_INTF0 + 0x034, ave);
	wr(M_INTF0 + 0x060, 0);
	wr(M_INTF0 + 0x064, 0);
	wr(M_INTF0 + 0x068, 0);
	say("  hsync %u vsync %u, display v %u..%u, active h %u..%u v %u..%u", hp, vp, dvs, dve, hsx, hsx + m.ha - 1, avs, ave);
	uint32_t layer = rd(M_CTL1 + 0x008);
	wr(M_CTL1 + 0x008, 0x01000000u);                        /* border only first */
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8) | (1u << 11));
	usleep(1000);
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	np_check("1 border");
	pause_watch("1 (border white, Qualcomm DP timing): steady white = the timing was it", 8);
	step("2: DMA0 (panel buffer) staged again");
	wr(M_CTL1 + 0x008, layer ? layer : (0x01000000u | (1u << 18)));
	wr(M_CTL1 + 0x018, (1u << 17) | (1u << 11) | (1u << 8));
	usleep(60000);
	np_check("2 dma0");
	pause_watch("2 (DMA0 on the panel buffer): a skewed panel image = fetch works", 8);
	return 0;
}

/* dpaux panel: the panel's command-mode path put back as the "[panel]" dump (dpaux desktop, 2026-12-09) and the fixes'
 * before-values had it: CTL0 TOP 0x20000, LAYER 01000005 / 01000028, DSC_ACTIVE 3, INTF_ACTIVE 2, INTF_MASTER 2; LM0
 * 720x3120; VIG0 720x3120 at 0x9c000000 stride 5760; PP0/PP1 DSC on, PP0 out swap 0x6c688; DSC0/1 COMMON_MODE 3 bound
 * to PP0/PP1; INTF1 mux PP0, tear check on (0x284 1, 0x288 0x00180066), autorefresh 0x80000001; DP_PHY_INTF_SEL 0 */
static int panel_back(void)
{
	step("DP side off: INTF0 timing off, CTL1 without INTF0, INTF0 unbound");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	wr(M_CTL1 + 0x0f4, 0);
	wr(M_CTL1 + 0x0e4, 0);
	wr(M_CTL1 + 0x008, 0);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8) | (1u << 11));
	wr(M_INTF0 + 0x25c, 0xf);
	wr(MDPB + 0x460, 0);
	int zero = 0;
	(void)sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &zero, sizeof(zero));
	step("CTL0 command mode for INTF1 with both mixers and DSC");
	wr(M_CTL0 + 0x000, 0x01000005u);
	wr(M_CTL0 + 0x004, 0x01000028u);
	wr(M_CTL0 + 0x014, 0x00020000u);
	wr(M_CTL0 + 0x0e4, 0);
	wr(M_CTL0 + 0x0e8, 3);
	wr(M_CTL0 + 0x0f4, 2);
	wr(M_CTL0 + 0x134, 2);
	step("LM0 / VIG0 back to the panel's left half (720x3120 at 0x9c000000, stride 5760)");
	wr(M_LM0 + 4, 0x0c3002d0u);
	wr(M_VIG0 + 0x00, 0x0c3002d0u);
	wr(M_VIG0 + 0x08, 0);
	wr(M_VIG0 + 0x0c, 0x0c3002d0u);
	wr(M_VIG0 + 0x10, 0);
	wr(M_VIG0 + 0x14, 0x9c000000u);
	wr(M_VIG0 + 0x24, 0x1680);
	for (unsigned c = 0; c < 3; c++)
		wr(M_VIG0 + 0x108 + 0x10 * c, 0x0c3002d0u);
	step("DSC back: PP0/PP1 DSC mode on, PP0 out swap, DSC0/1 on and bound to PP0/PP1");
	wr(M_PP0 + 0x0c8, 0x0006c688u);
	wr(M_PP0 + 0x0a0, 1);
	wr(M_PP1 + 0x0a0, 1);
	wr(MDPB + 0x81800, 0);
	wr(MDPB + 0x81804, 1);
	wr(MDPB + 0x80000, 3);
	wr(MDPB + 0x80400, 3);
	step("INTF1: fed from PINGPONG0, tear check back on");
	wr(M_INTF1 + 0x25c, 0);
	wr(M_INTF1 + 0x288, 0x00180066u);
	wr(M_INTF1 + 0x284, 1);
	step("CTL0 flush (INTF0+INTF1, DSC, VIG0/VIG1, LM0/LM1, CTL), then INTF1 autorefresh on");
	wr(M_CTL0 + 0x110, 3);
	wr(M_CTL0 + 0x104, 3);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 22) | (1u << 17) | (1u << 7) | (1u << 6) | 3u);
	usleep(20000);
	wr(M_INTF1 + 0x2b4, 0x80000001u);
	usleep(200000);
	mdp_dump("panel back");
	uint32_t l1 = rd(M_INTF1 + 0x2b0) & 0xffff;
	usleep(30000);
	say("  INTF1 line count %u -> %u (moving = the panel is being refreshed again); CTL0 flush %08x", l1,
	    rd(M_INTF1 + 0x2b0) & 0xffff, rd(M_CTL0 + 0x018));
	say("  the panel should show the desktop again (the kernel draws to it with kern.sweet_fb_dp_on=0)");
	return 0;
}

/* dpaux kick: command mode moves a frame on CTL START; autorefresh repeats it once a frame has started */
static int panel_kick(void)
{
	if (rd(M_CTL0 + 0x0f4) != 2 || rd(M_CTL0 + 0x014) != 0x00020000u) {
		say("  CTL0 is not in the panel's command mode (run dpaux panel first)");
		return 1;
	}
	for (unsigned t = 0; t < 3; t++) {
		char w[64];
		snprintf(w, sizeof(w), "try %u: autorefresh off, CTL0 START, autorefresh on", t + 1);
		step(w);
		wr(M_INTF1 + 0x2b4, 0);
		usleep(20000);
		wr(M_CTL0 + 0x018, (1u << 31) | (1u << 22) | (1u << 17) | (1u << 7) | (1u << 6) | 3u);
		usleep(5000);
		wr(M_CTL0 + 0x01c, 1);
		usleep(40000);
		wr(M_INTF1 + 0x2b4, 0x80000001u);
		uint32_t a = rd(M_INTF1 + 0x2b0) & 0xffff;
		usleep(30000);
		uint32_t b = rd(M_INTF1 + 0x2b0) & 0xffff;
		usleep(30000);
		uint32_t c = rd(M_INTF1 + 0x2b0) & 0xffff;
		say("  INTF1 line %u -> %u -> %u, CTL0 start %08x flush %08x, MDP INTR %08x", a, b, c, rd(M_CTL0 + 0x01c),
		    rd(M_CTL0 + 0x018), rd(MDPB + 0x014));
		if (a != b || b != c) {
			say("  the panel is being refreshed again");
			return 0;
		}
	}
	say("  still not moving");
	return 1;
}

/* dpaux panelfix: CTL0 stuck (flush 804200c3, START pending) and INTF1's tear-check line counter frozen at 5216 = no TE
 * pulse from the panel since autorefresh went off. 1: CTL0 SW reset + the panel path again; 2: if still frozen, INTF1
 * tear check on the MDP's internal vsync (SYNC_CONFIG_VSYNC bit 20 external TE off; bit 19 counter on; count 0x66 of the
 * 19.2 MHz vsync clock = 188235 lines/s -> SYNC_CONFIG_HEIGHT 3137 for 60 Hz), then START + autorefresh */
static bool intf1_moving(const char *when)
{
	uint32_t a = rd(M_INTF1 + 0x2b0) & 0xffff;
	usleep(25000);
	uint32_t b = rd(M_INTF1 + 0x2b0) & 0xffff;
	usleep(25000);
	uint32_t c = rd(M_INTF1 + 0x2b0) & 0xffff;
	say("  [%s] INTF1 line %u -> %u -> %u | CTL0 flush %08x start %08x | tear %08x %08x %08x %08x autorefresh %08x | INTR %08x",
	    when, a, b, c, rd(M_CTL0 + 0x018), rd(M_CTL0 + 0x01c), rd(M_INTF1 + 0x284), rd(M_INTF1 + 0x288), rd(M_INTF1 + 0x28c),
	    rd(M_INTF1 + 0x294), rd(M_INTF1 + 0x2b4), rd(MDPB + 0x014));
	return a != b || b != c;
}

static int panel_fix(void)
{
	step("read only: INTF1 tear check block now");
	for (unsigned o = 0x280; o < 0x2c0; o += 0x10)
		say("  INTF1 +%03x: %08x %08x %08x %08x", o, rd(M_INTF1 + o), rd(M_INTF1 + o + 4), rd(M_INTF1 + o + 8),
		    rd(M_INTF1 + o + 12));
	intf1_moving("start");
	step("1: autorefresh off, CTL0 SW reset (drops the stuck flush/start), the panel path programmed again");
	wr(M_INTF1 + 0x2b4, 0);
	usleep(20000);
	wr(M_CTL0 + 0x030, 1);
	bool rst = wait_clear(M_CTL0 + 0x030, 1u, 20000);
	say("  CTL0 SW reset %s; flush %08x start %08x", rst ? "done" : "did not clear", rd(M_CTL0 + 0x018), rd(M_CTL0 + 0x01c));
	panel_back();
	usleep(100000);
	if (intf1_moving("after reset, panel TE")) {
		say("  the panel's TE is back: the panel is refreshing");
		return 0;
	}
	step("2: tear check on the MDP's internal vsync (panel TE ignored), START, autorefresh");
	wr(M_INTF1 + 0x2b4, 0);
	wr(M_INTF1 + 0x284, 0);
	wr(M_INTF1 + 0x288, (1u << 19) | 0x66u);                /* counter on, internal vsync, count 0x66 */
	wr(M_INTF1 + 0x28c, 3137);                               /* SYNC_CONFIG_HEIGHT: ~60 Hz */
	wr(M_INTF1 + 0x294, 3120);                               /* VSYNC_INIT_VAL */
	wr(M_INTF1 + 0x284, 1);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 22) | (1u << 17) | (1u << 7) | (1u << 6) | 3u);
	usleep(5000);
	wr(M_CTL0 + 0x01c, 1);
	usleep(40000);
	wr(M_INTF1 + 0x2b4, 0x80000001u);
	usleep(100000);
	if (intf1_moving("internal vsync")) {
		say("  refreshing on the internal vsync: the panel should show the desktop (may tear slightly)");
		return 0;
	}
	step("3: tear check off entirely, START per frame by hand 30 times (does a frame reach the panel at all?)");
	wr(M_INTF1 + 0x2b4, 0);
	wr(M_INTF1 + 0x284, 0);
	for (unsigned i = 0; i < 30; i++) {
		wr(M_CTL0 + 0x018, (1u << 17) | (1u << 7) | (1u << 6) | 3u);
		wr(M_CTL0 + 0x01c, 1);
		usleep(33000);
	}
	intf1_moving("manual starts");
	say("  CTL0 start %08x flush %08x INTR %08x: if START stays 1, the DSI side is not taking frames", rd(M_CTL0 + 0x01c),
	    rd(M_CTL0 + 0x018), rd(MDPB + 0x014));
	return 1;
}

/* dpaux dscreset: panel refreshing again but DSC garbage over most of each frame; restart both encoders between
 * frames (autorefresh off, encoders + PP DSC off with a flush, a frame's wait, back on with a flush, autorefresh on) */
static int dsc_reset(void)
{
	if (rd(M_CTL0 + 0x0f4) != 2) {
		say("  CTL0 is not on the panel (run dpaux panelfix first)");
		return 1;
	}
	step("LM0/INTF0 MISR off; autorefresh off");
	wr(M_LM0 + 0x310, 0);
	wr(M_INTF0 + 0x180, 0);
	wr(M_INTF1 + 0x2b4, 0);
	usleep(40000);
	say("  DSC0 %08x %08x ctl %08x | DSC1 %08x %08x ctl %08x | PP0 dsc %08x swap %08x in %08x | PP1 dsc %08x swap %08x in %08x",
	    rd(MDPB + 0x80000), rd(MDPB + 0x80004), rd(MDPB + 0x81800), rd(MDPB + 0x80400), rd(MDPB + 0x80404), rd(MDPB + 0x81804),
	    rd(M_PP0 + 0xa0), rd(M_PP0 + 0xc8), rd(M_PP0 + 0xac), rd(M_PP1 + 0xa0), rd(M_PP1 + 0xc8), rd(M_PP1 + 0xac));
	step("encoders off (PP DSC off, COMMON_MODE 0), DSC flush");
	wr(M_PP0 + 0xa0, 0);
	wr(M_PP1 + 0xa0, 0);
	wr(MDPB + 0x80000, 0);
	wr(MDPB + 0x80400, 0);
	wr(M_CTL0 + 0x104, 3);
	wr(M_CTL0 + 0x018, (1u << 22) | (1u << 17));
	usleep(40000);
	step("encoders back (COMMON_MODE 3, PP DSC on), DSC + pipe + mixer + CTL flush, START, autorefresh on");
	wr(MDPB + 0x80000, 3);
	wr(MDPB + 0x80400, 3);
	wr(M_PP0 + 0xa0, 1);
	wr(M_PP1 + 0xa0, 1);
	wr(M_CTL0 + 0x104, 3);
	wr(M_CTL0 + 0x110, 2);
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 22) | (1u << 17) | (1u << 7) | (1u << 6) | 3u);
	usleep(5000);
	wr(M_CTL0 + 0x01c, 1);
	usleep(40000);
	wr(M_INTF1 + 0x2b4, 0x80000001u);
	usleep(100000);
	intf1_moving("dsc reset");
	pause_watch("is the panel clean now?", 3);
	return 0;
}

/* dpaux pps: the panel's own DSC resync, qcom,mdss-dsi-timing-switch-command of timing@0 (1440x3120) in the phone's
 * kernel dts 19863/dsi-panel-samsung_oneplus_dsc.dtsi (HS mode, no sleep): F0 5A 5A, compression mode 01, C3 00, CASET,
 * PASET, the PPS (DCS 0x0a, 89 bytes), 53 20 (60 Hz), F0 A5 A5. Sent the way the kernel sends its 90 Hz command
 * (SweetFramebuffer.cpp sweet_fb_panel_90hz): DSI0 0x0ae94000, embedded-header DMA from 0x9d124000, software trigger,
 * CMD_DMA_DONE (INTR_CTRL bit 0). One packet per DMA. */
#define DSI0            0x0ae94000ull
#define DSI_BUF         0x9d124000ull

static bool dsi_send(uint8_t dt, const uint8_t *p, unsigned n, bool hs)
{
	uint32_t words[32];
	unsigned nw = 0;
	if (dt == 0x29 || dt == 0x39) {
		words[nw++] = 0xc0000000u | (uint32_t)dt << 16 | n;
		for (unsigned i = 0; i < n; i += 4) {
			uint32_t w = 0xffffffffu;
			for (unsigned j = 0; j < 4 && i + j < n; j++)
				w = (w & ~(0xffu << (8 * j))) | (uint32_t)p[i + j] << (8 * j);
			words[nw++] = w;
		}
	} else {
		words[nw++] = 0x80000000u | (uint32_t)dt << 16 | (n > 1 ? (uint32_t)p[1] << 8 : 0) | (n > 0 ? p[0] : 0);
	}
	for (unsigned i = 0; i < nw; i++)
		wr(DSI_BUF + 4 * i, words[i]);
	uint32_t dma = rd(DSI0 + 0x03c), trig = rd(DSI0 + 0x084);
	wr(DSI0 + 0x110, rd(DSI0 + 0x110) | 1u);
	wr(DSI0 + 0x03c, (dma & ~((1u << 31) | (1u << 30) | (1u << 26))) | (1u << 28) | (hs ? 0 : (1u << 26)));
	if ((trig & 7) != 4)
		wr(DSI0 + 0x084, (trig & ~7u) | 4u);
	wr(DSI0 + 0x048, (uint32_t)DSI_BUF);
	wr(DSI0 + 0x04c, 4 * nw);
	wr(DSI0 + 0x090, 1);
	bool done = false;
	for (unsigned i = 0; i < 500 && !(done = (rd(DSI0 + 0x110) & 1u) != 0); i++)
		usleep(200);
	wr(DSI0 + 0x110, rd(DSI0 + 0x110) | 1u);
	if ((trig & 7) != 4)
		wr(DSI0 + 0x084, trig);
	wr(DSI0 + 0x03c, dma);
	say("  DSI type %02x len %u (%u words, first %08x): %s", dt, n, nw, words[0], done ? "sent" : "NO CMD_DMA_DONE in 100 ms");
	return done;
}

static int panel_pps(void)
{
	uint32_t ver = rd(DSI0), ctrl = rd(DSI0 + 0x004);
	say("  DSI0 version %08x CTRL %08x DMA_CTRL %08x TRIG %08x", ver, ctrl, rd(DSI0 + 0x03c), rd(DSI0 + 0x084));
	if ((ver >> 24) != 0x20 || !(ctrl & 1) || !(ctrl & 4)) {
		say("  DSI0 not as the kernel probed it: stopping");
		return 1;
	}
	static const uint8_t unlock[] = { 0xf0, 0x5a, 0x5a }, lock[] = { 0xf0, 0xa5, 0xa5 }, dsc[] = { 0x01 },
	    scaler[] = { 0xc3, 0x00 }, caset[] = { 0x2a, 0x00, 0x00, 0x05, 0x9f }, paset[] = { 0x2b, 0x00, 0x00, 0x0c, 0x2f },
	    hz60[] = { 0x53, 0x20 };
	static const uint8_t pps[90] = { 0x0a,
		0x10, 0x00, 0x00, 0x89, 0x30, 0x80, 0x0c, 0x30, 0x05, 0xa0, 0x00, 0x41, 0x02, 0xd0, 0x02, 0xd0,
		0x02, 0x00, 0x02, 0xc2, 0x00, 0x20, 0x06, 0x58, 0x00, 0x0a, 0x00, 0x0f, 0x01, 0xe0, 0x01, 0x2d,
		0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
		0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
		0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xb6,
		0x2a, 0xf4, 0x2a, 0xf4, 0x4b, 0x34, 0x63, 0x74, 0x00 };
	step("panel refresh paused (INTF1 autorefresh off)");
	wr(M_INTF1 + 0x2b4, 0);
	usleep(40000);
	step("the panel's DSC resync (timing-switch-command), HS mode");
	bool ok = dsi_send(0x29, unlock, sizeof(unlock), true);
	ok = dsi_send(0x07, dsc, sizeof(dsc), true) && ok;
	ok = dsi_send(0x15, scaler, sizeof(scaler), true) && ok;
	ok = dsi_send(0x29, caset, sizeof(caset), true) && ok;
	ok = dsi_send(0x29, paset, sizeof(paset), true) && ok;
	ok = dsi_send(0x39, pps, sizeof(pps), true) && ok;
	ok = dsi_send(0x15, hz60, sizeof(hz60), true) && ok;
	ok = dsi_send(0x29, lock, sizeof(lock), true) && ok;
	step("refresh back: CTL0 flush + START, INTF1 autorefresh on");
	wr(M_CTL0 + 0x018, (1u << 31) | (1u << 22) | (1u << 17) | (1u << 7) | (1u << 6) | 3u);
	usleep(5000);
	wr(M_CTL0 + 0x01c, 1);
	usleep(40000);
	wr(M_INTF1 + 0x2b4, 0x80000001u);
	usleep(100000);
	intf1_moving("after resync");
	say("  %s; the panel ran at 60 Hz after this (the kernel's 90 Hz is DCS 53 30)", ok ? "all 8 packets sent" :
	    "some packets not confirmed");
	return ok ? 0 : 1;
}

/* dpaux dsidump: read only, DSI0 0x000-0x1ff (status, FIFO, error, INTR_CTRL, DMA, trigger) and the command buffer */
static int dsi_dump(void)
{
	for (unsigned o = 0; o < 0x200; o += 0x20)
		say("  DSI0 +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", o, rd(DSI0 + o), rd(DSI0 + o + 4), rd(DSI0 + o + 8),
		    rd(DSI0 + o + 12), rd(DSI0 + o + 16), rd(DSI0 + o + 20), rd(DSI0 + o + 24), rd(DSI0 + o + 28));
	say("  buffer 0x9d124000: %08x %08x %08x %08x %08x %08x %08x %08x", rd(DSI_BUF), rd(DSI_BUF + 4), rd(DSI_BUF + 8),
	    rd(DSI_BUF + 12), rd(DSI_BUF + 16), rd(DSI_BUF + 20), rd(DSI_BUF + 24), rd(DSI_BUF + 28));
	return 0;
}

/* dpaux dock / undock (2026-12-09, after the night's runs wedged the MDP by reconfiguring the panel path mid-frame):
 * the panel's path (CTL0, LM0/1, VIG0/1, DSC0/1, PP0/1, INTF1) is never written except INTF1's autorefresh, which is
 * stopped at a frame boundary (DSI0 STATUS 0x008 bits 0-2 idle, CTL0 FLUSH 0) and started again on undock. DP has its
 * own path: CTL1 -> LM2 -> PP2 -> INTF0 with DMA0 (Qualcomm SDE order: program, flush, timing engine on). */
static bool o_dock;
static bool g_panel_paused;                             /* undock restarts the panel only if this run paused it */
static int o_after = -1;                                   /* dock after=N: stages 1..N, then undock (bisect) */
static int undock(void);

static bool bisect_stop(int stage, const char *what)
{
	if (o_after != stage)
		return false;
	say("== bisect: stopped after stage %d (%s); undock now", stage, what);
	int r = undock();
	say("== bisect result after stage %d: the panel %s", stage, r == 0 ? "CAME BACK (the fault is later)" :
	    "did NOT come back (the fault is this stage or earlier)");
	return true;
}

static bool panel_pause(void)
{
	step("panel paused at a frame boundary: INTF1 autorefresh off, wait for DSI idle and CTL0 flush 0");
	g_panel_paused = true;
	uint32_t ar = rd(M_INTF1 + 0x2b4);
	wr(M_INTF1 + 0x2b4, 0);
	unsigned t;
	uint32_t st = 0, fl = 0;
	for (t = 0; t < 200; t++) {
		st = rd(DSI0 + 0x008);
		fl = rd(M_CTL0 + 0x018);
		if (!(st & 7u) && !fl)
			break;
		usleep(1000);
	}
	say("  autorefresh was %08x; after %u ms: DSI STATUS %08x CTL0 flush %08x start %08x INTF1 line %u -> %s", ar, t, st, fl,
	    rd(M_CTL0 + 0x01c), rd(M_INTF1 + 0x2b0) & 0xffff, (!(st & 7u) && !fl) ? "idle" : "NOT idle");
	return !(st & 7u) && !fl;
}

static bool panel_resume(void)
{
	step("panel resumed: one CTL0 START with autorefresh off, wait for that frame, then autorefresh on");
	wr(M_INTF1 + 0x2b4, 0);
	wr(M_CTL0 + 0x01c, 1);
	unsigned t;
	uint32_t st = 0;
	for (t = 0; t < 100; t++) {
		usleep(1000);
		st = rd(DSI0 + 0x008);
		if (!(rd(M_CTL0 + 0x01c) & 1u) && !(st & 7u))
			break;
	}
	say("  first frame: %s after %u ms (CTL0 start %08x, DSI STATUS %08x, INTF1 line %u)", t < 100 ? "done" : "NOT done", t,
	    rd(M_CTL0 + 0x01c), st, rd(M_INTF1 + 0x2b0) & 0xffff);
	wr(M_INTF1 + 0x2b4, 0x80000001u);
	usleep(100000);
	bool mv = intf1_moving("panel");
	say("  DSI STATUS %08x; panel %s", rd(DSI0 + 0x008), mv ? "refreshing" : "NOT refreshing");
	return mv;
}

static bool o_fine, o_force, o_cmdkick, o_nopause, o_sweep, o_ctltest, o_nom3d, o_mdssreset;
static uint32_t base_2b0, base_dsi00c;

static void fine_base(void)
{
	base_2b0 = rd(MDPB + 0x2b0);
	base_dsi00c = rd(DSI0 + 0x00c);
	say("  baseline: TOP +2b0 %08x, DSI0 FIFO +00c %08x, VBIF +204 %08x, INTR %08x", base_2b0, base_dsi00c,
	    rd(0x0aeb0204ull), rd(MDPB + 0x014));
}

/* run 2026-12-09: TOP +2b0 and VBIF +204 differ between a paused and a refreshing panel, so they only mean something
 * compared paused to paused. Each part: the panel runs for 6 s (the user watches it and moves the mouse), then it is
 * paused again and the paused readings are compared with the baseline. Never stops on its own: the eyes decide. */
static bool fine_check(const char *part)
{
	if (!o_fine)
		return false;
	if (!o_nopause)
		panel_resume();
	say(" ");
	say(">>>>>> LOOK NOW: part %s, the panel runs for 6 s: move the mouse, watch for the strip / freeze <<<<<<", part);
	sleep(6);
	say(">>>>>> end of part %s <<<<<<", part);
	bool idle = o_nopause ? true : panel_pause();
	uint32_t t = rd(MDPB + 0x2b0), d = rd(DSI0 + 0x00c), vb = rd(0x0aeb0204ull);
	say("== fine %s (paused%s): TOP +2b0 %08x (base %08x), DSI0 FIFO %08x (base %08x), VBIF +204 %08x, INTR %08x", part,
	    idle ? "" : ", NOT idle", t, base_2b0, d, base_dsi00c, vb, rd(MDPB + 0x014));
	return false;
}

/* with the panel never paused (nopause) the DP side can be poked live; each try clears INTF0's underrun/vsync bits and
 * samples them 50 ms later, with DMA0's fetch (VBIF xin1 idle = +204 bit 17, TOP clk status +2b0 bit 8) and LM2 */
static bool dp_sample(const char *what)
{
	wr(MDPB + 0x018, 0x03000000u);
	usleep(50000);
	uint32_t st = rd(MDPB + 0x014);
	say("  [%s] INTR %08x underrun %s | VBIF +204 %08x (DMA0 xin1 %s) | TOP +2b0 %08x | CTL1 flush %08x | INTF0 frame %u line %u",
	    what, st, (st >> 24) & 1 ? "YES" : "no", rd(0x0aeb0204ull), (rd(0x0aeb0204ull) >> 17) & 1 ? "idle" : "FETCHING",
	    rd(MDPB + 0x2b0), rd(M_CTL1 + 0x018), rd(M_INTF0 + 0x0ac), rd(M_INTF0 + 0x0b0));
	return !((st >> 24) & 1);
}

static void live_tries(void)
{
	if (!o_nopause)
		return;
	step("live tries on the running DP path (the panel is never touched)");
	say("  INTF0 regs: 000 %08x 004 %08x 008 %08x 00c %08x 010 %08x 014 %08x 01c %08x 024 %08x", rd(M_INTF0), rd(M_INTF0 + 4),
	    rd(M_INTF0 + 8), rd(M_INTF0 + 0xc), rd(M_INTF0 + 0x10), rd(M_INTF0 + 0x14), rd(M_INTF0 + 0x1c), rd(M_INTF0 + 0x24));
	say("  INTF0 regs: 02c %08x 034 %08x 03c %08x 040 %08x 050 %08x 060 %08x 090 %08x 0a8 %08x 25c %08x", rd(M_INTF0 + 0x2c),
	    rd(M_INTF0 + 0x34), rd(M_INTF0 + 0x3c), rd(M_INTF0 + 0x40), rd(M_INTF0 + 0x50), rd(M_INTF0 + 0x60), rd(M_INTF0 + 0x90),
	    rd(M_INTF0 + 0xa8), rd(M_INTF0 + 0x25c));
	say("  LM2 00 %08x 04 %08x 08 %08x | PP2 00 %08x 04 %08x a0 %08x | DMA0 00 %08x 14 %08x 24 %08x 30 %08x 38 %08x",
	    rd(M_LM2), rd(M_LM2 + 4), rd(M_LM2 + 8), rd(M_PP2), rd(M_PP2 + 4), rd(M_PP2 + 0xa0), rd(M_DMA0), rd(M_DMA0 + 0x14),
	    rd(M_DMA0 + 0x24), rd(M_DMA0 + 0x30), rd(M_DMA0 + 0x38));
	say("  CTL1: 000-014 %08x %08x %08x %08x %08x %08x | 0e4 %08x 0e8 %08x 0f4 %08x 0fc %08x 100 %08x 110 %08x 134 %08x",
	    rd(M_CTL1), rd(M_CTL1 + 4), rd(M_CTL1 + 8), rd(M_CTL1 + 0xc), rd(M_CTL1 + 0x10), rd(M_CTL1 + 0x14), rd(M_CTL1 + 0xe4),
	    rd(M_CTL1 + 0xe8), rd(M_CTL1 + 0xf4), rd(M_CTL1 + 0xfc), rd(M_CTL1 + 0x100), rd(M_CTL1 + 0x110), rd(M_CTL1 + 0x134));
	if (dp_sample("as set up"))
		return;
	say("  try A: CTL1 START once more (INTF0 running)");
	wr(M_CTL1 + 0x01c, 1);
	if (dp_sample("after START"))
		return;
	say("  try B: full CTL1 flush again (incl. merge3d), wait two frames");
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 11) | (1u << 8));
	usleep(40000);
	if (dp_sample("after re-flush"))
		return;
	say("  try C: LM2 border only (DMA0 off the mixer): does LM2/PP2 reach INTF0 at all?");
	wr(M_CTL1 + 0x008, 0x01000000u);
	wr(M_CTL1 + 0x018, (1u << 17) | (1u << 8));
	usleep(40000);
	bool c = dp_sample("border only");
	say("  -> %s", c ? "border-only path WORKS: the fault is DMA0's fetch" : "even border-only underruns: the fault is CTL1/LM2/PP2/INTF0 wiring");
	wr(M_CTL1 + 0x008, 0x01000000u | (1u << 18));
	wr(M_CTL1 + 0x018, (1u << 17) | (1u << 11) | (1u << 8));
	usleep(40000);
	(void)dp_sample("DMA0 back on");
}

/* sweep (2026-12-09: even LM2 border-only underran, LM2 MISR never completed a frame): which CTL / LM / PP combination
 * actually drives INTF0? LM0/1 and PP0/1 are the panel's and are skipped. Each combo: INTF0 off, the old CTL emptied,
 * the new one reset and set up border-only, START, INTF0 on; then LM MISR (ctrl bit 9 = a frame completed) and the
 * INTF0 underrun bit after a clear. */
static void sweep_combos(const struct vmode *m)
{
	uint32_t sz = (uint32_t)m->va << 16 | m->ha;
	step("sweep: CTL1/CTL2 x LM2..LM5 (PP2..PP5), border only, which one feeds INTF0");
	wr(M_INTF0 + 0x000, 0);
	usleep(30000);
	wr(MDPB + 0x018, 0x03000000u);
	say("  INTR clear check with INTF0 off: %08x (bits 24/25 should be 0)", rd(MDPB + 0x014));
	static const unsigned lmflush[6] = { 6, 7, 8, 9, 10, 20 };
	uint64_t prev = 0;
	unsigned prevlm = 0;
	for (unsigned ctl = 1; ctl <= 2; ctl++) {
		for (unsigned lm = 2; lm <= 5; lm++) {
			uint64_t C = MDPB + 0x1000 + 0x200ull * ctl, L = MDPB + 0x44000 + 0x1000ull * lm;
			uint64_t P = MDPB + 0x70000 + 0x800ull * lm, M3 = MDPB + 0x83000 + 0x100ull * (lm / 2);
			wr(M_INTF0 + 0x000, 0);
			usleep(30000);
			if (prev) {
				wr(prev + (prevlm == 5 ? 0x024 : 4 * prevlm), 0);
				wr(prev + 0x0f4, 0);
				wr(prev + 0x110, 1);
				wr(prev + 0x018, (1u << 31) | (1u << 17) | (1u << lmflush[prevlm]));
				wr(prev + 0x01c, 1);
				usleep(5000);
			}
			wr(C + 0x030, 1);
			(void)wait_clear(C + 0x030, 1u, 20000);
			for (unsigned i = 0; i < 6; i++)
				wr(C + (i == 5 ? 0x024 : 4 * i), 0);
			wr(L + 0x04, sz);
			wr(L + 0x00, 0);
			wr(L + 0x08, 0xff);                         /* border colour: not black, so the TV shows it */
			wr(L + 0x10, 0);
			wr(P + 0x00, 0);
			wr(P + 0xa0, 0);
			wr(M3 + 0x004, 0);
			wr(M3 + 0x000, 0);
			wr(C + (lm == 5 ? 0x024 : 4 * lm), 0x01000000u);
			wr(C + 0x014, 0);
			wr(C + 0x0f4, 1);
			wr(C + 0x134, 0);
			wr(C + 0x110, 1);
			wr(C + 0x100, 1u << (lm / 2));
			wr(C + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << lmflush[lm]));
			wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | lm);
			wr(C + 0x01c, 1);
			usleep(5000);
			uint32_t fl = rd(C + 0x018);
			wr(M_INTF0 + 0x000, 1);
			usleep(100000);
			wr(L + 0x310, 1u << 10);
			wr(L + 0x310, (1u << 31) | (1u << 8) | 1u);
			wr(MDPB + 0x018, 0x03000000u);
			usleep(80000);
			uint32_t st = rd(MDPB + 0x014), mc = rd(L + 0x310);
			say("  CTL%u LM%u PP%u: flush after START %08x | LM misr ctrl %08x sig %08x%s | INTR %08x underrun %s | frame %u",
			    ctl, lm, lm, fl, mc, rd(L + 0x314), (mc >> 9) & 1 ? " (FRAME DONE)" : "", st, (st >> 24) & 1 ? "YES" : "no",
			    rd(M_INTF0 + 0x0ac));
			prev = C;
			prevlm = lm;
		}
	}
	wr(M_INTF0 + 0x000, 0);
	usleep(30000);
	if (prev) {
		wr(prev + (prevlm == 5 ? 0x024 : 4 * prevlm), 0);
		wr(prev + 0x0f4, 0);
		wr(prev + 0x110, 1);
		wr(prev + 0x018, (1u << 31) | (1u << 17) | (1u << lmflush[prevlm]));
		wr(prev + 0x01c, 1);
	}
	wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | 0xfu);
}

/* ctltest (2026-12-09 dump: CTL1 +0x094 had collected every flush bit ever written (80920700) while CTL0's is 0, and
 * no LM ever completed a frame for INTF0): does CTL1 ever see a frame start? Each try prints CTL1 flush, +094, LM2 MISR
 * (ctrl bit 9 = frame done), INTF0 MISR and status, the underrun bit after a clear. */
static void ctl_probe(const char *what)
{
	say(">>> TV: %s (3 s) <<<", what);
	sleep(3);
	wr(M_LM2 + 0x310, 1u << 10);
	wr(M_LM2 + 0x310, (1u << 31) | (1u << 8) | 1u);
	wr(M_INTF0 + 0x180, 1u << 10);
	wr(M_INTF0 + 0x180, (1u << 31) | (1u << 8) | 1u);
	wr(MDPB + 0x018, 0x03000000u);
	usleep(80000);
	uint32_t st = rd(MDPB + 0x014), lm = rd(M_LM2 + 0x310), im = rd(M_INTF0 + 0x180);
	say("  [%s] CTL1 flush %08x +094 %08x top %08x master %08x | LM2 misr %08x%s | INTF0 misr %08x %08x%s status %08x | underrun %s"
	    " frame %u", what, rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x094), rd(M_CTL1 + 0x014), rd(M_CTL1 + 0x134), lm,
	    (lm >> 9) & 1 ? " DONE" : "", im, rd(M_INTF0 + 0x184), (im >> 9) & 1 ? " DONE" : "", rd(M_INTF0 + 0x26c),
	    (st >> 24) & 1 ? "YES" : "no", rd(M_INTF0 + 0x0ac));
}

static void ctl_tests(void)
{
	step("ctltest: what does CTL1 need to see INTF0's frames");
	wr(M_CTL1 + 0x008, 0x01000000u);                        /* LM2 border only for all tries */
	wr(M_LM2 + 0x08, 0xff);
	wr(M_CTL1 + 0x018, (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	ctl_probe("A border only, running");
	say("  try B: INTF_MASTER = INTF0 (the bootloader sets INTF_MASTER on CTL0 even with one INTF)");
	wr(M_CTL1 + 0x134, 1);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	ctl_probe("B master");
	say("  try C: INTF0 off, flush with the INTF idle, INTF0 on again");
	wr(M_INTF0 + 0x000, 0);
	usleep(40000);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
	usleep(5000);
	say("  with INTF0 off: CTL1 flush %08x +094 %08x", rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x094));
	wr(M_INTF0 + 0x000, 1);
	usleep(50000);
	ctl_probe("C re-enabled");
	say("  try D: CTL1 in command mode + START (one frame pushed through LM2/PP2, does LM2 complete it?)");
	wr(M_CTL1 + 0x014, 1u << 17);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	usleep(20000);
	ctl_probe("D cmd START");
	wr(M_CTL1 + 0x01c, 1);
	usleep(20000);
	ctl_probe("D cmd START 2");
	wr(M_CTL1 + 0x014, 0);
	wr(M_CTL1 + 0x018, 1u << 17);
	wr(M_CTL1 + 0x01c, 1);
	ctl_probe("D back to video");
	say("  try E: CTL1 SW reset with everything set, flush, START");
	wr(M_INTF0 + 0x000, 0);
	usleep(40000);
	wr(M_CTL1 + 0x030, 1);
	(void)wait_clear(M_CTL1 + 0x030, 1u, 20000);
	say("  after reset: +094 %08x", rd(M_CTL1 + 0x094));
	wr(M_CTL1 + 0x008, 0x01000000u);
	wr(M_CTL1 + 0x014, 0);
	wr(M_CTL1 + 0x0f4, 1);
	wr(M_CTL1 + 0x134, 1);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	usleep(5000);
	wr(M_INTF0 + 0x000, 1);
	usleep(50000);
	ctl_probe("E after reset");
	say("  try F: INTF0 off, CTL1 command mode with NO interface: LM2 -> PP2 only, START (does LM2 run at all?)");
	wr(M_INTF0 + 0x000, 0);
	usleep(40000);
	wr(M_CTL1 + 0x0f4, 0);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x014, 1u << 17);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
	wr(MDPB + 0x018, 1u << 10);
	wr(M_LM2 + 0x310, 1u << 10);
	wr(M_LM2 + 0x310, (1u << 31) | (1u << 8) | 1u);
	wr(M_CTL1 + 0x01c, 1);
	usleep(50000);
	uint32_t lmf = rd(M_LM2 + 0x310);
	say("  [F] CTL1 flush %08x start %08x +094 %08x | LM2 misr %08x %08x%s | INTR %08x (bit 10 = PP2 done%s)",
	    rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x01c), rd(M_CTL1 + 0x094), lmf, rd(M_LM2 + 0x314), (lmf >> 9) & 1 ? " DONE" : "",
	    rd(MDPB + 0x014), (rd(MDPB + 0x014) >> 10) & 1 ? ": YES" : ": no");
	wr(M_CTL1 + 0x014, 0);
	/* tries G-J: back to video mode with INTF0 + merge-3D active, then one untried knob each */
	wr(M_CTL1 + 0x0f4, 1);
	wr(M_CTL1 + 0x0e4, 1u << 1);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	wr(M_INTF0 + 0x000, 1);
	usleep(50000);
	say("  try G: CTL1 SW reset WHILE INTF0 runs, then set up + flush again");
	wr(M_CTL1 + 0x030, 1);
	(void)wait_clear(M_CTL1 + 0x030, 1u, 20000);
	wr(M_CTL1 + 0x008, 0x01000000u);
	wr(M_CTL1 + 0x014, 0);
	wr(M_CTL1 + 0x0f4, 1);
	wr(M_CTL1 + 0x0e4, 1u << 1);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	ctl_probe("G reset while running");
	say("  try H: CTL_PREPARE (0x0d0) = 1");
	wr(M_CTL1 + 0x0d0, 1);
	ctl_probe("H prepare");
	say("  try I: CTL_SW_RESET_OVERRIDE (0x060) = 1, flush, START");
	wr(M_CTL1 + 0x060, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	ctl_probe("I reset override");
	wr(M_CTL1 + 0x060, 0);
	say("  try J: MDP HW_EVENTS / vsync select / INTF0 TE vsync select (top 0x414 = 0, INTF0 0x280 = 0)");
	wr(M_INTF0 + 0x280, 0);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	ctl_probe("J vsync sel");
	/* 2026-12-09 regdiff + try C: the CTL1/LM2 bits latch on INTF0's vsync, but the INTF0 and merge-3D flushes stay
	 * pending in CTL1 +0x094 forever and INTF0's double-buffered registers (CONFIG, PANEL_FORMAT) never change: INTF0
	 * never acks its flush. INTF1 (panel) keeps CONFIG2 bit 8 (0x100, the reset value) which this tool cleared on INTF0;
	 * INTF1 +0x1c4 is 0x800 where INTF0 reads 0x600. */
	say("  INTF0 1c0-1cc %08x %08x %08x %08x | INTF1 %08x %08x %08x %08x", rd(M_INTF0 + 0x1c0), rd(M_INTF0 + 0x1c4),
	    rd(M_INTF0 + 0x1c8), rd(M_INTF0 + 0x1cc), rd(M_INTF1 + 0x1c0), rd(M_INTF1 + 0x1c4), rd(M_INTF1 + 0x1c8),
	    rd(M_INTF1 + 0x1cc));
	say("  try K: INTF0 CONFIG2 = 0x100 (its reset value, as INTF1 keeps it), INTF flush");
	wr(M_CTL1 + 0x060, 0);
	wr(M_INTF0 + 0x060, 0x100);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	ctl_probe("K cfg2 0x100");
	say("  INTF0 CONFIG %08x PANEL_FORMAT %08x CONFIG2 %08x", rd(M_INTF0 + 0x004), rd(M_INTF0 + 0x090), rd(M_INTF0 + 0x060));
	say("  try L: INTF0 +0x1c4 = 0x800 (as INTF1), INTF flush");
	wr(M_INTF0 + 0x1c4, 0x800);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << 8));
	ctl_probe("L 1c4");
	say("  try M: INTF0 timing off, CTL1 without merge-3D (MERGE_3D_ACTIVE 0, no bit 23), INTF flush, START, timing on");
	wr(M_INTF0 + 0x000, 0);
	usleep(40000);
	wr(M_CTL1 + 0x0e4, 0);
	wr(M_CTL1 + 0x100, 0);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
	wr(M_CTL1 + 0x01c, 1);
	wr(M_INTF0 + 0x000, 1);
	ctl_probe("M no merge3d");
	/* try N: everything now latches (flush 0, +094 0 after K) and CTL1 is idle (+064 = 1) yet LM2 never starts a
	 * frame. MDP TOP 0x3a8-0x3b8 / 0x3d0 look like clock-control banks (the dtsi puts WB's at 0x3b8 bit 24, SSPPs' at
	 * 0x2ac.. bit 0/8; force-on = the field's low bit) with some fields 0 or 4 where the used ones read c: force every
	 * field on, re-flush, START, probe; then restore */
	{
		static const unsigned to[] = { 0x2ac, 0x2b4, 0x2bc, 0x2c4, 0x3a8, 0x3b0, 0x3b8, 0x3d0 };
		uint32_t keep[8];
		say("  try N: MDP TOP clock-control fields forced on (|= 0x01010101)");
		for (unsigned i = 0; i < 8; i++) {
			keep[i] = rd(MDPB + to[i]);
			wr(MDPB + to[i], keep[i] | 0x01010101u);
		}
		say("  TOP 2ac %08x 2b4 %08x 2bc %08x 2c4 %08x 3a8 %08x 3b0 %08x 3b8 %08x 3d0 %08x", rd(MDPB + 0x2ac), rd(MDPB + 0x2b4),
		    rd(MDPB + 0x2bc), rd(MDPB + 0x2c4), rd(MDPB + 0x3a8), rd(MDPB + 0x3b0), rd(MDPB + 0x3b8), rd(MDPB + 0x3d0));
		wr(M_CTL1 + 0x110, 1);
		wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 8));
		wr(M_CTL1 + 0x01c, 1);
		ctl_probe("N clocks forced on");
		say("  CTL1 +064 %08x | CTL0 +064 %08x", rd(M_CTL1 + 0x064), rd(M_CTL0 + 0x064));
		for (unsigned i = 0; i < 8; i++)
			wr(MDPB + to[i], keep[i]);
	}
	say("  CTL1 regs 080-0d4: %08x %08x %08x %08x %08x %08x %08x %08x | 0d0 %08x", rd(M_CTL1 + 0x80), rd(M_CTL1 + 0x84),
	    rd(M_CTL1 + 0x88), rd(M_CTL1 + 0x8c), rd(M_CTL1 + 0x90), rd(M_CTL1 + 0x94), rd(M_CTL1 + 0x98), rd(M_CTL1 + 0x9c),
	    rd(M_CTL1 + 0xd0));
}

/* combos on a wiped MDSS (mdssreset: the panel's CTL0 / LM0 / PP0 are free): any CTL, any LM (its own PP), border
 * only, INTF0. TV holds 3 s per combo. */
static void combo(unsigned ctl, unsigned lm, const struct vmode *m)
{
	static const unsigned lmflush[6] = { 6, 7, 8, 9, 10, 20 };
	uint64_t C = MDPB + 0x1000 + 0x200ull * ctl, L = MDPB + 0x44000 + 0x1000ull * lm;
	uint64_t P = MDPB + 0x70000 + 0x800ull * lm, M3 = MDPB + 0x83000 + 0x100ull * (lm / 2);
	uint32_t sz = (uint32_t)m->va << 16 | m->ha;
	wr(M_INTF0 + 0x000, 0);
	usleep(40000);
	for (unsigned c = 0; c < 3; c++) {                      /* every CTL emptied: one owner of INTF0 */
		uint64_t X = MDPB + 0x1000 + 0x200ull * c;
		for (unsigned i = 0; i < 6; i++)
			wr(X + (i == 5 ? 0x024 : 4 * i), 0);
		wr(X + 0x0f4, 0);
		wr(X + 0x0e4, 0);
		wr(X + 0x0e8, 0);
		wr(X + 0x110, 1);
		wr(X + 0x018, (1u << 31) | (1u << 17) | 0x7c0u | (1u << 20));
		wr(X + 0x01c, 1);
	}
	usleep(20000);
	wr(C + 0x030, 1);
	(void)wait_clear(C + 0x030, 1u, 20000);
	wr(L + 0x04, sz);
	wr(L + 0x00, 0);
	wr(L + 0x08, 0xff);
	wr(L + 0x10, 0);
	wr(P + 0x00, 0);
	wr(P + 0xa0, 0);
	wr(M3 + 0x004, 0);
	wr(M3 + 0x000, 0);
	wr(C + (lm == 5 ? 0x024 : 4 * lm), 0x01000000u);
	wr(C + 0x014, 0);
	wr(C + 0x0f4, 1);
	wr(C + 0x0e4, 1u << (lm / 2));
	wr(C + 0x134, 0);
	wr(C + 0x110, 1);
	wr(C + 0x100, 1u << (lm / 2));
	wr(C + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << lmflush[lm]));
	wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | lm);
	wr(C + 0x01c, 1);
	usleep(5000);
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	wr(L + 0x310, 1u << 10);
	wr(L + 0x310, (1u << 31) | (1u << 8) | 1u);
	wr(MDPB + 0x018, 0x03000000u);
	say(">>> TV: CTL%u LM%u PP%u (3 s) <<<", ctl, lm, lm);
	sleep(3);
	uint32_t st = rd(MDPB + 0x014), mc = rd(L + 0x310);
	say("  [combo CTL%u LM%u PP%u] flush %08x +094 %08x +064 %08x | LM misr %08x %08x%s | underrun %s | frame %u", ctl, lm, lm,
	    rd(C + 0x018), rd(C + 0x094), rd(C + 0x064), mc, rd(L + 0x314), (mc >> 9) & 1 ? " DONE" : "",
	    (st >> 24) & 1 ? "YES" : "no", rd(M_INTF0 + 0x0ac));
}

static void combos_after_reset(const struct vmode *m)
{
	step("combos on the wiped MDSS: which CTL / LM pair feeds INTF0 at all");
	combo(1, 0, m);                                         /* the panel's mixer under CTL1 */
	combo(0, 2, m);                                         /* the panel's CTL driving LM2 */
	combo(0, 0, m);                                         /* the panel's own CTL + mixer, now to INTF0 */
	combo(1, 2, m);                                         /* the failing pair, on clean hardware */
	combo(2, 3, m);
}

/* intf1 test (2026-12-09, mdssreset only: INTF1 is free, DSI clocks still run): the same video-mode pipeline into the
 * panel's INTF1 instead of INTF0. Works there -> the fault is INTF0/DP-specific; fails there too -> video mode itself. */
static void intf_combo(unsigned ctl, unsigned lm, unsigned intf, const struct vmode *m)
{
	static const unsigned lmflush[6] = { 6, 7, 8, 9, 10, 20 };
	uint64_t C = MDPB + 0x1000 + 0x200ull * ctl, L = MDPB + 0x44000 + 0x1000ull * lm;
	uint64_t P = MDPB + 0x70000 + 0x800ull * lm, M3 = MDPB + 0x83000 + 0x100ull * (lm / 2);
	uint64_t I = MDPB + 0x6a000 + 0x800ull * intf;
	unsigned hbp = m->hbp + m->hfp, vbp = m->vbp + m->vfp, hsw = m->hsw, vsw = m->vsw;
	unsigned hp = hsw + hbp + m->ha, vp = vsw + vbp + m->va;
	uint32_t dvs = (vsw + vbp) * hp, dve = vp * hp - 1, hsx = hbp + hsw;
	uint32_t ahctl = (hsx + m->ha - 1) << 16 | hsx, sz = (uint32_t)m->va << 16 | m->ha;
	wr(M_INTF0 + 0x000, 0);
	wr(M_INTF1 + 0x000, 0);
	usleep(40000);
	for (unsigned c = 0; c < 3; c++) {
		uint64_t X = MDPB + 0x1000 + 0x200ull * c;
		for (unsigned i = 0; i < 6; i++)
			wr(X + (i == 5 ? 0x024 : 4 * i), 0);
		wr(X + 0x0f4, 0);
		wr(X + 0x0e4, 0);
		wr(X + 0x0e8, 0);
		wr(X + 0x110, 3);
		wr(X + 0x018, (1u << 31) | (1u << 17) | 0x7c0u | (1u << 20));
		wr(X + 0x01c, 1);
	}
	usleep(20000);
	/* the interface: the same timing as INTF0 gets, tear check off, mux to this PP */
	wr(I + 0x284, 0);
	wr(I + 0x2b4, 0);
	wr(I + 0x008, hp << 16 | hsw);
	wr(I + 0x00c, vp * hp);
	wr(I + 0x014, vsw * hp);
	wr(I + 0x01c, dvs + hsw + hbp);
	wr(I + 0x024, dve);
	wr(I + 0x02c, dvs);
	wr(I + 0x034, dvs + m->va * hp - 1);
	wr(I + 0x03c, ahctl);
	wr(I + 0x040, ahctl);
	wr(I + 0x048, 0xff);
	wr(I + 0x050, 0);
	wr(I + 0x060, 1u << 4);
	wr(I + 0x064, ahctl);
	wr(I + 0x068, ahctl);
	wr(I + 0x090, 0x3fu | (0x21u << 8));
	wr(I + 0x0a8, 3);
	wr(I + 0x25c, (rd(I + 0x25c) & ~0xfu) | lm);
	wr(C + 0x030, 1);
	(void)wait_clear(C + 0x030, 1u, 20000);
	wr(L + 0x04, sz);
	wr(L + 0x00, 0);
	wr(L + 0x08, 0xff);
	wr(L + 0x10, 0);
	wr(P + 0x00, 0);
	wr(P + 0xa0, 0);
	wr(M3 + 0x004, 0);
	wr(M3 + 0x000, 0);
	wr(C + (lm == 5 ? 0x024 : 4 * lm), 0x01000000u);
	wr(C + 0x014, 0);
	wr(C + 0x0f4, 1u << intf);
	wr(C + 0x0e4, 1u << (lm / 2));
	wr(C + 0x134, 0);
	wr(C + 0x110, 1u << intf);
	wr(C + 0x100, 1u << (lm / 2));
	wr(C + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | (1u << lmflush[lm]));
	wr(C + 0x01c, 1);
	usleep(5000);
	wr(I + 0x000, 1);
	usleep(150000);
	wr(L + 0x310, 1u << 10);
	wr(L + 0x310, (1u << 31) | (1u << 8) | 1u);
	wr(MDPB + 0x018, 0xff000000u);
	usleep(300000);
	uint32_t st = rd(MDPB + 0x014), mc = rd(L + 0x310);
	if (intf == 3)
		say("  INTF3 underrun %s vsync %s", (rd(MDPB + 0x014) >> 30) & 1 ? "YES" : "no", (rd(MDPB + 0x014) >> 31) & 1 ? "yes" : "no");
	say("  [CTL%u LM%u PP%u -> INTF%u video] flush %08x +094 %08x +064 %08x | LM misr %08x %08x%s | INTR %08x (INTF0 under %s"
	    " vsync %s, INTF1 under %s vsync %s) | INTF frame %u line %u status %08x", ctl, lm, lm, intf, rd(C + 0x018),
	    rd(C + 0x094), rd(C + 0x064), mc, rd(L + 0x314), (mc >> 9) & 1 ? " DONE" : "", st, (st >> 24) & 1 ? "YES" : "no",
	    (st >> 25) & 1 ? "yes" : "no", (st >> 26) & 1 ? "YES" : "no", (st >> 27) & 1 ? "yes" : "no", rd(I + 0x0ac), rd(I + 0x0b0),
	    rd(I + 0x26c));
	wr(I + 0x000, 0);
	usleep(40000);
}

/* INTF3 (the second DP-type interface, never touched): its pixel clock is DP pixel1 (CBCR DISPCC + 0x2050, RCG
 * assumed at + 0x21c4, the next RCG after pixel0's 0x21ac); copy pixel0's source / M / N / D into it */
static void intf3_clock(void)
{
	const uint64_t r0 = PIXEL_RCG, r1 = DISPCC + 0x21c4;
	say("  pixel1 RCG before: cmd %08x cfg %08x m %08x n %08x d %08x | CBCR %08x", rd(r1), rd(r1 + 4), rd(r1 + 8), rd(r1 + 12),
	    rd(r1 + 16), rd(DISPCC + 0x2050));
	wr(r1 + 8, rd(r0 + 8));
	wr(r1 + 12, rd(r0 + 12));
	wr(r1 + 16, rd(r0 + 16));
	wr(r1 + 4, rd(r0 + 4));
	(void)rcg_update(r1, "pixel1 (copied from pixel0)");
	(void)branch_on(DISPCC + 0x2050, "dp pixel1");
}

static void intf1_tests(const struct vmode *m)
{
	if (o_intf3) {
		step("video mode into INTF3 (the other DP-type interface, pixel1 clock)");
		intf3_clock();
		intf_combo(1, 2, 3, m);
		intf_combo(1, 2, 0, m);
		return;
	}
	step("video mode into INTF1 (the panel's, free after mdssreset) vs INTF0");
	say("  INTF0 TEST_CTL (054) %08x TPG_ENABLE (100) %08x TPG_MAIN (104) %08x CONFIG %08x | INTF1 054 %08x 100 %08x CONFIG %08x",
	    rd(M_INTF0 + 0x054), rd(M_INTF0 + 0x100), rd(M_INTF0 + 0x104), rd(M_INTF0 + 0x004), rd(M_INTF1 + 0x054),
	    rd(M_INTF1 + 0x100), rd(M_INTF1 + 0x004));
	intf_combo(1, 2, 1, m);
	intf_combo(0, 0, 1, m);
	intf_combo(1, 2, 0, m);
	say("  INTF1 after: CONFIG %08x PANEL_FORMAT %08x | INTF0 CONFIG %08x PANEL_FORMAT %08x", rd(M_INTF1 + 0x004),
	    rd(M_INTF1 + 0x090), rd(M_INTF0 + 0x004), rd(M_INTF0 + 0x090));
}

/* wbtest (2026-12-09): CTL1 -> LM2 (border) -> PP2 -> WB2 -> memory, no interface at all (sde_hw_wb.c register
 * layout, ARGB8888 = SSPP format 0x237ff / pattern 0x03020001). WB2 = mdss 0x66000, xin 6. Destination: the kernel's
 * DP buffer 0 (0x9d200000, 1920x1080x4 fits). Done = MDP INTR bit 4 (WB_2_DONE) and the buffer changes. */
#define M_WB2           (MDPB + 0x65000)
static void wb_test(const struct vmode *m)
{
	const uint64_t buf = 0x9d200000ull;
	uint32_t sz = (uint32_t)m->va << 16 | m->ha;
	step("writeback: CTL1 -> LM2 border -> PP2 -> WB2 -> memory (no interface)");
	wr(M_INTF0 + 0x000, 0);
	usleep(40000);
	for (unsigned i = 0; i < 64; i += 4)
		wr(buf + i, 0xdeadbeefu);
	wr(buf + 7680 * 540 + 3840, 0xdeadbeefu);
	/* WB2 */
	wr(M_WB2 + 0x078, 0xff);
	wr(M_WB2 + 0x000, 0x237ffu);
	wr(M_WB2 + 0x004, 0);
	wr(M_WB2 + 0x008, 0x03020001u);
	wr(M_WB2 + 0x00c, (uint32_t)buf);
	wr(M_WB2 + 0x010, 0);
	wr(M_WB2 + 0x014, 0);
	wr(M_WB2 + 0x018, 0);
	wr(M_WB2 + 0x01c, 7680);
	wr(M_WB2 + 0x020, 0);
	wr(M_WB2 + 0x074, sz);
	wr(M_WB2 + 0x048, 0);
	wr(M_WB2 + 0x2b0, 0);
	wr(M_WB2 + 0x2c0, sz);
	wr(M_WB2 + 0x2c4, 0);
	wr(M_WB2 + 0x090, 0);
	wr(M_WB2 + 0x2b4, 0);
	wr(M_WB2 + 0x150, (rd(M_WB2 + 0x150) & ~0xfu) | 2u);   /* WB_MUX: PP2 */
	/* LM2 border, CTL1 command mode, WB2 active */
	wr(M_LM2 + 0x04, sz);
	wr(M_LM2 + 0x00, 0);
	wr(M_LM2 + 0x08, 0x00ff00ffu);
	wr(M_LM2 + 0x10, 0x000000ffu);
	wr(M_CTL1 + 0x030, 1);
	(void)wait_clear(M_CTL1 + 0x030, 1u, 20000);
	wr(M_CTL1 + 0x008, 0x01000000u);
	wr(M_CTL1 + 0x014, 1u << 17);
	wr(M_CTL1 + 0x0f4, 0);
	wr(M_CTL1 + 0x0ec, 1u << 2);
	wr(M_CTL1 + 0x0e4, 1u << 1);
	wr(M_CTL1 + 0x108, 1u << 2);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 23) | (1u << 17) | (1u << 16) | (1u << 8));
	say("  WB2 fmt %08x addr %08x stride %08x size %08x mux %08x | CTL1 top %08x wb %08x flush %08x | VBIF wr lim 0c4 %08x",
	    rd(M_WB2 + 0x000), rd(M_WB2 + 0x00c), rd(M_WB2 + 0x01c), rd(M_WB2 + 0x074), rd(M_WB2 + 0x150), rd(M_CTL1 + 0x014),
	    rd(M_CTL1 + 0x0ec), rd(M_CTL1 + 0x018), rd(0x0aeb00c4ull));
	wr(M_LM2 + 0x310, 1u << 10);
	wr(M_LM2 + 0x310, (1u << 31) | (1u << 8) | 1u);
	wr(MDPB + 0x018, 0xffffffffu);
	wr(M_CTL1 + 0x01c, 1);
	usleep(100000);
	uint32_t st = rd(MDPB + 0x014), mc = rd(M_LM2 + 0x310);
	say("  [WB] CTL1 start %08x flush %08x +094 %08x +064 %08x | LM2 misr %08x %08x%s | INTR %08x (bit 4 WB2 done: %s)",
	    rd(M_CTL1 + 0x01c), rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x094), rd(M_CTL1 + 0x064), mc, rd(M_LM2 + 0x314),
	    (mc >> 9) & 1 ? " DONE" : "", st, (st >> 4) & 1 ? "YES" : "no");
	say("  [WB] buffer: %08x %08x %08x %08x | middle %08x | VBIF +204 %08x WB2 sw status %08x", rd(buf), rd(buf + 4),
	    rd(buf + 8), rd(buf + 12), rd(buf + 7680 * 540 + 3840), rd(0x0aeb0204ull), rd(M_WB2 + 0x2b0));
	wr(M_CTL1 + 0x01c, 1);
	usleep(100000);
	say("  [WB 2nd START] CTL1 +064 %08x | LM2 misr %08x | INTR %08x | buffer %08x", rd(M_CTL1 + 0x064), rd(M_LM2 + 0x310),
	    rd(MDPB + 0x014), rd(buf));
	wr(M_CTL1 + 0x0ec, 0);
	wr(M_CTL1 + 0x108, 1u << 2);
	wr(M_CTL1 + 0x014, 0);
	wr(M_CTL1 + 0x018, (1u << 17) | (1u << 16));
	wr(M_WB2 + 0x150, (rd(M_WB2 + 0x150) & ~0xfu) | 0xfu);
}

/*
 * relish123: how the right half of a wide picture is put together: DMA1's pixels on LM3. As relish105 had it (0), the G9 showed the left half and black
 * beside it (photo 2026-12-30). The panel's own right half differs in one thing: its pipe lies on a stage above the border colour, not in the
 * lowest one ("base"). As the panel (1) it is whole (seen on the G9 the same day). Should another phone differ: "dpaux half", docked and with a picture on the monitor, tries them all and keeps
 * the first with pixels in the right half (LM3's checksum is another one than the border colour's alone); the next dock starts with it.
 */
#define HALF_FILE "/var/local/dp/right-half"
static const struct { bool stage, split, global; const char *what; } halves[] = {
	{ false, true, true, "base stage, LM3 a right mixer, x from the picture's left edge (relish105)" },
	{ true, true, true, "stage 0 over the border, LM3 a right mixer, x from the picture's left edge (as the panel)" },
	{ true, true, false, "stage 0 over the border, LM3 a right mixer, x from the half's edge" },
	{ true, false, false, "stage 0 over the border, LM3 on its own, x from the half's edge" },
	{ true, false, true, "stage 0 over the border, LM3 on its own, x from the picture's left edge" },
	{ false, true, false, "base stage, LM3 a right mixer, x from the half's edge" },
	{ false, false, false, "base stage, LM3 on its own, x from the half's edge" },
};
#define HALVES ((unsigned)(sizeof(halves) / sizeof(halves[0])))

static unsigned half_kept(void)
{
	unsigned v = 1;
	FILE *f = fopen(HALF_FILE, "r");
	if (f) {
		if (fscanf(f, "%u", &v) != 1 || v >= HALVES)
			v = 1;
		fclose(f);
	}
	return v;
}

/* the registers, taken with the next flush */
static void half_set(unsigned v, unsigned part)
{
	const uint32_t border = halves[v].stage ? 1u << 24 : 0, stage = halves[v].stage ? 2u : 1u;
	for (unsigned k = 0; k < 2; k++) {
		const uint64_t lm = k ? M_LM3 : M_LM2;
		wr(lm + 0x24, 0x00ff0000u);			/* stage 0: the picture as it is, whatever its alpha says */
		wr(lm + 0x20, 0x100u);
	}
	wr(M_LM3 + 0x00, halves[v].split ? 1u << 31 : 0);
	wr(M_DMA1 + 0x10, halves[v].global ? part : 0);
	wr(M_CTL1 + 0x008, border | stage << 18);
	wr(M_CTL1 + 0x00c, border | stage << 21);
}

static uint32_t half_sum(uint64_t lm)
{
	wr(lm + 0x310, 1u << 10);
	wr(lm + 0x310, (1u << 31) | (1u << 8) | 1u);
	usleep(120000);
	return rd(lm + 0x314);
}

static int half_try(void)
{
	const uint32_t flush = (1u << 17) | (1u << 12) | (1u << 11) | (1u << 9) | (1u << 8), size = rd(M_LM3 + 0x04), part = size & 0xffff;
	if (!(rd(M_CTL1 + 0x0f4) & 1) || !rd(M_CTL1 + 0x00c) || !part) {
		say("right half: no wide picture on the monitor");
		return 2;
	}
	const uint32_t was = rd(M_CTL1 + 0x00c);
	wr(M_CTL1 + 0x00c, 1u << 24);
	wr(M_CTL1 + 0x018, flush);
	usleep(60000);
	const uint32_t none = half_sum(M_LM3);
	wr(M_CTL1 + 0x00c, was);
	wr(M_CTL1 + 0x018, flush);
	say("right half: %u wide, checksum with nothing in it %08x", part, none);
	static const uint8_t order[] = { 1, 0, 2, 3, 4, 5, 6 };
	int good = -1;
	for (unsigned i = 0; i < sizeof(order); i++) {
		const unsigned v = order[i];
		half_set(v, part);
		wr(M_CTL1 + 0x018, flush);
		usleep(60000);
		const uint32_t l = half_sum(M_LM2), h = half_sum(M_LM3);
		wr(MDPB + 0x018, 1u << 24);
		usleep(30000);
		const bool ok = h != none, under = (rd(MDPB + 0x014) >> 24) & 1;
		say("right half: way %u: left %08x right %08x%s%s: %s", v, l, h, ok ? " PIXELS" : " empty", under ? ", underrun" : "", halves[v].what);
		if (ok && !under && good < 0)
			good = (int)v;
	}
	half_set(good >= 0 ? (unsigned)good : half_kept(), part);
	wr(M_CTL1 + 0x018, flush);
	if (good < 0) {
		say("right half: none of them has pixels there (or the picture is black there)");
		return 1;
	}
	FILE *f = fopen(HALF_FILE, "w");
	if (f) {
		fprintf(f, "%d\n", good);
		fclose(f);
	}
	say("right half: way %d from now on", good);
	return 0;
}

static bool dock_path(const struct vmode *m, unsigned lanes, uint32_t src, unsigned stride)
{
	const bool stream_commit = o_nopause && o_notpg && !o_mdssreset && !o_ctltest &&
	    !o_wbtest && !o_sweep && !o_fine && o_after < 0 && !o_cmdkick;
	say("== dock: DP on its own path (CTL1 -> LM2 -> PP2 -> INTF0, DMA0)");
	mdp_dump("before");
	if (rd(M_CTL0 + 0x0f4) != 2 && !o_mdssreset) {
		say("  CTL0 does not drive the panel (INTF_ACTIVE %08x): this boot is not clean, stopping", rd(M_CTL0 + 0x0f4));
		return false;
	}
	if (o_nopause)
		say("  nopause: the panel keeps refreshing the whole time (its path is never touched)");
	else if (!panel_pause()) {
		say("  the panel did not reach a frame boundary: resuming it and stopping");
		panel_resume();
		return false;
	}
	if (o_fine)
		fine_base();
	if (bisect_stop(0, "panel pause only")) {
		return true;
	}
	if (stop_before("mdp")) {
		panel_resume();
		return false;
	}
	unsigned hbp = m->hbp + m->hfp, vbp = m->vbp + m->vfp, hsw = m->hsw, vsw = m->vsw;   /* Qualcomm: DP fp -> bp */
	unsigned hp = hsw + hbp + m->ha, vp = vsw + vbp + m->va;
	uint32_t dvs = (vsw + vbp) * hp, dve = vp * hp - 1, hsx = hbp + hsw;
	uint32_t avs = dvs, ave = avs + m->va * hp - 1, ahctl = (hsx + m->ha - 1) << 16 | hsx;
	dvs += hsw + hbp;
	const unsigned part = g_dual ? m->ha / 2 : m->ha;
	uint32_t sz = (uint32_t)m->va << 16 | part;
	step("INTF0 timing (Qualcomm DP), mux PINGPONG2; MDP top DP_PHY_INTF_SEL 0x41");
	wr(M_INTF0 + 0x000, 0);
	wr(M_INTF0 + 0x008, hp << 16 | hsw);
	wr(M_INTF0 + 0x00c, vp * hp);
	wr(M_INTF0 + 0x014, vsw * hp);
	wr(M_INTF0 + 0x03c, ahctl);
	wr(M_INTF0 + 0x01c, dvs);
	wr(M_INTF0 + 0x024, dve);
	wr(M_INTF0 + 0x040, ahctl);
	wr(M_INTF0 + 0x02c, avs);
	wr(M_INTF0 + 0x034, ave);
	wr(M_INTF0 + 0x044, 0);
	wr(M_INTF0 + 0x048, 0xff);
	wr(M_INTF0 + 0x04c, 0);
	wr(M_INTF0 + 0x050, (m->vpos ? 0 : 2u) | (m->hpos ? 0 : 1u));
	wr(M_INTF0 + 0x0a8, 3);
	wr(M_INTF0 + 0x090, 0x3fu | (0x21u << 8));
	/* upstream dpu_hw_intf_setup_timing_engine, DPU >= 5.0 (this chip: 5.0.1): INTF_CFG2_DATA_HCTL_EN (bit 4) with
	 * INTF_DISPLAY_DATA_HCTL = display hctl and INTF_ACTIVE_DATA_HCTL = active hctl. Qualcomm's downstream driver
	 * (and so this tool) only set them with compression; INTF0 then ran without its data timing. "nodatahctl" = old */
	if (o_nodatahctl || stream_commit) {
		wr(M_INTF0 + 0x060, 0);
		wr(M_INTF0 + 0x064, 0);
		wr(M_INTF0 + 0x068, 0);
	} else {
		wr(M_INTF0 + 0x060, 1u << 4);
		wr(M_INTF0 + 0x064, ahctl);
		wr(M_INTF0 + 0x068, ahctl);
	}
	say("  INTF0 CONFIG2 %08x DISPLAY_DATA_HCTL %08x ACTIVE_DATA_HCTL %08x", rd(M_INTF0 + 0x060), rd(M_INTF0 + 0x064),
	    rd(M_INTF0 + 0x068));
	wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | 2u);
	say("  hsync %u vsync %u, display v %u..%u, active h %u..%u v %u..%u", hp, vp, dvs, dve, hsx, hsx + m->ha - 1, avs, ave);
	if (bisect_stop(1, "INTF0 timing + mux"))
		return true;
	step("MDP top DP_PHY_INTF_SEL 0x41");
	wr(MDPB + 0x460, 0x41);
	if (bisect_stop(2, "DP_PHY_INTF_SEL"))
		return true;
	step("LM2 out, border black; PP2 plain");
	wr(M_LM2 + 0x04, sz);
	wr(M_LM2 + 0x00, 0);
	wr(M_LM2 + 0x08, 0);
	wr(M_LM2 + 0x10, 0);
	wr(M_PP2 + 0x00, 0);
	wr(M_PP2 + 0xa0, 0);
	/* the right half as the bootloader did the panel's (VIG1, LM1): is its mixer marked "right", do its pipe's positions count from the whole
	 * picture's left edge, and are both pipes staged on both mixers? */
	const uint32_t lm1 = rd(M_LM0 + 0x1000), vig1_xy = rd(M_VIG0 + 0x2010) & 0xffff, l0 = rd(M_CTL0 + 0x000), l1 = rd(M_CTL0 + 0x004);
	const bool both = (l0 & 0x38) != 0;             /* VIG1 on LM0 too */
	if (g_dual) {
		step("right half: LM3, PP3, DMA1 (as the panel's LM1 and VIG1)");
		say("  panel: LM1 op %08x, VIG1 x %u, layers %08x %08x: %s", lm1, vig1_xy, l0, l1, both ? "both pipes on both mixers" : "a pipe each");
		wr(M_LM3 + 0x04, sz);
		wr(M_LM3 + 0x00, lm1 & (1u << 31));
		wr(M_LM3 + 0x08, 0);
		wr(M_LM3 + 0x10, 0);
		wr(M_PP3 + 0x00, 0);
		wr(M_PP3 + 0xa0, 0);
	}
	if (bisect_stop(3, "LM2 + PP2"))
		return true;
	step("DMA0 from the source (format / QoS as VIG0)");
	unsigned width = stride / 4 < part ? stride / 4 : part;
	uint32_t fetch_size = (uint32_t)m->va << 16 | width;
	say("  DMA0 source %08x pitch %u fetch %ux%u", src, stride, width, m->va);
	static const unsigned cp[] = { 0x30, 0x34, 0x48, 0x4c, 0x60, 0x64, 0x6c, 0x74, 0x78 };
	for (unsigned i = 0; i < sizeof(cp) / sizeof(cp[0]); i++)
		wr(M_DMA0 + cp[i], rd(M_VIG0 + cp[i]));
	wr(M_DMA0 + 0x38, 0x80000000u);                        /* SRC_OP_MODE: PE_OVERRIDE, as sde_hw_sspp_setup_format */
	wr(M_DMA0 + 0x00, fetch_size);
	wr(M_DMA0 + 0x08, 0);
	wr(M_DMA0 + 0x0c, fetch_size);
	wr(M_DMA0 + 0x10, (part - width) / 2);
	wr(M_DMA0 + 0x14, src);
	wr(M_DMA0 + 0x24, stride);
	for (unsigned c = 0; c < 3; c++) {
		wr(M_DMA0 + 0x100 + 0x10 * c, 0);
		wr(M_DMA0 + 0x104 + 0x10 * c, 0);
		wr(M_DMA0 + 0x108 + 0x10 * c, fetch_size);
	}
	if (g_dual) {
		for (unsigned o = 0x00; o < 0x140; o += 4)
			if (o == 0x08 || o == 0x0c || o == 0x00 || o == 0x24 || o == 0x30 || o == 0x34 || o == 0x38 || o == 0x48 || o == 0x4c || o == 0x60 ||
			    o == 0x64 || o == 0x6c || o == 0x74 || o == 0x78 || (o >= 0x100 && o < 0x130 && (o & 0xc) != 0xc))
				wr(M_DMA1 + o, rd(M_DMA0 + o));
		wr(M_DMA1 + 0x10, vig1_xy ? part : 0);
		wr(M_DMA1 + 0x14, src + part * 4);
		say("  DMA1 source %08x x %u size %08x", rd(M_DMA1 + 0x14), rd(M_DMA1 + 0x10), rd(M_DMA1 + 0x00));
	}
	if (bisect_stop(4, "DMA0 setup"))
		return true;
	/* stage 5 in parts (2026-12-09: after=5 wedged the panel, after=4 did not); with "fine" the panel is resumed and
	 * checked after each part (TOP +0x2b0 and DSI0 FIFO status +0x00c against their values before docking) */
	step("CTL1 part a: SW reset only");
	wr(M_CTL1 + 0x030, 1);
	(void)wait_clear(M_CTL1 + 0x030, 1u, 20000);
	say("  CTL1 SW reset %08x layer2 %08x intf %08x flush %08x", rd(M_CTL1 + 0x030), rd(M_CTL1 + 0x008), rd(M_CTL1 + 0x0f4),
	    rd(M_CTL1 + 0x018));
	if (fine_check("5a CTL1 SW reset"))
		return true;
	step("CTL1 part b: layers cleared, LM2 with DMA0 at the base, video mode; flush CTL + LM2 + DMA0 (no INTF)");
	for (unsigned lm = 0; lm < 6; lm++) {
		wr(M_CTL1 + (lm == 5 ? 0x024 : 4 * lm), 0);
		wr(M_CTL1 + 0x040 + 4 * lm, 0);
		wr(M_CTL1 + 0x070 + 4 * lm, 0);
		wr(M_CTL1 + 0x0a0 + 4 * lm, 0);
	}
	wr(M_CTL1 + 0x008, o_border ? 0x01000000u : (1u << 18) | (g_dual && both ? 1u << 21 : 0));
	if (g_dual)
		wr(M_CTL1 + 0x00c, o_border ? 0x01000000u : (1u << 21) | (both ? 1u << 18 : 0));
	if (g_dual && !both && !o_border) {
		half_set(half_kept(), part);
		say("  right half: way %u (%s)", half_kept(), halves[half_kept()].what);
	}
	if (o_border)
		wr(M_LM2 + 0x08, 0xff);                         /* border colour: not black, not the blue underflow */
	wr(M_CTL1 + 0x014, 0);
	wr(M_CTL1 + 0x0e4, 0);
	wr(M_CTL1 + 0x0e8, 0);
	if (!stream_commit)
		wr(M_CTL1 + 0x018, (1u << 17) | (1u << 11) | (1u << 8));
	usleep(1000);
	say("  CTL1 flush now %08x", rd(M_CTL1 + 0x018));
	if (fine_check("5b CTL1 layer DMA0 + flush"))
		return true;
	step("CTL1 part c: INTF_ACTIVE INTF0, INTF flush");
	/* PP2 sits on MERGE_3D_1 (sm8150-sde.dtsi pp-merge-3d-id 1 -> +0x84100): Qualcomm's video enable flushes it
	 * (update_bitmask_merge3d: CTL flush bit 23 + MERGE_3D_FLUSH bit 1) with mode 0 for a single mixer */
	wr(M_M3D1 + 0x004, g_dual ? 3u : 0);            /* 3: on, two halves side by side (dpu_hw_merge_3d_setup_3d_mode, H_ROW_INT) */
	wr(M_M3D1 + 0x000, 0);
	/* mainline dpu_hw_ctl_intf_cfg_v1 sets CTL_MERGE_3D_ACTIVE whenever the PP has a merge-3D block, even for one
	 * mixer (2026-12-09: CTL1 +0x094 kept the merge-3D flush bit pending forever and LM2 never finished a frame:
	 * PP2 -> MERGE_3D_1 with the merge block owned by no CTL looks like what stalls the whole path) */
	if (!o_nom3d)
		wr(M_CTL1 + 0x0e4, 1u << 1);
	if (stream_commit) {
		wr(M_CTL1 + 0x0ec, 0); /* WB, CWB and CDM inactive (intf_cfg_v1) */
		wr(M_CTL1 + 0x0f0, 0);
		wr(M_CTL1 + 0x0f8, 0);
	}
	wr(M_CTL1 + 0x0f4, 1);
	wr(M_CTL1 + 0x134, 0);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x100, 1u << 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 23) | (1u << 17) | ((stream_commit && o_border) ? 0 : (1u << 11)) | (1u << 8) |
	    (g_dual ? (1u << 9) | (o_border ? 0 : 1u << 12) : 0));
	usleep(1000);
	say("  CTL1 flush now %08x intf flush %08x merge3d flush %08x | MERGE_3D_1 mux %08x mode %08x", rd(M_CTL1 + 0x018),
	    rd(M_CTL1 + 0x110), rd(M_CTL1 + 0x100), rd(M_M3D1 + 0x000), rd(M_M3D1 + 0x004));
	if (fine_check("5c CTL1 INTF0 bound"))
		return true;
	/* run 2026-12-09: CTL1's flush stayed 80020900 for 7 s of INTF0 frames (and across SW reset), so nothing on the DP
	 * path was ever latched and DMA0/INTF0 ran on stale state (INTF0 underrun, panel frozen). Get the flush latched
	 * BEFORE INTF0 runs; if it will not latch, INTF0 is not turned on at all (the panel stays safe). */
	step("CTL1 flush latch check (INTF0 still off)");
	uint32_t f = rd(M_CTL1 + 0x018);
	say("  CTL1 flush %08x intf flush %08x top %08x intf %08x layer2 %08x", f, rd(M_CTL1 + 0x110), rd(M_CTL1 + 0x014),
	    rd(M_CTL1 + 0x0f4), rd(M_CTL1 + 0x008));
	if (f && !stream_commit) {
		say("  try 1: CTL1 START (video mode)");
		wr(M_CTL1 + 0x01c, 1);
		usleep(50000);
		f = rd(M_CTL1 + 0x018);
		say("  CTL1 flush %08x start %08x", f, rd(M_CTL1 + 0x01c));
	}
	if (f && !o_cmdkick)
		say("  try 2 (command-mode START on CTL1) skipped: add cmdkick to try it");
	if (f && o_cmdkick) {
		say("  try 2: CTL1 in command mode, flush again, START, then back to video mode");
		wr(M_CTL1 + 0x014, 1u << 17);
		wr(M_CTL1 + 0x110, 1);
		wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 11) | (1u << 8));
		wr(M_CTL1 + 0x01c, 1);
		usleep(50000);
		f = rd(M_CTL1 + 0x018);
		say("  CTL1 flush %08x start %08x top %08x", f, rd(M_CTL1 + 0x01c), rd(M_CTL1 + 0x014));
		wr(M_CTL1 + 0x014, 0);
		if (!f) {
			wr(M_CTL1 + 0x018, 1u << 17);
			usleep(1000);
			say("  back to video mode: CTL1 flush %08x (the CTL bit may wait for INTF0's first vsync)", rd(M_CTL1 + 0x018));
		}
	}
	say("  INTF0 CONFIG %08x PANEL_FORMAT %08x (reset 00800000: still unlatched)", rd(M_INTF0 + 0x004), rd(M_INTF0 + 0x090));
	if (f && !stream_commit && !o_force) {
		say("== CTL1 flush never latched (%08x): NOT turning INTF0 on (that is what froze the panel); undock", f);
		undock();
		return true;
	}
	if (bisect_stop(5, "CTL1 reset/config/flush"))
		return true;
	step("INTF0 timing on");
	wr(M_INTF0 + 0x000, 1);
	usleep(100000);
	if (o_notpg) {
		usleep(200000);
		wr(MDPB + 0x018, 0x03000000u);
		wr(M_LM2 + 0x310, 1u << 10);
		wr(M_LM2 + 0x310, (1u << 31) | (1u << 8) | 1u);
		usleep(100000);
		say("  [notpg] CTL1 flush %08x +094 %08x +064 %08x | INTF0 CONFIG %08x PANEL_FORMAT %08x | LM2 misr %08x%s | underrun %s",
		    rd(M_CTL1 + 0x018), rd(M_CTL1 + 0x094), rd(M_CTL1 + 0x064), rd(M_INTF0 + 0x004), rd(M_INTF0 + 0x090),
		    rd(M_LM2 + 0x310), (rd(M_LM2 + 0x310) >> 9) & 1 ? " DONE" : "", (rd(MDPB + 0x014) >> 24) & 1 ? "YES" : "no");
		if (stream_commit) {
			uint32_t frame = rd(M_INTF0 + 0x0ac);
			wr(MDPB + 0x018, 1u << 24);
			usleep(120000);
			uint32_t frames = rd(M_INTF0 + 0x0ac) - frame;
			bool done = (rd(M_LM2 + 0x310) & (1u << 9)) != 0;
			bool under = (rd(MDPB + 0x014) & (1u << 24)) != 0;
			say("  dock frame check: frames %u LM2 MISR %s signature %08x underrun %s",
			    frames, done ? "DONE" : "pending", rd(M_LM2 + 0x314), under ? "YES" : "no");
			return frames && done && !under;
		}
		say(">>> TV: DP controller on INTF0's stream, no test pattern (8 s) <<<");
		sleep(8);
	}
	say("  INTF0 en %08x frame %u line %u | CTL1 flush %08x | INTR %08x (bit 24 INTF0 underrun, 25 vsync) | VBIF +204 %08x",
	    rd(M_INTF0 + 0x000), rd(M_INTF0 + 0x0ac), rd(M_INTF0 + 0x0b0), rd(M_CTL1 + 0x018), rd(MDPB + 0x014), rd(0x0aeb0204ull));
	if (fine_check("6 INTF0 on"))
		return true;
	live_tries();
	if (o_wbtest) {
		wb_test(m);
		say("== writeback test done; undock");
		undock();
		return true;
	}
	if (o_mdssreset && o_intf1) {
		intf1_tests(m);
		say("== intf1 tests done; undock");
		undock();
		return true;
	}
	if (o_mdssreset && o_ctltest) {
		combos_after_reset(m);
		say("== combos done; undock");
		undock();
		return true;
	}
	if (o_ctltest) {
		ctl_tests();
		say("== ctltest done; undock");
		undock();
		return true;
	}
	if (o_sweep) {
		sweep_combos(m);
		say("== sweep done; undock");
		undock();
		return true;
	}
	if (bisect_stop(6, "INTF0 on"))
		return true;
	step("DP controller: test pattern off (the stream comes from INTF0 now)");
	wr(DP_P0 + 0x10, 0);
	wr(DP_P0 + 0x00, 0);
	wr(DP_P0 + 0x60, 0);
	usleep(100000);
	np_check("docked");
	usleep(500000);
	np_check("docked +0.5 s");
	sink_check("docked", lanes);
	say("  the TV should show the panel buffer (the live desktop, skewed: stride %u); blue = underrun", stride);
	if (bisect_stop(7, "test pattern off (full dock)"))
		return true;
	return true;
}

static void undock_hw(void);
static int undock(void)
{
	int zero = 0;
	(void)sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &zero, sizeof(zero));
	undock_hw();
	/* 2026-12-09: a standalone "dpaux undock" (o_nopause unset) restarted the never-paused panel and froze it:
	 * the panel is only ever restarted when this same run paused it */
	if (o_nopause || !g_panel_paused) {
		usleep(100000);
		bool mv = intf1_moving("panel (never paused)");
		say("  DSI STATUS %08x FIFO %08x INTR %08x; panel %s", rd(DSI0 + 0x008), rd(DSI0 + 0x00c), rd(MDPB + 0x014),
		    mv ? "refreshing" : "NOT refreshing");
		return mv ? 0 : 1;
	}
	return panel_resume() ? 0 : 1;
}

/* the DP path's hardware off (undock, and the start of a retime: the kernel keeps the DP desktop meanwhile) */
static void undock_hw(void)
{
	step("DP path off: INTF0 timing off, CTL1 without INTF0 (flushed), INTF0 unbound");
	wr(M_INTF0 + 0x000, 0);
	usleep(20000);
	wr(M_CTL1 + 0x0f4, 0);
	wr(M_CTL1 + 0x0e4, 0);
	wr(M_CTL1 + 0x008, 0);
	wr(M_CTL1 + 0x00c, 0);
	wr(M_M3D1 + 0x004, 0);
	wr(M_CTL1 + 0x110, 1);
	wr(M_CTL1 + 0x018, (1u << 31) | (1u << 17) | (1u << 12) | (1u << 11) | (1u << 9) | (1u << 8));
	wr(M_INTF0 + 0x25c, (rd(M_INTF0 + 0x25c) & ~0xfu) | 0xfu);
	wr(MDPB + 0x460, 0);                                    /* DP_PHY_INTF_SEL back to the boot value */
	link_off("undock");
	int hold = 0;
	(void)sysctlbyname("kern.sweet_mdp_hold", NULL, NULL, &hold, sizeof(hold));
}

/* dpaux smmu [resume]: is the display engine's memory path stalled by an SMMU fault? apps SMMU (MMU-500) at 0x15000000:
 * global sGFSR 0x48, sGFSYNR0/1/2 0x50/54/58; ID1 0x24 (bit 31 PAGESIZE 64K else 4K, bits 30:28 NUMPAGENDXB, bits 7:0
 * NUMCB); context banks from base + numpage * pagesize, one page each: SCTLR 0x0, RESUME 0x8, FSR 0x58, FAR 0x60,
 * FSYNR0 0x68, CBFRSYNRA (global page 1, 0x400 + 4n) = the faulting stream ID. resume: FSR written back (clear), RESUME
 * = 0 (retry) for every stalled bank */
#define SMMU            0x15000000ull

static int smmu_probe(bool resume)
{
	uint32_t id1 = rd(SMMU + 0x24), id0 = rd(SMMU + 0x20);
	uint64_t pg = (id1 >> 31) ? 0x10000u : 0x1000u;
	unsigned numpage = 1u << (((id1 >> 28) & 7) + 1), ncb = id1 & 0xff;
	uint64_t cbbase = SMMU + (uint64_t)numpage * pg;  /* Linux arm-smmu: ARM_SMMU_CB(n) = page numpage + n */
	say("  SMMU ID0 %08x ID1 %08x: page %llu, numpage %u, %u context banks at %#llx", id0, id1, (unsigned long long)pg,
	    numpage, ncb, (unsigned long long)cbbase);
	say("  global sCR0 %08x sGFSR %08x sGFSYNR0 %08x 1 %08x 2 %08x sGFAR %08x%08x", rd(SMMU + 0x0), rd(SMMU + 0x48),
	    rd(SMMU + 0x50), rd(SMMU + 0x54), rd(SMMU + 0x58), rd(SMMU + 0x44), rd(SMMU + 0x40));
	if (ncb == 0 || ncb > 128) {
		say("  implausible context bank count: stopping");
		return 1;
	}
	unsigned faults = 0;
	for (unsigned n = 0; n < ncb; n++) {
		uint64_t cb = cbbase + n * pg;
		uint32_t sctlr = rd(cb + 0x0), fsr = rd(cb + 0x58);
		if (!fsr)
			continue;
		faults++;
		say("  CB%u SCTLR %08x FSR %08x FAR %08x%08x FSYNR0 %08x FSYNR1 %08x stream(CBFRSYNRA) %08x%s", n, sctlr, fsr,
		    rd(cb + 0x64), rd(cb + 0x60), rd(cb + 0x68), rd(cb + 0x6c), rd(SMMU + pg + 0x400 + 4 * n),
		    (fsr >> 30) & 1 ? " STALLED" : "");
		if (resume) {
			wr(cb + 0x58, fsr);                     /* clear */
			if ((fsr >> 30) & 1)
				wr(cb + 0x8, 0);                    /* RESUME: retry the stalled transaction */
			say("    cleared%s; FSR now %08x", (fsr >> 30) & 1 ? " and resumed" : "", rd(cb + 0x58));
		}
	}
	say("  %u context bank(s) with a fault%s", faults, faults ? "" : ": not an SMMU stall");
	if (resume && faults) {
		usleep(100000);
		intf1_moving("after resume");
		say("  DSI STATUS %08x", rd(DSI0 + 0x008));
	}
	return 0;
}

/* dpaux snap: read only, every shared display block as raw words (run on a clean boot and after a failure, then diff):
 * VBIF 0x0aeb0000 0-0x2ff + 0x550-0x5ff, MDP top 0-0x47f, CTL0, LM0, VIG0 0-0x13f + 0x200-0x23f, DMA0 0-0x13f, PP0,
 * INTF1 0-0x2bf, DSI0 0-0x1ff. Only blocks the panel itself runs on, plus DMA0 (one line, its state) */
static void snap_block(const char *name, uint64_t base, unsigned from, unsigned to)
{
	for (unsigned o = from; o < to; o += 0x20)
		say("  %s +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", name, o, rd(base + o), rd(base + o + 4), rd(base + o + 8),
		    rd(base + o + 12), rd(base + o + 16), rd(base + o + 20), rd(base + o + 24), rd(base + o + 28));
}

static int snap(void)
{
	snap_block("VBIF", M_VBIF, 0x000, 0x300);
	snap_block("VBIF", M_VBIF, 0x540, 0x600);
	snap_block("TOP", MDPB, 0x000, 0x480);
	snap_block("CTL0", M_CTL0, 0x000, 0x140);
	snap_block("LM0", M_LM0, 0x000, 0x120);
	snap_block("VIG0", M_VIG0, 0x000, 0x140);
	snap_block("VIG0", M_VIG0, 0x200, 0x240);
	snap_block("DMA0", M_DMA0, 0x000, 0x140);
	snap_block("PP0", M_PP0, 0x000, 0x0e0);
	snap_block("INTF1", M_INTF1, 0x000, 0x2c0);
	snap_block("DSI0", DSI0, 0x000, 0x200);
	return 0;
}

/* regdiff (2026-12-09): the panel's working blocks next to the DP path's, every register that differs. Run while
 * docked ("dock nopause" leaves it docked). Read only. */
static int reg_diff(void)
{
	static const struct { const char *name; uint64_t a, b; unsigned size; } t[] = {
		{ "CTL0 vs CTL1", MDPB + 0x1000, MDPB + 0x1200, 0x1e0 },
		{ "LM0 vs LM2", MDPB + 0x44000, MDPB + 0x46000, 0x320 },
		{ "PP0 vs PP2", MDPB + 0x70000, MDPB + 0x71000, 0xd4 },
		{ "INTF1 vs INTF0", MDPB + 0x6a800, MDPB + 0x6a000, 0x2b8 },
		{ "MERGE_3D_0 vs MERGE_3D_1", MDPB + 0x83000, MDPB + 0x83100, 0x40 },
		{ "DSPP0 vs DSPP2", MDPB + 0x54000, MDPB + 0x58000, 0x100 },
		{ "VIG0 vs DMA0", MDPB + 0x4000, MDPB + 0x24000, 0x1f0 },
	};
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		say("== %s (panel block first)", t[i].name);
		unsigned n = 0;
		for (unsigned o = 0; o < t[i].size; o += 4) {
			uint32_t a = rd(t[i].a + o), b = rd(t[i].b + o);
			if (a != b) {
				say("  +%03x: %08x  %08x", o, a, b);
				n++;
			}
		}
		say("  %u differ", n);
	}
	say("== MDP TOP 0x000-0x4ff, non-zero");
	for (unsigned o = 0; o < 0x500; o += 4) {
		uint32_t v = rd(MDPB + o);
		if (v && v != 0xdeadbeefu)
			say("  TOP +%03x: %08x", o, v);
	}
	return 0;
}

/* dbgbus TAG (2026-12-09): the MDP debug bus, as sde_dbg.c _sde_dbg_dump_sde_dbg_bus does it for sm8150
 * (DBGBUS_FLAGS_DSPP): per test point write TEST_MASK(block, test) to MDP top + wr, keep the DSPP test point on
 * (0x7001) and read DBGBUS_DSPP_STATUS (0x34c); then clear. Read-only as far as the display goes. Every point goes to
 * /var/local/dbgbus-TAG.txt; the blend / LM, PP, INTF, DSC and CTL points are also printed. */
#define DBGBUS_SSPP0    0x188
#define DBGBUS_AXI_INTF 0x194
#define DBGBUS_SSPP1    0x298
#define DBGBUS_DSPP     0x348
#define DBGBUS_PERIPH   0x418
#include "dbgbus_sm8150.h"

static int dbgbus_dump(const char *tag)
{
	char path[128];
	snprintf(path, sizeof(path), "/var/local/dbgbus-%s.txt", tag);
	FILE *f = fopen(path, "w");
	unsigned n = sizeof(dbgbus_sm8150) / sizeof(dbgbus_sm8150[0]);
	say("== MDP debug bus, %u test points -> %s", n, path);
	for (unsigned i = 0; i < n; i++) {
		uint32_t wa = dbgbus_sm8150[i].wr;
		wr(MDPB + wa, (dbgbus_sm8150[i].blk << 4) | (dbgbus_sm8150[i].tst << 1) | 1u);
		if (wa != DBGBUS_DSPP)
			wr(MDPB + DBGBUS_DSPP, 0x7001);
		uint32_t v = rd(MDPB + 0x34c);
		wr(MDPB + wa, 0);
		if (wa != DBGBUS_DSPP)
			wr(MDPB + DBGBUS_DSPP, 0);
		if (f)
			fprintf(f, "%03x %3u %2u %08x %s\n", wa, dbgbus_sm8150[i].blk, dbgbus_sm8150[i].tst, v, dbgbus_sm8150[i].what);
		const char *w = dbgbus_sm8150[i].what;
		if (strstr(w, "LM0") || strstr(w, "LM2") || strstr(w, "INTF_0") || strstr(w, "INTF_1") || strstr(w, "intf") ||
		    strstr(w, "DP") || strstr(w, "ppb") || strstr(w, "scheduler") || strstr(w, "crossbar") || strstr(w, "blend"))
			say("  %03x %3u %2u %08x %s", wa, dbgbus_sm8150[i].blk, dbgbus_sm8150[i].tst, v, w);
	}
	if (f)
		fclose(f);
	return 0;
}

static bool g_held;					/* the kernel holds the frames for a retime */
static void let_go(void)
{
	int off = 0;
	if (g_held)			/* the retime did not end in a docked desktop: the panel again, and WindowServer told */
		(void)sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &off, sizeof(off));
	g_held = false;
}

/* is the monitor still there? line 2 of kern.sweet_pd */
static bool hpd_high(void)
{
	size_t len = 0;
	char *b = NULL, *l = NULL;
	bool r = false;
	if (!sysctlbyname("kern.sweet_pd", NULL, &len, NULL, 0) && len && (b = calloc(1, len + 4096)) != NULL &&
	    (len += 4095, !sysctlbyname("kern.sweet_pd", b, &len, NULL, 0)) && (l = strchr(b, '\n')) != NULL) {
		l[1 + strcspn(l + 1, "\n")] = 0;
		r = strstr(l, "HPD high") != NULL;
	}
	free(b);
	return r;
}

static bool g_fast, g_tried;				/* the mode is not an easy one; its training or first frames failed */
static bool main_link(int cc2)
{
	say("== main link: training at 1920x1080@60 and the DP controller's test pattern");
	if (!g_dpcd_ok) {
		say("  no DPCD: stopping");
		return false;
	}
	unsigned maxbw = g_dpcd[1], maxl = g_dpcd[2] & 0x1f;
	if (g_ext_ok && g_ext[1] > maxbw)
		maxbw = g_ext[1];
	if (g_ext_ok && (g_ext[2] & 0x1f) > maxl)
		maxl = g_ext[2] & 0x1f;
	unsigned lanes = o_lanes ? o_lanes : dp_lanes_now();
	if (lanes > maxl)
		lanes = maxl;
	if (lanes != 1 && lanes != 2 && lanes != 4)
		lanes = 2;
	say("  sink max %02x x%u; using x%u lanes", maxbw, maxl, lanes);
	int order[4], n = 0;
	if (!strcmp(o_rate, "auto")) {
		/* Lowest rate that fits the selected timing, then retry faster only if training fails. */
		order[n++] = 0;
		order[n++] = 1;
		order[n++] = 2;
		order[n++] = 3;
	} else {
		static const char *const nm[4] = { "rbr", "hbr", "hbr2", "hbr3" };
		for (int i = 0; i < 4; i++)
			if (!strcmp(o_rate, nm[i]))
				order[n++] = i;
	}
	if (!n) {
		say("  unknown rate=%s (rbr hbr hbr2 hbr3 auto)", o_rate);
		return false;
	}
	struct vmode m = pick_mode(o_dock);
	g_dual = o_dock && dual(&m);
	g_fast = o_dock && !easy(&m);
	g_tried = false;
	if (o_dock && !g_fast) {
		int hold = 0;
		(void)sysctlbyname("kern.sweet_mdp_hold", NULL, NULL, &hold, sizeof(hold));
	}
	if (g_fast) {
		int hold = 1;
		step("display controller to 460 MHz (kern.sweet_mdp_hold)");
		if (sysctlbyname("kern.sweet_mdp_hold", NULL, NULL, &hold, sizeof(hold))) {
			say("  %s: this mode cannot be drawn", strerror(errno));
			return false;
		}
		(void)mdp_clk_mhz();
	}
	step("DPCD 0x600 = 1 (sink power D0)");
	int e = dpcd_w1(0x600, 1);
	usleep(100000);                                         /* a sink coming out of D3 (our link_off) needs time */
	uint8_t pw = 0;
	int e2 = dpcd_r(0x600, &pw, 1);
	say("  %s; read back %02x%s", e ? strerror(e) : "ok", pw, e2 ? " (read failed)" : "");
	say("  DP HW version %08x", rd(DP_HW_VERSION));
	link_dump("start");
	for (int k = 0; k < n; k++) {
		int ri = order[k];
		if (rate_bw[ri] > maxbw) {
			say("  skipping %s Gb/s: above the sink's max", rate_name[ri]);
			continue;
		}
		double need = m.pclk * 3.0, have = rate_khz[ri] * (double)lanes;
		const bool last = rate_bw[ri] == maxbw || k == n - 1;	/* nothing faster to try */
		if (need > have * (last ? LINK_MOST / 1000.0 : 0.98)) {
			say("  skipping %s Gb/s x%u: %.0f kB/s needed, %.0f there", rate_name[ri], lanes, need, have);
			continue;
		}
		/* clocks off the PHY while it is reprogrammed */
		g_link_clk = false;
		if (stop_before("phy"))
			return false;
		rcg_xo(LINK_RCG, "link (to XO while the PLL changes)");
		rcg_xo(PIXEL_RCG, "pixel (to XO while the PLL changes)");
		if (!phy_link(ri, lanes, cc2))
			say("  PHY did not report ready: carrying on to see what the clocks do");
		uint32_t mvid = 0, nvid = 0;
		if (stop_before("clocks"))
			return false;
		if (!link_clocks(ri, m.pclk, &mvid, &nvid)) {
			say("  link/pixel clocks did not come up at %s: next rate", rate_name[ri]);
			continue;
		}
		if (stop_before("mainlink"))
			return false;
		step("DP controller: CONFIGURATION_CTRL, lane map, mainlink enable");
		uint32_t cfg = (2u << 13) | ((lanes - 1) << 4) | ((g_dpcd[2] & 0x80) ? 0x40u : 0) | 0x04u | 0x02u | 0x01u |
		    (1u << 8);
		wr(DP_LINK + L_CONFIG, cfg);
		wr(DP_LINK + L_LANEMAP, 0 << 0 | 1 << 2 | 2 << 4 | 3 << 6);
		uint32_t mc = rd(DP_LINK + L_MAINLINK) & ~3u;
		wr(DP_LINK + L_MAINLINK, mc);
		wr(DP_LINK + L_MAINLINK, mc | 2u);
		wr(DP_LINK + L_MAINLINK, mc);
		wr(DP_LINK + L_MAINLINK, mc | 1u | 0x02000000u);
		link_dump("mainlink on");
		if (stop_before("train"))
			return false;
		dp_sw_reset("before training, as dp_ctrl_link_setup");
		g_tried = true;
		if (!train(ri, lanes)) {
			link_dump("training failed");
			continue;
		}
		if (!video(ri, lanes, &m, mvid, nvid))
			say("  no READY_FOR_VIDEO: the sink may still show something; check the TV");
		usleep(100000);
		sink_check("+100 ms", lanes);
		sleep(2);
		sink_check("+2 s", lanes);
		link_dump("+2 s");
		phy_dump("+2 s");
		say("  the TV should now show the test pattern at %s Gb/s x%u (TPG %#x); it stays on until reboot", rate_name[ri],
		    lanes, o_tpg);
		if (o_dock) {
			uint32_t src = rd(M_VIG0 + 0x14), stride = rd(M_VIG0 + 0x24) & 0xffffu;
			char status[256] = {0};
			size_t len = sizeof(status);
			unsigned mode, w, h, pitch;
			unsigned long long pa;
			/* 2026-12-14: the kernel lays its DP buffers out for this mode (kern.sweet_fb_dp then shows them) */
			if (!o_border && o_nopause && o_notpg) {
				char km[48];
				snprintf(km, sizeof(km), g_dual ? "%u %u %u 1" : "%u %u %u", m.ha, m.va, g_mode_mhz);
				if (sysctlbyname("kern.sweet_fb_dp_mode", NULL, NULL, km, strlen(km) + 1))
					say("  kern.sweet_fb_dp_mode %s: %s (an older kernel: 1920x1080 only)", km, strerror(errno));
			}
			bool desktop = !o_border && o_nopause && o_notpg &&
			    !sysctlbyname("kern.sweet_fb_dp", status, &len, NULL, 0) &&
			    strstr(status, " dma0") && sscanf(status, "mode %u w %u h %u pitch %u pa0 %llx",
			    &mode, &w, &h, &pitch, &pa) == 5 && mode && w == m.ha && h == m.va &&
			    pitch == w * 4 && pa && pa <= UINT32_MAX;
			if (desktop) {
				src = (uint32_t)pa;
				stride = pitch;
			}
			if (!desktop && !o_border && o_nopause && o_notpg) {
				say("  the kernel has no DP buffers for this mode (%s)", status);
				return false;
			}
			if (!src || stride < 4 || !dock_path(&m, lanes, src, stride))
				return false;
			if (desktop) {
				int on = 1;
				if (sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &on, sizeof(on))) {
					say("  enabling DMA0 desktop flips: %s", strerror(errno));
					return false;
				}
				g_held = false;
			}
			return true;
		}
		if (o_desktop)
			return mdp_desktop(&m, lanes);
		return true;
	}
	say("  no rate trained");
	if (lanes == 4) {
		say("== four lanes did not come up: two");
		o_lanes = 2;
		return main_link(cc2);
	}
	return false;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "run";
	logf = fopen("/var/local/dpaux.log", "a");
	say("==== dpaux %s ====", cmd);
	pm_init();
	if (!strcmp(cmd, "peek") && argc > 2) {
		for (int i = 2; i < argc; i++) {
			unsigned long long a = strtoull(argv[i], NULL, 0);
			say("  %#llx = %08x", a, rd(a & ~3ull));
		}
		return 0;
	}
	if (!strcmp(cmd, "poke") && argc > 3) {
		unsigned long long a = strtoull(argv[2], NULL, 0);
		uint32_t v = (uint32_t)strtoul(argv[3], NULL, 0), was = rd(a & ~3ull);
		wr(a & ~3ull, v);
		say("  %#llx: %08x -> %08x (read back %08x)", a, was, v, rd(a & ~3ull));
		return 0;
	}
	if (!strcmp(cmd, "half"))
		return half_try();
	if (!strcmp(cmd, "snap"))
		return snap();
	if (!strcmp(cmd, "regdiff"))
		return reg_diff();
	if (!strcmp(cmd, "dbgbus"))
		return dbgbus_dump(argc > 2 ? argv[2] : "now");
	if (!strcmp(cmd, "smmu"))
		return smmu_probe(argc > 2 && !strcmp(argv[2], "resume"));
	if (!strcmp(cmd, "undock"))
		return undock();
	if (!strcmp(cmd, "dsidump"))
		return dsi_dump();
	if (!strcmp(cmd, "pps"))
		return panel_pps();
	if (!strcmp(cmd, "dscreset"))
		return dsc_reset();
	if (!strcmp(cmd, "panelfix"))
		return panel_fix();
	if (!strcmp(cmd, "kick"))
		return panel_kick();
	if (!strcmp(cmd, "panel"))
		return panel_back();
	if (!strcmp(cmd, "mdpfix11"))
		return mdp_fix11();
	if (!strcmp(cmd, "newpath"))
		return new_path();
	if (!strcmp(cmd, "mdpfix10"))
		return mdp_fix10();
	if (!strcmp(cmd, "mdpfix9"))
		return mdp_fix9();
	if (!strcmp(cmd, "mdpfix8"))
		return mdp_fix8();
	if (!strcmp(cmd, "mdpfix7"))
		return mdp_fix7();
	if (!strcmp(cmd, "mdpfix6"))
		return mdp_fix6();
	if (!strcmp(cmd, "mdpfix5"))
		return mdp_fix5();
	if (!strcmp(cmd, "mdpfix4"))
		return mdp_fix4();
	if (!strcmp(cmd, "mdpfix3"))
		return mdp_fix3();
	if (!strcmp(cmd, "mdpfix2"))
		return mdp_fix2();
	if (!strcmp(cmd, "mdpfix"))
		return mdp_fix();
	if (!strcmp(cmd, "vig"))
		return argc > 2 ? vig_test(argv[2], argc > 3 ? argv[3] : NULL) : vig_test("0", NULL);
	/* the PD side: alt mode, HPD, orientation (bsd/dev/sweet_pd.c) */
	/* the sysctl carries the whole 16 KB PD log: ask its size first (a fixed 4 KB buffer failed) */
	size_t len = 0;
	int cc2 = -1;
	char *pdbuf = NULL;
	if (sysctlbyname("kern.sweet_pd", NULL, &len, NULL, 0) == 0 && len && (pdbuf = calloc(1, len + 4096)) != NULL &&
	    (len += 4095, sysctlbyname("kern.sweet_pd", pdbuf, &len, NULL, 0) == 0)) {
		char *l2 = strchr(pdbuf, '\n');
		if (l2) {
			char *end = strchr(l2 + 1, '\n');
			if (end)
				*end = 0;
			say("PD: %s", l2 + 1);
			cc2 = strstr(l2, "plug CC2") ? 1 : strstr(l2, "plug CC1") ? 0 : -1;
			if (!strstr(l2, "DP alt mode configured"))
				say("WARNING: DP alt mode is not configured: AUX will not reach the monitor");
			if (!strstr(l2, "HPD high"))
				say("WARNING: HPD is not high (no monitor seen by the dock)");
		}
	}
	for (int i = 2; i < argc; i++) {
		const char *a = argv[i], *v = strchr(a, '=');
		if (!v && (!strcmp(a, "1") || !strcmp(a, "2")))
			cc2 = atoi(a) == 2;
		else if (v && !strncmp(a, "rate=", 5))
			o_rate = v + 1;
		else if (v && !strncmp(a, "mode=", 5))
			o_mode = v + 1;
		else if (v && !strncmp(a, "maxpclk=", 8))
			o_maxpclk = (unsigned)strtoul(v + 1, NULL, 0);
		else if (v && !strncmp(a, "lanes=", 6))
			o_lanes = (unsigned)strtoul(v + 1, NULL, 0);
		else if (v && !strncmp(a, "tpg=", 4))
			o_tpg = (unsigned)strtoul(v + 1, NULL, 0);
		else if (v && !strncmp(a, "tps=", 4))
			o_tps = (unsigned)strtoul(v + 1, NULL, 0);
		else if (v && !strncmp(a, "tu=", 3))
			o_tu = (int)strtol(v + 1, NULL, 0);
		else if (v && !strncmp(a, "vb=", 3))
			o_vb = (int)strtol(v + 1, NULL, 0);
		else if (!v && !strcmp(a, "fine"))
			o_fine = true;
		else if (!v && !strcmp(a, "intf3"))
			o_intf3 = o_intf1 = true;
		else if (!v && !strcmp(a, "wbtest"))
			o_wbtest = true;
		else if (!v && !strcmp(a, "intf1"))
			o_intf1 = true;
		else if (!v && !strcmp(a, "nodatahctl"))
			o_nodatahctl = true;
		else if (!v && !strcmp(a, "notpg"))
			o_notpg = true;
		else if (!v && !strcmp(a, "border"))
			o_border = true;
		else if (!v && !strcmp(a, "mdssreset"))
			o_mdssreset = true;
		else if (!v && !strcmp(a, "nom3d"))
			o_nom3d = true;
		else if (!v && !strcmp(a, "ctltest"))
			o_ctltest = true;
		else if (!v && !strcmp(a, "sweep"))
			o_sweep = true;
		else if (!v && !strcmp(a, "nopause"))
			o_nopause = true;
		else if (!v && !strcmp(a, "cmdkick"))
			o_cmdkick = true;
		else if (!v && !strcmp(a, "force"))
			o_force = true;
		else if (v && !strncmp(a, "after=", 6))
			o_after = atoi(v + 1);
		else if (v && !strncmp(a, "stop=", 5))
			o_stop = v + 1;
		else if (v && !strncmp(a, "delay=", 6))
			o_delay = (int)strtol(v + 1, NULL, 0);
		else
			say("ignoring argument %s (1|2 rate= lanes= tpg= tps= tu= vb= delay= stop=phy|clocks|mainlink|train|mdp)", a);
	}
	if (o_tps > 4)
		o_tps = 0;
	if (cc2 < 0) {
		say("plug orientation unknown (kern.sweet_pd): give it: dpaux run 1|2");
		return 1;
	}
	say("plug orientation: CC%d", cc2 ? 2 : 1);
	/*
	 * 2026-12-14: dpaux retime [opts]: the docked monitor to the mode WindowServer picked (kern.sweet_fb_dp_want),
	 * or to mode=WxH@Hz. The kernel holds its DP frames (kern.sweet_fb_dp_mode written while on), the DP path goes
	 * off, then the dock runs again with the new timing; the panel is never shown and WindowServer is not told.
	 */
	o_retime = !strcmp(cmd, "retime");
	if (o_retime) {
		char want[64] = { 0 }, km[48];
		size_t wl = sizeof(want) - 1;
		unsigned id = 0, ww = 0, wh = 0, wmhz = 0;
		if (o_mode && sscanf(o_mode, "%ux%u@%u", &ww, &wh, &wmhz) == 3)
			wmhz *= 1000;
		else if (sysctlbyname("kern.sweet_fb_dp_want", want, &wl, NULL, 0) ||
		    sscanf(want, "%u %u %u %u", &id, &ww, &wh, &wmhz) != 4 || !id) {
			say("retime: no mode asked for (kern.sweet_fb_dp_want %s) and no mode=: nothing to do", want);
			return 0;
		}
		snprintf(km, sizeof(km), "%u %u %u", ww, wh, wmhz);
		step("retime: kernel holds the DP frames (kern.sweet_fb_dp_mode while on)");
		if (sysctlbyname("kern.sweet_fb_dp_mode", NULL, NULL, km, strlen(km) + 1)) {
			say("  kern.sweet_fb_dp_mode %s: %s: stopping", km, strerror(errno));
			return 1;
		}
		g_held = true;
		atexit(let_go);
		undock_hw();
		o_nopause = o_notpg = true;     /* as the dock daemon docks */
	}
	probe();
	if (!strcmp(cmd, "probe"))
		return 0;
	if (rd(MDSS_GDSC) & (1u << 31))
		link_off("start of run: leftover link from an earlier run");
	if (o_mdssreset) {
		/* msm_mdss_reset (upstream Linux): "Reset the MDSS core to ensure display state cleared from bootloader".
		 * DISP_CC_MDSS_CORE_BCR (dispcc-sm8150.c) = DISPCC + 0x2000. Wipes the panel's setup too (black until reboot). */
		step("MDSS core reset (DISP_CC_MDSS_CORE_BCR): the whole display block back to its reset state");
		say("  before: CTL0 top %08x layer0 %08x intf %08x | INTF1 tear %08x | DSC0 mode %08x | TOP 3a8 %08x", rd(M_CTL0 + 0x014),
		    rd(M_CTL0 + 0x000), rd(M_CTL0 + 0x0f4), rd(M_INTF1 + 0x284), rd(MDPB + 0x80000), rd(MDPB + 0x3a8));
		wr(DISPCC + 0x2000, 1);
		usleep(100);
		wr(DISPCC + 0x2000, 0);
		usleep(20000);
		say("  after:  CTL0 top %08x layer0 %08x intf %08x | INTF1 tear %08x | DSC0 mode %08x | TOP 3a8 %08x | BCR %08x",
		    rd(M_CTL0 + 0x014), rd(M_CTL0 + 0x000), rd(M_CTL0 + 0x0f4), rd(M_INTF1 + 0x284), rd(MDPB + 0x80000),
		    rd(MDPB + 0x3a8), rd(DISPCC + 0x2000));
		o_nopause = true;                               /* nothing of the panel's is left to pause or resume */
	}
	supplies();
	bool mux = fsa4480(cc2);
	if (!mux)
		say("(continuing without the mux: AUX will most likely time out)");
	phy(cc2);
	if (!aux_init())
		return 1;
	dpcd_edid();
	modes_write();                                  /* 2026-12-11: /var/local/dp/modes.txt for the dock daemon */
	o_desktop = !strcmp(cmd, "desktop");
	o_dock = !strcmp(cmd, "dock") || o_retime;
	if (!strcmp(cmd, "link") || o_desktop || o_dock) {
		for (unsigned failed = 1;; failed++) {
		if (main_link(cc2))
			return 0;
		if (!g_fast || *o_stop || failed > 3)
			return 1;
		o_first = failed == 3;	/* before that: the chosen size at another rate, if it has one */
		say("== %ux%u @%u.%03u Hz did not come up (%s): %s", g_mode_w, g_mode_h, g_mode_mhz / 1000, g_mode_mhz % 1000,
		    g_tried ? "training or the first frames" : "clocks", o_first ? "back to the monitor's first mode" : "the next");
		if (hpd_high())		/* a pulled cable is not the mode's fault */
			skip_add(g_mode_w, g_mode_h, g_mode_mhz);
		int off = 0;		/* WindowServer hears of the panel, then of the monitor again: it has to leave the size it chose */
		(void)sysctlbyname("kern.sweet_fb_dp_on", NULL, NULL, &off, sizeof(off));
		undock_hw();
		o_mode = NULL;
		o_retime = false;
		sleep(1);
		phy(cc2);
		if (!aux_init())
			return 1;
		dpcd_edid();
		}
	}
	say("==== dpaux done ====");
	return 0;
}
