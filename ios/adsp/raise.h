/*
 * raise.h: raise to wake for slpid (2026-12-24). On this model iOS leaves the gesture to Apple's sensor coprocessor and only takes
 * its verdict: a 26-byte report from the HID service at page FF0C, usage 3 (CLGestureService, CMWakeGestureManager).
 * "Raised" here: with the display off, the phone came from another pose into the one it is looked at in (upright-ish, screen
 * tilted up to the face, not on its side), by at least RAISE_TURN degrees within RAISE_WINDOW, and is held still there.
 * It has to have been out of that pose since the display went off, so locking the phone in the hand does not wake it again,
 * and nothing may cover the proximity sensor (pocket, face down).
 *
 * The report, from CoreMotion 27.2: 0 type 6; 1 notification (1 Detected, 2 Dismissed, 3 Rejected, 4 PreDetection); 2 start pose
 * (1 FaceUp, 2 Other); 3 view pose (1 Nominal); 4 mode (1 Normal, 3 Nightstand); 5 host awake; 6-9 zero; 10 u64 mach time of the
 * detection; 18 u64 delta. The pose, mode and awake values are those CoreMotion itself falls back to.
 */
#ifndef RAISE_H
#define RAISE_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define RAISE_REPORT	26
#define RAISE_TURN	25.0f		/* degrees */
#define RAISE_WINDOW	1300		/* ms */
#define RAISE_HOLD	140		/* ms in the pose */
#define RAISE_HIST	32

struct raise {
	bool off, covered, armed;
	uint64_t off_ms, view_ms;	/* display off since; in the pose since (0: not in it) */
	struct { uint64_t ms; float up[3]; } h[RAISE_HIST];
	unsigned n;
};

static inline void raise_display(struct raise *r, bool off, uint64_t ms)
{
	if (off == r->off)
		return;
	r->off = off;
	r->off_ms = ms;
	r->armed = false;
	r->view_ms = 0;
	r->n = 0;
}

static inline bool raise_view(const float u[3])
{
	return u[1] > 0.38f && u[2] > 0.18f && fabsf(u[0]) < 0.45f;
}

/* one accelerometer sample in g, up positive (flat, screen up: z +1; upright: y +1), and the turn rate in rad/s; true: wake */
static inline bool raise_step(struct raise *r, const float a[3], float rate, uint64_t ms)
{
	const float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
	if (!r->off || !(n > 0.6f) || !(n < 1.6f))	/* shaken or thrown: no pose to be had */
		return false;
	const float u[3] = { a[0] / n, a[1] / n, a[2] / n };
	const unsigned k = r->n++ % RAISE_HIST;
	r->h[k].ms = ms;
	memcpy(r->h[k].up, u, sizeof(u));
	if (r->covered || !raise_view(u)) {
		r->view_ms = 0;
		if (!raise_view(u) && ms - r->off_ms > 300)
			r->armed = true;
		return false;
	}
	if (!r->view_ms)
		r->view_ms = ms;
	if (!r->armed || ms - r->view_ms < RAISE_HOLD || !(rate < 1.2f) || n < 0.8f || n > 1.25f)
		return false;
	float turn = 0;
	const unsigned c = r->n < RAISE_HIST ? r->n : RAISE_HIST;
	for (unsigned i = 0; i < c; i++)
		if (ms - r->h[i].ms <= RAISE_WINDOW) {
			const float d = u[0] * r->h[i].up[0] + u[1] * r->h[i].up[1] + u[2] * r->h[i].up[2];
			turn = fmaxf(turn, acosf(fmaxf(-1, fminf(1, d))) * 57.29578f);
		}
	if (ms - r->view_ms > RAISE_WINDOW)		/* drifted in slowly: not a raise, wait for the next one */
		r->armed = false;
	if (turn < RAISE_TURN)
		return false;
	r->armed = false;
	return true;
}

static inline unsigned raise_report(uint8_t o[RAISE_REPORT], uint64_t mach)
{
	static const uint8_t head[6] = { 6, 1, 1, 1, 1, 1 };
	memset(o, 0, RAISE_REPORT);
	memcpy(o, head, sizeof(head));
	memcpy(o + 10, &mach, 8);
	return RAISE_REPORT;
}
#endif
