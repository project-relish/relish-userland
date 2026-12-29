/*
 * 802.11n and ac for radio.c (2026-12-28): what the access point's elements say, what we say about ourselves, and what the firmware is told of both.
 * No radio in here, so that it can be tested on any computer (tests/ht-test.c). Until now the station was a plain 802.11a/g one, 54 Mbit/s at most.
 *
 * The chip (WCN3990/3998) as its SERVICE_READY_EXT says on both phones: two streams, 80 MHz, short guard interval, LDPC, STBC (one stream to receive),
 * MCS 0-9. The reordering of A-MPDUs and the block acknowledgement sessions are the firmware's business (SVC_RX_FULL_REORDER, HTT_RX_IN_ORD_PADDR_IND).
 * The commands' values follow Linux's ath10k (mac.c ath10k_peer_assoc_h_*, wmi-tlv.c; ISC, Copyright (c) 2005-2011 Atheros Communications Inc.,
 * 2011-2017 Qualcomm Atheros, Inc., 2018-2019 The Linux Foundation). Left out: beamforming, 160 MHz, 40 MHz at 2.4 GHz (the neighbours need the room).
 */
#ifndef HT_H
#define HT_H
#include <stdint.h>
#include <string.h>

enum { HT_LEGACY, HT_20, HT_40, HT_80 };	/* how much is tried: each step down after a failure */

struct ht_bss {					/* what the beacon or the association response says */
	int ht, vht, wmm;
	uint16_t ht_cap;
	uint8_t ampdu, mcs[2];
	uint32_t vht_cap;
	uint16_t vht_rx, vht_tx;		/* MCS maps */
	int above, below;			/* the second 20 MHz of a 40 MHz channel */
	int vht_width;				/* of the operation element: 0: 20/40 */
	uint8_t seg0;
	uint8_t ac[4][4];			/* WMM: BE, BK, VI, VO: aifsn+acm, ecw, txop */
};

struct ht_link {				/* what we make of it */
	int mode;				/* HT_* */
	int vht;
	uint32_t phymode, center;		/* wmi_phy_mode; MHz */
};

static const uint8_t *ht_find(const uint8_t *e, uint32_t n, uint8_t id, uint32_t least)
{
	for (uint32_t o = 0; o + 2 <= n && o + 2 + e[o + 1] <= n; o += 2 + e[o + 1])
		if (e[o] == id && e[o + 1] >= least)
			return e + o + 2;
	return NULL;
}

static uint16_t ht_16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static void ht_parse(const uint8_t *e, uint32_t n, struct ht_bss *b)
{
	const uint8_t *p;
	memset(b, 0, sizeof(*b));
	if ((p = ht_find(e, n, 45, 26))) {
		b->ht = 1;
		b->ht_cap = ht_16(p);
		b->ampdu = p[2];
		b->mcs[0] = p[3];
		b->mcs[1] = p[4];
	}
	if ((p = ht_find(e, n, 61, 22))) {
		if (p[1] & 4) {				/* any width allowed */
			b->above = (p[1] & 3) == 1;
			b->below = (p[1] & 3) == 3;
		}
	} else {
		b->ht = 0;
	}
	const uint8_t *c = ht_find(e, n, 191, 12), *op = ht_find(e, n, 192, 5);
	if (b->ht && c && op) {
		b->vht = 1;
		b->vht_cap = ht_16(c) | (uint32_t)ht_16(c + 2) << 16;
		b->vht_rx = ht_16(c + 4);
		b->vht_tx = ht_16(c + 8);
		b->vht_width = op[0];
		b->seg0 = op[1];
	}
	for (uint32_t o = 0; o + 2 <= n && o + 2 + e[o + 1] <= n; o += 2 + e[o + 1])
		if (e[o] == 221 && e[o + 1] >= 24 && !memcmp(e + o + 2, "\x00\x50\xf2\x02\x01", 5)) {
			b->wmm = 1;
			memcpy(b->ac, e + o + 2 + 8, 16);
		} else if (e[o] == 221 && e[o + 1] >= 7 && !memcmp(e + o + 2, "\x00\x50\xf2\x02\x00", 5)) {
			b->wmm = 1;
		}
}

