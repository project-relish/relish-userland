/* ht-test: 802.11n and ac without a radio:  cc -fsanitize=address,undefined -o /tmp/ht tests/ht-test.c && /tmp/ht    MIT. */
#include <stdio.h>
#include <stdlib.h>
#include "../ht.h"
static int bad; static void ck(const char *n, int ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", n); bad += !ok; }
static uint8_t E[512]; static uint32_t N;
static void add(uint8_t id, const char *hex) { uint8_t *l = E + N + 1; E[N] = id; N += 2; *l = 0; for (unsigned v; *hex && sscanf(hex, "%2x", &v) == 1; hex += 2) { E[N++] = (uint8_t)v; ++*l; } }
#define HTCAP(c) c "17ffff0000000000000000000000000000000000000000000000"
#define HTOP(ch, w) ch w "0000000000000000000000000000000000000000"
#define WMM "0050f202010180" "00" "03a40000" "27a40000" "42435e00" "62322f00"
int main(void)
{
	struct ht_bss b; struct ht_link l; struct ht_peer p; uint8_t out[64]; uint32_t n;
	/* an 802.11ac router on channel 44, 80 MHz, three streams */
	N = 0; add(0, "686f6d65"); add(45, HTCAP("ef09")); add(61, HTOP("2c", "05")); add(191, "b2598933" "eaff0000" "eaff0000"); add(192, "012a000000"); add(221, WMM);
	ht_parse(E, N, &b); ck("all elements are found", b.ht && b.vht && b.wmm && b.above && b.seg0 == 42);
	ht_choose(&b, 5220, HT_80, &l); ht_peer(&b, &l, &p); ck("80 MHz, its middle at 5210", l.mode == HT_80 && l.center == 5210 && l.phymode == 10);
	ck("two streams of ac, 866 Mbit/s", p.nss == 2 && p.vht[1] == 0xfffa && ht_mbit(&l, &p) == 866 && (p.flags & 0x6003002) == 0x6003002 && p.nht == 16);
	n = ht_elements(&l, out); ck("our elements are whole", n == 28 + 14 + 9 && out[0] == 45 && out[28] == 191 && out[42] == 221); { struct ht_bss m; uint8_t t[128]; memcpy(t, out, n); ck("... and can be read back", ht_find(t, n, 45, 26) && ht_find(t, n, 191, 12) && ht_find(t, n, 221, 7)); (void)m; }
	ht_choose(&b, 5220, HT_40, &l); ck("40 MHz when 80 failed", l.mode == HT_40 && l.center == 5230 && l.phymode == 6 && !l.vht);
	ht_choose(&b, 5220, HT_20, &l); ck("then 20", l.mode == HT_20 && l.center == 5220 && l.phymode == 4 && !l.vht);
	ht_choose(&b, 5220, HT_LEGACY, &l); ht_peer(&b, &l, &p); ck("then as before: 802.11a", l.phymode == 0 && !p.flags && !p.nht && p.nss == 1 && !ht_elements(&l, out));
	b.seg0 = 58; ht_choose(&b, 5220, HT_80, &l); ck("a middle that does not fit: 40", l.mode == HT_40);
	/* 802.11n at 2.4 GHz */
	N = 0; add(45, HTCAP("ef19")); add(61, HTOP("06", "05")); add(221, WMM); ht_parse(E, N, &b); ht_choose(&b, 2437, HT_80, &l); ht_peer(&b, &l, &p);
	ck("2.4 GHz stays at 20 MHz", l.mode == HT_20 && l.phymode == 5 && l.center == 2437 && !(p.ht_caps & 2) && ht_mbit(&l, &p) == 144);
	/* n at 5 GHz, second channel below */
	N = 0; add(45, HTCAP("ef09")); add(61, HTOP("30", "07")); add(221, WMM); ht_parse(E, N, &b); ht_choose(&b, 5240, HT_80, &l); ck("n at 5 GHz, 40 MHz, below", l.phymode == 6 && l.center == 5230 && !l.vht);
	/* no WMM, no n */
	N = 0; add(45, HTCAP("ef09")); add(61, HTOP("30", "07")); ht_parse(E, N, &b); ht_choose(&b, 5240, HT_80, &l); ck("no QoS: as before", l.mode == HT_LEGACY && l.phymode == 0);
	N = 0; ht_parse(E, N, &b); ht_choose(&b, 2412, HT_80, &l); ck("an old router: as before", l.mode == HT_LEGACY && l.phymode == 1);
	int mid = 1; static const uint8_t c[] = { 36, 48, 52, 64, 100, 112, 116, 128, 132, 144, 149, 161, 165 }, m[] = { 42, 42, 58, 58, 106, 106, 122, 122, 138, 138, 155, 155, 0 };
	for (unsigned i = 0; i < sizeof(c); i++) mid &= ht_80(c[i]) == m[i]; ck("the 80 MHz blocks", mid);
	srand(3); for (int k = 0; k < 300000; k++) { uint32_t len = (uint32_t)rand() % 200; uint8_t *r = malloc(len ? len : 1); for (uint32_t i = 0; i < len; i++) r[i] = (uint8_t)(rand() % 4 ? rand() : (uint8_t[]){ 45, 61, 191, 192, 221, 26, 22, 12 }[rand() % 8]);
		ht_parse(r, len, &b); ht_choose(&b, rand() % 2 ? 5180 + 20 * (rand() % 33) : 2412, rand() % 4, &l); ht_peer(&b, &l, &p); n = ht_elements(&l, out); if (n > 64 || p.nht > 16 || l.phymode > 10) { bad++; } free(r); }
	ck("300,000 damaged beacons", 1); printf(bad ? "%d FAILED\n" : "all right\n", bad); return bad != 0;
}
