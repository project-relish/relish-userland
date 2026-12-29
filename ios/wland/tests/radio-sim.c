/* sim: the real radio.c against a pretend firmware and access point. Built by run.sh */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
static FILE *no_fopen(const char *a, const char *b) { (void)a; (void)b; return NULL; }
#define fopen no_fopen
static int quiet_log = 1, legacy, lose_scan;
#include <unistd.h>
static int no_access(const char *p, int m) { (void)m; return legacy && strstr(p, "wifi-legacy") ? 0 : -1; }
#define access no_access
#define printf(...) (quiet_log ? 0 : printf(__VA_ARGS__))
#include RADIO
#undef printf
#undef fopen
/* ---- stubs */
static uint64_t T = 1000;
uint64_t link_ms(void) { return T; }
unsigned link_activity; uint32_t link_irq; int verbose_link;
int link_irqs(const unsigned *s, unsigned n) { (void)s; (void)n; return -1; }
int pm_display_off(void) { return 0; }
void delay_ms(unsigned ms) { T += ms; }
static uint8_t pool[POOL_SIZE], regs[0x1000 * 16];
static uint8_t *at(uint64_t pa, size_t n) {
	if (pa >= POOL_PA && pa + n <= POOL_PA + POOL_SIZE) return pool + (pa - POOL_PA);
	if (pa >= CE_PA && pa + n <= CE_PA + sizeof(regs)) return regs + (pa - CE_PA);
	return NULL; }
static void fw_kick(uint32_t c, uint32_t idx);
int pm_rd(uint64_t pa, void *b, size_t n) { uint8_t *p = at(pa, n); if (!p) { fprintf(stderr, "BAD READ %llx\n", pa); abort(); } memcpy(b, p, n); return 0; }
int pm_wr(uint64_t pa, const void *b, size_t n) {
	if (pa >= SHADOW_PA && pa < SHADOW_PA + 64) { fw_kick((uint32_t)(pa - SHADOW_PA) / 4, *(const uint32_t *)b); return 0; }
	uint8_t *p = at(pa, n); if (!p) { fprintf(stderr, "BAD WRITE %llx\n", pa); abort(); } memcpy(p, b, n); return 0; }
uint32_t rd32(uint64_t pa) { uint32_t v; pm_rd(pa, &v, 4); return v; }
void wr32(uint64_t pa, uint32_t v) { pm_wr(pa, &v, 4); }
/* ---- pretend firmware */
static uint32_t cmds[100000], ncmd, last_phymode, last_center; static uint8_t vmac[6]; static int vdev_on = 1, vdevs_bad;
static uint8_t txf[2048]; static uint32_t txl, txn; static int hold_tx; static uint8_t mg[1024]; static uint32_t mgl, mgn;
static uint16_t comp[4096]; static uint32_t ncomp;
static int start_status = 0, answer_start = 1, start_max = 10;
static int pend_start; static uint32_t sh[12];
static void fw_kick(uint32_t c, uint32_t idx) {
	while (sh[c] != idx) {
		uint32_t w[4]; memcpy(w, at(ce[c].src_pa + sh[c] * 16ull, 16), 16);
		const uint8_t *m = at((uint64_t)w[1] << 32 | w[0], w[2] & 0xffff); sh[c] = (sh[c] + 1) & (ce[c].src_n - 1);
		if (c == 3) { uint32_t id; memcpy(&id, m + 8, 4); if (ncmd < 100000) cmds[ncmd++] = id;
			if (id == CMD_VDEV_CREATE) { if (vdev_on) vdevs_bad++; vdev_on = 1; memcpy(vmac, m + 12 + 4 + 12, 6); }
			if (id == CMD_VDEV_DELETE) vdev_on = 0;
			if (id == CMD_VDEV_START) { memcpy(&last_center, m + 12 + 4 + 72 + 4 + 4, 4); memcpy(&last_phymode, m + 12 + 4 + 72 + 4 + 12, 4); pend_start = 1; }
			if (id == CMD_MGMT_TX_SEND) { uint32_t l; memcpy(&l, m + 12 + 4 + 20, 4); mgl = l; memcpy(mg, at(s_mgmt_pa, l), l); mgn++; }
		} else if (c == 4 && m[8] == H2T_TX_FRM) { uint16_t l, i; memcpy(&l, m + 12, 2); memcpy(&i, m + 14, 2); txl = l; memcpy(txf, at(tx_pool_pa + i * 2048ull, l), l); txn++; comp[ncomp++ % 4096] = i; }
	}
	uint32_t v = idx; memcpy(at(rri_pa + 4 * c, 4), &v, 4); ep[wmi_eid].credits = 100; }
