/*
 * gps5g: GPS on the 7T Pro 5G (2026-12-28). Its inner modem has no location service: that is in the SDX55, the 5G modem, which runs its own firmware
 * and rests (mdm.c mdm_rest). This wakes the link to it (/dev/sweetmhi_ipcr, bsd/dev/sweet_pcie1.c), speaks QRTR with it as wland does with the inner
 * modem, and lets gnss.c do the rest. A process of its own, beside wland: Wi-Fi does not know of it.
 *
 *   wland gps5g          until SIGTERM (sweet-gnssfeed starts and ends it as apps want the location); the SDX55 goes back to rest at the end
 *   wland gps5g SECS     for a test: as if the location were wanted, for so long
 *   wland gps5g look     only what services the SDX55 has
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include "link.h"
#include "qmi.h"
#include "gnss.h"
#include "dms.h"
#include "mdm.h"
#include "gps5g.h"
#include "pmem.h"

#define DEV	"/dev/sweetmhi_ipcr"
static int fd = -1, services;
static volatile sig_atomic_t ending;

static void on_end(int s)
{
	(void)s;
	ending = 1;
}

static int to_sdx55(const void *data, uint32_t len)
{
	const ssize_t n = write(fd, data, len);
	if (n != (ssize_t)len)
		printf("gps5g: %u bytes not sent: %s\n", len, strerror(errno));
	return n == (ssize_t)len ? 0 : -1;
}

static void from_sdx55(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	uint32_t w[5] = { 0 };
	memcpy(w, d, n < sizeof(w) ? n : sizeof(w));
	if (h->type == QRTR_TYPE_DATA) {
		if (h->confirm_rx)
			qrtr_resume_tx(h);
		if (h->dst_port == GNSS_PORT)
			gnss_handle(h, d, n);
		else if (h->dst_port == DMS_PORT)
			dms_handle(h, d, n);
		return;
	}
	if (h->type == QRTR_TYPE_HELLO) {
		static int greeted;
		printf("[%6llu] gps5g: the SDX55 is there: node %u\n", (unsigned long long)link_ms(), h->src_node);
		if (!greeted++) {
			uint32_t hello[5] = { QRTR_TYPE_HELLO };
			qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, h->src_node, QRTR_PORT_CTRL, hello, sizeof(hello));
		}
	} else if (h->type == QRTR_TYPE_NEW_SERVER) {
		services++;
		printf("gps5g:   service %#x instance %#x at %u:%x\n", w[1], w[2], w[3], w[4]);
		if (w[1] == GNSS_SERVICE)
			gnss_new_server(w[3], w[4]);
		else if (w[1] == DMS_SERVICE)
			dms_new_server(w[3], w[4]);
	}
}

static int rest_state(void)
{
	int v = 0;
	size_t n = sizeof(v);
	return sysctlbyname("kern.sweet_pcie1_rest", &v, &n, NULL, 0) ? 0 : v;
}

int gps5g(const char *how)
{
	static uint8_t b[65536];
	const int look = how && !strcmp(how, "look");
	const unsigned secs = how && !look ? (unsigned)atoi(how) : 0;
	uint64_t end = 0, touched = 0;
	int lock = open("/var/local/gps5g.lock", O_RDWR | O_CREAT, 0600);

	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		printf("gps5g: runs already\n");
		return 1;
	}
	signal(SIGTERM, on_end);
	signal(SIGINT, on_end);
	/* after a start of the phone its firmware goes over and it lies down first (wland mdm-rest, about half a minute after Wi-Fi) */
	for (int t = 0; rest_state() <= 0 && t < 120 && !ending; t++) {
		if (t == 0)
			printf("gps5g: waiting for the SDX55 to be on its own firmware and at rest\n");
		sleep(1);
	}
	if (rest_state() <= 0) {				/* the link is mdm-rest's or a test's still: not ours to switch off */
		printf("gps5g: the SDX55 is not at rest (%d)\n", rest_state());
		return 1;
	}
	/* it rests a moment before mdm-rest has switched the link's clocks and power off */
	for (int i = 0; i < 100 && (rd32(0x18d004) & 0x80000000u); i++)
		usleep(10000);
	if ((fd = open(DEV, O_RDWR)) < 0) {
		const int e = errno;
		printf("gps5g: no way to the SDX55 (%s): %s\n", DEV, strerror(e));
		if (e != EBUSY)					/* the link woke, then something failed: off again */
			mdm_link_off();
		return 1;
	}
	printf("[%6llu] gps5g: the link to the SDX55 is awake\n", (unsigned long long)link_ms());
	link_raw = to_sdx55;
	uint32_t hello[5] = { QRTR_TYPE_HELLO };
	qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, QRTR_NODE_BCAST, QRTR_PORT_CTRL, hello, sizeof(hello));
	if (look || secs)
		end = link_ms() + (look ? 5000 : secs * 1000ull);
	unsigned quiet = 0;
	int broken = 0;
	const pid_t parent = getppid();
	while (!broken) {
		ssize_t n;
		if (getppid() != parent)		/* sweet-gnssfeed is gone: nobody would end us, and its next one would find the lock taken */
			ending = 1;
		while ((n = read(fd, b, sizeof(b))) > 0) {
			quiet = 0;
			link_raw_in(from_sdx55, b, (uint32_t)n);
		}
		if (n < 0 && errno != EWOULDBLOCK && errno != EAGAIN) {
			printf("gps5g: the SDX55 does not answer any more: %s\n", strerror(errno));
			broken = 1;
			break;
		}
		if (secs && link_ms() - touched > 5000) {	/* a test: wanted */
			touched = link_ms();
			close(open(GNSS_WANT, O_WRONLY | O_CREAT | O_TRUNC, 0644));
		}
		if (!look)
			gnss_poll();
		if (ending || (end && link_ms() > end))
			gnss_quit = 1;
		static uint64_t quit_at;
		if (gnss_quit) {
			if (!quit_at)
				quit_at = link_ms();
			if (look || gnss_idle() || link_ms() - quit_at > 6000)
				break;
		}
		if (!services && link_ms() > 60000 && !gnss_quit) {
			printf("gps5g: no word from the SDX55 in a minute\n");
			gnss_quit = 1;
		}
		/* a fix a second: often while it talks, seldom in between (each look goes over the link) */
		quiet = quiet < 100 ? quiet + 1 : 100;
		usleep(quiet < 20 ? 10000 : quiet < 60 ? 30000 : 100000);
	}
	printf("[%6llu] gps5g: %d services; the SDX55 goes to rest\n", (unsigned long long)link_ms(), services);
	close(fd);
	unlink(GNSS_FIX);
	mdm_link_off();
	return broken || !services ? 1 : 0;
}
