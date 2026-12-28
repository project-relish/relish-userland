/*
 * torchd: the flashlight. The two LEDs beside the main camera hang on the PM8150L's flash block (SPMI SID 5, 0xd300), as
 * current sources of their own; no other part of this system touches that block.
 *   torchd serve     the job (com.relish.torchd): waits for the level the camera service gives (camera_device.c torch_set)
 *   torchd N         N of 1000 now (0 off), for a test; it stays so until the next level
 *   torchd status    the block's registers and faults, nothing written
 *
 * cameracaptured's sandbox keeps it from the hardware, so it says the level as the state of a Darwin notification: thousandths in
 * the low 32 bits, its pid in the high ones. A level whose process is gone is off.
 *
 * Access: /dev/pmem and the SPMI arbiter v5 as execution environment 0, as rebootbl.c: every peripheral has a channel of its
 * own there, so this does not meet the kernel's commands to others. Only a channel EE0 owns is written (another's write ends
 * in CrashDump). Current: at most 200 mA an LED (OnePlus's device tree: 300 as its default, 500 as the most); the PMIC's own
 * guards for short, open, battery droop and heat are switched on first, as its driver does.
 * Copyright 2026 Project Relish. SPDX-License-Identifier: MIT
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <notify.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pmem.h"

#define NAME		"org.relish.torch"
#define SPMI_CORE	0x0c440000ull
#define SPMI_CHNLS	0x0c600000ull
#define SPMI_OBSRVR	0x0e600000ull
#define SPMI_CNFG	0x0c40a000ull
#define SID		5
#define PERIPH		0xd3
#define MOST_MA		200

/* the block's registers; the ones of an LED are one after the other (+0, +1) */
enum {
	STATUS1 = 0x08, STATUS2 = 0x09, FAULTS = 0x10, SAFETY_TIMER = 0x40, CURRENT = 0x43, MODULE = 0x46, RESOLUTION = 0x47,
	STROBE = 0x49, LEDS = 0x4c, HEADROOM = 0x4d, AUTO_HEADROOM = 0x50, WARMUP = 0x51, SHORT_DELAY = 0x52, HEAT_RAMP = 0x55,
	DROOP_LEVEL = 0x61, DROOP_DELAY = 0x62, GUARDS = 0x76
};

static int apid = -1;
static bool failed;

static int
done(uint64_t ch)
{
	for (int i = 0; i < 2000; i++) {
		uint32_t s = rd32(ch + 0x08);

		if (s & 1)
			return s & 0x0e ? -1 : 0;
		usleep(5);
	}
	return -1;
}

static bool
find(void)
{
	uint32_t version = rd32(SPMI_CORE), n = rd32(SPMI_CORE + 4) & 0x7ff;

	if (version < 0x50000000u || version >= 0x70000000u || n > 512) {
		printf("torchd: SPMI arbiter %08x with %u channels, not the v5 one expected\n", version, n);
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t map = rd32(SPMI_CORE + 0x900 + 4 * i);

		if (map && (map >> 8 & 0xfff) == (SID << 8 | PERIPH) && (rd32(SPMI_CNFG + 0x700 + 4 * i) & 7) == 0)
			apid = (int)i;
	}
	if (apid < 0)
		printf("torchd: no channel of ours to the flash block\n");
	return apid >= 0;
}

static uint8_t
get(unsigned reg)
{
	uint64_t ch = SPMI_OBSRVR + 0x80ull * (unsigned)apid;

	wr32(ch, 1u << 27 | reg << 4);
	if (done(ch) != 0) {
		failed = true;
		return 0;
	}
	return (uint8_t)rd32(ch + 0x18);
}

static void
set(unsigned reg, uint8_t mask, uint8_t value)
{
	uint64_t ch = SPMI_CHNLS + 0x10000ull * (unsigned)apid;

	if (mask != 0xff)
		value = (uint8_t)((get(reg) & ~mask) | (value & mask));
	if (failed)
		return;
	wr32(ch + 0x10, value);
	wr32(ch, reg << 4);
	if (done(ch) != 0)
		failed = true;
}

