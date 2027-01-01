/*
 * The gatekeeper: the phone's keymaster program in TrustZone keeps a password and signs, with a key that never leaves TrustZone, that it was given again.
 * Android asks for its screen lock's PIN this way before it adds a finger. Here it is a random password of ours, kept beside the fingers and readable by
 * root only. Qualcomm's own library does the talking; only its class GatekeeperHalDevice is used. Project Relish, MIT.
 */
#include "elf.h"
#include "host.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define USER 501u
static struct { uint32_t magic, pass_n, handle_n; uint8_t pass[32], handle[256]; } kept;
#define MAGIC 0x314b4752u
/* Android hands over what does not fit in registers in whole 8 byte steps, Apple packed: fill the steps */
typedef int (*enroll8_fn)(void *, uint64_t, const uint8_t *, uint64_t, const uint8_t *, uint64_t, const uint8_t *, uint64_t, uint8_t **, uint32_t *);
typedef int (*verify8_fn)(void *, uint64_t, uint64_t, const uint8_t *, uint64_t, const uint8_t *, uint64_t, uint8_t **, uint32_t *, uint8_t *);
static struct { void *vt, *utils; uint64_t level; uint64_t rest[8]; } dev;
static verify8_fn verify;
static char path[300];

static int
save(void)
{
	const int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	const int ok = f >= 0 && write(f, &kept, sizeof(kept)) == (ssize_t)sizeof(kept) && fsync(f) == 0;
	if (f >= 0)
		close(f);
	return ok ? 0 : -1;
}

int
gk_open(const char *dir, const char *file)
{
	static const char *const libs[] = { "libqcbor.so", "libkeymasterdeviceutils.so", "libkeymasterutils.so", "gatekeeper.so" };
	struct elf *e = NULL;
	char p[400];
	elf_partly = 1;
	for (int i = 0; i < 4; i++) {
		snprintf(p, sizeof(p), "%s/%s", dir, libs[i]);
		if ((e = elf_open(p, host_lookup)) == NULL) {
			elf_partly = 0;
			return host_log(6, "gatekeeper", "%s", elf_error()), -1;
		}
	}
	elf_partly = 0;
	uint8_t *vt = elf_sym(e, "_ZTV19GatekeeperHalDevice");
	void (*make)(void *, int) = (void (*)(void *, int))elf_find("_ZN14keymasterutils14KeymasterUtilsC1E26keymaster_security_level_t");
	enroll8_fn enroll = (enroll8_fn)elf_sym(e, "_ZN19GatekeeperHalDevice6enrollEjPKhjS1_jS1_jPPhPj");
	verify = (verify8_fn)elf_sym(e, "_ZN19GatekeeperHalDevice6verifyEjmPKhjS1_jPPhPjPb");
	if (!vt || !make || !enroll || !verify)
		return host_log(6, "gatekeeper", "this library is another one"), -1;
	dev.vt = vt + 16;
	dev.utils = calloc(1, 256);
	dev.level = 1;							/* TrustZone, not the secure processor */
	make(dev.utils, 1);
	snprintf(path, sizeof(path), "%s", file);
	int f = open(path, O_RDONLY);
	if (f >= 0) {
		if (read(f, &kept, sizeof(kept)) != (ssize_t)sizeof(kept) || kept.magic != MAGIC || kept.handle_n > sizeof(kept.handle))
			memset(&kept, 0, sizeof(kept));
		close(f);
	}
	if (kept.magic == MAGIC)
		return 0;
	f = open("/dev/urandom", O_RDONLY);
	if (f < 0 || read(f, kept.pass, sizeof(kept.pass)) != (ssize_t)sizeof(kept.pass))
		return -1;
	close(f);
	uint8_t *h = NULL;
	uint32_t n = 0;
	const int r = enroll(&dev, USER, NULL, 0, NULL, 0, kept.pass, sizeof(kept.pass), &h, &n);
	if (r || !h || n == 0 || n > sizeof(kept.handle))
		return host_log(6, "gatekeeper", "no password set: %d, %u bytes", r, n), -1;
	memcpy(kept.handle, h, n);
	kept.handle_n = n;
	kept.pass_n = sizeof(kept.pass);
	kept.magic = MAGIC;
	host_log(4, "gatekeeper", "password set (%u bytes to keep)", n);
	return save();
}

int
gk_token(uint64_t challenge, uint8_t token[69])
{
	uint8_t *t = NULL, again = 0;
	uint32_t n = 0;
	const int r = verify(&dev, USER, challenge, kept.handle, kept.handle_n, kept.pass, kept.pass_n, &t, &n, &again);
	if (r || !t || n != 69) {
		host_log(6, "gatekeeper", "no token: %d, %u bytes", r, n);
		if (r < 0)						/* it does not know our password (any more): a new one next time */
			(void)unlink(path);
		return -1;
	}
	memcpy(token, t, 69);
	memset(t, 0, n);
	free(t);
	return 0;
}
