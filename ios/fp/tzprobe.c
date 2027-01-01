/*
 * tzprobe DIR NAME: can iOS start the fingerprint sensor's program in TrustZone? Says QSEE's version, which programs it knows, how the sensor's pins stand,
 * loads DIR/NAME.mdt (.b00 ...) and ends it again. Nothing is written to flash. Project Relish, MIT.
 */
#include "tz.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static void
say(const char *what, const struct tz_answer *a)
{
	printf("  %-22s ret %lld result %lld (0x%llx) type 0x%llx data %lld\n", what, (long long)a->ret, (long long)a->result, (unsigned long long)a->result,
	    (unsigned long long)a->type, (long long)a->data);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	struct tz_answer a;
	if (argc != 3)
		return fprintf(stderr, "usage: tzprobe DIR NAME\n"), 2;
	if (tz_open())
		return perror("/dev/pmem"), 1;
	const uint32_t v = tz_version(&a);
	say("version", &a);
	printf("  QSEE %u.%u.%u\n", v >> 22, v >> 12 & 0x3ff, v & 0xfff);
	if (a.ret)
		return 1;
	static const struct { int pin; const char *what; } pin[] = { { 101, "power" }, { 131, "reset" }, { 118, "interrupt" } };
	for (int i = 0; i < 3; i++) {		/* all three in the chip's south pin block */
		const uint64_t r = 0x03d00000ull + 0x1000ull * (unsigned)pin[i].pin;
		const uint32_t c = tz_reg(r), io = tz_reg(r + 4);
		printf("  pin %d (%s): control 0x%x (%s), in %u out %u\n", pin[i].pin, pin[i].what, c, c >> 9 & 1 ? "output" : "input", io & 1, io >> 1 & 1);
	}
	static const char *const known[] = { "keymaster64", "keymaster", "cmnlib64", "fingerprint" };
	for (int i = 0; i < 4; i++)
		if (tz_lookup(known[i], &a) == 0)
			say(known[i], &a);
	if (tz_lookup(argv[2], &a) == 0)
		say(argv[2], &a);
	printf("loading %s\n", argv[2]);
	fflush(stdout);
	if (tz_load(argv[1], argv[2], &a))
		return printf("  not loaded: %s\n", strerror(errno)), 1;
	say("loaded", &a);
	if (a.ret || a.result || a.type != 0xEE01)
		return printf("NOT STARTED\n"), 1;
	const uint32_t app = (uint32_t)a.data;
	if (tz_lookup(argv[2], &a) == 0)
		say("known by its name", &a);
	if (tz_unload(app, &a) == 0)
		say("ended", &a);
	printf("STARTED: TrustZone runs the sensor's program (id %u)\n", app);
	return 0;
}
