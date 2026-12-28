/*
 * See camera_pd.h. The IMX586 has pairs of pixels that see through the left and the right half of the lens. Out of focus the two halves'
 * pictures lie beside each other, by an amount and to a side that say where the focus is. The sensor sends them as a picture of 992x1488:
 * for each 16x16 of the frame's pixels 4 across (left, right, left, right: 8 pixels from pair to pair) and 8 down.
 *
 * The 8 lines of a block are added up (less noise; a pair is a pair on each of them), what is even along the line is taken out (the
 * two halves are lit differently), and the two are laid over each other at every shift that is likely: where they are most alike is it.
 */
#include <math.h>
#include <string.h>
#include "camera_pd.h"

#define PAIRS           496u            /* a line's */
#define REACH           14              /* pairs either way: 112 of the frame's pixels */
#define TRUST           0.45f           /* less alike than this is no measurement */

struct pd_look
pd_measure(const uint8_t *pd, uint32_t stride, uint32_t lines, const float window[4])
{
	struct pd_look none = { 0, 0 };
	int x0 = (int)(window[0] * PAIRS), x1 = (int)(window[2] * PAIRS), y0 = (int)(window[1] * (lines / 8)), y1 = (int)(window[3] * (lines / 8));
	double ll[2 * REACH + 1] = { 0 }, rr[2 * REACH + 1] = { 0 }, lr[2 * REACH + 1] = { 0 };
	float alike[2 * REACH + 1];

	x0 = x0 < REACH + 2 ? REACH + 2 : x0;
	x1 = x1 > (int)PAIRS - REACH - 2 ? (int)PAIRS - REACH - 2 : x1;
	y0 = y0 < 0 ? 0 : y0;
	y1 = y1 > (int)(lines / 8) ? (int)(lines / 8) : y1;
	if (pd == NULL || stride < PAIRS * 2 * 5 / 4 || x1 - x0 < 24 || y1 - y0 < 4) {
		return none;
	}
	for (int y = y0; y < y1; y++) {
		int32_t sum[2][PAIRS] = { { 0 } };
		float half[2][PAIRS];

		for (int i = 0; i < 8; i++) {
			const uint8_t *p = pd + (size_t)(y * 8 + i) * stride;

			for (unsigned k = 0; k < PAIRS; k += 2, p += 5) {
				sum[0][k] += p[0] << 2 | (p[4] & 3);
				sum[1][k] += p[1] << 2 | (p[4] >> 2 & 3);
				sum[0][k + 1] += p[2] << 2 | (p[4] >> 4 & 3);
				sum[1][k + 1] += p[3] << 2 | p[4] >> 6;
			}
		}
		memset(half, 0, sizeof(half));
		for (int h = 0; h < 2; h++) {
			for (unsigned k = 2; k < PAIRS - 2; k++) {
				half[h][k] = (float)(sum[h][k + 1] + sum[h][k + 2] - sum[h][k - 1] - sum[h][k - 2]);
			}
		}
		for (int d = -REACH; d <= REACH; d++) {
			const float *l = half[0], *r = half[1] + d;
			float a = 0, b = 0, c = 0;

			for (int k = x0; k < x1; k++) {
				a += l[k] * l[k];
				b += r[k] * r[k];
				c += l[k] * r[k];
			}
			ll[d + REACH] += a;
			rr[d + REACH] += b;
			lr[d + REACH] += c;
		}
	}
	int best = 0;
	for (int i = 0; i <= 2 * REACH; i++) {
		alike[i] = ll[i] > 0 && rr[i] > 0 ? (float)(lr[i] / sqrt(ll[i] * rr[i])) : 0;
		best = alike[i] > alike[best] ? i : best;
	}
	if (best == 0 || best == 2 * REACH || alike[best] < TRUST) {
		return none;            /* (further out than it reaches, or nothing with an edge there) */
	}
	float bend = alike[best - 1] - 2 * alike[best] + alike[best + 1];
	float part = bend < 0 ? 0.5f * (alike[best - 1] - alike[best + 1]) / bend : 0;

	return (struct pd_look){ ((float)(best - REACH) + part) * 8, alike[best] };
}

void
pd_note(struct pd_search *s, uint32_t at, struct pd_look look)
{
	if (look.trust <= 0 || s->n >= PD_PLACES) {
		return;
	}
	s->at[s->n] = (float)at;
	s->shift[s->n++] = look.shift;
}

bool
pd_learn(struct pd_module *m, const struct pd_search *s, uint32_t at, float *fit)
{
	float keep[PD_PLACES];
	double slope = 0, zero = 0;

	*fit = 0;
	for (unsigned i = 0; i < s->n; i++) {
		keep[i] = 1;
	}
	/* a line through the places, twice: the second time without those far from the first (a hand that moved, another thing in view) */
	for (int turn = 0; turn < 2; turn++) {
		double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0, least = INFINITY, most = -INFINITY, off = 0;

		for (unsigned i = 0; i < s->n; i++) {
			double x = s->at[i] - (double)at, y = s->shift[i];

			if (keep[i] == 0) {
				continue;
			}
			n++; sx += x; sy += y; sxx += x * x; sxy += x * y; syy += y * y;
			least = x < least ? x : least;
			most = x > most ? x : most;
		}
		double vx = n * sxx - sx * sx, vy = n * syy - sy * sy, vxy = n * sxy - sx * sy;

		if (n < 5 || most - least < 80 || vx <= 0 || vy <= 0) {
			return false;
		}
		slope = vxy / vx;
		zero = (sy - slope * sx) / n;
		*fit = (float)(vxy * vxy / (vx * vy));
		for (unsigned i = 0; i < s->n; i++) {
			off += keep[i] * fabs(s->shift[i] - zero - slope * (s->at[i] - (double)at));
		}
		for (unsigned i = 0; i < s->n; i++) {
			keep[i] = fabs(s->shift[i] - zero - slope * (s->at[i] - (double)at)) <= 2.5 * off / n + 0.5;
		}
	}
	if (*fit < 0.9f || fabs(slope) < 0.005) {
		return false;
	}
	if (m->searches > 0 && (slope / m->slope < 0.7 || slope / m->slope > 1.4)) {
		m->searches = 0;                /* not what was learned before: begun again with this one */
	}
	float part = 1.0f / (float)(m->searches < 7 ? m->searches + 1 : 8);
	m->slope = m->searches ? m->slope + ((float)slope - m->slope) * part : (float)slope;
	m->zero = m->searches ? m->zero + ((float)zero - m->zero) * part : (float)zero;
	m->searches++;
	return true;
}

bool
pd_steps(const struct pd_module *m, struct pd_look look, float *steps)
{
	if (m->searches == 0 || look.trust <= 0) {
		return false;
	}
	*steps = (m->zero - look.shift) / m->slope;
	return true;
}