/* the middle of the 80 MHz that channel C is in; 0: there is none */
static unsigned ht_80(unsigned c)
{
	if (c >= 36 && c <= 64)
		return c <= 48 ? 42 : 58;
	if (c >= 100 && c <= 144)
		return 106 + (c - 100) / 16 * 16;
	return c >= 149 && c <= 161 ? 155 : 0;
}

/* the best way both can, MOST at most, on the channel at FREQ MHz */
static void ht_choose(const struct ht_bss *b, uint32_t freq, int most, struct ht_link *l)
{
	const int two = freq < 4000;
	const unsigned ch = two ? 0 : (freq - 5000) / 5;
	memset(l, 0, sizeof(*l));
	l->center = freq;
	l->phymode = two ? 1 : 0;			/* MODE_11G, MODE_11A */
	if (most == HT_LEGACY || !b->ht || !b->wmm || !b->mcs[0])
		return;
	l->mode = HT_20;
	l->phymode = two ? 5 : 4;			/* MODE_11NG_HT20, MODE_11NA_HT20 */
	if (two)
		return;
	/* our map has MCS 0-7 at least of one stream; 3 is "none" */
	l->vht = b->vht && (b->vht_rx & 3) != 3 && (b->vht_tx & 3) != 3;
	if (l->vht)
		l->phymode = 8;				/* MODE_11AC_VHT20 */
	if (most >= HT_40 && (b->ht_cap & 2) && (b->above || b->below)) {
		l->mode = HT_40;
		l->center = b->above ? freq + 10 : freq - 10;
		l->phymode = l->vht ? 9 : 6;		/* MODE_11AC_VHT40, MODE_11NA_HT40 */
		const unsigned mid = ht_80(ch);
		if (most >= HT_80 && l->vht && b->vht_width >= 1 && b->vht_width <= 3 && mid &&
		    (b->vht_width != 1 || b->seg0 == mid)) {
			l->mode = HT_80;
			l->center = 5000 + 5 * mid;
			l->phymode = 10;		/* MODE_11AC_VHT80 */
		}
	}
	/* who says VHT gets 80 MHz frames from an 80 MHz AP: narrower than the AP is only possible as plain n */
	const int wide = b->vht_width ? HT_80 : b->above || b->below ? HT_40 : HT_20;
	if (l->vht && l->mode < wide) {
		l->vht = 0;
		l->phymode = l->mode == HT_40 ? 6 : 4;
	}
}

#define HT_OURS		(0x0001 | 0x000c | 0x0020 | 0x0080 | 0x0100)	/* LDPC, no SM power save, SGI 20, STBC: send, receive one */
#define VHT_OURS	(0x10u | 0x20u | 0x80u | 0x100u | 7u << 23)	/* LDPC, SGI 80, STBC send, receive one; A-MPDU 1 MB; MPDU 3895 */
#define VHT_MAP		0xfffa						/* two streams, MCS 0-9 */

