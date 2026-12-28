/*
 * The microphone (2026-12-26): included by adspd.c, as fusion.h by the sensor daemon. MIT.
 *
 *   microphone -> WCD9340 codec (decimator 7, SLIMbus TX port 7) -> SLIMbus channel 135 -> ADSP: AFE port SLIMBUS_0_TX
 *   -> ADM (live record) -> ASM session 2 -> buffers below 4 GB -> /var/local/mic.ring -> the audio plug-in
 *
 * The ADSP is the SLIMbus manager. We are a satellite: its QMI service 0x301 turns the bus on, then messages go through the
 * controller's own message registers (no BAM pipes: a register access is a few words, and only the ADSP carries samples).
 * The register and message facts are those of Linux's qcom-ngd-ctrl, wcd934x and qdsp6 drivers and of the phones' live
 * device tree; which input is which is from OnePlus's mixer_paths_tavil.xml (handset-mic = dmic3 = "DMIC2").
 *
 *   mic test [SECS]   everything once, levels of all inputs, /var/local/mic.wav and mic-all.wav; good sound turns the plug-in's
 *                     side on (/var/local/mic.enable, which
 *                     holds the input's number)
 *   mic on | mic off | mic stats | mic input N (0-5 digital, 6-9 analog 1-4, 10 analog 5) | mic gain DB
 */
#include "../audio/sweetmic.h"

#define SLIM_PA			0x171c0000ull
#define NGD			(SLIM_PA + 0x1000)	/* cell-index 1 */
#define NGD_CFG			(NGD + 0x00)
#define NGD_STATUS		(NGD + 0x04)
#define NGD_INT_EN		(NGD + 0x10)
#define NGD_INT_STAT		(NGD + 0x14)
#define NGD_INT_CLR		(NGD + 0x18)
#define NGD_TX_MSG		(NGD + 0x30)
#define NGD_RX_MSG		(NGD + 0x70)
#define NGD_HAS_LADDR		(1u << 1)
#define NGD_TX_BAD		(0xfu << 25 & ~(1u << 28))	/* NACK 25, buffer contention 26, invalid 27 */
#define NGD_DEV_ERR		(1u << 29)
#define NGD_RX_RCVD		(1u << 30)
#define NGD_TX_SENT		(1u << 31)

#define SLIM_MT_CORE		0
#define SLIM_MT_USER		2	/* destination-referred user message */
#define SLIM_MT_SRC_USER	6
#define SLIM_LA_MGR		0xff

#define MIC_AFE_PORT		0x4001	/* SLIMBUS_0_TX */
#define MIC_TX_PORT		7
#define MIC_CHANNEL		(128 + MIC_TX_PORT)
#define MIC_SESSION		2
#define MIC_PORT		((MIC_SESSION << 8) | 1)
#define MIC_PA			(PCM_PA + 0x20000)	/* beside the speaker's 64 KB */
#define MIC_FRAMES		512u			/* 10.7 ms a buffer */
#define MIC_BYTES		(MIC_FRAMES * 2)
#define MIC_BUFS		16u
#define MIC_INFLIGHT		8u
#define MIC_ENABLE		"/var/local/mic.enable"
#define MIC_STARTING		"/var/local/mic.starting"
#define MIC_LEFTOVERS		"/var/local/adspd.mic"
#define MIC_WAV			"/var/local/mic.wav"
#define MIC_WAV_ALL		"/var/local/mic-all.wav"

/* slim_node:slim_port, the ADSP's SLIMbus service: adspd.c (qrtr_rx, or the saved state) */
static uint16_t slim_txn = 1, slim_rsp_id, slim_rsp_result;
static int slim_rsp;

static void slim_qmi_rx(const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	uint16_t l = 0;
	if (qmi_parse(d, n, &m) || m.type != QMI_RESPONSE)
		return;
	const uint8_t *r = qmi_get(&m, 2, &l);
	slim_rsp_id = m.id;
	slim_rsp_result = r && l >= 4 ? (uint16_t)(r[0] ? 0x100 | r[2] : 0) : 0xffff;
	slim_rsp = 1;
}

static int slim_qmi(uint16_t id, uint32_t v1, int v10)
{
	static struct qmi_buf q;
	qmi_start(&q, QMI_REQUEST, slim_txn++, id);
	qmi_tlv_u32(&q, 1, v1);
	if (v10 >= 0)
		qmi_tlv_u32(&q, 0x10, (uint32_t)v10);
	slim_rsp = 0;
	if (qrtr_tx(QRTR_TYPE_DATA, SLIM_QMI_PORT, slim_node, slim_port, q.b, (uint32_t)qmi_finish(&q)))
		return -1;
	for (int t = 0; t < 400; t++) {
		edge_poll(5);
		if (slim_rsp && slim_rsp_id == id)
			return slim_rsp_result;
	}
	return -1;
}

/* an adspd that adopted a running ADSP never saw its services: the last announcement in this boot's log */
static void slim_from_log(void)
{
	FILE *f = fopen("/var/local/adspd.out", "r");
	char line[512];
	unsigned node, port;
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		const char *p = strstr(line, "server service 0x301 ");
		if (p && (p = strstr(p, " at ")) && sscanf(p, " at %u:%x", &node, &port) == 2) {
			slim_node = node;
			slim_port = port;
		}
	}
	fclose(f);
}

/* ---- the controller's message registers ---- */

static int slim_cap;				/* the manager asked who we are */
static uint8_t slim_tid, slim_rb[32], slim_rlen, slim_rtid;
static int slim_have;
static unsigned slim_strange, slim_tx_errors;