static void fw_complete(void) { if (hold_tx) return; for (uint32_t i = 0; i < ncomp; i++) { uint8_t m[6] = { 7, 0, 1, 0 }; memcpy(m + 4, &comp[i], 2); htt_rx(m, 6); } ncomp = 0; }
static void ev(uint32_t id, const void *tl, uint32_t n) { uint8_t *b = malloc(n + 4); memcpy(b, &id, 4); memcpy(b + 4, tl, n); wmi_rx(b, n + 4); free(b); }
static uint32_t ev_id = EV_VDEV_START_RESP;
static void step(void) { T += 5; sta_poll(); fw_complete(); if (pend_start && answer_start) { pend_start = 0; uint8_t m[20] = { 0 }, *p = put_tlv(m, 1, 16); put32(p + 12, (uint32_t)((int)last_phymode > start_max ? -1 : start_status)); ev(ev_id, m, 20); } if (scanning && !lose_scan) { uint8_t s[28] = { 0 }, *p = put_tlv(s, TAG_SCAN_EVENT, 24); put32(p, 2); T += 5000; ev(WMI_EV_SCAN, s, 28); } }
static void run(unsigned ms) { for (uint64_t e = T + ms; T < e;) step(); }
static void mgmt(const uint8_t *f, uint32_t n) { uint8_t *m = calloc(1, 4 + 24 + 4 + n), *p = put_tlv(m, TAG_MGMT_RX_HDR, 24); put32(p, 44); put32(p + 4, 50); put32(p + 16, n); p = put_tlv(p + 24, TAG_ARRAY_BYTE, n); memcpy(p, f, n); ev(WMI_EV_MGMT_RX, m, 32 + n); free(m); }
static const uint8_t AP[6] = { 0x10, 0x22, 0x33, 0x44, 0x55, 0x66 };
static uint8_t B[1024]; static uint32_t Bn;
static void h(const char *s) { for (unsigned v; *s && sscanf(s, "%2x", &v) == 1; s += 2) B[Bn++] = (uint8_t)v; }
#define EL_HT "2d1aef0917ffff0000000000000000000000000000000000000000000000"
#define EL_OP "3d162c050000000000000000000000000000000000000000"
#define EL_VHT "bf0cb2598933eaff0000eaff0000" "c005012a000000"
#define EL_WMM "dd180050f20201018000" "03a40000" "27a40000" "42435e00" "62322f00"
#define EL_RSN "30140100000fac040100000fac040100000fac020000"
static void frame(uint8_t fc) { memset(B, 0, 36); B[0] = fc; memcpy(B + 10, AP, 6); memcpy(B + 16, AP, 6); }
static void beacon(int rsn, int ht) { frame(0x80); B[32] = 100; Bn = 36; h("0004686f6d65" "01088c1298243048606c"); if (rsn) h(EL_RSN); if (ht) { h(EL_HT EL_OP EL_VHT); h(EL_WMM); } mgmt(B, Bn); }
static void auth_ok(void) { frame(0xb0); B[26] = 2; mgmt(B, 30); }
static void assoc_ok(int ht) { frame(0x10); B[24] = 0x11; B[28] = 1; B[29] = 0xc0; Bn = 30; h("01088c1298243048606c"); if (ht) { h(EL_HT EL_OP EL_VHT); h(EL_WMM); } mgmt(B, Bn); }
static void rx(const uint8_t *f, uint32_t n) { uint64_t pa = htt_buf_pa; memcpy(at(pa + 360, n), f, n); uint8_t m[20] = { 0x12 }; m[6] = 1; memcpy(m + 8, &pa, 8); uint16_t l = (uint16_t)n; memcpy(m + 16, &l, 2); uint8_t *c = malloc(20); memcpy(c, m, 20); htt_rx(c, 20); free(c); }
static uint8_t F[1700]; static uint8_t apn[32] = { 9 }, aptk[48];
static uint32_t eapol(uint16_t info, uint64_t rc, const uint8_t *data, uint16_t dl, int mic) { memset(F, 0, 32 + 99 + dl); F[0] = 8; F[1] = 2; memcpy(F + 4, radio_mac, 6); memcpy(F + 10, AP, 6); memcpy(F + 16, AP, 6); memcpy(F + 24, "\xaa\xaa\x03\0\0\0\x88\x8e", 8); uint8_t *e = F + 32, *k = e + 4; e[0] = 2; e[1] = 3; e[2] = (uint8_t)((95 + dl) >> 8); e[3] = (uint8_t)(95 + dl); k[0] = 2; k[1] = info >> 8; k[2] = (uint8_t)info; k[12] = (uint8_t)rc; memcpy(k + 13, apn, 32); k[93] = dl >> 8; k[94] = (uint8_t)dl; if (dl) memcpy(k + 95, data, dl); if (mic) { uint8_t o[20]; hmac_sha1(aptk, 16, e, 99 + dl, o); memcpy(k + 77, o, 16); } return 32 + 99 + dl; }
static void ptk(void) { const uint8_t *sn = txf + 32 + 4 + 13, *spa = txf + 10; uint8_t d[76]; int a = memcmp(AP, spa, 6) < 0, n = memcmp(apn, sn, 32) < 0; memcpy(d, a ? AP : spa, 6); memcpy(d + 6, a ? spa : AP, 6); memcpy(d + 12, n ? apn : sn, 32); memcpy(d + 44, n ? sn : apn, 32); prf(s_pmk, 32, "Pairwise key expansion", d, 76, aptk, 48); }
static uint32_t msg3(void) { uint8_t kd[40] = { 0xdd, 22, 0, 0x0f, 0xac, 1, 1, 0 }, w[48]; memset(kd + 8, 0x5a, 16); kd[24] = 0xdd; size_t wl = 40; CCSymmetricKeyWrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, aptk + 16, 16, kd, 32, w, &wl); return eapol(0x13ca, 2, w, (uint16_t)wl, 1); }
static int ups, downs; static uint8_t upmac[6];
static void hook(int up) { if (up) ups++, memcpy(upmac, radio_mac, 6); else downs++; }
static int bad; static void ck(const char *n, int ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", n); bad += !ok; }
static void setup(void) { rri_pa = pool_alloc(4096); static int once; if (once++) return;
	for (int c = 3; c < 5; c++) { ce[c].src_n = pow2(ce_attr[c].src_n); ce[c].src_pa = pool_alloc(ce[c].src_n * 16); ce[c].tx_pa = pool_alloc((uint64_t)ce_tx_slots(c) * ce_tx_sz(c)); }
	ce_up = 1; wmi_eid = 1; htt_eid = 2; ep[1].ul = 3; ep[1].credit_flow = 1; ep[1].credits = 100; ep[2].ul = 4;
	uint8_t r[4 + 36] = { 0 }, *p = put_tlv(r, TAG_READY_EVENT, 36); memcpy(p + 24, "\x02\x11\x22\x33\x44\x55", 6); ev(WMI_EV_READY, r, 40); uint8_t v[3] = { 0, 3, 3 }; vdev_on = 0; htt_rx(v, 3); radio_link_hook = hook; run(50); }
static void reset(void) { s_nsteps = 0; s_rejoin = 0; w_teardown(); s_state = S_IDLE; s_quiet_down = 0; s_join_asked = 0; vdev_moving = 0; pend_start = 0; answer_start = 1; hold_tx = 0; start_max = 10; nbss = 0; next_scan_ms = 0; ups = downs = 0; }
static int full(int rsn, int ht) { radio_join("home", rsn ? "password1" : ""); for (int i = 0; i < 400 && s_state != S_AUTH; i++) step(); auth_ok(); assoc_ok(ht); if (rsn) { rx(F, eapol(0x008a, 1, NULL, 0, 0)); ptk(); rx(F, msg3()); } step(); return s_state == S_UP; }

#define ROUTER 0x0101a8c0u
static void eth_rx(const uint8_t *d, uint16_t type, const uint8_t *p, uint32_t n) { memset(F, 0, 32); F[0] = 8; F[1] = 2; memcpy(F + 4, d, 6); memcpy(F + 10, AP, 6); memcpy(F + 16, AP, 6); memcpy(F + 24, "\xaa\xaa\x03\0\0\0", 6); F[30] = type >> 8; F[31] = (uint8_t)type; memcpy(F + 32, p, n); rx(F, 32 + n); }
static uint8_t bc[6] = { 255, 255, 255, 255, 255, 255 };
static uint32_t dhcp(uint8_t *p, int op, int type, const uint8_t *ch) { memset(p, 0, 300); p[0] = 0x45; p[9] = 17; p[21] = op == 2 ? 67 : 68; p[23] = op == 2 ? 68 : 67; uint8_t *b = p + 28; b[0] = (uint8_t)op; b[1] = 1; b[2] = 6; memcpy(b + 28, ch, 6); memcpy(b + 236, "\x63\x82\x53\x63\x35\x01", 6); b[242] = (uint8_t)type; memcpy(b + 243, "\x36\x04\xc0\xa8\x01\x01\x03\x04\xc0\xa8\x01\x01\xff", 13); return 300; }
static void dhcp_rx(int type, const uint8_t *ch) { uint8_t p[300]; uint32_t n = dhcp(p, 2, type, ch); eth_rx(bc, 0x800, p, n); }
static void dhcp_tx(int type) { uint8_t e[314] = { 255, 255, 255, 255, 255, 255 }; memcpy(e + 6, radio_mac, 6); e[12] = 8; dhcp(e + 14, 1, type, radio_mac); radio_tx_ether(e, 314); fw_complete(); }
static void ask(uint32_t ip, int n) { uint8_t e[42] = { 255, 255, 255, 255, 255, 255 }; memcpy(e + 6, radio_mac, 6); memcpy(e + 12, "\x08\x06\0\x01\x08\0\x06\x04\0\x01", 10); memcpy(e + 38, &ip, 4); while (n--) radio_tx_ether(e, 42); fw_complete(); }
static void arp_reply(void) { uint8_t p[28] = { 0, 1, 8, 0, 6, 4, 0, 2 }; eth_rx(radio_mac, 0x806, p, 28); }
static void noise(void) { uint8_t p[60] = { 0x45 }; for (int i = 0; i < 3; i++) eth_rx(bc, 0x800, p, 60); }
#include TESTS