/* our elements for the association request (after RSN); returns how much; 64 bytes are enough */
static uint32_t ht_elements(const struct ht_link *l, uint8_t *out)
{
	uint8_t *p = out;
	if (l->mode == HT_LEGACY)
		return 0;
	uint16_t cap = HT_OURS;
	if (l->mode >= HT_40)
		cap |= 0x0002 | 0x0040;			/* 40 MHz, SGI 40 */
	*p++ = 45;
	*p++ = 26;
	memset(p, 0, 26);
	p[0] = (uint8_t)cap;
	p[1] = (uint8_t)(cap >> 8);
	p[2] = 3 | 6 << 2;				/* A-MPDUs of 64 KB, 8 us between their parts */
	p[3] = p[4] = 0xff;				/* MCS 0-15 */
	p[15] = 1;					/* the same to send */
	p += 26;
	if (l->vht) {
		const uint32_t v = VHT_OURS;
		*p++ = 191;
		*p++ = 12;
		memset(p, 0, 12);
		memcpy(p, (uint8_t[]){ (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }, 4);
		p[4] = p[8] = VHT_MAP & 0xff;
		p[5] = p[9] = VHT_MAP >> 8;
		p += 12;
	}
	/* WMM information: without it no QoS, and without QoS no A-MPDU */
	memcpy(p, "\xdd\x07\x00\x50\xf2\x02\x00\x01\x00", 9);
	return (uint32_t)(p + 9 - out);
}

struct ht_peer {				/* the fields of WMI PEER_ASSOC_COMPLETE that n and ac fill */
	uint32_t flags, ht_caps, max_mpdu, density, rate_caps, nss, vht_caps, phymode, nht;
	uint8_t ht[16];
	uint32_t vht[4];			/* the most and the map to receive, the same to send */
};

static uint16_t ht_map(uint16_t theirs)
{
	uint16_t r = 0xfff0;
	for (int s = 0; s < 2; s++) {
		const unsigned a = theirs >> (2 * s) & 3, o = VHT_MAP >> (2 * s) & 3;
		r |= (uint16_t)((a == 3 || o == 3 ? 3 : a < o ? a : o) << (2 * s));
	}
	return r;
}

static void ht_peer(const struct ht_bss *b, const struct ht_link *l, struct ht_peer *p)
{
	static const uint8_t density[8] = { 0, 1, 1, 1, 2, 4, 8, 16 };
	memset(p, 0, sizeof(*p));
	p->nss = 1;
	p->phymode = l->phymode;
	if (l->mode == HT_LEGACY)
		return;
	uint16_t cap = b->ht_cap & (HT_OURS | 0x0002 | 0x0040);
	/* STBC goes the other way round: what we may send is what they can receive */
	cap = (uint16_t)((cap & ~0x0380) | ((b->ht_cap & 0x0300) ? 0x0080 : 0) | ((b->ht_cap & 0x0080) ? 0x0100 : 0));
	if (l->mode < HT_40)
		cap &= (uint16_t)~(0x0002 | 0x0040);
	p->flags = 0x2 | 0x1000;			/* QOS, HT */
	p->ht_caps = cap;
	p->max_mpdu = (1u << (13 + (b->ampdu & 3))) - 1;
	p->density = density[b->ampdu >> 2 & 7];
	p->rate_caps = 0x08;				/* HT */
	if (cap & 0x0001)
		p->flags |= 0x10000;			/* LDPC */
	if (l->mode >= HT_40) {
		p->flags |= 0x2000;
		p->rate_caps |= 0x02;
	}
	if (cap & (0x0020 | 0x0040))
		p->rate_caps |= 0x04;			/* SGI */
	if (cap & 0x0080) {
		p->rate_caps |= 0x20;
		p->flags |= 0x8000;
	}
	if (cap & 0x0100) {
		p->rate_caps |= 1u << 6;
		p->flags |= 0x8000;
	}
	for (int i = 0; i < 16; i++)
		if (b->mcs[i / 8] >> (i % 8) & 1)
			p->ht[p->nht++] = (uint8_t)i;
	if (b->mcs[1]) {
		p->rate_caps |= 0x01;			/* two streams */
		p->nss = 2;
	}
	if (!l->vht)
		return;
	p->flags |= 0x2000000;
	if (l->mode == HT_80)
		p->flags |= 0x4000000;
	uint32_t v = b->vht_cap & (0x3u | 0x10u | 0x20u);
	v |= (b->vht_cap & 0x700u) ? 0x80u : 0;
	v |= (b->vht_cap & 0x80u) ? 0x100u : 0;
	const uint32_t e = b->vht_cap >> 23 & 7, big = (1u << (13 + e)) - 1;
	p->vht_caps = v | e << 23;
	if (big > p->max_mpdu)				/* some routers say 0 there: keep the HT value */
		p->max_mpdu = big;
	p->vht[1] = ht_map(b->vht_rx);
	p->vht[3] = ht_map(b->vht_tx);
	p->nss = (p->vht[1] >> 2 & 3) != 3 ? 2 : 1;
}

/* the most this link can do, Mbit/s (for the log) */
static unsigned ht_mbit(const struct ht_link *l, const struct ht_peer *p)
{
	static const uint16_t ht1[] = { 54, 72, 150 }, ac1[] = { 54, 86, 200, 433 };
	return (l->vht ? ac1[l->mode] : ht1[l->mode > 2 ? 2 : l->mode]) * (l->mode ? p->nss : 1);
}
#endif