static int ngd_poll(void)
{
	union { uint32_t w[8]; uint8_t b[32]; } m = { .w = { 0 } };
	if (!(rd32(NGD_INT_STAT) & NGD_RX_RCVD))
		return 0;
	m.w[0] = rd32(NGD_RX_MSG);
	const unsigned len = m.b[0] & 0x1f;
	for (unsigned i = 1; i < (len + 3) / 4; i++)
		m.w[i] = rd32(NGD_RX_MSG + 4 * i);
	wr32(NGD_INT_CLR, NGD_RX_RCVD);
	const unsigned mt = m.b[0] >> 5, mc = m.b[1] & 0x7f;
	if (mt == SLIM_MT_SRC_USER && mc == 0) {
		slim_cap = 1;
	} else if (len >= 4 && ((mt == SLIM_MT_CORE && (mc == 0x64 || mc == 0x24)) ||
		   (mt == SLIM_MT_SRC_USER && (mc == 0x0e || mc == 0x25)))) {
		slim_rtid = m.b[3];
		slim_rlen = (uint8_t)(len - 4);
		memcpy(slim_rb, m.b + 4, slim_rlen);
		slim_have = 1;
	} else if (slim_strange++ < 10) {
		printf("slim: < type %u code %#x from %#x, %u bytes: %08x %08x\n", mt, mc, m.b[2], len, m.w[0], m.w[1]);
	}
	return 1;
}

/* a message to logical address LA: PAYLOAD after the 3-byte header */
static int ngd_send(unsigned mt, unsigned mc, uint8_t la, const uint8_t *payload, unsigned n)
{
	union { uint32_t w[8]; uint8_t b[32]; } m = { .w = { 0 } };
	const unsigned len = 3 + n;
	if (len > 31)
		return -1;
	m.w[0] = len | mt << 5 | mc << 8 | (uint32_t)la << 16;
	memcpy(m.b + 3, payload, n);
	wr32(NGD_INT_CLR, NGD_TX_SENT | NGD_TX_BAD | NGD_DEV_ERR);
	for (unsigned i = 0; i < (len + 3) / 4; i++)
		wr32(NGD_TX_MSG + 4 * i, m.w[i]);
	const uint64_t end = edge_ms() + 100;
	for (;;) {
		const uint32_t st = rd32(NGD_INT_STAT);
		if (st & (NGD_TX_BAD | NGD_DEV_ERR)) {
			wr32(NGD_INT_CLR, st & ~NGD_RX_RCVD);
			if (slim_tx_errors++ < 10)
				printf("slim: message %u/%#x to %#x refused: interrupts %#x\n", mt, mc, la, st);
			return -1;
		}
		if (st & NGD_TX_SENT) {
			wr32(NGD_INT_CLR, NGD_TX_SENT);
			return 0;
		}
		if (edge_ms() > end) {
			if (slim_tx_errors++ < 10)
				printf("slim: message %u/%#x to %#x never left: interrupts %#x status %#x\n", mt, mc, la, st, rd32(NGD_STATUS));
			return -1;
		}
	}
}

/* wait for the answer to TID; the sound that plays meanwhile keeps being served */
static int slim_answer(uint8_t tid, unsigned ms)
{
	const uint64_t end = edge_ms() + ms;
	uint64_t served = edge_ms();
	while (edge_ms() <= end) {
		if (ngd_poll()) {
			if (slim_have && slim_rtid == tid)
				return 0;
			continue;
		}
		if (edge_ms() != served) {
			edge_poll(0);
			served = edge_ms();
		}
	}
	return -1;
}

static uint8_t slim_next_tid(void)
{
	slim_have = 0;
	slim_tid = slim_tid >= 250 ? 1 : (uint8_t)(slim_tid + 1);
	return slim_tid;
}

/* a request to the manager that it acknowledges with its tid: at most 16 bytes, tid goes to p[at] */
static int slim_mgr(unsigned mc, uint8_t *p, unsigned n, unsigned at, const char *what)
{
	const uint8_t tid = slim_next_tid();
	p[at] = tid;
	int rc = ngd_send(SLIM_MT_USER, mc, SLIM_LA_MGR, p, n);
	if (!rc)
		rc = slim_answer(tid, 1000);
	if (rc)
		printf("slim: %s: no answer\n", what);
	return rc;
}

static int slim_laddr(const uint8_t ea[6], uint8_t *la)
{
	uint8_t p[7];
	static const uint8_t none[6];
	memcpy(p + 1, ea, 6);
	if (slim_mgr(0x0d, p, 7, 0, "address query"))
		return -1;
	if (slim_rlen < 7 || !memcmp(slim_rb, none, 6))
		return 1;		/* not on the bus (yet) */
	*la = slim_rb[6];
	return 0;
}

static int slim_rd8(uint8_t la, unsigned off, uint8_t *v)
{
	const uint16_t ec = (uint16_t)(1u << 3 | (off & 0xfff) << 4);
	uint8_t p[3] = { slim_next_tid(), (uint8_t)ec, (uint8_t)(ec >> 8) };
	if (ngd_send(SLIM_MT_CORE, 0x60, la, p, 3) || slim_answer(p[0], 200) || slim_rlen < 1)
		return -1;
	*v = slim_rb[0];
	return 0;
}

static int slim_wr8(uint8_t la, unsigned off, uint8_t v)
{
	const uint16_t ec = (uint16_t)(1u << 3 | (off & 0xfff) << 4);
	uint8_t p[3] = { (uint8_t)ec, (uint8_t)(ec >> 8), v };
	return ngd_send(SLIM_MT_CORE, 0x68, la, p, 3);
}

/* ---- the WCD9340 codec: 256-byte pages behind a window at 0x800, the page number in the window's first byte ---- */

static uint8_t wcd_la, wcd_ifd_la;
static int wcd_page = -1, wcd_bad, mic_codec_known;

static int wcd_reach(unsigned reg)
{
	const int page = (int)(reg >> 8);
	if (page == wcd_page)
		return 0;
	if (slim_wr8(wcd_la, 0x800, (uint8_t)page)) {
		wcd_page = -1;
		return -1;
	}
	wcd_page = page;
	return 0;
}

static int wcd_rd(unsigned reg)
{
	uint8_t v = 0;
	if (wcd_reach(reg) || slim_rd8(wcd_la, 0x800 + (reg & 0xff), &v)) {
		wcd_bad++;
		return -1;
	}
	return v;
}

static void wcd_wr(unsigned reg, uint8_t v)
{
	if (wcd_reach(reg) || slim_wr8(wcd_la, 0x800 + (reg & 0xff), v))
		wcd_bad++;
}

