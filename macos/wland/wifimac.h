/*
 * This phone's Wi-Fi address: since 2026-12-28 the one Android has, which OnePlus wrote into the partition "persist" at the factory; the kernel reads
 * it there (kern.sweet_wifi_mac, bsd/dev/sweet_wifimac.c). iOS's private addresses are another matter: they come with each join (bridge.c).
 * Without it (an older kernel, a phone whose persist has none) as before: every phone had 02:53:57:45:45:01 until 2026-12-24: two of them on one network got the same
 * IP address from the router and took it from each other. Now a locally administered address (02:...) made from the chip's
 * serial number, so it is the same after every boot and in iOS and macOS, and different on every phone. The serial itself
 * does not leave the phone (the address is a hash of it). /var/local/wifi-mac ("02:53:57:45:45:01") overrides it.
 */
#ifndef WIFIMAC_H
#define WIFIMAC_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>

/* m from "aa:bb:cc:dd:ee:ff"; 0 = usable (a unicast address, not all zero) */
static int wifi_mac_parse(const char *s, uint8_t m[6])
{
	unsigned v[6];
	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", v, v + 1, v + 2, v + 3, v + 4, v + 5) != 6)
		return -1;
	unsigned any = 0;
	for (int i = 0; i < 6; i++)
		any |= m[i] = (uint8_t)v[i];
	return any && !(m[0] & 1) ? 0 : -1;
}

static void wifi_mac_from_serial(uint32_t serial, uint8_t m[6])
{
	uint64_t h = 0xcbf29ce484222325ull;	/* FNV-1a over "relish-wifi" and the serial */
	const char *salt = "relish-wifi";
	for (const char *p = salt; *p; p++)
		h = (h ^ (uint8_t)*p) * 0x100000001b3ull;
	for (int i = 0; i < 4; i++)
		h = (h ^ (uint8_t)(serial >> (8 * i))) * 0x100000001b3ull;
	h ^= h >> 32;
	m[0] = 0x02;
	for (int i = 1; i < 6; i++)
		m[i] = (uint8_t)(h >> (8 * (i - 1)));
}

/* returns where it came from */
static const char *wifi_mac(const char *file, uint32_t serial, uint8_t m[6])
{
	char line[64] = "";
	FILE *f = fopen(file, "r");
	if (f) {
		if (!fgets(line, sizeof(line), f))
			line[0] = 0;
		fclose(f);
		if (wifi_mac_parse(line, m) == 0)
			return "file";
	}
	size_t n = sizeof(line) - 1;
	memset(line, 0, sizeof(line));
	if (sysctlbyname("kern.sweet_wifi_mac", line, &n, NULL, 0) == 0 && wifi_mac_parse(line, m) == 0)
		return "the phone's own";
	if (serial) {
		wifi_mac_from_serial(serial, m);
		return "chip serial";
	}
	static const uint8_t old[6] = { 0x02, 0x53, 0x57, 0x45, 0x45, 0x01 };
	memcpy(m, old, 6);
	return "built in: no chip serial";
}
#endif
