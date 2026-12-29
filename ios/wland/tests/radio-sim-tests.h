int main(int argc, char **argv) {
	unsigned N = argc > 1 ? (unsigned)atoi(argv[1]) : 200000; setup(); if (argc > 2 && atoi(argv[2])) quiet_log = 0;
	ck("vdev made once at start", vdev_on && !vdevs_bad);
	beacon(1, 1); ck("WPA2 + ac: joins", full(1, 1)); ck("80 MHz, centre 5210", last_phymode == 10 && last_center == 5210 && s_link.mode == HT_80 && ups == 1);
	reset(); beacon(1, 0); ck("WPA2, no n: joins as before", full(1, 0) && last_phymode == 0 && s_link.mode == 0);
	reset(); beacon(0, 0); ck("open, no n: joins", full(0, 0));
	reset(); beacon(0, 1); start_max = 9; ck("80 MHz refused by the firmware: joins", full(0, 1)); printf("     then phymode %u, mode %d, our VHT element %s in an 80 MHz BSS\n", last_phymode, s_link.mode, s_link.vht ? "SENT" : "not sent");
	ck("F1: narrower than the BSS without VHT", !(s_link.mode < HT_80 && s_link.vht));
	/* walked out of range: no auth reply once; later back in range */
	reset(); beacon(1, 1); radio_join("home", "password1"); run(6000); ck("out of range: join ends", s_state == S_IDLE && !s_join_asked);
	beacon(1, 1); ck("back in range: joins", full(1, 1)); printf("     mode now %d (3: 80 MHz, 0: 54 Mbit/s)\n", s_link.mode); ck("F2: not held at 802.11a for good", s_link.mode == HT_80);
	/* private address */
	reset(); uint8_t pm[6] = { 0x0a, 1, 2, 3, 4, 5 }; beacon(1, 1); radio_set_address(pm); ck("private address: joins", full(1, 1) && !memcmp(vmac, pm, 6) && !memcmp(upmac, pm, 6) && !vdevs_bad);
	reset(); beacon(1, 1); radio_set_address(NULL); ck("and back to the phone's own", full(1, 1) && !memcmp(vmac, wmi_mac, 6) && !vdevs_bad);
	/* group-addressed answers only. Until 2026-12-28 this test sent 20 broadcasts of nobody in particular and wanted the link kept; those prove nothing. Now a real DHCP exchange */
	uint8_t e[64] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	reset(); beacon(0, 1); full(0, 1); run(1000); dhcp_tx(1); ask(0x0b0b0b0b, 2); dhcp_rx(2, radio_mac); run(6000); dhcp_tx(3); ask(1, 2); dhcp_rx(5, radio_mac); run(200);
	ck("F3: DHCP by broadcast only, slow: still joined with ac", downs == 0 && s_state == S_UP && s_link.mode == HT_80);
	for (int i = 0; i < 6; i++) { ask(0x0b0b0b0b, 1); run(1000); } run(9000); ck("F3: then only announcements of ours: kept", downs == 0 && s_state == S_UP && s_link.mode == HT_80);
	ask(ROUTER, 1); arp_reply(); run(9000); ck("F3: the router answers us: proven, kept", s_flow_ok && downs == 0 && s_link.mode == HT_80);
	reset(); beacon(0, 1); full(0, 1); run(500); dhcp_rx(2, radio_mac); dhcp_rx(5, radio_mac); run(200); for (int i = 0; i < 8; i++) { ask(ROUTER, 1); run(1000); } run(1500); ck("F3b: lease by broadcast, but the router's answers do not get to us: without n/ac", s_nsteps == 1 && s_steps[0].most == HT_LEGACY && s_state != S_UP);
	reset(); beacon(0, 1); full(0, 1); run(500); for (int i = 0; i < 10; i++) { dhcp_tx(1); noise(); run(900); } ck("F3c: others' broadcasts are no proof: without n/ac", s_nsteps == 1 && s_state != S_UP);
	static const uint8_t other[6] = { 2, 9, 9, 9, 9, 9 }; reset(); beacon(0, 1); full(0, 1); run(500); for (int i = 0; i < 10; i++) { dhcp_tx(1); dhcp_rx(2, other); run(900); } ck("F3d: nor DHCP answers to another phone", s_nsteps == 1 && s_state != S_UP);
	reset(); beacon(0, 1); full(0, 1); for (int i = 0; i < 30; i++) { dhcp_tx(1); dhcp_rx(2, radio_mac); run(900); } ck("F3e: offers for ever, never a lease: not waited for without end", s_nsteps >= 1 || s_link.mode == 0);
	/* nobody answers, not at 802.11a either: not n/ac's fault */
	reset(); beacon(0, 1); full(0, 1); for (int i = 0; i < 10; i++) { dhcp_tx(1); run(1000); } beacon(0, 1); for (int i = 0; i < 400 && s_state != S_AUTH; i++) step(); auth_ok(); assoc_ok(1); step(); int was = s_link.mode; for (int i = 0; i < 12; i++) { dhcp_tx(1); run(1000); } ck("a dead network: 802.11a tried, kept up, and n/ac not blamed", was == 0 && s_state == S_UP && s_nsteps == 0);
	/* the passphrase */
	reset(); beacon(1, 1); radio_join("home", "password1"); int n4 = 0; for (int t = 0; t < 2; t++) { for (int i = 0; i < 400 && s_state != S_AUTH; i++) step(); auth_ok(); assoc_ok(1); n4 += s_state == S_4WAY; for (int i = 0; i < 4 && s_state == S_4WAY; i++) rx(F, eapol(0x008a, 1 + i, NULL, 0, 0)); }
	run(300); ck("wrong passphrase: said so after one more try at 802.11a", n4 == 2 && s_state == S_IDLE && s_result == EAUTH && !s_nsteps);
	/* the join that works at 802.11a after its handshake failed */
	reset(); beacon(1, 1); radio_join("home", "password1"); for (int i = 0; i < 400 && s_state != S_AUTH; i++) step(); auth_ok(); assoc_ok(1); run(100); frame(0xc0); B[24] = 15; mgmt(B, 26); for (int i = 0; i < 400 && s_state != S_AUTH; i++) step(); auth_ok(); assoc_ok(1); rx(F, eapol(0x008a, 1, NULL, 0, 0)); ptk(); rx(F, msg3()); step(); ck("handshake lost with ac, fine without: joined and remembered", s_state == S_UP && s_link.mode == 0 && s_nsteps == 1);
	/* on the way back by itself, and iOS asks for something else */
	reset(); beacon(1, 1); full(1, 1); downs = 0; w_link_lost("peer kickout"); run(100); int held = downs; radio_join("elsewhere", ""); ck("a join in the quiet time: iOS hears that the old link is down", held == 0 && downs == 1 && !s_rejoin);
	reset(); beacon(1, 1); full(1, 1); downs = 0; w_link_lost("peer kickout"); run(100); radio_disconnect(); run(9000); ck("leave in the quiet time: down, and no way back by itself", downs == 1 && s_state == S_IDLE && !s_join_asked && !s_rejoin);
	reset(); beacon(1, 1); radio_join("home", "password1"); for (int i = 0; i < 400 && s_state != S_AUTH; i++) step(); radio_disconnect(); ck("leave while a join of iOS's runs: it goes on, as before", s_state == S_AUTH);
	/* marks among the rates */
	reset(); beacon(0, 1); full(0, 1); s_body_len = 14; memcpy(s_body, "\x01\x08\x8c\x12\x98\x24\xb0\x48\x60\x6c\x32\x02\xff\xfe", 14); uint8_t rt[16]; ck("marks are no rates", w_ap_rates(rt) == 8 && rt[7] == 0x6c);
	/* the firmware forgets to say that a scan ended */
	reset(); lose_scan = 1; radio_scan_now(); radio_poll(); int sc = scanning; unsigned before = scans; beacon(0, 1); radio_join("home", ""); for (int i = 0; i < 100 && s_state < S_START; i++) { T += 500; radio_poll(); step(); } lose_scan = 0; ck("a scan that never ends does not hold up joins for ever", sc && scans > before && s_state >= S_START);
	reset(); uint8_t sm[8] = { 0 }; for (uint32_t l = 4; l <= 8; l++) { uint8_t *x = malloc(l); memset(x, 0, l); uint32_t id = 0x1d011; memcpy(x, &id, 4); wmi_rx(x, l); id = 3; memcpy(x, &id, 4); wmi_rx(x, l); free(x); } (void)sm; ck("short firmware messages", 1);
	/* the way back */
	legacy = 1; reset(); beacon(1, 1); ck("wifi-legacy: a/g, nothing of n or ac said", full(1, 1) && s_link.mode == 0 && last_phymode == 0 && !ht_find(s_assoc_req + 28, s_assoc_req_len - 28, 45, 1) && !ht_find(s_assoc_req + 28, s_assoc_req_len - 28, 191, 1)); for (int i = 0; i < 12; i++) { dhcp_tx(1); run(1000); } ck("wifi-legacy: never taken down by the check", s_state == S_UP); legacy = 0;
	/* a frame of ours never completed */
	reset(); beacon(0, 1); full(0, 1); hold_tx = 1; int sent = 0; for (int i = 0; i < 400; i++) sent += radio_tx_ether(e, 60) == 0; ck("256 frames in flight at most", sent == 256 && !radio_tx_room()); 
	ncomp = 0; hold_tx = 0; reset(); beacon(0, 1); full(0, 1); ck("F4: room again after a new join though they were never completed", (T += 6000, radio_tx_room())); memset(tx_busy, 0, sizeof(tx_busy)); tx_inflight = 0;
	/* unauthenticated message 1 while joined */
	reset(); beacon(1, 1); full(1, 1); for (int i = 0; i < 4; i++) rx(F, eapol(0x008a, 9, NULL, 0, 0)); ck("F5: forged message 1s do not end a link", s_state == S_UP);
	/* fuzz */
	srand(argc > 3 ? atoi(argv[3]) : 5); unsigned joins = 0; quiet_log = 1;
	for (unsigned k = 0; k < N; k++) {
		if (s_state == S_IDLE || rand() % 500 == 0) { reset(); beacon(rand() % 2, rand() % 4 != 0); radio_join("home", rand() % 2 ? "password1" : ""); for (int i = 0; i < 100 && s_state != S_AUTH; i++) step(); int d = rand() % 4; if (d > 0) auth_ok(); if (d > 1) assoc_ok(1); if (d > 2 && s_state == S_4WAY) { rx(F, eapol(0x8a, 1, NULL, 0, 0)); ptk(); rx(F, msg3()); } joins += s_state == S_UP; }
		int w = rand() % 6; uint8_t *s; uint32_t n;
		if (w < 3) { if (w == 0) { frame(0x80); Bn = 36; } else if (w == 1) { frame(0x10); B[28] = 1; Bn = 30; } else { frame((uint8_t[]){ 0xb0, 0xc0, 0xa0, 0x50 }[rand() % 4]); Bn = 36; } h("0004686f6d65" "01088c1298243048606c" EL_RSN EL_HT EL_OP EL_VHT); h(EL_WMM); s = B; n = Bn; }
		else if (w < 5) { uint8_t kd[80]; for (int i = 0; i < 80; i++) kd[i] = (uint8_t)rand(); n = rand() % 2 ? eapol((uint16_t)(rand() % 2 ? 0x1382 : 0x13ca), rand(), kd, (uint16_t)(rand() % 80), rand() % 2) : msg3(); s = F; }
		else { for (int i = 0; i < 100; i++) F[i] = (uint8_t)rand(); F[0] = 8; memcpy(F + 24, "\xaa\xaa\x03\0\0\0\x08\0", 8); if (rand() % 2) memcpy(F + 26, "\xaa\xaa\x03\0\0\0\x08\0", 8); s = F; n = 100; }
		if (w == 5 && rand() % 2) { uint8_t q[300]; uint32_t k = dhcp(q, 2, rand() % 7, radio_mac); memset(F, 0, 32); F[0] = 8; F[1] = 2; memset(F + 4, 255, 6); memcpy(F + 24, "\xaa\xaa\x03\0\0\0\x08\0", 8); memcpy(F + 32, q, k); n = 32 + k - rand() % 40; }
		for (int i = rand() % 6; i > 0; i--) s[(w < 3 ? 24 : 0) + rand() % (int)(n - 24)] = (uint8_t)(rand() % 3 ? rand() : (uint8_t[]){ 0, 1, 127, 255, 128 }[rand() % 5]);
		if (rand() % 3 == 0) n = (uint32_t)rand() % (n + 1);
		if (w < 3) mgmt(s, n); else rx(s, n);
		if (rand() % 20 == 0) { uint8_t r[64]; for (int i = 0; i < 64; i++) r[i] = (uint8_t)rand(); uint32_t rl = (uint32_t)rand() % 64; r[0] = rand() % 2 ? 7 : 0x12; uint8_t *c = malloc(rl + 1); memcpy(c, r, rl); if (rl) htt_rx(c, rl); free(c); uint16_t l = (uint16_t)(rand() % 40); memcpy(r, &l, 2); ev((uint32_t[]){ EV_VDEV_START_RESP, EV_PEER_STA_KICKOUT, EV_ROAM, WMI_EV_MGMT_RX, EV_DEBUG_MESG }[rand() % 5], r, rl); }
		if (rand() % 4 == 0) step();
	}
	printf("ok   fuzz: %u hostile frames, %u joins in between\n", N, joins);
	printf("%d FAILED\n", bad); return bad; }