static void wcd_upd(unsigned reg, uint8_t mask, uint8_t v)
{
	const int o = wcd_rd(reg);
	if (o >= 0 && ((uint8_t)o & mask) != v)
		wcd_wr(reg, (uint8_t)((o & ~mask) | v));
}

/* its SLIMbus side is a second device, always on page 0 */
static void ifd_wr(unsigned reg, uint8_t v)
{
	if (slim_wr8(wcd_ifd_la, 0x800 + reg, v))
		wcd_bad++;
}

static int ifd_rd(unsigned reg)
{
	uint8_t v = 0;
	return slim_rd8(wcd_ifd_la, 0x800 + reg, &v) ? -1 : v;
}

#define WCD_RESET_PIN	(TLMM_SOUTH + 0x1000ull * 143)

static void wcd_reset(void)
{
	wr32(WCD_RESET_PIN + 4, 0);
	wr32(WCD_RESET_PIN, 1u << 9 | 3u << 6 | 1u);	/* GPIO, output, 8 mA, pull down (aud_active) */
	usleep(20000);
	wr32(WCD_RESET_PIN + 4, 2);
	usleep(20000);
	wcd_page = -1;
	mic_codec_known = 0;
	printf("mic: codec out of reset (pin %#x/%#x)\n", rd32(WCD_RESET_PIN), rd32(WCD_RESET_PIN + 4));
}

/*
 * The SLIMbus controller's streams (live DT iommu_slim_ctrl_cb: 0x1b46 mask 8, 0x1b4d mask 2, 0x1b50 mask 1): Android puts them
 * through untranslated too. Into the bank smmu_adsp_identity made; a stream the hypervisor does not take is only logged.
 */
static void smmu_slim(void)
{
	static int done;
	static const uint16_t want[][2] = { { 0x1b46, 8 }, { 0x1b4d, 2 }, { 0x1b50, 1 } };
	if (done)
		return;
	done = 1;
	const int lock = smmu_lock();
	const uint64_t s = SMMU_PA;
	const uint32_t nsmr = rd32(s + 0x20) & 0xff;
	int cb = -1;
	for (uint32_t i = 0; i < nsmr && i < 128 && cb < 0; i++) {
		const uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		if ((smr >> 31) && sid_match(smr, 0x1b21, 0) && ((s2cr >> 16) & 3) == 0)
			cb = (int)(s2cr & 0xff);
	}
	for (unsigned k = 0; k < 3 && cb >= 0; k++) {
		int slot = -1, have = 0;
		for (uint32_t i = 0; i < nsmr && i < 128; i++) {
			const uint32_t smr = rd32(s + 0x800 + 4 * i);
			if ((smr >> 31) && sid_match(smr, want[k][0], want[k][1]))
				have = 1;
			else if (!(smr >> 31) && slot < 0)
				slot = (int)i;
		}
		if (have || slot < 0) {
			printf("smmu: SLIMbus %#x: %s\n", want[k][0], have ? "already matched" : "no free SMR");
			continue;
		}
		wr32(s + 0xc00 + 4 * slot, (uint32_t)cb);
		wr32(s + 0x800 + 4 * slot, 1u << 31 | (uint32_t)want[k][1] << 16 | want[k][0]);
		const uint32_t smr = rd32(s + 0x800 + 4 * slot);
		if (!(smr >> 31))
			wr32(s + 0xc00 + 4 * slot, 2u << 16);
		printf("smmu: SLIMbus %#x -> CB%d via SMR%d: %s\n", want[k][0], cb, slot, smr >> 31 ? "ok" : "not taken by the hypervisor");
	}
	smmu_unlock(lock);
}

static int slim_on;

static int slim_up(void)
{
	static const uint8_t sat[4] = { 0xd9, 0xc5, 1, 1 };
	static const uint8_t ea_codec[6] = { 0, 1, 0x50, 2, 0x17, 2 }, ea_ifd[6] = { 0, 0, 0x50, 2, 0x17, 2 };
	static int selected;
	if (slim_on)
		return 0;
	if (!slim_port)
		slim_from_log();
	if (!slim_port) {
		printf("mic: the ADSP announced no SLIMbus service (0x301)\n");
		return -1;
	}
	printf("mic: 1 streams, clock, codec reset\n");
	smmu_slim();
	const uint32_t off = 4, one = 1;
	const int clk = pm_rpmh("lnbclka2", 1, &off, &one);	/* the codec's reference clock, LN_BB_CLK2 */
	if ((rd32(WCD_RESET_PIN) & (1u << 9 | 0x3c)) != 1u << 9 || !(rd32(WCD_RESET_PIN + 4) & 2))
		wcd_reset();
	int sel = 0;
	if (!selected) {
		sel = slim_qmi(0x20, 0, 2);		/* controller 0, the ADSP is its master */
		selected = 1;				/* an earlier adspd may have chosen it: its refusal is not the end */
	}
	const int pw = slim_qmi(0x21, 2, -1);		/* power: active */
	printf("mic: clock %d, SLIMbus service %u:%x: select %#x, power %#x\n", clk, slim_node, slim_port, sel, pw);
	if (pw)
		return -1;			/* its registers have no clock: do not touch them */
	usleep(1000);
	printf("mic: 2 controller registers\n");
	const uint32_t st0 = rd32(NGD_STATUS);
	slim_cap = 0;
	wr32(NGD_INT_CLR, 0xffffffff);
	wr32(NGD_INT_EN, 0xfe000000);		/* for the status bits; the line itself stays masked in the kernel */
	wr32(NGD_CFG, 1);			/* on, without the BAM message queues */
	uint64_t end = edge_ms() + (st0 & NGD_HAS_LADDR ? 100 : 1500);
	while (!slim_cap && edge_ms() < end)
		if (!ngd_poll())
			edge_poll(1);
	printf("mic: SLIMbus controller version %#x, status %#x -> %#x, manager %s\n", rd32(SLIM_PA) >> 16, st0, rd32(NGD_STATUS),
	       slim_cap ? "asked for us" : "said nothing");
	if (!slim_cap && !(rd32(NGD_STATUS) & NGD_HAS_LADDR)) {
		printf("mic: interrupts %#x, config %#x, bus pins %#x %#x %#x\n", rd32(NGD_INT_STAT), rd32(NGD_CFG),
		       rd32(TLMM_SOUTH + 0x1000ull * 149), rd32(TLMM_SOUTH + 0x1000ull * 150), rd32(TLMM_SOUTH + 0x1000ull * 151));
		(void)slim_qmi(0x21, 1, -1);
		return -1;
	}
	if (slim_cap && ngd_send(SLIM_MT_SRC_USER, 1, SLIM_LA_MGR, sat, 4)) {
		(void)slim_qmi(0x21, 1, -1);
		return -1;
	}
	wcd_page = -1;
	int a = 1, b = 1;
	for (int t = 0; t < 40 && (a || b); t++) {
		if (a)
			a = slim_laddr(ea_codec, &wcd_la);
		if (b)
			b = slim_laddr(ea_ifd, &wcd_ifd_la);
		if (a < 0 || b < 0)
			break;
		if (t == 15 && (a || b))
			wcd_reset();		/* it was on before the bus was: let it report itself again */
		if (a || b)
			edge_poll(20);
	}
	printf("mic: codec on the bus: %s (address %#x), its bus side: %s (%#x)\n", a ? "NO" : "yes", wcd_la, b ? "NO" : "yes", wcd_ifd_la);
	if (a || b) {
		(void)slim_qmi(0x21, 1, -1);
		return -1;
	}
	slim_on = 1;
	return 0;
}

