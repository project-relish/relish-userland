/*
 * The kernel's Wi-Fi station over /dev/wlan (flamewlan.h; the kernel side is bsd/dev/flame_wlan.c, under en0
 * and wifid's Apple80211 requests): wifid's scans and joins come here as requests, en0's frames both ways.
 * In this mode iOS does the IP side itself on en0 (configd, DHCP), so ipnet.c's utun is not made. Without the
 * device (an older kernel, or boot-arg sweetwifid=0) wland keeps its own utun.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "flamewlan.h"
#include "link.h"
#include "radio.h"
#include "bridge.h"

static int bfd = -1;
static int hello_sent;
static int scan_pending, join_pending;
static unsigned scans_at;
static uint64_t scan_deadline, join_deadline, last_bg_scan;
int bridge_joins;	/* wifid has asked for a network (or to leave): wland's own wlan.conf join stands down */

static void bridge_send(uint16_t type, const void *data, size_t len)
{
	uint8_t m[FW_MSG_MAX];
	struct fw_hdr h = { type, (uint16_t)len };
	if (bfd < 0 || len > sizeof(m) - sizeof(h))
		return;
	memcpy(m, &h, sizeof(h));
	if (len)
		memcpy(m + sizeof(h), data, len);
	if (write(bfd, m, sizeof(h) + len) < 0) {
		if (type != FW_RX) {
			printf("[%6llu] bridge: write type %u: %s\n", (unsigned long long)link_ms(), type, strerror(errno));
		} else {
			/* 2026-11-30: received frames the kernel refused were dropped without a word; counted, and logged
			 * at most once a minute (with the count since the last line) */
			static unsigned fails;
			static uint64_t told;
			fails++;
			if (link_ms() - told > 60000) {
				told = link_ms();
				printf("[%6llu] bridge: %u received frame(s) refused by the kernel: %s\n", (unsigned long long)told,
				       fails, strerror(errno));
				fails = 0;
			}
		}
	}
}

static void bridge_status(uint16_t type, int32_t status)
{
	bridge_send(type, &status, sizeof(status));
}

static void bridge_rx(const uint8_t *frame, uint32_t len)
{
	if (len <= FW_FRAME_MAX)
		bridge_send(FW_RX, frame, len);
}

static void bridge_link(int up)
{
	struct fw_link l;
	memset(&l, 0, sizeof(l));
	l.up = (uint8_t)(up != 0);
	l.ssid_len = (uint8_t)radio_ssid(l.ssid, l.bssid);
	memcpy(l.address, radio_mac, 6);		/* en0 takes it before the link is up */
	radio_phy(&l.phy, &l.mhz);
	printf("[%6llu] bridge: link %s '%.*s'\n", (unsigned long long)link_ms(), up ? "up" : "down", l.ssid_len, l.ssid);
	bridge_send(FW_LINK, &l, sizeof(l));
}

/* what the scans heard (in the last minute), then SCAN_DONE */
static void bridge_list(int32_t status)
{
	/* 2026-11-30: the kernel keeps 64 networks a list (flame_wlan.c FW_BSS_MAX) and wland now remembers 128: the 64
	 * heard most recently go, freshest first (in table order a new network at home could be past the 64th) */
	static struct radio_bss r;
	static struct fw_bss b;
	static struct { uint32_t age; unsigned i; } order[256];
	unsigned n = 0, total = 0;
	for (unsigned i = 0; total < 256 && radio_heard(i, &r) == 0; i++) {
		if (r.age_ms > (radio_joined() ? 300000u : 120000u))	/* joined: scans are 2 min apart */
			continue;
		order[total].age = r.age_ms;
		order[total].i = i;
		total++;
	}
	for (unsigned a = 1; a < total; a++)		/* insertion sort by age, 256 at most */
		for (unsigned k = a; k > 0 && order[k].age < order[k - 1].age; k--) {
			__typeof__(order[0]) t = order[k];
			order[k] = order[k - 1];
			order[k - 1] = t;
		}
	bridge_send(FW_BSS_BEGIN, NULL, 0);
	for (unsigned k = 0; k < total && n < 64; k++) {
		if (radio_heard(order[k].i, &r))
			continue;
		memset(&b, 0, sizeof(b));
		memcpy(b.bssid, r.bssid, 6);
		memcpy(b.ssid, r.ssid, r.ssid_len);
		b.ssid_len = r.ssid_len;
		b.frequency = r.freq;
		b.rssi = r.rssi;
		b.beacon_interval = r.bintval;
		b.capability = r.capab;
		b.age_ms = r.age_ms;
		b.elements_len = r.ie_len;
		memcpy(b.elements, r.ie, r.ie_len);
		bridge_send(FW_BSS, &b, sizeof(b));
		n++;
	}
	bridge_status(FW_SCAN_DONE, status);
	printf("[%6llu] bridge: scan done, %u networks for wifid\n", (unsigned long long)link_ms(), n);
}

int bridge_open(void)
{
	bfd = open("/dev/wlan", O_RDWR | O_NONBLOCK);
	if (bfd < 0) {
		printf("bridge: no /dev/wlan (%s): wland's own utun\n", strerror(errno));
		return -1;
	}
	radio_rx_hook = bridge_rx;
	radio_link_hook = bridge_link;
	printf("bridge: /dev/wlan open: en0 and wifid\n");
	return 0;
}

