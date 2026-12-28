/*
 * The main camera's focus pixels (relish, 2026-12-26): which way the picture is out of focus and how far, from one frame (camera_pd.c).
 */
#ifndef CAMERA_PD_H
#define CAMERA_PD_H

#include <stdbool.h>
#include <stdint.h>

#define PD_STRIDE       1248u           /* the kernel's (sweet_camhw.c), for the IMX586's 992x1488 */
#define PD_LINES        1488u
#define PD_BYTES        (PD_STRIDE * PD_LINES)

struct pd_look {
	float   shift;                  /* the right halves' picture against the left halves', in the frame's pixels */
	float   trust;                  /* how alike the two are there, 0 to 1; 0: nothing to go by */
};

/* window: fractions of the frame, x0 y0 x1 y1 */
struct pd_look pd_measure(const uint8_t *pd, uint32_t stride, uint32_t lines, const float window[4]);

/* what a search saw: the shift at each place of the lens */
#define PD_PLACES       40
struct pd_search {
	unsigned n;
	float   at[PD_PLACES], shift[PD_PLACES];
};
void pd_note(struct pd_search *s, uint32_t at, struct pd_look look);

/* the module's own: how much the shift changes with a step of the lens, and what it is in focus; learned from searches that ended well */
struct pd_module {
	float   slope, zero;
	unsigned searches;
};
/* the search ended in focus at `at`: true if it taught something; *fit: how well its places lie on a line, 0 to 1 */
bool pd_learn(struct pd_module *m, const struct pd_search *s, uint32_t at, float *fit);
/* where the lens should go from `at`, in steps (nearer: more); false: not known */
bool pd_steps(const struct pd_module *m, struct pd_look look, float *steps);

#endif