static void slim_down(void)
{
	const uint32_t off = 4, zero = 0;
	if (!slim_on)
		return;
	slim_on = 0;
	(void)slim_qmi(0x21, 1, -1);		/* power: inactive. None of its registers after this */
	(void)pm_rpmh("lnbclka2", 1, &off, &zero);
}

/* ---- the codec's microphone path ---- */

static int mic_input = 2;			/* DMIC2: OnePlus's handset and speaker microphone */
static int mic_gain = 12;			/* dB; OnePlus's DEC7 Volume 102 is 18; not judged with speech yet */

#define MIC_INPUTS	11

static const char *mic_name(int n)
{
	static const char *const t[MIC_INPUTS] = { "digital 0", "digital 1", "digital 2", "digital 3", "digital 4", "digital 5",
		"analog 1", "analog 2", "analog 3", "analog 4", "analog 5" };
	return t[n];
}

/* decimator 7's source: digital microphone N, or analog input N-5 through its converter (18 dB) */
static void wcd_mic_input(int n)
{
	const int adc = n < 6 ? 0 : n < 10 ? n - 5 : 4;
	if (adc) {
		const uint8_t hold = adc & 1 ? 0x40 : 0x20;
		const unsigned hold_reg = adc < 3 ? 0x060f : 0x0611;
		if (adc == 4)
			wcd_upd(0x0727, 0x80, n == 10 ? 0x80 : 0);
		wcd_upd(hold_reg, hold, hold);
		wcd_upd(0x060d + (unsigned)adc, 0x9f, 0x80 | 12);
		wcd_upd(0x0d29, 0x07, (uint8_t)adc);
		wcd_upd(0x0d25, 0x0c, 0x04);
		wcd_upd(0x0aa2, 0x80, 0);
		usleep(5000);
		wcd_upd(hold_reg, hold, 0);
	} else {
		wcd_upd(0x0d29, 7u << 3, (uint8_t)((n + 1) << 3));
		wcd_upd(0x0d25, 0x0c, 0x00);
		wcd_upd(0x0aa2, 0x80, 0x80);
	}
	for (int a = 1; a <= 4; a++)
		if (a != adc)
			wcd_upd(0x060d + (unsigned)a, 0x80, 0);
}