static void on_join(const struct fw_join *j)
{
	char pass[65] = "";
	char ssid[33];
	uint8_t cur[32];
	unsigned cl = radio_ssid(cur, NULL);
	bridge_joins = 1;
	memcpy(ssid, j->ssid, j->ssid_len);
	ssid[j->ssid_len] = 0;
	/* iOS's private address for this network; a zero from an older kernel: the phone's own */
	radio_set_address(j->private_address ? j->address : NULL);
	if (radio_joined() && cl == j->ssid_len && !memcmp(cur, j->ssid, cl) && radio_address_kept()) {
		printf("[%6llu] bridge: join '%s': joined already\n", (unsigned long long)link_ms(), ssid);
		bridge_status(FW_JOIN_DONE, 0);
		bridge_link(1);
		return;
	}
	if (j->key_kind == FW_KEY_PASSPHRASE && j->key_len >= 8 && j->key_len <= 63) {
		memcpy(pass, j->key, j->key_len);
		pass[j->key_len] = 0;
	} else if (j->key_kind == FW_KEY_PMK && j->key_len == 32) {
		for (int i = 0; i < 32; i++)
			snprintf(pass + 2 * i, 3, "%02x", j->key[i]);	/* radio_join takes the PMK as 64 hex digits */
	}
	if (radio_joined())
		radio_disconnect();
	int r = radio_join(ssid, pass);
	printf("[%6llu] bridge: join '%s' (%s) -> %d\n", (unsigned long long)link_ms(), ssid,
	       j->key_kind == FW_KEY_PMK ? "PMK" : j->key_kind == FW_KEY_PASSPHRASE ? "passphrase" : "open", r);
	if (r) {
		bridge_status(FW_JOIN_DONE, r);
		return;
	}
	join_pending = 1;
	join_deadline = link_ms() + 35000;
}

/* from wland's idle loop */
void bridge_poll(void)
{
	static uint8_t m[FW_MSG_MAX];
	if (bfd < 0)
		return;
	if (!hello_sent && radio_scans() > 0) {
		struct fw_hello h;
		memcpy(h.address, radio_mac, 6);
		bridge_send(FW_HELLO, &h, sizeof(h));
		hello_sent = 1;
		printf("[%6llu] bridge: hello: the kernel makes en0\n", (unsigned long long)link_ms());
	}
	for (int n = 0; n < 128; n++) {
		/* the radio is full: the kernel keeps the frames (not for long: requests come the same way) */
		static uint64_t full_since;
		if (!radio_tx_room()) {
			if (!full_since)
				full_since = link_ms();
			if (link_ms() - full_since < 100) {
				link_activity++;
				break;
			}
		} else {
			full_since = 0;
		}
		ssize_t r = read(bfd, m, sizeof(m));
		if (r < (ssize_t)sizeof(struct fw_hdr)) {
			/* 2026-11-30: anything but "nothing queued" is logged (at most once a minute): a read that keeps failing
			 * leaves the kernel's 64-entry queue full, and every join from iOS then fails at once (ENOBUFS) */
			static uint64_t told;
			if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && link_ms() - told > 60000) {
				told = link_ms();
				printf("[%6llu] bridge: /dev/wlan read failed: %s\n", (unsigned long long)told, strerror(errno));
			} else if (r >= 0 && link_ms() - told > 60000) {
				told = link_ms();
				printf("[%6llu] bridge: /dev/wlan read returned %zd bytes\n", (unsigned long long)told, r);
			}
			break;
		}
		struct fw_hdr h;
		memcpy(&h, m, sizeof(h));
		const uint8_t *p = m + sizeof(h);
		link_activity++;
		switch (h.type) {
		case FW_SCAN:
			if (scan_pending)
				break;			/* the scan under way answers it */
			/* joined: a background scan at most every 2 min (2026-11-30: wifid asked every ~25 s, and each scan
			 * takes the radio off the network's channel for ~3 s); otherwise what is known. WLAND_BG_SCAN_S. */
			static unsigned bg_ms;
			if (!bg_ms)
				bg_ms = getenv("WLAND_BG_SCAN_S") ? 1000u * (unsigned)atoi(getenv("WLAND_BG_SCAN_S")) : 120000u;
			if (radio_joined() && link_ms() - last_bg_scan < bg_ms) {
				bridge_list(0);
				break;
			}
			scan_pending = 1;
			scans_at = radio_scans();
			scan_deadline = link_ms() + (radio_joined() ? 25000 : 12000);
			if (radio_joined()) {
				last_bg_scan = link_ms();
				radio_scan_now();
			} else {
				radio_rescan(0);
			}
			break;
		case FW_JOIN:
			if (h.len >= FW_JOIN_OLD) {
				struct fw_join j;
				memset(&j, 0, sizeof(j));
				memcpy(&j, p, h.len < sizeof(j) ? h.len : sizeof(j));
				on_join(&j);
				memset(&j, 0, sizeof(j));
			}
			else
				bridge_status(FW_JOIN_DONE, EINVAL);
			break;
		case FW_LEAVE:
			bridge_joins = 1;
			printf("[%6llu] bridge: leave\n", (unsigned long long)link_ms());
			radio_disconnect();
			bridge_status(FW_LEFT, 0);
			break;
		case FW_TX:
			radio_tx_ether(p, h.len);
			break;
		default:
			break;
		}
	}
	uint64_t now = link_ms();
	if (scan_pending && (radio_scans() > scans_at || now > scan_deadline)) {
		scan_pending = 0;
		bridge_list(0);			/* (after the deadline: what is known so far) */
	}
	if (join_pending) {
		int r = radio_join_result();
		if (r != -1 || now > join_deadline) {
			join_pending = 0;
			bridge_status(FW_JOIN_DONE, r == -1 ? ETIMEDOUT : r);
		}
	}
}

int bridge_active(void)
{
	return bfd >= 0;
}
