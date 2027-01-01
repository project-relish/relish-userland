/*
 * Programs in TrustZone (Qualcomm's QSEE) from iOS, over /dev/pmem: load one from the phone's own firmware, talk to it, end it. Project Relish, MIT.
 * The calls are the secure monitor's public numbers for Armv8 (owner 50 = QSEE, 48 = its programs). All addresses are physical.
 */
#ifndef RELISH_TZ_H
#define RELISH_TZ_H
#include <stddef.h>
#include <stdint.h>

struct tz_answer {
	int64_t ret;		/* the monitor's own status: 0 good, < 0 refused */
	uint64_t result;	/* QSEE's: 0 good, 1 it waits for a service of ours (data: which), else failed */
	uint64_t type;		/* 0xEE01: data is a program's id; 0xEE02: a service's */
	uint64_t data;
};
#define TZ_INCOMPLETE	1u
#define TZ_BLOCKED	2u
#define TZ_TABLE	32		/* bytes: where a command holds addresses of shared memory, 4 entries of two words */

extern uint64_t tz_list;	/* a page for long argument lists; made when needed, the caller's to free */
int tz_open(void);					/* 0, or -1 with errno */
uint64_t tz_alloc(uint64_t size);			/* physical address, 0: none */
void tz_free(uint64_t pa);
int tz_put(uint64_t pa, const void *buf, size_t n);
int tz_get(uint64_t pa, void *buf, size_t n);
uint32_t tz_reg(uint64_t pa);
uint32_t tz_version(struct tz_answer *a);		/* QSEE's */
int tz_lookup(const char *name, struct tz_answer *a);
int tz_load(const char *dir, const char *name, struct tz_answer *a);	/* DIR/NAME.mdt and .b00 on; 0: a has the answer */
int tz_unload(uint32_t app, struct tz_answer *a);
/* a command to a program. table: physical address of its TZ_TABLE. An answer with TZ_INCOMPLETE wants a service: do it, then tz_reply, whose answer counts */
int tz_send(uint32_t app, uint64_t req, uint32_t req_len, uint64_t rsp, uint32_t rsp_len, uint64_t table, struct tz_answer *a);
int tz_listen(uint32_t id, uint64_t pa, uint32_t len, struct tz_answer *a);	/* a service of ours, for the programs; pa, len: what both read and write */
int tz_deaf(uint32_t id, struct tz_answer *a);
int tz_reply(uint32_t id, uint32_t status, uint64_t table, struct tz_answer *a);
int tz_log(uint64_t pa, uint32_t len, struct tz_answer *a);	/* QSEE writes its log there from now on: two 16 bit words (turns, place), then the text */
#endif