static int wcd_mic_on(int all)
{
	wcd_bad = 0;
	printf("mic: 3 codec setup\n");
	if (!mic_codec_known) {
		const int id0 = wcd_rd(0x21), id1 = wcd_rd(0x22), id2 = wcd_rd(0x23), id3 = wcd_rd(0x24);
		printf("mic: codec id %02x%02x, revision %02x%02x\n", id3 & 0xff, id2 & 0xff, id1 & 0xff, id0 & 0xff);
		if (wcd_bad)
			return -1;
		wcd_wr(0x0009, 0x01);			/* the digital core's supplies, then its resets */
		wcd_wr(0x071b, 0x19);
		wcd_wr(0x071c, 0x15);
		usleep(1100);
		wcd_wr(0x0011, 0x05);
		wcd_wr(0x0011, 0x07);
		wcd_wr(0x0009, 0x03);
		wcd_wr(0x0009, 0x07);
		wcd_wr(0x0011, 0x03);
		mic_codec_known = !wcd_bad;
	}
	/* bias and the master clock: 19.2 MHz in, halved */
	wcd_upd(0x0003, 0x07, 0x05);
	wcd_upd(0x0601, 0x80, 0x80);
	wcd_upd(0x0601, 0x40, 0x40);
	usleep(1100);
	wcd_upd(0x0601, 0x60, 0x00);
	wcd_upd(0x0602, 0x8c, 0x84);
	wcd_upd(0x0711, 0x80, 0x80);
	wcd_upd(0x0711, 0x30, 0x10);
	wcd_upd(0x0711, 0x02, 0x00);
	wcd_upd(0x0711, 0x01, 0x01);
	wcd_upd(0x0d42, 0x01, 0x01);
	wcd_upd(0x0d41, 0x01, 0x01);
	wcd_upd(0x0002, 0x03, 0x00);
	wcd_upd(0x0603, 0x80, 0x80);
	usleep(200);
	/* what OnePlus's driver sets once the clock runs, the part that concerns recording (the core drops writes without it) */
	static const struct { uint16_t reg; uint8_t mask, v; } init[] = {
		{ 0x021b, 0x80, 0x00 },			/* digital microphones out of reset */
		{ 0x0d82, 0x03, 0x03 }, { 0x0002, 0x08, 0x00 }, { 0x8019, 0xff, 0x0a }, { 0x801a, 0xff, 0x0a }, { 0x803b, 0x0c, 0x00 },
		{ 0x0214, 0x60, 0x00 }, { 0x021c, 0x10, 0x10 }, { 0x0213, 0x1f, 0x09 }, { 0x0629, 0xff, 0x75 },
		{ 0x066b, 0xff, 0xfa }, { 0x066e, 0xff, 0xfa }, { 0x0671, 0xff, 0xfa }, { 0x0674, 0xff, 0xfa }, { 0x066c, 0x07, 0x01 },
		{ 0x0aa3, 0x01, 0x00 },
	};
	for (unsigned i = 0; i < sizeof(init) / sizeof(init[0]); i++)
		wcd_upd(init[i].reg, init[i].mask, init[i].v);
	/* biases 1-4 (live DT: 2.7, 2.7, 1.8, 2.7 V); DMIC 0/1 are on bias 1, 2/3 on 3, 4/5 on 4, the headset on 2. 2.4 MHz */
	static const uint8_t volts[4] = { 34, 34, 16, 34 }, pair_bias[3] = { 0, 2, 3 };
	for (int b = 0; b < 4; b++)
		if (all || mic_input >= 6 || b == pair_bias[mic_input / 2])
			wcd_upd(0x0622 + (unsigned)(b == 0 ? 0 : b + (b > 1)), 0xff, 0x40 | volts[b]);
	for (int p = 0; p < 3; p++)
		if (all || mic_input / 2 == p)
			wcd_upd(0x0218 + (unsigned)p, 0x0f, 0x05);
	usleep(2000);
	/* decimator 7: 48 kHz, 150 Hz high pass, to SLIMbus port 7 */
	wcd_upd(0x0aa2, 0x66, 0x40);
	wcd_mic_input(mic_input);
	wcd_upd(0x0d3b, 0xc0, 0x80);
	wcd_upd(0x0aa1, 0x1f, 0x04);
	wcd_upd(0x0aa1, 0x20, 0x20);
	wcd_upd(0x0aa9, 0x02, 0x02);
	usleep(1100);
	wcd_upd(0x0aa9, 0x02, 0x00);
	wcd_wr(0x0aa4, (uint8_t)mic_gain);
	ifd_wr(0x100 + 4 * MIC_TX_PORT, 1u << MIC_TX_PORT);
	ifd_wr(0x101 + 4 * MIC_TX_PORT, 0);
	ifd_wr(0x50 + MIC_TX_PORT, 0x05);		/* on, 12-byte water mark */
	return wcd_bad ? -1 : 0;
}

static void wcd_mic_off(void)
{
	ifd_wr(0x50 + MIC_TX_PORT, 0);
	wcd_upd(0x0aa1, 0x20, 0x00);
	for (unsigned p = 0; p < 3; p++)
		wcd_upd(0x0218 + p, 0x01, 0x00);
	for (unsigned a = 0; a < 4; a++)
		wcd_upd(0x060e + a, 0x80, 0);
	wcd_upd(0x0622, 0xc0, 0);
	wcd_upd(0x0623, 0xc0, 0);
	wcd_upd(0x0625, 0xc0, 0);
	wcd_upd(0x0626, 0xc0, 0);
	wcd_upd(0x0602, 0x84, 0x00);
	wcd_upd(0x0711, 0x81, 0x00);
	wcd_upd(0x0601, 0xc0, 0x00);
}

static void wcd_mic_show(void)
{
	static const uint16_t r[] = { 0x0601, 0x0711, 0x0d41, 0x0d42, 0x0622, 0x0625, 0x0219, 0x021b, 0x0d25, 0x0d29, 0x0d3b, 0x0aa1, 0x0aa2, 0x0aa4 };
	printf("mic: codec");
	for (unsigned i = 0; i < sizeof(r) / sizeof(r[0]); i++)
		printf(" %x=%02x", r[i], wcd_rd(r[i]) & 0xff);
	printf("; port %02x channels %02x, status %02x source %02x\n", ifd_rd(0x50 + MIC_TX_PORT) & 0xff,
	       ifd_rd(0x100 + 4 * MIC_TX_PORT) & 0xff, ifd_rd(0x36) & 0xff, ifd_rd(0x70 + MIC_TX_PORT) & 0xff);
}

/* ---- the bus channel ---- */

static int slim_chan_up;

static int slim_reconfigure(void)
{
	uint8_t p[2] = { 0, wcd_la };
	return slim_mgr(0x24, p, 2, 0, "reconfigure");
}

/*
 * 48 kHz as 3 * 4 kHz * 2^2, isochronous, 16 bits, as Qualcomm's own driver defines it. The first byte is the data format in the top 3
 * bits and only 5 bits of the codec's address (2026-12-26: the whole address, as Linux sends it, 0xcf, is format 6: the codec's
 * port overflowed and the DSP got zeros). shape 0: format not given, as Qualcomm; 1: linear PCM
 */
static int slim_channel_on(int shape)
{
	uint8_t c[4] = { wcd_la, MIC_TX_PORT, MIC_CHANNEL, 0 };
	if (slim_mgr(0x2c, c, 4, 3, "connect the port"))
		return -1;
	uint8_t d[6] = { (uint8_t)(shape << 5 | (wcd_la & 0x1f)), 4 | 1u << 5, 2u << 4, 3 | 0x80, 0, MIC_CHANNEL };
	if (slim_mgr(0x21, d, 6, 4, "define the channel") || slim_reconfigure())
		return -1;
	slim_chan_up = 1;
	return 0;
}

static void slim_channel_off(void)
{
	if (!slim_chan_up)
		return;
	slim_chan_up = 0;
	uint8_t r[3] = { (uint8_t)(2u << 6 | (wcd_la & 0x1f)), 0, MIC_CHANNEL };
	slim_mgr(0x23, r, 3, 1, "remove the channel");
	slim_reconfigure();
	uint8_t p[3] = { wcd_la, MIC_TX_PORT, 0 };
	slim_mgr(0x2e, p, 3, 2, "disconnect the port");
}

/* ---- the ADSP's side ---- */

