/*
 * The flash's replay protected memory as Qualcomm's librpmb.so expects it on Android: /dev/sg0 with SCSI's generic commands and the flash driver's
 * descriptor query. The kernel (bsd/dev/sweet_ufs.c, sweet_ufs_rpmb) carries the frames, which TrustZone signs and the flash checks. Project Relish, MIT.
 */
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct sg { int32_t id, dir; uint8_t cmd_len, sense_len; uint16_t vecs; uint32_t len; uint8_t *data; const uint8_t *cmd; uint8_t *sense; uint32_t timeout, flags;
	int32_t pack; uint8_t *user; uint8_t status, masked, msg, sense_used; uint16_t host, driver; int32_t left; uint32_t ms, info; };
struct query { uint32_t op; uint8_t idn, pad; uint16_t size; uint8_t buf[]; };

#ifdef __APPLE__
struct pmem_rpmb { uint64_t uaddr; uint32_t len; uint16_t op, idn; };
#define PMEM_RPMB	_IOW('P', 10, struct pmem_rpmb)
static int
carry(int op, int idn, uint8_t *b, uint32_t n)
{
	static int fd = -1;
	const struct pmem_rpmb q = { (uintptr_t)b, n, (uint16_t)op, (uint16_t)idn };
	if (fd < 0)
		fd = open("/dev/pmem", O_RDWR);
	return ioctl(fd, PMEM_RPMB, &q) ? errno : 0;
}
#else
static int
carry(int op, int idn, uint8_t *b, uint32_t n)
{
	printf("   sim rpmb op %d idn %d %u bytes, type %02x%02x\n", op, idn, n, op == 2 ? b[510] : 0, op == 2 ? b[511] : 0);
	if (op != 2)
		memset(b, 0, n);
	if (op == 0 && idn == 7)
		b[0x17] = 0x20;
	if (op == 0 && idn == 2)
		b[0x10] = 0x01;					/* 65536 pieces of 256 bytes */
	return 0;
}
#endif

int
rpmb_ioctl(unsigned long cmd, void *arg)
{
	if (cmd == 0x5382) {						/* which unit is this */
		memset(arg, 0, 8);
		*(uint32_t *)arg = 0x44u << 8;
		return 0;
	}
	if (cmd == 0x5388) {
		struct query *q = arg;
		const int e = q->op == 1 && q->size >= 2 && q->size < 256 ? carry(0, q->idn, q->buf, q->size) : EINVAL;
		if (e)
			host_log(6, "flash", "descriptor %u: %s", q->idn, strerror(e));
		return e ? -5 : 0;
	}
	if (cmd != 0x2285)
		return -25;
	struct sg *g = arg;
	g->status = g->masked = g->msg = g->sense_used = 0;
	g->host = g->driver = 0;
	g->left = 0;
	g->info = 0;
	const uint8_t c = g->cmd[0];
	if (c == 0x03) {						/* "what was wrong": the kernel has said it already */
		memset(g->data, 0, g->len);
		return 0;
	}
	if ((c != 0xa2 && c != 0xb5) || g->cmd[1] != 0xec || g->cmd[3] != 1 || g->vecs)
		return host_log(6, "flash", "command %02x is not for this", c), -22;
	const int e = carry(c == 0xa2 ? 1 : 2, 0, g->data, g->len);
	if (host_verbose || e)
		host_log(e ? 6 : 3, "flash", "protected memory, %s %u bytes: %s", c == 0xa2 ? "in" : "out", g->len, e ? strerror(e) : "good");
	if (e)
		g->status = 2, g->driver = 8;
	return 0;
}
