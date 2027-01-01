/* What an Android vendor library finds in our process (bionic.c), its device files (sensor.c) and TrustZone (qsee.c). Project Relish, MIT. */
#ifndef RELISH_HOST_H
#define RELISH_HOST_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
extern const char *host_root;		/* every path of the library's lies under this folder */
extern int host_verbose;		/* 1: also the library's "enter" and "exit" lines */
extern int host_quiet;			/* 1: nothing of the library's or ours from host_log */
void host_log(int prio, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void *host_lookup(const char *name);
void *host_thread(void *(*fn)(void *), void *arg);	/* a detached thread of ours */

struct fn { const char *name; void *p; };

/* files that are no files: numbers from here on */
#define FAKE_FD		0x10000
int dev_open(const char *path);				/* -1: an ordinary file */
int dev_ioctl(int fd, unsigned long cmd, void *arg);	/* Linux error numbers below 0 */
void dev_close(int fd);
int dev_event(int *what, int timeout_ms);		/* the next event of the sensor's "kernel driver"; 1: there is one */
void dev_post(int what);
int rpmb_ioctl(unsigned long cmd, void *arg);		/* rpmb.c: /dev/sg0 */
extern volatile int dev_rest;				/* 1: nobody waits for the sensor, its pin is not looked at */
void dev_off(void);					/* the sensor's power off, its pins as they were */
void dev_wrote(const char *path, const void *buf, size_t n);	/* something written to /sys or /proc */

void *ion_map(int fd, size_t len);			/* NULL: none of ours */
int ion_is(const void *p);
extern const struct fn qsee_fns[];
int qsee_open(const char *state);			/* ends what a run before left behind; 0 good */
void qsee_close(void);
void qsee_print_log(int all);				/* TrustZone's own words since the last call */
/* gk.c: the phone's gatekeeper signs that a password was right; the sensor's program wants that before it adds a finger. 0: good */
int gk_open(const char *lib_folder, const char *file);	/* file: our password for it, made at random the first time */
int gk_token(uint64_t challenge, uint8_t token[69]);
int touch_open(void);				/* touch.c: fingers on the sensor become events of its driver; 0: good */
int touch_arm(int x, int y, int r);		/* r 0: off */
int touch_light(int ms);				/* the light without a finger */
const char *touch_state(void);
int touch_shown(void);				/* the ring is there */
extern int touch_bare;					/* 1: SpringBoard draws the ring (relish139) */
extern void (*touch_screen)(void);		/* the display went on or off */
extern const char *qsee_images;				/* folder with the .mdt and .bNN files */
/* relish-fpd.c */
struct msg { int32_t type, pad, a, b, c; };
struct elf;
struct lib { struct elf *e; uint64_t *c; void *core; };
extern const char *stage;			/* for the words after a crash */
extern int where;
extern void (*lib_tell)(const struct msg *m);
int lib_start(const char *folder, const char *state, const char *hal, int rpmb, struct lib *l);
void lib_stop(struct lib *l);
void lib_group(struct lib *l);
/* serve.c */
int serve_ios(const char *folder, const char *state, const char *hal);
int ask(int n, char **words);
int lock_folder(const char *folder);		/* 0: it is ours; only one may talk to the sensor */
#endif