static struct sweetmic *mic_ring;
static int mic_on, mic_open, mic_copp = -1, mic_afe;
static uint32_t mic_mem;
static unsigned mic_done, mic_errors, mic_starts;
static struct { uint64_t n, zero; double sum, sq; int peak; } mic_lv;
static int16_t *mic_rec;
static size_t mic_rec_n, mic_rec_max;

static int mic_ring_open(void)
{
	if (mic_ring)
		return 0;
	int fd = open(SWEETMIC_PATH, O_RDWR | O_CREAT, 0666);
	if (fd < 0 || ftruncate(fd, SWEETMIC_SIZE) || fchmod(fd, 0666)) {
		perror(SWEETMIC_PATH);
		if (fd >= 0)
			close(fd);
		return -1;
	}
	void *m = mmap(NULL, SWEETMIC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED)
		return -1;
	mic_ring = m;
	mic_ring->want = 0;
	mic_ring->rate = SWEETMIC_RATE;
	mic_ring->frames = SWEETMIC_FRAMES;
	mic_ring->channels = 1;
	mic_ring->magic = SWEETMIC_MAGIC;
	return 0;
}

static int mic_read(unsigned idx)
{
	const uint32_t rd[5] = { (uint32_t)(MIC_PA + (uint64_t)idx * MIC_BYTES), PCM_SID_MSW, mic_mem, MIC_BYTES, idx };
	uint8_t b[sizeof(struct apr_hdr) + sizeof(rd)];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_CMD, .pkt_size = sizeof(b),
		.src_svc = APR_SVC_ASM, .src_domain = APR_DOMAIN_APPS, .src_port = MIC_PORT,
		.dest_svc = APR_SVC_ASM, .dest_domain = APR_DOMAIN_ADSP, .dest_port = MIC_PORT,
		.token = idx, .opcode = 0x00010dac,	/* ASM_DATA_CMD_READ_V2 */
	};
	memcpy(b, &h, sizeof(h));
	memcpy(b + sizeof(h), rd, sizeof(rd));
	return edge_send(CH_APR, b, sizeof(b));
}

/* ASM_DATA_EVENT_READ_DONE_V2 { status, address, address high, handle, bytes, offset, ... } */
static void mic_read_done(uint32_t token, const uint32_t *w)
{
	int16_t s[MIC_FRAMES];
	const unsigned idx = token % MIC_BUFS;
	if (!mic_open)
		return;
	if (++mic_done <= 9) {
		/* the first 100 ms are the converter settling */
	} else if (w[0]) {
		if (mic_errors++ < 5)
			printf("mic: buffer %u: status %#x\n", idx, w[0]);
	} else {
		const uint32_t n = w[4] && w[4] <= MIC_BYTES ? w[4] / 2 : MIC_FRAMES;
		pm_rd(MIC_PA + (uint64_t)idx * MIC_BYTES, s, sizeof(s));
		uint64_t at = mic_ring->wpos;
		for (uint32_t i = 0; i < n; i++) {
			const int v = s[i];
			mic_ring->data[(at + i) % SWEETMIC_FRAMES] = s[i];
			mic_lv.sum += v;
			mic_lv.sq += (double)v * v;
			mic_lv.zero += v == 0;
			if (abs(v) > mic_lv.peak)
				mic_lv.peak = abs(v);
			if (mic_rec && mic_rec_n < mic_rec_max)
				mic_rec[mic_rec_n++] = s[i];
		}
		mic_lv.n += n;
		__atomic_store_n(&mic_ring->wpos, at + n, __ATOMIC_RELEASE);
	}
	mic_read((idx + MIC_INFLIGHT) % MIC_BUFS);
}

/* loudness without the constant part, dB below full scale */
static double mic_db(void)
{
	if (!mic_lv.n)
		return -200;
	const double mean = mic_lv.sum / (double)mic_lv.n, var = mic_lv.sq / (double)mic_lv.n - mean * mean;
	return var < 1e-6 ? -120 : 10 * log10(var / (32768.0 * 32768.0));
}

static void mic_level(const char *what)
{
	printf("mic: %s: %.2f s of sound, %.1f dB, peak %d, mean %.0f, zeros %.0f%%\n", what, (double)mic_lv.n / 48000, mic_db(), mic_lv.peak,
	       mic_lv.n ? mic_lv.sum / (double)mic_lv.n : 0, mic_lv.n ? 100.0 * (double)mic_lv.zero / (double)mic_lv.n : 0);
}

static void mic_dsp_close(int copp, uint32_t handle)
{
	(void)apr_cmd_ex(APR_SVC_ASM, ASM_STREAM_CMD_CLOSE, MIC_PORT, MIC_SESSION, NULL, 0, 0);
	if (copp >= 0)
		(void)apr_cmd_ports(APR_SVC_ADM, ADM_CMD_DEVICE_CLOSE_V5, MIC_AFE_PORT, (uint16_t)copp, (uint32_t)MIC_AFE_PORT << 16, NULL, 0, 0);
	if (handle)
		(void)apr_cmd_ex(APR_SVC_ASM, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, 0, MIC_SESSION << 8, &handle, sizeof(handle), 0);
	unlink(MIC_LEFTOVERS);
}

static int mic_dsp_afe(void)
{
	struct __attribute__((packed)) {
		uint16_t port_id, payload_size;
		uint32_t addr_lsw, addr_msw, mem_map_handle;
		uint32_t module_id, param_id;
		uint16_t param_size, reserved;
		uint32_t minor;
		uint16_t dev, bits, format, channels;
		uint8_t map[8];
		uint32_t rate;
	} p = {
		.port_id = MIC_AFE_PORT, .payload_size = 12 + 24, .module_id = AFE_MODULE_AUDIO_DEV_INTERFACE,
		.param_id = 0x00010212 /* SLIMbus config */, .param_size = 24, .minor = 1, .bits = 16, .channels = 1,
		.map = { MIC_CHANNEL }, .rate = 48000,
	};
	printf("mic: 4 ADSP port, channel, stream\n");
	const int st = apr_cmd(APR_SVC_AFE, AFE_PORT_CMD_SET_PARAM_V2, &p, sizeof(p));
	printf("mic: AFE port %#x on channel %u -> %d\n", MIC_AFE_PORT, MIC_CHANNEL, st);
	if (st)
		return -1;
	mic_afe = afe_port(MIC_AFE_PORT, 1) == 0;
	return mic_afe ? 0 : -1;
}