static void
prepare(void)
{
	for (unsigned led = 0; led < 2; led++) {
		set(HEADROOM + led, 0xff, 0x84);	/* 325 mV, window 100 mV */
		set(SAFETY_TIMER + led, 0xff, 0x13);	/* the timer is for flashes: off */
	}
	set(AUTO_HEADROOM, 0xff, 0x03);
	set(SHORT_DELAY, 0x03, 3);
	set(WARMUP, 0x03, 2);
	set(GUARDS, 0x07, 0x07);
	set(HEAT_RAMP, 0x80, 0x80);
	set(DROOP_DELAY, 0x03, 2);
	set(DROOP_LEVEL, 0x37, 2 << 4 | 5);
}

/* thousandths of the brightest */
static bool
light(unsigned level)
{
	static unsigned now = ~0u;
	unsigned ma, step, code;

	level = level > 1000 ? 1000 : level;
	if (level == now)
		return true;
	failed = false;
	set(LEDS, 0x03, 0);
	if (level == 0) {
		set(MODULE, 0x80, 0);
		set(CURRENT, 0x7f, 0);
		set(CURRENT + 1, 0x7f, 0);
	} else {
		ma = 10 + level * (MOST_MA - 10) / 1000;
		step = ma <= 20 ? 5000 : 12500;		/* uA a step; the fine one for the dimmest */
		code = (ma * 1000 + step / 2) / step - 1;
		prepare();
		set(RESOLUTION, 0x0f, ma <= 20 ? 0x0f : 0);
		for (unsigned led = 0; led < 2; led++) {
			set(STROBE + led, 0x04, 0);	/* lit by software, not by the camera's strobe line */
			set(CURRENT + led, 0x7f, (uint8_t)code);
		}
		if (!failed) {
			set(MODULE, 0x80, 0x80);
			set(LEDS, 0x03, 0x03);
		}
	}
	if (failed) {
		failed = false;
		set(LEDS, 0x03, 0);
		set(MODULE, 0x80, 0);
		printf("torchd: the PMIC did not answer; off\n");
		now = ~0u;
		return false;
	}
	now = level;
	return true;
}

static void
status(void)
{
	static const uint8_t regs[] = { 4, 5, MODULE, LEDS, CURRENT, CURRENT + 1, RESOLUTION, STATUS1, STATUS2, FAULTS, GUARDS };
	uint8_t v[sizeof(regs)];

	failed = false;
	for (unsigned i = 0; i < sizeof(regs); i++)
		v[i] = get(regs[i]);
	printf("torchd: channel %d, type %02x %02x; module %02x leds %02x current %02x %02x step %02x; status %02x %02x, faults %02x, guards %02x%s\n",
	    apid, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], failed ? " (a read FAILED)" : "");
}

static pid_t owner;

static void
take(int token)
{
	uint64_t state = 0;

	notify_get_state(token, &state);
	owner = (pid_t)(state >> 32);
	unsigned level = (unsigned)(state & 0xffffffff);

	if (level != 0 && (owner <= 0 || (kill(owner, 0) != 0 && errno == ESRCH)))
		level = 0;
	if (light(level))
		printf("torchd: %u of 1000\n", level);
	if (level == 0)
		owner = 0;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: torchd serve | N (0 to 1000) | status\n");
		return 2;
	}
	pm_init();
	if (!find())
		return 1;
	if (strcmp(argv[1], "serve") != 0) {
		if (strcmp(argv[1], "status") != 0 && !light((unsigned)atoi(argv[1])))
			return 1;
		usleep(50000);
		status();
		return 0;
	}
	static int token;
	uint32_t r = notify_register_dispatch(NAME, &token, dispatch_get_main_queue(), ^(int t) { take(t); });

	if (r != NOTIFY_STATUS_OK) {
		printf("torchd: notify: %u\n", r);
		return 1;
	}
	signal(SIGTERM, SIG_IGN);
	dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
	dispatch_source_set_event_handler(term, ^{ light(0); exit(0); });
	dispatch_resume(term);
	/* a level whose process died */
	dispatch_source_t tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(tick, DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_source_set_event_handler(tick, ^{
		if (owner > 0 && kill(owner, 0) != 0 && errno == ESRCH)
			take(token);
	});
	dispatch_resume(tick);
	printf("torchd: ready\n");
	take(token);
	dispatch_main();
}