static int mic_dsp_stream(void)
{
	struct __attribute__((packed)) {
		uint16_t pool, nregions;
		uint32_t flags, lsw, msw, size;
	} map = { ADSP_MEMORY_MAP_SHMEM8_4K_POOL, 1, 0, (uint32_t)MIC_PA, PCM_SID_MSW, MIC_BYTES * MIC_BUFS };
	int st = apr_cmd_ex(APR_SVC_ASM, ASM_CMD_SHARED_MEM_MAP_REGIONS, 0, MIC_SESSION << 8, &map, sizeof(map), ASM_CMDRSP_SHARED_MEM_MAP_REGIONS);
	mic_mem = st ? 0 : rsp2_w[0];
	const uint32_t rd[5] = { 0, 0 /* from the device matrix */, ASM_NULL_POPP_TOPOLOGY, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2, 16 };
	const int o = mic_mem ? apr_cmd_ex(APR_SVC_ASM, 0x00010db4 /* OPEN_READ_V3 */, MIC_PORT, MIC_SESSION, rd, sizeof(rd), 0) : -1;
	struct __attribute__((packed)) {
		uint16_t flags, mode, ep1, ep2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} adm = { 0, 2 /* live record */, MIC_AFE_PORT, 0xffff, NULL_COPP_TOPOLOGY, 1, 16, 48000, { 3 } };
	int a = -1, r = -1, e = -1, g = -1;
	if (!o) {
		a = apr_cmd_ex(APR_SVC_ADM, ADM_CMD_DEVICE_OPEN_V5, MIC_AFE_PORT, (uint32_t)MIC_AFE_PORT << 16, &adm, sizeof(adm),
			       ADM_CMDRSP_DEVICE_OPEN_V5);
		if (!a && rsp2_opcode == ADM_CMDRSP_DEVICE_OPEN_V5)
			a = (int)rsp2_w[0];
	}
	if (!a) {
		mic_copp = (int)(rsp2_w[1] & 0xffff);
		FILE *f = fopen(MIC_LEFTOVERS, "w");	/* for the next adspd in this ADSP boot */
		if (f) {
			fprintf(f, "%x %d\n", mic_mem, mic_copp);
			fclose(f);
		}
		struct __attribute__((packed)) {
			uint32_t matrix, nsessions;
			uint16_t session, ncopps, copp, pad;
		} route = { 1 /* capture */, 1, MIC_SESSION, 1, (uint16_t)mic_copp, 0 };
		r = apr_cmd_ex(APR_SVC_ADM, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, 0, 0, &route, sizeof(route), 0);
	}
	if (!r) {
		struct __attribute__((packed)) {
			uint32_t param, param_size, frames_per_buf, blk_size;
			uint16_t channels, bits;
			uint32_t rate;
			uint16_t is_signed, reserved;
			uint8_t map[8];
		} enc = { 0x00010da3, 28, 0, 20, 1, 16, 48000, 1, 0, { 3 } };
		e = apr_cmd_ex(APR_SVC_ASM, 0x00010c10 /* SET_ENCDEC_PARAM */, MIC_PORT, MIC_SESSION, &enc, sizeof(enc), 0);
	}
	if (!e) {
		const uint32_t run[3] = { 0, 0, 0 };
		mic_done = mic_errors = 0;
		memset(&mic_lv, 0, sizeof(mic_lv));
		mic_open = 1;
		for (unsigned i = 0; i < MIC_INFLIGHT; i++)
			mic_read(i);
		g = apr_cmd_ex(APR_SVC_ASM, ASM_SESSION_CMD_RUN_V2, MIC_PORT, MIC_SESSION, run, sizeof(run), 0);
	}
	printf("mic: stream: map %d, open %d, adm %d (copp %d), route %d, format %d, run %d\n", st, o, a, mic_copp, r, e, g);
	return g ? -1 : 0;
}

static void mic_stop(void)
{
	mic_open = 0;
	if (mic_mem || mic_copp >= 0)
		mic_dsp_close(mic_copp, mic_mem);
	mic_mem = 0;
	mic_copp = -1;
	if (slim_on)
		slim_channel_off();
	if (mic_afe)
		afe_port(MIC_AFE_PORT, 0);
	mic_afe = 0;
	if (slim_on)
		wcd_mic_off();
	slim_down();
	mic_on = 0;
}

static int mic_start(int shape, int all)
{
	static int cleaned;
	if (mic_on)
		return 0;
	const uint64_t t0 = edge_ms();
	mic_starts++;
	if (mic_ring_open() || (!smmu_done && smmu_adsp_identity()))
		return -1;
	if (!cleaned) {
		cleaned = 1;
		FILE *f = fopen(MIC_LEFTOVERS, "r");
		if (f) {
			uint32_t h = 0;
			int c = -1;
			if (fscanf(f, "%x %d", &h, &c) == 2)
				mic_dsp_close(c, h);
			fclose(f);
			(void)afe_port(MIC_AFE_PORT, 0);
		}
	}
	mic_on = 1;
	if (slim_up() || wcd_mic_on(all)) {
		if (slim_on)
			printf("mic: the codec refused %d register accesses\n", wcd_bad);
		mic_stop();
		return -1;
	}
	if (mic_dsp_afe() || slim_channel_on(shape) || mic_dsp_stream()) {
		wcd_mic_show();
		mic_stop();
		return -1;
	}
	printf("mic: running after %llu ms\n", (unsigned long long)(edge_ms() - t0));
	return 0;
}

static void mic_wait(unsigned ms)
{
	const uint64_t end = edge_ms() + ms;
	while (edge_ms() < end) {
		edge_poll(10);
		smp2p_service();
	}
}

static void mic_wav(const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f)
		return;
	const uint32_t bytes = (uint32_t)(mic_rec_n * 2), riff = 36 + bytes, sixteen = 16, rate = 48000, bps = 96000;
	const uint16_t fmt[2] = { 1, 1 }, al[2] = { 2, 16 };
	fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&sixteen, 4, 1, f);
	fwrite(fmt, 2, 2, f); fwrite(&rate, 4, 1, f); fwrite(&bps, 4, 1, f); fwrite(al, 2, 2, f);
	fwrite("data", 1, 4, f); fwrite(&bytes, 4, 1, f); fwrite(mic_rec, 2, mic_rec_n, f);
	fclose(f);
}

/* sound: buffers come, and they are neither silence nor one stuck value */
static int mic_alive(void)
{
	return mic_lv.n > 4800 && mic_lv.zero * 10 < mic_lv.n * 9 && mic_db() > -100;
}

static void mic_rec_start(unsigned secs)
{
	free(mic_rec);
	mic_rec_n = 0;
	mic_rec_max = secs * 48000;
	mic_rec = malloc(mic_rec_max * 2);
}

static void mic_rec_end(const char *path)
{
	if (mic_rec)
		mic_wav(path);
	free(mic_rec);
	mic_rec = NULL;
}

static void mic_test(unsigned secs)
{
	const int usual = mic_input;
	int ok = 0;
	if (mic_on)
		mic_stop();
	for (int shape = 0; shape < 2 && !ok; shape++) {
		int best = -1;
		double db[MIC_INPUTS], top = -200;
		printf("mic: == test, channel data format %d\n", shape);
		if (mic_start(shape, 1)) {
			if (!mic_codec_known)
				break;		/* the codec was not reached: the channel is not the question */
			continue;
		}
		mic_wait(500);			/* the high pass settles */
		ifd_wr(0x3a, 1u << MIC_TX_PORT);	/* forget the start's port errors */
		mic_wait(300);
		wcd_mic_show();
		mic_rec_start(MIC_INPUTS);
		for (int i = 0; i < MIC_INPUTS; i++) {	/* which input hears something: a second of each */
			const size_t from = (size_t)i * 48000;
			while (mic_rec && mic_rec_n < from && mic_rec_n < mic_rec_max)
				mic_rec[mic_rec_n++] = 0;
			mic_rec_max = mic_rec_n;	/* hold the recording while the input changes */
			wcd_mic_input(i);
			mic_wait(300);
			memset(&mic_lv, 0, sizeof(mic_lv));
			mic_rec_n = from;
			mic_rec_max = from + 48000;
			mic_wait(1000);
			mic_level(mic_name(i));
			db[i] = mic_alive() ? mic_db() : -200;
			if (db[i] > top) {
				top = db[i];
				best = i;
			}
		}
		mic_rec_end(MIC_WAV_ALL);
		if (best >= 0) {
			if (db[usual] > top - 10)
				best = usual;
			mic_input = best;
			wcd_mic_input(best);
			mic_wait(300);
			memset(&mic_lv, 0, sizeof(mic_lv));
			printf("mic: recording %u s from %s\n", secs, mic_name(best));
			mic_rec_start(secs);
			mic_wait(secs * 1000);
			mic_level("recording");
			ok = mic_alive();
			mic_rec_end(MIC_WAV);
		} else {
			wcd_mic_show();
		}
		mic_stop();
	}
	if (ok) {
		FILE *f = fopen(MIC_ENABLE, "w");
		if (f) {
			fprintf(f, "%d\n", mic_input);
			fclose(f);
		}
		unlink(MIC_STARTING);
	} else {
		mic_input = usual;
	}
	printf("mic: test done: %s\n", ok ? "SOUND" : "NO SOUND");
}

/* serve's loop: the microphone runs while the plug-in reads, once a test has heard something */
static void mic_service(void)
{
	static uint64_t retry;
	static int fails, by_plugin;
	if (!mic_ring)
		return;
	const uint64_t want = mic_ring->want, now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	const int wanted = want != 0 && now - want < 1500000000ull;
	if (mic_on) {
		if (by_plugin && !wanted) {
			mic_level("the app stopped");
			mic_stop();
			by_plugin = 0;
		}
		return;
	}
	if (!wanted || fails >= 3 || edge_ms() < retry || access(MIC_ENABLE, F_OK))
		return;
	if (mic_starts == 0) {
		FILE *f = fopen(MIC_ENABLE, "r");
		int n;
		if (f) {
			if (fscanf(f, "%d", &n) == 1 && n >= 0 && n < MIC_INPUTS)
				mic_input = n;
			fclose(f);
		}
		/* the first start of this boot: one that took the phone down is not tried again by itself */
		if (access(MIC_STARTING, F_OK) == 0) {
			printf("mic: the last start did not finish (" MIC_STARTING "): off until a mic test\n");
			fails = 3;
			return;
		}
		const int fd = open(MIC_STARTING, O_CREAT | O_WRONLY, 0644);
		if (fd >= 0) {
			(void)fcntl(fd, F_FULLFSYNC);
			close(fd);
		}
	}
	const int rc = mic_start(0, 0);
	unlink(MIC_STARTING);
	fails = rc ? fails + 1 : 0;
	retry = edge_ms() + 5000;
	by_plugin = !rc;
}

static void mic_command(char *a)
{
	int n;
	if (!strncmp(a, "test", 4)) {
		n = atoi(a + 4);
		mic_test(n > 0 && n <= 60 ? (unsigned)n : 5);
	} else if (!strcmp(a, "on")) {
		mic_start(0, 0);
	} else if (!strcmp(a, "off")) {
		mic_stop();
	} else if (sscanf(a, "input %d", &n) == 1 && n >= 0 && n < MIC_INPUTS) {
		mic_input = n;
		if (mic_on)
			wcd_mic_input(n);
	} else if (sscanf(a, "gain %d", &n) == 1 && n >= -84 && n <= 40) {
		mic_gain = n;
		if (mic_on)
			wcd_wr(0x0aa4, (uint8_t)n);
	} else {
		printf("mic: %s, input %d, gain %d dB, %u buffers, %u errors, %u starts, plug-in %s\n", mic_on ? "on" : "off", mic_input, mic_gain,
		       mic_done, mic_errors, mic_starts, mic_ring && mic_ring->want ? "listening" : "idle");
		mic_level("since the start");
	}
}
